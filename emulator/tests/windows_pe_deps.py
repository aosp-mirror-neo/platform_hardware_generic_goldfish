"""Windows PE import parser and release-zip DLL packaging validator."""

from collections import deque
import posixpath
import zipfile

import pefile

# Standard Windows OS DLLs guaranteed to be provided by the OS (System32).
# MSVC / VC++ Redistributable DLLs (msvcp140*.dll, vcruntime140*.dll,
# concrt140.dll, etc.) are intentionally EXCLUDED because hosts may lack them
# or ship an older ABI-incompatible version in System32.
WINDOWS_SYSTEM_DLLS: frozenset[str] = frozenset({
    "advapi32.dll",
    "avrt.dll",
    "bcrypt.dll",
    "bcryptprimitives.dll",
    "bthprops.cpl",
    "cfgmgr32.dll",
    "combase.dll",
    "comctl32.dll",
    "comdlg32.dll",
    "credui.dll",
    "crypt32.dll",
    "cryptui.dll",
    "d3d9.dll",
    "d3d11.dll",
    "d3d12.dll",
    "dbghelp.dll",
    "dcomp.dll",
    "dhcpcsvc.dll",
    "dismapi.dll",
    "dnsapi.dll",
    "dwmapi.dll",
    "dwrite.dll",
    "dxgi.dll",
    "gdi32.dll",
    "gdiplus.dll",
    "hid.dll",
    "imagehlp.dll",
    "imm32.dll",
    "iphlpapi.dll",
    "kernel32.dll",
    "kernelbase.dll",
    "mf.dll",
    "mfplat.dll",
    "mfreadwrite.dll",
    "mmdevapi.dll",
    "msi.dll",
    "msvcrt.dll",
    "mswsock.dll",
    "ncrypt.dll",
    "netapi32.dll",
    "normaliz.dll",
    "ntdll.dll",
    "ole32.dll",
    "oleacc.dll",
    "oleaut32.dll",
    "opengl32.dll",
    "pdh.dll",
    "powrprof.dll",
    "propsys.dll",
    "psapi.dll",
    "rpcrt4.dll",
    "secur32.dll",
    "setupapi.dll",
    "shcore.dll",
    "shell32.dll",
    "shlwapi.dll",
    "ucrtbase.dll",
    "uiautomationcore.dll",
    "urlmon.dll",
    "user32.dll",
    "userenv.dll",
    "uxtheme.dll",
    "version.dll",
    "virtdisk.dll",
    "wevtapi.dll",
    "winhttp.dll",
    "winhvplatform.dll",
    "wininet.dll",
    "winmm.dll",
    "winspool.drv",
    "wintrust.dll",
    "winusb.dll",
    "wlanapi.dll",
    "wldap32.dll",
    "ws2_32.dll",
    "wsock32.dll",
    "wtsapi32.dll",
})

_API_SET_PREFIXES = ("api-ms-win-", "ext-ms-win-")

# MSVC debug CRT DLLs linked under --config=debug (/MDd). These are
# intentionally excluded from release zips and are only permitted when
# allow_debug_crt=True (i.e. Bazel compilation_mode=dbg).
WINDOWS_DEBUG_CRT_DLLS: frozenset[str] = frozenset({
    "msvcp140d.dll",
    "msvcp140d_atomic_wait.dll",
    "ucrtbased.dll",
    "vcruntime140d.dll",
    "vcruntime140_1d.dll",
})

# Redistributable runtime DLL prefixes that may exist in System32 at an older
# ABI-incompatible version and therefore must live in the executable directory
# (which Windows searches before System32).
_REDIST_RUNTIME_PREFIXES = (
    "concrt",
    "mfc",
    "msvcp",
    "vccorlib",
    "vcomp",
    "vcruntime",
)

_IMPORT_DIRECTORIES = (
    ("IMAGE_DIRECTORY_ENTRY_IMPORT", "DIRECTORY_ENTRY_IMPORT"),
    ("IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT", "DIRECTORY_ENTRY_DELAY_IMPORT"),
)


def is_windows_system_dll(dll_name: str) -> bool:
    """Returns True if dll_name is a standard Windows OS DLL or API set."""
    lower = dll_name.lower()
    return lower.startswith(_API_SET_PREFIXES) or lower in WINDOWS_SYSTEM_DLLS


def is_redist_runtime_dll(dll_name: str) -> bool:
    """Returns True if dll_name is an MSVC/VC++ redistributable runtime DLL."""
    lower = dll_name.lower()
    return lower.endswith(".dll") and lower.startswith(_REDIST_RUNTIME_PREFIXES)


