# -*- coding: utf-8 -*-
# Copyright 2026 - The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Unit tests for emulator_lib."""

import asyncio
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import sys
import tempfile
import unittest
from unittest.mock import AsyncMock, MagicMock, patch

import psutil

from emulator_lib import EmulatorLocator, EmulatorRunner, find_available_port


class EmulatorLocatorTest(unittest.TestCase):
    """Tests for EmulatorLocator resource detection."""

    def setUp(self):
        self.mock_runfiles = unittest.mock.MagicMock()
        patcher = patch("emulator_lib.Runfiles.Create", return_value=self.mock_runfiles)
        self.addCleanup(patcher.stop)
        patcher.start()
        self.locator = EmulatorLocator("x86_64", False, "/tmp", None)

    @patch("platform.system", return_value="Linux")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_aquarium_ui_success(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/aquarium-ui"
        self.locator._locate_aquarium_ui()
        self.assertEqual(self.locator.aquarium_exec, Path("/mock/aquarium-ui"))

    @patch("platform.system", return_value="Windows")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_aquarium_ui_windows_appends_exe(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/aquarium-ui"
        self.locator._locate_aquarium_ui()
        self.assertEqual(self.locator.aquarium_exec, Path("/mock/aquarium-ui.exe"))

    def test_locate_aquarium_ui_not_in_runfiles(self):
        self.mock_runfiles.Rlocation.return_value = None
        with self.assertRaises(FileNotFoundError) as ctx:
            self.locator._locate_aquarium_ui()
        self.assertIn("aquarium-ui", str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch.object(Path, "exists", return_value=False)
    def test_locate_aquarium_ui_missing_file(self, mock_exists, mock_system):
        self.mock_runfiles.Rlocation.return_value = "/mock/missing-aquarium-ui"
        with self.assertRaises(FileNotFoundError) as ctx:
            self.locator._locate_aquarium_ui()
        self.assertIn(str(Path("/mock/missing-aquarium-ui")), str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch.object(Path, "is_dir", return_value=True)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_aquarium_ui_is_directory(self, mock_exists, mock_is_dir, mock_system):
        self.mock_runfiles.Rlocation.return_value = "/mock/dir-aquarium-ui"
        with self.assertRaises(IsADirectoryError) as ctx:
            self.locator._locate_aquarium_ui()
        self.assertIn(str(Path("/mock/dir-aquarium-ui")), str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch("os.access", return_value=False)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_aquarium_ui_not_executable(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/noexec-aquarium-ui"
        with self.assertRaises(PermissionError) as ctx:
            self.locator._locate_aquarium_ui()
        self.assertIn(str(Path("/mock/noexec-aquarium-ui")), str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_success(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/android-device-hub"
        self.locator._locate_device_hub()
        self.assertEqual(self.locator.device_hub_exec, Path("/mock/android-device-hub"))

    @patch("platform.system", return_value="Darwin")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_darwin_success(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/android-device-hub"
        self.locator._locate_device_hub()
        self.assertEqual(self.locator.device_hub_exec, Path("/mock/android-device-hub"))

    @patch("platform.system", return_value="Windows")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_windows_success(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/android_device_hub.exe"
        self.locator._locate_device_hub()
        self.mock_runfiles.Rlocation.assert_called_once_with(
            "goldfish+/emulator/launcher/android-device-hub/android_device_hub.exe"
        )
        self.assertEqual(
            self.locator.device_hub_exec, Path("/mock/android_device_hub.exe")
        )

    @patch("platform.system", return_value="Linux")
    @patch("os.access", return_value=True)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_use_zip_uses_runfiles(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/android-device-hub"
        zip_locator = EmulatorLocator(
            "x86_64", True, "/tmp", None, android_device_hub=True
        )
        zip_locator.goldfish_exec = Path("/tmp/goldfish/emulator/emulator")
        zip_locator._locate_device_hub()
        self.mock_runfiles.Rlocation.assert_called_once_with(
            "goldfish+/emulator/launcher/android-device-hub/android-device-hub"
        )
        self.assertEqual(
            zip_locator.device_hub_exec,
            Path("/mock/android-device-hub"),
        )

    @patch("platform.system", return_value="Linux")
    def test_locate_device_hub_not_in_runfiles(self, mock_system):
        self.mock_runfiles.Rlocation.return_value = None
        with self.assertRaises(FileNotFoundError) as ctx:
            self.locator._locate_device_hub()
        self.assertIn("android-device-hub", str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch.object(Path, "exists", return_value=False)
    def test_locate_device_hub_missing_file(self, mock_exists, mock_system):
        self.mock_runfiles.Rlocation.return_value = "/mock/missing-device-hub"
        with self.assertRaises(FileNotFoundError) as ctx:
            self.locator._locate_device_hub()
        self.assertIn(str(Path("/mock/missing-device-hub")), str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch.object(Path, "is_dir", return_value=True)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_is_directory(
        self, mock_exists, mock_is_dir, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/dir-device-hub"
        with self.assertRaises(IsADirectoryError) as ctx:
            self.locator._locate_device_hub()
        self.assertIn(str(Path("/mock/dir-device-hub")), str(ctx.exception))

    @patch("platform.system", return_value="Linux")
    @patch("os.access", return_value=False)
    @patch.object(Path, "is_file", return_value=True)
    @patch.object(Path, "is_dir", return_value=False)
    @patch.object(Path, "exists", return_value=True)
    def test_locate_device_hub_not_executable(
        self, mock_exists, mock_is_dir, mock_is_file, mock_access, mock_system
    ):
        self.mock_runfiles.Rlocation.return_value = "/mock/noexec-device-hub"
        with self.assertRaises(PermissionError) as ctx:
            self.locator._locate_device_hub()
        self.assertIn(str(Path("/mock/noexec-device-hub")), str(ctx.exception))

    @patch.object(Path, "exists", return_value=True)
    def test_locate_system_image_supports_api_level_repos(self, mock_exists):
        def fake_rlocation(path):
            if path == "sysimg-android-36-x86_64/x86_64/source.properties":
                return "/mock/sysimg-android-36-x86_64/x86_64/source.properties"
            return None

        self.mock_runfiles.Rlocation.side_effect = fake_rlocation
        self.locator._locate_system_image()
        self.assertEqual(self.locator.abi, "x86_64")
        self.assertEqual(
            self.locator.system_image_dir,
            Path("/mock/sysimg-android-36-x86_64/x86_64"),
        )


class EmulatorLibTest(unittest.IsolatedAsyncioTestCase):
    """Tests for emulator_lib helpers and runner."""

    def test_find_available_port_returns_port(self):
        port = find_available_port(start_port=8085, host="127.0.0.1")
        self.assertGreaterEqual(port, 8085)

    def test_find_available_port_skips_occupied_port(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            occupied_port = s.getsockname()[1]
            s.listen(1)

            next_port = find_available_port(start_port=occupied_port, host="127.0.0.1")
            self.assertGreater(next_port, occupied_port)

    def test_find_available_port_exhaustion_raises(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            occupied_port = s.getsockname()[1]
            s.listen(1)

            with self.assertRaises(RuntimeError):
                find_available_port(
                    start_port=occupied_port, host="127.0.0.1", max_attempts=1
                )

    def test_find_available_port_ipv6_returns_port(self):
        if not socket.has_ipv6:
            self.skipTest("IPv6 not supported on this platform")
        try:
            with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as s:
                s.bind(("::1", 0))
        except OSError:
            self.skipTest("IPv6 loopback '::1' not available")

        port = find_available_port(start_port=8085, host="::1")
        self.assertGreaterEqual(port, 8085)

    def test_find_available_port_ipv6_skips_occupied_port(self):
        if not socket.has_ipv6:
            self.skipTest("IPv6 not supported on this platform")
        try:
            with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as s:
                s.bind(("::1", 0))
                occupied_port = s.getsockname()[1]
                s.listen(1)

                next_port = find_available_port(start_port=occupied_port, host="::1")
                self.assertGreater(next_port, occupied_port)
        except OSError:
            self.skipTest("IPv6 loopback '::1' not available")

    @patch("socket.socket")
    def test_find_available_port_uses_af_inet6_for_ipv6(self, mock_socket_cls):
        if not socket.has_ipv6:
            self.skipTest("IPv6 not supported on this platform")
        try:
            addrinfo = socket.getaddrinfo(
                "::1", None, family=socket.AF_UNSPEC, type=socket.SOCK_STREAM, flags=socket.AI_PASSIVE
            )
            if not addrinfo or addrinfo[0][0] != socket.AF_INET6:
                self.skipTest("IPv6 loopback '::1' did not resolve to AF_INET6")
        except OSError:
            self.skipTest("IPv6 loopback '::1' not available")

        mock_sock = mock_socket_cls.return_value.__enter__.return_value
        mock_sock.bind.return_value = None

        port = find_available_port(start_port=8085, host="::1")
        self.assertEqual(port, 8085)
        mock_socket_cls.assert_called_with(socket.AF_INET6, socket.SOCK_STREAM)

    @patch("asyncio.create_subprocess_exec")
    async def test_launch_aquarium_cmd_includes_http_port_and_address(
        self, mock_subprocess
    ):
        mock_proc = AsyncMock()
        mock_proc.stdout = AsyncMock()
        mock_proc.stdout.readline = AsyncMock(return_value=b"")
        mock_proc.returncode = None
        mock_subprocess.return_value = mock_proc

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=Path("/tmp/aquarium-ui"),
            env={},
            http_port=9090,
            http_address="127.0.0.1",
        )

        with patch("emulator_lib.find_available_port", return_value=9095):
            await runner._launch_aquarium("/tmp/discovery.ini")

        mock_subprocess.assert_called_once()
        cmd_args = list(mock_subprocess.call_args[0])
        self.assertIn("--discovery_file", cmd_args)
        self.assertIn("/tmp/discovery.ini", cmd_args)
        self.assertIn("--http_address", cmd_args)
        self.assertIn("127.0.0.1", cmd_args)
        self.assertIn("--http_port", cmd_args)
        self.assertIn("9095", cmd_args)

    async def test_stream_output_invokes_on_emulator_line(self):
        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=Path("/tmp/aquarium-ui"),
            env={},
        )
        lines = [b"booting...\n", b"ready.\n", b""]
        mock_stream = AsyncMock()
        mock_stream.readline.side_effect = lines

        handled_lines = []

        async def fake_on_line(line):
            handled_lines.append(line)

        runner._on_emulator_line = fake_on_line
        await runner._stream_output(mock_stream)

        self.assertEqual(handled_lines, ["booting...", "ready."])

    @patch("asyncio.create_subprocess_exec")
    async def test_stream_output_launches_aquarium_when_target_log_falsy(
        self, mock_subprocess
    ):
        mock_proc = AsyncMock()
        mock_proc.stdout = AsyncMock()
        mock_proc.stdout.readline = AsyncMock(return_value=b"")
        mock_proc.returncode = None
        mock_subprocess.return_value = mock_proc

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=Path("/tmp/aquarium-ui"),
            env={},
        )
        lines = [
            b"booting...\n",
            b"Advertising in discovery file: /tmp/discovery.ini\n",
            b"ready.\n",
            b"",
        ]
        mock_stream = AsyncMock()
        mock_stream.readline.side_effect = lines

        with patch("emulator_lib.find_available_port", return_value=8085):
            status = await runner._stream_output_and_find_log(
                mock_stream, target_log=None
            )

        self.assertTrue(status)
        self.assertIsNotNone(runner.aquarium)
        mock_subprocess.assert_called_once()
        cmd_args = list(mock_subprocess.call_args[0])
        self.assertIn("/tmp/discovery.ini", cmd_args)

    @patch("asyncio.create_subprocess_exec")
    async def test_launch_device_hub_cmd_includes_emulator_and_serial(
        self, mock_subprocess
    ):
        mock_proc = AsyncMock()
        mock_proc.stdout = AsyncMock()
        mock_proc.stdout.readline = AsyncMock(return_value=b"")
        mock_proc.returncode = None
        mock_subprocess.return_value = mock_proc

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=None,
            env={},
            device_hub_exec=Path("/tmp/android-device-hub"),
            serial_port=12344,
        )

        await runner._launch_device_hub("/tmp/nonexistent_discovery.ini")

        mock_subprocess.assert_called_once()
        cmd_args = list(mock_subprocess.call_args[0])
        self.assertEqual(
            cmd_args,
            [
                str(Path("/tmp/android-device-hub")),
                "--emulator",
                "--protocol",
                "v1",
                "--emulator-serial-port",
                "12344",
            ],
        )
        self.assertEqual(
            mock_subprocess.call_args.kwargs["env"]["AEMU_EXTENDED_CONTROLS"],
            "1",
        )
        self.assertIsNotNone(runner.device_hub)

    @patch("asyncio.create_subprocess_exec")
    async def test_launch_device_hub_cmd_with_v2_protocol(
        self, mock_subprocess
    ):
        mock_proc = AsyncMock()
        mock_proc.stdout = AsyncMock()
        mock_proc.stdout.readline = AsyncMock(return_value=b"")
        mock_proc.returncode = None
        mock_subprocess.return_value = mock_proc

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=None,
            env={},
            device_hub_exec=Path("/tmp/android-device-hub"),
            device_hub_protocol="v2",
            serial_port=12344,
        )

        await runner._launch_device_hub("/tmp/nonexistent_discovery.ini")

        mock_subprocess.assert_called_once()
        cmd_args = list(mock_subprocess.call_args[0])
        self.assertEqual(
            cmd_args,
            [
                str(Path("/tmp/android-device-hub")),
                "--emulator",
                "--protocol",
                "v2",
                "--emulator-serial-port",
                "12344",
            ],
        )
        self.assertIsNotNone(runner.device_hub)

    @patch("asyncio.create_subprocess_exec")
    async def test_on_emulator_line_launches_both_aquarium_and_device_hub(
        self, mock_subprocess
    ):
        mock_proc = AsyncMock()
        mock_proc.stdout = AsyncMock()
        mock_proc.stdout.readline = AsyncMock(return_value=b"")
        mock_proc.returncode = None
        mock_subprocess.return_value = mock_proc

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=Path("/tmp/aquarium-ui"),
            env={},
            device_hub_exec=Path("/tmp/android-device-hub"),
            serial_port=15554,
        )

        with patch("emulator_lib.find_available_port", return_value=8085):
            await runner._on_emulator_line(
                "Advertising in discovery file: /tmp/discovery.ini"
            )

        self.assertEqual(mock_subprocess.call_count, 2)
        self.assertIsNotNone(runner.aquarium)
        self.assertIsNotNone(runner.device_hub)


_CHILD_WRITER_CODE = """
import sys
from pathlib import Path

gfx_dir = (
    Path(sys.argv[1])
    / "phone.avd"
    / "snapshots"
    / "default_boot"
    / "renderer.tmp"
    / "gfxstream"
)
i = 0
while True:
    try:
        gfx_dir.mkdir(parents=True, exist_ok=True)
        (gfx_dir / f"f_{i % 64}.bin").write_bytes(b"x" * 16)
        i += 1
    except OSError:
        pass
"""

_FAKE_LAUNCHER_CODE = """
import platform
import signal
import subprocess
import sys
import time
from pathlib import Path

avd_dir = Path(sys.argv[1])
pid_file = Path(sys.argv[2])
mode = sys.argv[3]
child_code = sys.argv[4]

popen_kwargs = {}
if platform.system() == "Windows":
    popen_kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
else:
    popen_kwargs["start_new_session"] = True

child = subprocess.Popen(
    [sys.executable, "-c", child_code, str(avd_dir)],
    **popen_kwargs,
)
pid_file.write_text(str(child.pid), encoding="utf-8")

ready_file = (
    avd_dir
    / "phone.avd"
    / "snapshots"
    / "default_boot"
    / "renderer.tmp"
    / "gfxstream"
    / "f_0.bin"
)
deadline = time.monotonic() + 10.0
while not ready_file.exists() and child.poll() is None and time.monotonic() < deadline:
    time.sleep(0.01)

sigterm_count = 0
if platform.system() != "Windows":
    def on_term(signum, frame):
        global sigterm_count
        sigterm_count += 1

    signal.signal(signal.SIGTERM, on_term)

print("Boot completed in 100 ms", flush=True)
logged_first_sigterm = False
while True:
    if mode == "launcher_escalates":
        if sigterm_count >= 1 and not logged_first_sigterm:
            logged_first_sigterm = True
            print(
                "Signal received, sending shutdown command to emulator: 15",
                flush=True,
            )
        if sigterm_count >= 2:
            print(
                "Signal 15 received while already shutting down; "
                "sending SIGKILL to emulator",
                flush=True,
            )
            child.kill()
            child.wait()
            sys.exit(0)
    time.sleep(0.01)
"""

_VERBOSE_SHUTDOWN_CODE = """
import signal
import sys
import time

shutdown_requested = False

def on_term(signum, frame):
    global shutdown_requested
    shutdown_requested = True

signal.signal(signal.SIGTERM, on_term)
print("Boot completed in 100 ms", flush=True)
while not shutdown_requested:
    time.sleep(0.01)

# Write >64 KB to stdout during shutdown to verify teardown drains the pipe.
for i in range(2048):
    print(f"shutdown-log-line-{i:04d}-" + ("x" * 100), flush=True)
sys.exit(0)
"""


class EmulatorRunnerTeardownTest(unittest.IsolatedAsyncioTestCase):
    """Tests for EmulatorRunner process teardown and descendant cleanup."""

    async def _run_fake_launcher_teardown(
        self,
        mode,
        terminate_timeout,
        escalate_timeout,
        descendant_wait_timeout=5.0,
    ):
        child_pid = None
        avd_tmp = tempfile.TemporaryDirectory()
        try:
            with tempfile.TemporaryDirectory() as meta_dir:
                pid_file = Path(meta_dir) / "child.pid"
                runner = EmulatorRunner(
                    command=[
                        sys.executable,
                        "-c",
                        _FAKE_LAUNCHER_CODE,
                        avd_tmp.name,
                        str(pid_file),
                        mode,
                        _CHILD_WRITER_CODE,
                    ],
                    aquarium_exec=None,
                    env=os.environ.copy(),
                    terminate_timeout=terminate_timeout,
                    escalate_timeout=escalate_timeout,
                    descendant_wait_timeout=descendant_wait_timeout,
                )
                status = await runner.launch_and_wait(
                    timeout=15, target_log="Boot completed in"
                )
                self.assertTrue(status)
                child_pid = int(pid_file.read_text(encoding="utf-8").strip())
                self.assertFalse(
                    psutil.pid_exists(child_pid),
                    f"Detached child process {child_pid} survived teardown",
                )
                gfx_dir = (
                    Path(avd_tmp.name)
                    / "phone.avd"
                    / "snapshots"
                    / "default_boot"
                    / "renderer.tmp"
                    / "gfxstream"
                )
                self.assertTrue(
                    gfx_dir.is_dir(),
                    "Child writer did not populate the gfxstream directory",
                )
                avd_tmp.cleanup()
                return runner.process.returncode
        finally:
            if child_pid and psutil.pid_exists(child_pid):
                try:
                    psutil.Process(child_pid).kill()
                except (psutil.NoSuchProcess, psutil.AccessDenied):
                    pass
            shutil.rmtree(avd_tmp.name, ignore_errors=True)

    @patch("platform.system", return_value="Linux")
    @patch("emulator_lib._kill_and_wait_processes")
    @patch("emulator_lib._current_descendants")
    async def test_terminate_graceful_exit_does_not_escalate(
        self, mock_descendants, mock_kill_wait, mock_system
    ):
        mock_proc = MagicMock()
        mock_proc.pid = 12345
        mock_proc.returncode = None
        mock_proc.stdout = None
        mock_proc.wait = AsyncMock(return_value=0)

        runner = EmulatorRunner(
            command=["emulator"],
            aquarium_exec=None,
            env={},
            terminate_timeout=1.0,
            escalate_timeout=1.0,
        )
        runner.process = mock_proc

        await runner._terminate_process()

        mock_proc.terminate.assert_called_once()
        mock_proc.kill.assert_not_called()
        mock_descendants.assert_not_called()
        mock_kill_wait.assert_not_called()

    @patch("platform.system", return_value="Windows")
    async def test_terminate_windows_collects_descendants_before_terminate(
        self, mock_system
    ):
        events = []
        fake_descendant = MagicMock()
        fake_descendant.pid = 67890

        mock_proc = MagicMock()
        mock_proc.pid = 12345
        mock_proc.returncode = None
        mock_proc.stdout = None
        mock_proc.terminate.side_effect = lambda: events.append("terminate")

        async def fake_wait():
            events.append("wait")
            return 0

        mock_proc.wait = AsyncMock(side_effect=fake_wait)

        def fake_descendants(pid):
            events.append(("descendants", pid))
            return [fake_descendant]

        def fake_kill_wait(procs, timeout):
            events.append(("reap", [p.pid for p in procs], timeout))
            return []

        runner = EmulatorRunner(
            command=["emulator.exe"],
            aquarium_exec=None,
            env={},
            terminate_timeout=1.0,
            descendant_wait_timeout=3.0,
        )
        runner.process = mock_proc

        with (
            patch("emulator_lib._current_descendants", side_effect=fake_descendants),
            patch(
                "emulator_lib._kill_and_wait_processes", side_effect=fake_kill_wait
            ),
        ):
            await runner._terminate_process()

        self.assertEqual(
            events,
            [
                ("descendants", 12345),
                "terminate",
                "wait",
                ("reap", [67890], 3.0),
            ],
        )
        mock_proc.kill.assert_not_called()

    @unittest.skipIf(platform.system() == "Windows", "POSIX SIGTERM escalation")
    async def test_terminate_escalates_with_second_sigterm_before_sigkill(self):
        with self.assertLogs(level="INFO") as logs:
            returncode = await self._run_fake_launcher_teardown(
                mode="launcher_escalates",
                terminate_timeout=0.3,
                escalate_timeout=5.0,
            )
        self.assertEqual(returncode, 0, "\n".join(logs.output[-20:]))
        joined = "\n".join(logs.output)
        self.assertIn("sending second SIGTERM", joined)
        self.assertIn("Signal 15 received while already shutting down", joined)

    @unittest.skipIf(platform.system() == "Windows", "POSIX SIGKILL fallback")
    async def test_terminate_sigkill_fallback_reaps_detached_descendants(self):
        returncode = await self._run_fake_launcher_teardown(
            mode="ignores_sigterm",
            terminate_timeout=0.2,
            escalate_timeout=0.2,
        )
        self.assertEqual(returncode, -signal.SIGKILL)

    @unittest.skipUnless(
        platform.system() == "Windows",
        "Windows real TerminateProcess child-reaping test",
    )
    async def test_terminate_windows_real_subprocess_reaps_child_writer(self):
        await self._run_fake_launcher_teardown(
            mode="windows_terminate",
            terminate_timeout=5.0,
            escalate_timeout=5.0,
        )

    @unittest.skipIf(platform.system() == "Windows", "POSIX SIGTERM pipe drain test")
    async def test_terminate_drains_shutdown_output_without_blocking(self):
        runner = EmulatorRunner(
            command=[sys.executable, "-c", _VERBOSE_SHUTDOWN_CODE],
            aquarium_exec=None,
            env=os.environ.copy(),
            terminate_timeout=5.0,
            escalate_timeout=2.0,
        )
        with self.assertLogs(level="INFO") as logs:
            status = await runner.launch_and_wait(
                timeout=15, target_log="Boot completed in"
            )
        self.assertTrue(status)
        self.assertEqual(
            runner.process.returncode, 0, "\n".join(logs.output[-20:])
        )
        self.assertIn("shutdown-log-line-2047", "\n".join(logs.output))


if __name__ == "__main__":
    unittest.main()
