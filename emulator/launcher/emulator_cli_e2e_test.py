# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""End-to-end CLI lifecycle tests for the emulator launcher binary.

Verifies one-shot flags (`-version`, `-help`) and early-exit teardown paths
when metrics writers (`StudioFileMetricsWriter`, `PlaystoreMetricsWriter`) have
registered repeating timers on the launcher event loop.
"""

import argparse
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

from python.runfiles import Runfiles

ARGS = argparse.Namespace()

SUBPROCESS_TIMEOUT_SEC = 30
UNICODE_SUBDIR = "测试_🚀_é"
ASCII_SUBDIR = "e2e_workdir"
WINDOWS_UTF8_MANIFEST_MIN_BUILD = 18362
WINDOWS_CP_UTF8 = 65001
EXE_SUFFIX = ".exe" if sys.platform == "win32" else ""
ANDROID_DEVICE_HUB_BINARY = (
    "android_device_hub.exe"
    if sys.platform == "win32"
    else "android-device-hub"
)
VERSION_OUTPUT_RE = re.compile(
    r"\AAndroid emulator version \S+ \(build_id \S+\)\r?\n\Z"
)


def _supports_utf8_process_paths() -> bool:
    """Returns True if the child launcher binary runs with a UTF-8 active code page.

    Windows honors `<activeCodePage>UTF-8</activeCodePage>` from
    `cc_binary_with_manifest` starting in Windows 10 1903 (build 18362). Older
    Windows Server 2019 bots (build 17763) ignore the manifest and fall back to
    the legacy ANSI code page unless system ACP is CP_UTF8 (65001), which
    corrupts non-ASCII paths read via narrow getenv().
    """
    if sys.platform != "win32":
        return True
    if sys.getwindowsversion().build >= WINDOWS_UTF8_MANIFEST_MIN_BUILD:
        return True
    try:
        return ctypes.windll.kernel32.GetACP() == WINDOWS_CP_UTF8
    except (AttributeError, OSError):
        return False


def _workdir_subdir() -> str:
    return UNICODE_SUBDIR if _supports_utf8_process_paths() else ASCII_SUBDIR


def _resolve_binary(rlocation_path: str) -> Path:
    runfiles = Runfiles.Create()
    resolved = runfiles.Rlocation(rlocation_path)
    if not resolved:
        raise FileNotFoundError(
            f"Could not resolve Bazel runfiles path '{rlocation_path}'."
        )
    return Path(resolved)


def _create_launcher_layout(launcher_dir: Path) -> None:
    """Creates the minimal directory layout required by ResolveEmulatorPaths."""
    for rel_dir in (
        "bin",
        "lib/qemu",
        "lib64",
        "share/qemu",
        "android-device-hub",
    ):
        (launcher_dir / rel_dir).mkdir(parents=True, exist_ok=True)

    for rel_file in (
        f"bin/qemu-system-aarch64{EXE_SUFFIX}",
        f"bin/qemu-system-x86_64{EXE_SUFFIX}",
        f"bin/netsimd{EXE_SUFFIX}",
        f"bin/crashpad_handler{EXE_SUFFIX}",
        "lib/advancedFeatures.ini",
        "lib/emu-original-feature-flags.protobuf",
    ):
        (launcher_dir / rel_file).write_bytes(b"")

    # ResolveEmulatorPaths treats zero-byte Android Device Hub binaries as unavailable.
    (
        launcher_dir / "android-device-hub" / ANDROID_DEVICE_HUB_BINARY
    ).write_bytes(b"placeholder")


class EmulatorCliE2eTest(unittest.TestCase):
    """Spawns the compiled launcher binary to validate CLI and teardown flows."""

    @classmethod
    def setUpClass(cls) -> None:
        if not ARGS.emulator_binary:
            raise AssertionError("--emulator_binary argument is required.")
        cls.emulator_binary = _resolve_binary(ARGS.emulator_binary)
        if not cls.emulator_binary.is_file():
            raise AssertionError(
                f"Resolved emulator binary does not exist: {cls.emulator_binary}"
            )

    def _run_emulator(
        self,
        cli_args: list[str],
        *,
        create_layout: bool = True,
        studio_metrics_opted_in: bool = False,
    ) -> tuple[subprocess.CompletedProcess[str], Path]:
        with tempfile.TemporaryDirectory(prefix="emulator_cli_e2e_") as tmp:
            base = Path(tmp) / _workdir_subdir()
            launcher_dir = base / "launcher"
            user_home = base / "android_home"
            avd_home = base / "avd"
            runtime_dir = base / "runtime"
            crash_db = base / "crash_db"

            if create_layout:
                _create_launcher_layout(launcher_dir)
                user_home.mkdir(parents=True, exist_ok=True)
                avd_home.mkdir(parents=True, exist_ok=True)
                (runtime_dir / "Temp").mkdir(parents=True, exist_ok=True)
                (runtime_dir / "Library" / "Caches" / "TemporaryItems").mkdir(
                    parents=True, exist_ok=True
                )
                crash_db.mkdir(parents=True, exist_ok=True)

                if studio_metrics_opted_in:
                    settings = {
                        "optedIn": True,
                        "userId": "e2e-test-user",
                    }
                    (user_home / "analytics.settings").write_text(
                        json.dumps(settings), encoding="utf-8"
                    )

            env = os.environ.copy()
            for var in (
                "ANDROID_PRODUCT_OUT",
                "ANDROID_SDK_ROOT",
                "ANDROID_HOME",
                "ANDROID_PREFS_ROOT",
                "ANDROID_SDK_HOME",
                "ANDROID_STUDIO_PREFERENCES",
            ):
                env.pop(var, None)

            env["ANDROID_EMULATOR_LAUNCHER_DIR"] = str(launcher_dir)
            env["ANDROID_EMULATOR_HOME"] = str(user_home)
            env["ANDROID_AVD_HOME"] = str(avd_home)
            env["ANDROID_EMU_CRASH_REPORTING_DATABASE"] = str(crash_db)
            env["HOME"] = str(runtime_dir)
            env["XDG_RUNTIME_DIR"] = str(runtime_dir)
            env["LOCALAPPDATA"] = str(runtime_dir)

            result = subprocess.run(
                [str(self.emulator_binary), *cli_args],
                capture_output=True,
                encoding="utf-8",
                errors="replace",
                env=env,
                timeout=SUBPROCESS_TIMEOUT_SEC,
                check=False,
            )

            spool_dir = user_home / "metrics" / "spool"
            open_spool_files = (
                list(spool_dir.glob("*.open")) if spool_dir.is_dir() else []
            )
            self.assertEqual(
                open_spool_files,
                [],
                msg=(
                    "Launcher left unfinalized .open metrics spool files after exit: "
                    f"{open_spool_files}"
                ),
            )
            return result, user_home

    def _assert_no_fatal_or_abort(
        self, result: subprocess.CompletedProcess[str], invocation: str
    ) -> None:
        combined = f"{result.stdout}\n{result.stderr}"
        self.assertGreaterEqual(
            result.returncode,
            0,
            msg=(
                f"Running '{invocation}' terminated abnormally by signal "
                f"{-result.returncode}.\nstdout:\n{result.stdout}\n"
                f"stderr:\n{result.stderr}"
            ),
        )
        self.assertNotIn(
            "Check failed",
            combined,
            msg=(
                f"Running '{invocation}' hit a fatal CHECK failure.\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ),
        )

    def test_version_exits_zero_and_prints_version(self) -> None:
        result, _ = self._run_emulator(["-version"], studio_metrics_opted_in=True)
        self._assert_no_fatal_or_abort(result, "emulator -version")
        self.assertEqual(
            result.returncode,
            0,
            msg=(
                f"'emulator -version' exited with {result.returncode} (expected 0).\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ),
        )
        self.assertRegex(result.stdout, VERSION_OUTPUT_RE)
        self.assertEqual(result.stderr, "")

    def test_version_works_without_existing_avd_or_launcher_dirs(self) -> None:
        result, _ = self._run_emulator(["-version"], create_layout=False)
        self._assert_no_fatal_or_abort(result, "emulator -version (no dirs)")
        self.assertEqual(
            result.returncode,
            0,
            msg=(
                f"'emulator -version' without existing dirs exited with "
                f"{result.returncode} (expected 0).\nstdout:\n{result.stdout}\n"
                f"stderr:\n{result.stderr}"
            ),
        )
        self.assertRegex(result.stdout, VERSION_OUTPUT_RE)
        self.assertEqual(result.stderr, "")

    def test_version_rejects_unparsed_option(self) -> None:
        result, _ = self._run_emulator(
            ["-version", "-not-a-real-emulator-flag"], create_layout=False
        )
        self._assert_no_fatal_or_abort(result, "emulator -version -invalid")
        self.assertEqual(
            result.returncode,
            1,
            msg=(
                f"'emulator -version -not-a-real-emulator-flag' exited with "
                f"{result.returncode} (expected 1).\nstdout:\n{result.stdout}\n"
                f"stderr:\n{result.stderr}"
            ),
        )

    def test_no_avd_with_studio_metrics_opted_in_exits_cleanly(self) -> None:
        result, _ = self._run_emulator([], studio_metrics_opted_in=True)
        self._assert_no_fatal_or_abort(result, "emulator (Studio metrics opted in)")
        self.assertEqual(
            result.returncode,
            1,
            msg=(
                f"Expected clean exit code 1 for missing AVD, got {result.returncode}.\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ),
        )
        self.assertIn("No AVD specified", f"{result.stdout}\n{result.stderr}")

    def test_no_avd_with_metrics_collection_exits_cleanly(self) -> None:
        result, _ = self._run_emulator(["-metrics-collection"])
        self._assert_no_fatal_or_abort(result, "emulator -metrics-collection")
        self.assertEqual(
            result.returncode,
            1,
            msg=(
                f"Expected clean exit code 1 for missing AVD with -metrics-collection, "
                f"got {result.returncode}.\nstdout:\n{result.stdout}\n"
                f"stderr:\n{result.stderr}"
            ),
        )
        self.assertIn("No AVD specified", f"{result.stdout}\n{result.stderr}")

    def test_unknown_avd_with_studio_metrics_opted_in_exits_cleanly(self) -> None:
        result, _ = self._run_emulator(
            ["-avd", "nonexistent_avd_e2e"], studio_metrics_opted_in=True
        )
        self._assert_no_fatal_or_abort(
            result, "emulator -avd nonexistent_avd_e2e (Studio metrics opted in)"
        )
        self.assertEqual(
            result.returncode,
            1,
            msg=(
                f"Expected clean exit code 1 for unknown AVD, got {result.returncode}.\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ),
        )
        self.assertIn("Unknown AVD name", f"{result.stdout}\n{result.stderr}")

    def test_help_exits_zero(self) -> None:
        result, _ = self._run_emulator(["-help"], create_layout=False)
        self._assert_no_fatal_or_abort(result, "emulator -help")
        self.assertEqual(result.returncode, 0)
        self.assertIn("-version", result.stdout)

    def test_workdir_subdir_gates_unicode_on_windows_utf8_support(self) -> None:
        with mock.patch.object(sys, "platform", "linux"):
            self.assertEqual(_workdir_subdir(), UNICODE_SUBDIR)

        fake_windll = mock.MagicMock()
        fake_windll.kernel32.GetACP.return_value = 1252
        with (
            mock.patch.object(sys, "platform", "win32"),
            mock.patch.object(
                sys,
                "getwindowsversion",
                return_value=types.SimpleNamespace(build=17763),
                create=True,
            ),
            mock.patch.object(ctypes, "windll", fake_windll, create=True),
        ):
            self.assertEqual(_workdir_subdir(), ASCII_SUBDIR)

        fake_windll.kernel32.GetACP.return_value = WINDOWS_CP_UTF8
        with (
            mock.patch.object(sys, "platform", "win32"),
            mock.patch.object(
                sys,
                "getwindowsversion",
                return_value=types.SimpleNamespace(build=17763),
                create=True,
            ),
            mock.patch.object(ctypes, "windll", fake_windll, create=True),
        ):
            self.assertEqual(_workdir_subdir(), UNICODE_SUBDIR)

        with (
            mock.patch.object(sys, "platform", "win32"),
            mock.patch.object(
                sys,
                "getwindowsversion",
                return_value=types.SimpleNamespace(
                    build=WINDOWS_UTF8_MANIFEST_MIN_BUILD
                ),
                create=True,
            ),
        ):
            self.assertEqual(_workdir_subdir(), UNICODE_SUBDIR)


def _parse_args() -> None:
    parser = argparse.ArgumentParser(
        description="End-to-end CLI tests for the emulator launcher binary."
    )
    parser.add_argument(
        "--emulator_binary",
        required=True,
        help="Bazel rlocationpath of the compiled emulator launcher binary.",
    )
    global ARGS
    ARGS, remaining = parser.parse_known_args()
    sys.argv = sys.argv[:1] + remaining


if __name__ == "__main__":
    _parse_args()
    unittest.main()