def _is_ignored_dependency(dll_name: str, *, allow_debug_crt: bool) -> bool:
    lower = dll_name.lower()
    return is_windows_system_dll(lower) or (
        allow_debug_crt and lower in WINDOWS_DEBUG_CRT_DLLS
    )


def parse_pe_imported_dlls(data: bytes) -> set[str]:
    """Parses normal and delay-load PE import tables, returning lowercase DLL names."""
    try:
        pe = pefile.PE(data=data, fast_load=True)
    except pefile.PEFormatError as exc:
        raise ValueError(str(exc)) from exc

    try:
        pe.parse_data_directories(
            directories=[
                pefile.DIRECTORY_ENTRY[dir_name]
                for dir_name, _ in _IMPORT_DIRECTORIES
            ],
            import_dllnames_only=True,
        )
        warnings = pe.get_warnings()
        if warnings:
            raise ValueError(f"PE parsing warnings: {'; '.join(warnings)}")

        imported: set[str] = set()
        data_dirs = pe.OPTIONAL_HEADER.DATA_DIRECTORY
        for dir_name, attr_name in _IMPORT_DIRECTORIES:
            dir_idx = pefile.DIRECTORY_ENTRY[dir_name]
            entries = getattr(pe, attr_name, ())
            has_dir = (
                dir_idx < len(data_dirs)
                and data_dirs[dir_idx].VirtualAddress != 0
            )
            if has_dir and not entries:
                raise ValueError(
                    f"Non-zero {dir_name} "
                    f"(RVA {data_dirs[dir_idx].VirtualAddress:#x}) "
                    "yielded no import entries"
                )
            for entry in entries:
                if not entry.dll or entry.dll == b"*invalid*":
                    raise ValueError(
                        f"Invalid DLL name in {dir_name}: {entry.dll!r}"
                    )
                imported.add(
                    entry.dll.decode("ascii", errors="replace").lower()
                )
        return imported
    except pefile.PEFormatError as exc:
        raise ValueError(str(exc)) from exc
    finally:
        pe.close()


def _host_exe_dirs_for_dll(
    dll_dir: str, dirs_with_exes: set[str]
) -> list[str] | None:
    """Returns host executable directories whose processes load DLLs in dll_dir.

    Returns None for unmapped directories that contain no executable so callers
    fail closed instead of silently trusting DLLs outside any host .exe dir.
    """
    if dll_dir == "emulator/lib/qemu" or dll_dir.startswith("emulator/lib/qemu/"):
        return ["emulator/bin"]
    if dll_dir == "emulator/lib64" or dll_dir.startswith("emulator/lib64/"):
        return ["emulator", "emulator/bin"]
    if dll_dir in dirs_with_exes:
        return [dll_dir]
    return None


def _can_use_fallback_dir(
    dep: str, host_dir: str, fallback_dir: str | None
) -> bool:
    """Returns True if dep may be satisfied in fallback_dir (the DLL's own dir)."""
    return (
        fallback_dir is not None
        and fallback_dir != host_dir
        and not dep.endswith(".exe")
        and not is_redist_runtime_dll(dep)
    )


def _format_missing_dep(
    root_entry: str,
    chain: tuple[str, ...],
    dep: str,
    host_dir: str,
    fallback_dir: str | None,
    locations_by_name: dict[str, list[str]],
) -> str:
    via = f" (via {' -> '.join(chain)})" if chain else ""
    expected_locs = (
        f"'{host_dir}/' or '{fallback_dir}/'"
        if fallback_dir is not None
        else f"'{host_dir}/'"
    )
    is_redist = is_redist_runtime_dll(dep)
    elsewhere = locations_by_name.get(dep, [])
    if elsewhere and is_redist:
        loc_hint = (
            f"found elsewhere at {', '.join(elsewhere)}, which Windows "
            "System32 can shadow before PATH is searched"
        )
    elif elsewhere:
        loc_hint = (
            f"found elsewhere at {', '.join(elsewhere)}, outside the "
            "expected search directory"
        )
    else:
        loc_hint = "not packaged anywhere in archive"

    if is_redist:
        action_hint = (
            "package it into the host executable directory in "
            "emulator/BUILD.bazel"
        )
    elif dep.endswith(".exe"):
        action_hint = "package it in emulator/BUILD.bazel"
    else:
        action_hint = (
            "package it in emulator/BUILD.bazel or add it to "
            "WINDOWS_SYSTEM_DLLS if it is a Windows OS DLL"
        )
    return (
        f"{root_entry}{via} requires '{dep}' in {expected_locs} "
        f"({loc_hint}; {action_hint})"
    )


