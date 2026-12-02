"""Hermetic unit tests for Windows PE DLL dependency validation."""

import io
import struct
import unittest
import zipfile

from emulator.tests import windows_pe_deps


def _build_minimal_pe(
    imports: list[str] | None = None,
    delay_imports: list[str] | None = None,
    pe32: bool = False,
    delay_uses_va: bool = False,
) -> bytes:
    """Constructs a minimal valid PE32 or PE32+ image with import tables."""
    imports = imports or []
    delay_imports = delay_imports or []

    pe_offset = 0x80
    image_base = 0x00400000 if pe32 else 0x0000000140000000
    section_va = 0x1000
    section_raw_ptr = 0x200

    # Lay out .rdata section:
    #   [import descriptors][delay descriptors][dummy ordinal thunk][strings]
    imp_desc_size = (len(imports) + 1) * 20 if imports else 0
    delay_desc_size = (len(delay_imports) + 1) * 32 if delay_imports else 0
    thunk_blob = (
        struct.pack("<II", 0x80000001, 0)
        if pe32
        else struct.pack("<QQ", 0x8000000000000001, 0)
    )
    thunk_rva = section_va + imp_desc_size + delay_desc_size
    strings_offset = imp_desc_size + delay_desc_size + len(thunk_blob)

    imp_rva = section_va if imports else 0
    delay_rva = section_va + imp_desc_size if delay_imports else 0

    string_blob = bytearray()
    imp_name_rvas: list[int] = []
    for name in imports:
        imp_name_rvas.append(section_va + strings_offset + len(string_blob))
        string_blob.extend(name.encode("ascii") + b"\x00")

    delay_name_rvas: list[int] = []
    for name in delay_imports:
        delay_name_rvas.append(section_va + strings_offset + len(string_blob))
        string_blob.extend(name.encode("ascii") + b"\x00")

    rdata = bytearray()
    if imports:
        for name_rva in imp_name_rvas:
            rdata.extend(
                struct.pack("<IIIII", thunk_rva, 0, 0, name_rva, thunk_rva)
            )
        rdata.extend(b"\x00" * 20)
    if delay_imports:
        attrs = 0 if (pe32 and delay_uses_va) else 1
        thunk_field = (image_base + thunk_rva) if attrs == 0 else thunk_rva
        for name_rva in delay_name_rvas:
            name_field = (image_base + name_rva) if attrs == 0 else name_rva
            rdata.extend(
                struct.pack(
                    "<IIIIIIII",
                    attrs,
                    name_field,
                    0,
                    thunk_field,
                    thunk_field,
                    0,
                    0,
                    0,
                )
            )
        rdata.extend(b"\x00" * 32)
    rdata.extend(thunk_blob)
    rdata.extend(string_blob)

    # Pad raw section data to 0x200 alignment.
    raw_size = max(0x200, ((len(rdata) + 0x1FF) // 0x200) * 0x200)
    rdata_padded = bytes(rdata).ljust(raw_size, b"\x00")
    size_of_image = section_va + ((raw_size + 0xFFF) // 0x1000) * 0x1000

    num_data_dirs = 16
    if pe32:
        opt_header = bytearray(96 + num_data_dirs * 8)
        struct.pack_into("<H", opt_header, 0, 0x10B)
        struct.pack_into("<I", opt_header, 28, image_base)
        struct.pack_into("<I", opt_header, 92, num_data_dirs)
        dd_off = 96
    else:
        opt_header = bytearray(112 + num_data_dirs * 8)
        struct.pack_into("<H", opt_header, 0, 0x20B)
        struct.pack_into("<Q", opt_header, 24, image_base)
        struct.pack_into("<I", opt_header, 108, num_data_dirs)
        dd_off = 112

    struct.pack_into("<I", opt_header, 16, section_va)  # AddressOfEntryPoint
    struct.pack_into("<I", opt_header, 32, 0x1000)  # SectionAlignment
    struct.pack_into("<I", opt_header, 36, 0x200)  # FileAlignment
    struct.pack_into("<I", opt_header, 56, size_of_image)  # SizeOfImage
    struct.pack_into("<I", opt_header, 60, section_raw_ptr)  # SizeOfHeaders

    if imports:
        struct.pack_into("<II", opt_header, dd_off + 1 * 8, imp_rva, imp_desc_size)
    if delay_imports:
        struct.pack_into(
            "<II", opt_header, dd_off + 13 * 8, delay_rva, delay_desc_size
        )

    dos_header = bytearray(pe_offset)
    dos_header[0:2] = b"MZ"
    struct.pack_into("<I", dos_header, 0x3C, pe_offset)

    coff_header = struct.pack(
        "<HHIIIHH",
        0x014C if pe32 else 0x8664,  # Machine
        1,  # NumberOfSections
        0,  # TimeDateStamp
        0,  # PointerToSymbolTable
        0,  # NumberOfSymbols
        len(opt_header),  # SizeOfOptionalHeader
        0x0002,  # Characteristics
    )

    sec_header = struct.pack(
        "<8sIIIIIIHHI",
        b".rdata\x00\x00",
        len(rdata),  # VirtualSize
        section_va,  # VirtualAddress
        raw_size,  # SizeOfRawData
        section_raw_ptr,  # PointerToRawData
        0,
        0,
        0,
        0,
        0x40000040,
    )

    headers = bytes(dos_header) + b"PE\x00\x00" + coff_header + bytes(opt_header) + sec_header
    assert len(headers) <= section_raw_ptr
    return headers.ljust(section_raw_ptr, b"\x00") + rdata_padded


def _make_zip(files: dict[str, bytes]) -> zipfile.ZipFile:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for path, content in files.items():
            zf.writestr(path, content)
    buf.seek(0)
    return zipfile.ZipFile(buf, "r")


class WindowsPeDepsTest(unittest.TestCase):
    def test_parse_pe32_plus_imports_and_delay_imports(self):
        pe = _build_minimal_pe(
            imports=["KERNEL32.dll", "MSVCP140.dll", "VCRUNTIME140.dll"],
            delay_imports=["ffmpeg.dll", "d3d11.dll"],
        )
        self.assertEqual(
            windows_pe_deps.parse_pe_imported_dlls(pe),
            {"kernel32.dll", "msvcp140.dll", "vcruntime140.dll", "ffmpeg.dll", "d3d11.dll"},
        )

    def test_parse_pe32_legacy_va_delay_imports(self):
        pe = _build_minimal_pe(
            imports=["KERNEL32.dll"],
            delay_imports=["custom_delay.dll"],
            pe32=True,
            delay_uses_va=True,
        )
        self.assertEqual(
            windows_pe_deps.parse_pe_imported_dlls(pe),
            {"kernel32.dll", "custom_delay.dll"},
        )

    def test_valid_release_layout_passes(self):
        zf = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(
                ["KERNEL32.dll", "MSVCP140.dll", "MSVCP140_ATOMIC_WAIT.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll", "api-ms-win-crt-runtime-l1-1-0.dll"]
            ),
            "emulator/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/msvcp140_atomic_wait.dll": _build_minimal_pe(["KERNEL32.dll", "MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/vcruntime140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/vcruntime140_1.dll": _build_minimal_pe(["KERNEL32.dll", "VCRUNTIME140.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll", "MSVCP140.dll", "VCRUNTIME140.dll"]),
            "emulator/bin/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/bin/msvcp140_atomic_wait.dll": _build_minimal_pe(["KERNEL32.dll", "MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/bin/vcruntime140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/vcruntime140_1.dll": _build_minimal_pe(["KERNEL32.dll", "VCRUNTIME140.dll"]),
            "emulator/lib/qemu/goldfish.dll": _build_minimal_pe(
                ["qemu-system-x86_64.exe", "MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll", "KERNEL32.dll"]
            ),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(
                ["MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll", "KERNEL32.dll"]
            ),
            "emulator/android-device-hub/android_device_hub.exe": _build_minimal_pe(
                imports=["KERNEL32.dll"], delay_imports=["ffmpeg.dll", "d3d11.dll"]
            ),
            "emulator/android-device-hub/ffmpeg.dll": _build_minimal_pe(["KERNEL32.dll"]),
        })
        self.assertEqual(windows_pe_deps.find_missing_windows_dll_dependencies(zf), [])

    def test_catches_msvc_dlls_missing_from_bin_dir(self):
        # Exact regression case: msvcp140.dll is in emulator/ but missing from
        # emulator/bin/, allowing an older System32 copy to shadow it for qemu.
        zf = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["MSVCP140.dll", "VCRUNTIME140.dll"]),
            "emulator/msvcp140.dll": _build_minimal_pe(["VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/vcruntime140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/vcruntime140_1.dll": _build_minimal_pe(["VCRUNTIME140.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["MSVCP140.dll", "VCRUNTIME140.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 2)
        self.assertTrue(any("emulator/bin/qemu-system-x86_64.exe" in e and "'msvcp140.dll'" in e and "emulator/bin/" in e for e in errors))
        self.assertTrue(any("emulator/bin/qemu-system-x86_64.exe" in e and "'vcruntime140.dll'" in e and "emulator/bin/" in e for e in errors))

    def test_catches_missing_transitive_dll_in_bin_dir(self):
        # qemu-system-x86_64.exe -> msvcp140.dll -> vcruntime140_1.dll (missing).
        zf = _make_zip({
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["MSVCP140.dll", "VCRUNTIME140.dll"]),
            "emulator/bin/msvcp140.dll": _build_minimal_pe(["VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]),
            "emulator/bin/vcruntime140.dll": _build_minimal_pe(["KERNEL32.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 2)  # once from qemu.exe transitively, once from msvcp140.dll
        self.assertTrue(any("via msvcp140.dll" in e and "'vcruntime140_1.dll'" in e for e in errors))

    def test_catches_plugin_dll_missing_runtime_in_bin_dir(self):
        # Even if qemu-system-x86_64.exe had no MSVC imports, goldfish.dll does.
        zf = _make_zip({
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib/qemu/goldfish.dll": _build_minimal_pe(["qemu-system-x86_64.exe", "MSVCP140.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("emulator/lib/qemu/goldfish.dll", errors[0])
        self.assertIn("'msvcp140.dll'", errors[0])
        self.assertIn("'emulator/bin/'", errors[0])

    def test_catches_vulkan_dll_missing_runtime_in_either_host_dir(self):
        # libvulkan_lvp.dll is loaded by both emulator/ and emulator/bin/.
        zf = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(["MSVCP140.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("emulator/lib64/vulkan/libvulkan_lvp.dll", errors[0])
        self.assertIn("'emulator/bin/'", errors[0])

    def test_catches_missing_delay_loaded_dll(self):
        zf = _make_zip({
            "emulator/android-device-hub/android_device_hub.exe": _build_minimal_pe(
                imports=["KERNEL32.dll"], delay_imports=["ffmpeg.dll"]
            ),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("'ffmpeg.dll'", errors[0])
        self.assertIn("'emulator/android-device-hub/'", errors[0])

    def test_non_windows_archive_has_no_pe_files(self):
        zf = _make_zip({
            "emulator/emulator": b"\x7fELF",
            "emulator/bin/qemu-system-x86_64": b"\x7fELF",
        })
        self.assertFalse(windows_pe_deps.has_windows_pe_files(zf))
        self.assertEqual(windows_pe_deps.find_missing_windows_dll_dependencies(zf), [])

    def test_malformed_pe_raises_value_error(self):
        with self.assertRaises(ValueError):
            windows_pe_deps.parse_pe_imported_dlls(b"not a PE binary")
        zf = _make_zip({"emulator/broken.exe": b"not a PE binary"})
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("emulator/broken.exe: failed to parse PE imports", errors[0])

    def test_corrupt_or_truncated_import_table_fails_closed(self):
        valid = _build_minimal_pe(
            imports=["KERNEL32.dll", "MSVCP140.dll"],
            delay_imports=["ffmpeg.dll"],
        )
        # Truncated before the .rdata section containing import descriptors.
        with self.assertRaises(ValueError):
            windows_pe_deps.parse_pe_imported_dlls(valid[:0x200])

        # Corrupt standard import directory RVA.
        bad_imp = bytearray(valid)
        struct.pack_into("<II", bad_imp, 0x80 + 4 + 20 + 112 + 1 * 8, 0x99990000, 60)
        with self.assertRaises(ValueError):
            windows_pe_deps.parse_pe_imported_dlls(bytes(bad_imp))

        # Corrupt delay-import directory RVA.
        bad_delay = bytearray(valid)
        struct.pack_into("<II", bad_delay, 0x80 + 4 + 20 + 112 + 13 * 8, 0x99990000, 64)
        with self.assertRaises(ValueError):
            windows_pe_deps.parse_pe_imported_dlls(bytes(bad_delay))

        # Non-DOS DLL filename triggers pefile's b"*invalid*" marker.
        bad_name = _build_minimal_pe(imports=["bad\x01name.dll"])
        with self.assertRaises(ValueError):
            windows_pe_deps.parse_pe_imported_dlls(bad_name)

    def test_unmapped_dll_dir_without_exe_is_rejected(self):
        zf = _make_zip({
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/plugins/foo.dll": _build_minimal_pe(["MSVCP140.dll"]),
            "emulator/plugins/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertTrue(
            any(
                "emulator/plugins/foo.dll" in e
                and "_host_exe_dirs_for_dll" in e
                for e in errors
            ),
            msg=f"Expected error for unmapped DLL directory, got: {errors}",
        )

    def test_redist_dll_in_dll_dir_still_fails_when_missing_from_host_dir(self):
        # Placing msvcp140.dll alongside libvulkan_lvp.dll does NOT protect
        # against System32 shadowing; it must exist in emulator/bin/ as well.
        zf = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(["MSVCP140.dll"]),
            "emulator/lib64/vulkan/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("emulator/lib64/vulkan/libvulkan_lvp.dll", errors[0])
        self.assertIn("'msvcp140.dll'", errors[0])
        self.assertIn("'emulator/bin/'", errors[0])
        self.assertIn("System32", errors[0])
        self.assertIn("emulator/BUILD.bazel", errors[0])

    def test_private_dll_in_dll_dir_passes_and_validates_transitive_deps(self):
        # Private non-redist DLLs may reside in dll_dir alongside the loading DLL.
        zf_ok = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(["private_helper.dll"]),
            "emulator/lib64/vulkan/private_helper.dll": _build_minimal_pe(["MSVCP140.dll"]),
        })
        self.assertEqual(
            windows_pe_deps.find_missing_windows_dll_dependencies(zf_ok), []
        )

        # If that private DLL has a transitive redist dependency missing from
        # emulator/bin/, BFS from libvulkan_lvp.dll must still report it.
        zf_missing_transitive = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/msvcp140.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(["private_helper.dll"]),
            "emulator/lib64/vulkan/private_helper.dll": _build_minimal_pe(["MSVCP140.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(
            zf_missing_transitive
        )
        self.assertTrue(
            any(
                "emulator/lib64/vulkan/libvulkan_lvp.dll (via private_helper.dll)" in e
                and "'msvcp140.dll'" in e
                and "'emulator/bin/'" in e
                for e in errors
            ),
            msg=f"Expected transitive redist error via private_helper.dll, got: {errors}",
        )

        # Missing private DLL error mentions both allowed dirs and omits System32 wording.
        zf_misplaced_private = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/bin/qemu-system-x86_64.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/other/private_helper.dll": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/other/tool.exe": _build_minimal_pe(["KERNEL32.dll"]),
            "emulator/lib64/vulkan/libvulkan_lvp.dll": _build_minimal_pe(["private_helper.dll"]),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(
            zf_misplaced_private
        )
        self.assertEqual(len(errors), 2)  # checked against emulator/ and emulator/bin/
        for err in errors:
            self.assertIn("'emulator/lib64/vulkan/'", err)
            self.assertNotIn("System32", err)
            self.assertIn("WINDOWS_SYSTEM_DLLS", err)

    def test_plugin_dll_missing_host_exe_fails(self):
        # goldfish.dll imports symbols from qemu-system-x86_64.exe, which must
        # exist in emulator/bin/ (not merely in emulator/lib/qemu/).
        zf = _make_zip({
            "emulator/lib/qemu/goldfish.dll": _build_minimal_pe(
                ["qemu-system-x86_64.exe", "KERNEL32.dll"]
            ),
            "emulator/lib/qemu/qemu-system-x86_64.exe": _build_minimal_pe(
                ["KERNEL32.dll"]
            ),
        })
        errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(errors), 1)
        self.assertIn("emulator/lib/qemu/goldfish.dll", errors[0])
        self.assertIn("'qemu-system-x86_64.exe'", errors[0])
        self.assertIn("'emulator/bin/'", errors[0])

    def test_debug_crt_dlls_only_allowed_when_enabled(self):
        debug_crts = sorted(windows_pe_deps.WINDOWS_DEBUG_CRT_DLLS)
        zf = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(["KERNEL32.dll"] + debug_crts),
        })
        # Default (release mode) must reject debug CRT imports.
        release_errors = windows_pe_deps.find_missing_windows_dll_dependencies(zf)
        self.assertEqual(len(release_errors), len(debug_crts))
        for dll in debug_crts:
            self.assertTrue(any(f"'{dll}'" in e for e in release_errors))

        # Debug mode allows the known /MDd debug CRT DLLs...
        self.assertEqual(
            windows_pe_deps.find_missing_windows_dll_dependencies(
                zf, allow_debug_crt=True
            ),
            [],
        )

        # ...while still rejecting other missing DLLs.
        zf_with_other = _make_zip({
            "emulator/emulator.exe": _build_minimal_pe(
                ["KERNEL32.dll", "MSVCP140.dll"] + debug_crts
            ),
        })
        debug_errors = windows_pe_deps.find_missing_windows_dll_dependencies(
            zf_with_other, allow_debug_crt=True
        )
        self.assertEqual(len(debug_errors), 1)
        self.assertIn("'msvcp140.dll'", debug_errors[0])


if __name__ == "__main__":
    unittest.main()