def _validate_pe_dependency_closure(
    root_entry: str,
    host_dir: str,
    fallback_dir: str | None,
    entries_by_dir: dict[str, dict[str, str]],
    locations_by_name: dict[str, list[str]],
    imports_by_entry: dict[str, set[str]],
    *,
    allow_debug_crt: bool,
) -> list[str]:
    """Walks transitive imports of root_entry and returns missing-DLL errors."""
    host_files = entries_by_dir.get(host_dir, {})
    fallback_files = entries_by_dir.get(fallback_dir, {}) if fallback_dir else {}
    visited: set[str] = {root_entry}
    queue: deque[tuple[str, tuple[str, ...]]] = deque([(root_entry, ())])
    reported: set[str] = set()
    errors: list[str] = []

    while queue:
        cur_entry, chain = queue.popleft()
        for dep in sorted(imports_by_entry.get(cur_entry, ())):
            if _is_ignored_dependency(dep, allow_debug_crt=allow_debug_crt):
                continue
            allow_fallback = _can_use_fallback_dir(dep, host_dir, fallback_dir)
            dep_entry = host_files.get(dep) or (
                fallback_files.get(dep) if allow_fallback else None
            )
            if dep_entry is None:
                if dep not in reported:
                    reported.add(dep)
                    errors.append(
                        _format_missing_dep(
                            root_entry,
                            chain,
                            dep,
                            host_dir,
                            fallback_dir if allow_fallback else None,
                            locations_by_name,
                        )
                    )
                continue
            if dep_entry not in visited and dep_entry.lower().endswith(".dll"):
                visited.add(dep_entry)
                queue.append((dep_entry, chain + (dep,)))

    return errors


def has_windows_pe_files(zf: zipfile.ZipFile) -> bool:
    """Returns True if the archive contains any Windows .exe or .dll files."""
    return any(
        not name.endswith("/") and name.lower().endswith((".exe", ".dll"))
        for name in zf.namelist()
    )


def find_missing_windows_dll_dependencies(
    zf: zipfile.ZipFile,
    *,
    allow_debug_crt: bool = False,
) -> list[str]:
    """Verifies every Windows PE binary in zf has its non-OS DLL dependencies packaged.

    Windows searches the executable's own directory before C:\\Windows\\System32
    and before PATH. To prevent System32 from shadowing bundled runtimes (e.g.
    an older msvcp140.dll crashing MSVC 14.40+ binaries), this validator checks:
      1. For every .exe, every non-OS DLL in its transitive import closure is
         co-located in that .exe's directory.
      2. For every .dll (including plugins in emulator/lib/qemu/ and Vulkan/ANGLE
         libraries in emulator/lib64/), every non-OS dependency is satisfied in
         the host executable directory(ies) that load it (and for non-redist
         private DLLs, optionally in the DLL's own directory).
    """
    entries_by_dir: dict[str, dict[str, str]] = {}
    locations_by_name: dict[str, list[str]] = {}
    pe_entries: list[str] = []
    dirs_with_exes: set[str] = set()

    for name in sorted(zf.namelist()):
        if name.endswith("/"):
            continue
        dir_name = posixpath.dirname(name)
        base_lower = posixpath.basename(name).lower()
        entries_by_dir.setdefault(dir_name, {})[base_lower] = name
        locations_by_name.setdefault(base_lower, []).append(name)
        if base_lower.endswith((".exe", ".dll")):
            pe_entries.append(name)
            if base_lower.endswith(".exe"):
                dirs_with_exes.add(dir_name)

    errors: list[str] = []
    imports_by_entry: dict[str, set[str]] = {}
    for entry in pe_entries:
        try:
            imports_by_entry[entry] = parse_pe_imported_dlls(zf.read(entry))
        except ValueError as exc:
            errors.append(f"{entry}: failed to parse PE imports: {exc}")

    for entry in pe_entries:
        if entry not in imports_by_entry:
            continue
        entry_dir = posixpath.dirname(entry)
        if entry.lower().endswith(".exe"):
            errors.extend(
                _validate_pe_dependency_closure(
                    entry,
                    entry_dir,
                    None,
                    entries_by_dir,
                    locations_by_name,
                    imports_by_entry,
                    allow_debug_crt=allow_debug_crt,
                )
            )
            continue

        host_dirs = _host_exe_dirs_for_dll(entry_dir, dirs_with_exes)
        if host_dirs is None:
            errors.append(
                f"{entry}: DLL is in unmapped directory '{entry_dir}/' with no "
                "co-located .exe; register its host executable directory in "
                "_host_exe_dirs_for_dll() in emulator/tests/windows_pe_deps.py"
            )
            continue

        for host_dir in host_dirs:
            errors.extend(
                _validate_pe_dependency_closure(
                    entry,
                    host_dir,
                    entry_dir,
                    entries_by_dir,
                    locations_by_name,
                    imports_by_entry,
                    allow_debug_crt=allow_debug_crt,
                )
            )

    return errors
