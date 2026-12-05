# SPDX-License-Identifier: MPL-2.0
"""The desktop build as NBT Manager starts it: the health check without a
window, a user launch under Xvfb with the iDrive controller's socket; the
signed package's declaration; the notices being current."""

import os
from pathlib import Path
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
APP = Path(os.environ.get("NBT_VOICE_AI_APP", ROOT / "build/nbt-voice-ai-host"))
MGR_DIR = Path(os.environ.get("NBT_MGR_DIR", ROOT.parent / "manager"))
SDK_DIR = Path(os.environ.get("NBT_SDK_DIR", ROOT.parent / "sdk"))
FORM = os.environ.get("NBT_APP_FORM", "module")  # the Makefile's FORM

BACK = 1 << 2  # the SDK's nbt/controller_wire.h


def controller_state(sequence, keys=0, rotation=0):
    return struct.pack("<BBBBIIi", 0x43, 1, 1, 0, sequence, keys, rotation)


def mic_frame(samples, sequence=1, rate=16000):
    """One car-microphone datagram: the 12-byte header of mic_wire.cpp
    ('M', version, on, reason, rate, samples, sequence), then S16LE mono."""
    return (struct.pack("<BBBBHHI", 0x4D, 1, 1, 0, rate, len(samples), sequence) +
            struct.pack("<%dh" % len(samples), *samples))


def ptt(state):
    """The steering-wheel voice button, 15/02 fkt 0x512, Status, one byte."""
    return (struct.pack("<BBBBHHBBHIIHH", 1, 3, 0, 0x0C, 0x0100, 0x0200,
                        0x15, 0x02, 0x512, 0, 0, 1, 0) + bytes([state]))


def cds_dir(root, values):
    """NBT_CDS_DIR: one '<sequence> <value>' line per iDrive car-data name.
    Values are iDrive's own JSON text (docs/app-bridge.md, component 6)."""
    path = Path(root) / "cds"
    path.mkdir(parents=True, exist_ok=True)
    for name, value in values.items():
        (path / ("nbt-bridge1-cds-" + name)).write_text("1 " + value + "\n", encoding="ascii")
    return str(path)


def xvfb():
    r, w = os.pipe()
    proc = subprocess.Popen(
        ["Xvfb", "-displayfd", str(w), "-screen", "0", "1280x480x24", "-nolisten", "tcp"],
        pass_fds=(w,), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.close(w)
    number = b""
    while not number.endswith(b"\n"):
        ready, _, _ = select.select([r], [], [], 10)
        chunk = os.read(r, 1) if ready else b""
        if not chunk:
            break
        number += chunk
    os.close(r)
    return proc, ":" + number.decode().strip()


class App:
    """The application, its log (standard error) read by line."""

    def __init__(self, env, args=(), pass_fds=()):
        full = {k: v for k, v in os.environ.items() if not k.startswith("NBT_")}
        full.update(env)
        self.proc = subprocess.Popen([str(APP), *args], stdout=subprocess.DEVNULL,
                                     stderr=subprocess.PIPE, env=full, pass_fds=pass_fds)
        self.lines, self.seen, self.buf = [], [], b""

    def wait(self, pattern, timeout=20.0):
        regex, deadline = re.compile(pattern), time.monotonic() + timeout
        while True:
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                line = raw.decode(errors="replace")
                self.lines.append(line)
                self.seen.append(line)
            for i, line in enumerate(self.lines):
                if regex.search(line):
                    del self.lines[: i + 1]
                    return line
            fd = self.proc.stderr.fileno()
            left = deadline - time.monotonic()
            ready, _, _ = select.select([fd], [], [], max(0.0, left)) if left > 0 else ([], [], [])
            chunk = os.read(fd, 4096) if ready else b""
            if not chunk:
                raise AssertionError(f"no line matching {pattern!r}; saw {self.seen[-30:]!r}")
            self.buf += chunk

    def stop(self, sig=signal.SIGTERM):
        """Sends `sig` (None: only waits for the end) and returns the status."""
        if sig is not None and self.proc.poll() is None:
            self.proc.send_signal(sig)
        _, err = self.proc.communicate(timeout=20)
        self.buf += err
        return self.proc.returncode


@unittest.skipUnless(os.access(APP, os.X_OK), f"{APP} not built")
class CheckLaunchTest(unittest.TestCase):
    def test_reports_ready_without_a_window(self):
        """As NBT Manager runs it after an install or an update: no display,
        ready on --ready-fd, heartbeats, then SIGTERM ends it with status 0."""
        with tempfile.TemporaryDirectory() as data:
            lease_fd = os.open(Path(data) / "lease", os.O_CREAT | os.O_RDWR, 0o600)
            rfd, wfd = os.pipe()
            env = {"NBT_LAUNCH": "check", "NBT_DATA_DIR": data}
            app = App(env, ["--ready-fd", str(wfd), "--lease-fd", str(lease_fd)], (wfd, lease_fd))
            os.close(wfd)
            try:
                app.wait(r"ready, 1280x480")
                for _ in range(2):  # ready, then a heartbeat
                    readable, _, _ = select.select([rfd], [], [], 5.0)
                    self.assertEqual(os.read(rfd, 1) if readable else b"", b"R")
                self.assertEqual(app.stop(), 0, app.seen[-20:])
            finally:
                if app.proc.poll() is None:
                    app.proc.kill()
                os.close(rfd)
                os.close(lease_fd)


@unittest.skipUnless(os.access(APP, os.X_OK), f"{APP} not built")
@unittest.skipUnless(shutil.which("Xvfb"), "Xvfb not installed")
class UserLaunchTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="nbt-voice-ai-"))
        self.x, self.display = xvfb()
        self.controller_app, self.controller = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)

    def tearDown(self):
        self.controller_app.close()
        self.controller.close()
        self.x.terminate()
        self.x.wait(timeout=5)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def start(self, caps="show,controller", extra_env=None, extra_fds=(), **settings):
        env = {
            "NBT_LAUNCH": "user", "DISPLAY": self.display, "LIBGL_ALWAYS_SOFTWARE": "1",
            "NBT_NO_AUDIO": "1", "NBT_DATA_DIR": str(self.tmp),
            "NBT_BRIDGE_CAPS": caps,
            "NBT_CONTROLLER_FD": str(self.controller_app.fileno()),
        }
        if extra_env:
            env.update(extra_env)
        env.update({"NBT_SETTING_" + k.upper(): v for k, v in settings.items()})
        fds = (self.controller_app.fileno(),) + tuple(extra_fds)
        app = App(env, pass_fds=fds)
        self.addCleanup(lambda: app.proc.poll() is None and app.proc.kill())
        app.wait(r"ready, 1280x480, caps " + re.escape(caps))
        return app

    def test_it_runs_and_stops_when_asked(self):
        app = self.start(debug_log="on")
        time.sleep(0.5)
        self.assertIsNone(app.proc.poll())
        self.assertEqual(app.stop(), 0, app.seen[-20:])

    def test_a_long_back_hold_quits(self):
        app = self.start()
        self.controller.send(controller_state(1))  # keys count once all were seen up
        self.controller.send(controller_state(2, BACK))
        app.wait(r"BACK held: closing", timeout=3)
        self.assertEqual(app.stop(None), 0, app.seen[-20:])

    def test_it_logs_a_steering_wheel_most_message(self):
        """FBlock 15 is the steering wheel; the record layout is most_wire.h."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno())},
                         extra_fds=(most_app.fileno(),))
        record = struct.pack("<BBBBHHBBHIIHH", 1, 3, 0, 0, 0x0100, 0x0200, 0x15,
                             0x0C, 0xC02, 0, 0, 2, 0) + b"\x01\x00"
        most_host.send(record)
        app.wait(r"MOST KEY inst=0C fkt=C02", timeout=3)
        self.assertEqual(app.stop(), 0, app.seen[-20:])

    def test_a_long_voice_button_press_triggers_ai(self):
        """The PTT button is 15/02 fkt 0x512; >=750 ms is the assistant key."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno())},
                         extra_fds=(most_app.fileno(),),
                         watch_fkt="512", mode="answer")
        most_host.send(ptt(1))
        app.wait(r"MATCH KEY inst=02 fkt=512", timeout=3)
        app.wait(r"VOICE DOWN", timeout=3)
        time.sleep(0.8)
        most_host.send(ptt(0))
        app.wait(r"VOICE LONG PRESS: AI TRIGGER", timeout=3)
        self.assertEqual(app.stop(), 0, app.seen[-20:])

    def test_a_long_press_in_silence_asks_to_repeat(self):
        """With no microphone samples the assistant answers 'pardon'."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno())},
                         extra_fds=(most_app.fileno(),),
                         watch_fkt="512", mode="answer")
        most_host.send(ptt(1))
        app.wait(r"LISTENING", timeout=3)
        time.sleep(0.8)
        most_host.send(ptt(0))
        app.wait(r"ANSWER id=0 key=pardon", timeout=5)
        self.assertEqual(app.stop(), 0, app.seen[-20:])

    def test_a_long_press_with_speech_picks_an_answer(self):
        """Spoken audio recorded while the button is held selects an answer;
        without a mixer the answer is on the screen and in the log only."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        mic_app, mic_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        self.addCleanup(mic_app.close)
        self.addCleanup(mic_host.close)
        app = self.start(caps="show,most,mic",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno()),
                                    "NBT_MIC_FD": str(mic_app.fileno())},
                         extra_fds=(most_app.fileno(), mic_app.fileno()),
                         watch_fkt="512", mode="answer")
        most_host.send(ptt(1))
        app.wait(r"LISTENING", timeout=3)
        wave = [6000 if (i // 40) % 2 else -6000 for i in range(2048)]
        for sequence in range(1, 6):
            mic_host.send(mic_frame(wave, sequence))
        time.sleep(0.8)
        most_host.send(ptt(0))
        app.wait(r"VOICE level=", timeout=5)
        app.wait(r"ANSWER id=[123] key=", timeout=5)
        self.assertEqual(app.stop(), 0, app.seen[-20:])

    def test_probe_mode_still_only_logs_keys(self):
        """The original probe behaviour is available as a setting."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno())},
                         extra_fds=(most_app.fileno(),),
                         watch_fkt="512", mode="probe")
        most_host.send(ptt(1))
        app.wait(r"VOICE DOWN", timeout=3)
        time.sleep(0.8)
        most_host.send(ptt(0))
        app.wait(r"VOICE LONG PRESS: AI TRIGGER", timeout=3)
        self.assertEqual(app.stop(), 0, app.seen[-20:])
        self.assertFalse(any("ANSWER " in line for line in app.seen), app.seen[-20:])

    def _voice_press(self, app, most_host):
        most_host.send(ptt(1))
        app.wait(r"VOICE DOWN", timeout=3)
        time.sleep(0.8)
        most_host.send(ptt(0))
        app.wait(r"VOICE LONG PRESS: AI TRIGGER", timeout=3)

    def test_status_reports_numbers_actually_read_from_car_data(self):
        """ID7-style grounded query: the spoken number is the one iDrive
        published, shown on screen and in the log. No mixer on the desktop,
        so `spoken=no`, but the value and the clip sequence are the same."""
        cds = cds_dir(self.tmp, {
            "driving.odometer": '{"odometer":83150}',
            "sensors.fuel": '{"fuel":{"range":431,"reserve":0,"tanklevel":65}}',
            "sensors.temperatureExterior": '{"temperatureExterior":18.5}',
            "sensors.temperatureInterior": '{"temperatureInterior":22.0}',
            "climate.driverSettings": '{"driverSettings":{"desiredTemperature":21.5}}',
            "driving.speedActual": '{"speedActual":63}',
        })
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most,car-data",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno()),
                                    "NBT_CDS_DIR": cds},
                         extra_fds=(most_app.fileno(),), watch_fkt="512")
        self._voice_press(app, most_host)
        # build_report() logs all six CAR-DATA lines first, then the main loop
        # emits STATUS lines one item per frame. wait() consumes in order.
        app.wait(r"CAR-DATA 1/6 name=driving.odometer .*have=yes number=83150", timeout=5)
        app.wait(r"CAR-DATA 2/6 name=sensors.fuel .*have=yes number=431", timeout=5)
        app.wait(r"CAR-DATA report items=6/6", timeout=5)
        app.wait(r"STATUS 1/6 name=driving.odometer value=83150 .*screen=ODO 83150", timeout=5)
        app.wait(r"STATUS 3/6 name=sensors.temperatureExterior value=18.5 .*screen=EXT 18.5",
                 timeout=5)
        app.wait(r"STATUS 5/6 name=climate.driverSettings value=21.5 .*screen=AC 21.5",
                 timeout=5)
        app.wait(r"CAR-DATA report complete items=6/6", timeout=5)
        self.assertEqual(app.stop(), 0, app.seen[-30:])

    def test_status_never_invents_a_value(self):
        """Anti-hallucination: a missing file, a JSON without the expected
        key, and a non-numeric value must all be reported as 'no data'. The
        number that appears in an unrelated field is never spoken."""
        cds = cds_dir(self.tmp, {
            "driving.odometer": '{"someOtherKey":99999}',
            "sensors.fuel": '{"fuel":{"range":"n/a"}}',
            "sensors.temperatureExterior": '{"temperatureExterior":-3.5}',
            # temperatureInterior, climate.driverSettings, speedActual: no file
        })
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most,car-data",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno()),
                                    "NBT_CDS_DIR": cds},
                         extra_fds=(most_app.fileno(),), watch_fkt="512")
        self._voice_press(app, most_host)
        app.wait(r"CAR-DATA 1/6 name=driving.odometer .*have=no number=-", timeout=5)
        app.wait(r"STATUS 1/6 .*value=no data .*screen=ODO NO DATA", timeout=5)
        app.wait(r"STATUS 2/6 name=sensors.fuel .*value=no data .*screen=RANGE NO DATA", timeout=5)
        app.wait(r"STATUS 3/6 .*value=-3.5 .*screen=EXT -3.5", timeout=5)
        app.wait(r"CAR-DATA report complete items=1/6", timeout=5)
        self.assertEqual(app.stop(), 0, app.seen[-30:])
        self.assertFalse(any("number=99999" in line or "screen=ODO 99999" in line
                             for line in app.seen), app.seen[-30:])

    def test_status_without_car_data_capability_says_so(self):
        """No NBT_CDS_DIR (capability not granted): one 'unavailable' clip,
        no per-property STATUS lines and no invented numbers."""
        most_app, most_host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(most_app.close)
        self.addCleanup(most_host.close)
        app = self.start(caps="show,most",
                         extra_env={"NBT_MOST_FD": str(most_app.fileno())},
                         extra_fds=(most_app.fileno(),), watch_fkt="512")
        self._voice_press(app, most_host)
        app.wait(r"CAR-DATA report: capability not granted, no values invented", timeout=5)
        app.wait(r"STATUS car-data capability unavailable .*screen=NO CAR-DATA CAP", timeout=5)
        app.wait(r"CAR-DATA report complete items=0/6", timeout=5)
        self.assertEqual(app.stop(), 0, app.seen[-30:])
        self.assertFalse(any("STATUS 1/6" in line for line in app.seen), app.seen[-30:])


class PackageTest(unittest.TestCase):
    def test_the_package_declares_its_bridge_and_settings(self):
        """The Makefile's FORM, signed with a throw-away key: with the runner
        (module, guest) bridge 1.7 and `runner`; native, neither."""
        verify = MGR_DIR / "build" / "nbt-verify"
        if not (MGR_DIR / "tools/package.py").exists() or not verify.exists():
            self.skipTest("the manager's tools/package.py or build/nbt-verify is missing")
        if not shutil.which("openssl"):
            self.skipTest("openssl is missing")
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            key, public = tmp / "app.key", tmp / "app.pub"
            subprocess.run(["openssl", "genrsa", "-out", key, "3072"], check=True, capture_output=True)
            subprocess.run(["openssl", "rsa", "-in", key, "-pubout", "-out", public], check=True,
                           capture_output=True)
            # A stand-in for the payload: an ARM ELF header; with the runner it
            # carries the SDK's NBT ABI note, as the packer wants with `runner`.
            elf = bytearray(52)
            elf[:7] = b"\x7fELF\x01\x01\x01"
            if FORM == "native":
                elf[16:20] = b"\x02\x00\x28\x00"
                binary, payload = tmp / "stand-in", bytes(elf)
            else:
                note = struct.pack("<III", 4, 12, 1) + b"NBT\0" + struct.pack("<III", 1, 1, 1)
                struct.pack_into("<HHI", elf, 16, 3, 40, 1)
                struct.pack_into("<I", elf, 28, 52)
                struct.pack_into("<HHH", elf, 40, 52, 32, 1)
                phdr = struct.pack("<IIIIIIII", 4, 84, 0, 0, len(note), len(note), 4, 4)
                binary, payload = tmp / "stand-in.so", bytes(elf) + phdr + note
            binary.write_bytes(payload)
            subprocess.run(["make", "-s", "-C", str(ROOT), "package", f"FORM={FORM}", f"BUILD_DIR={tmp}",
                            f"PACKAGE_INPUT={binary}", f"APP_KEY={key}", f"NBT_MGR_DIR={MGR_DIR}",
                            f"NBT_SDK_DIR={SDK_DIR}", "APP_VERSION=0.1.0", "APP_SEQ=1000"],
                           check=True, capture_output=True)
            out = subprocess.run([str(verify), str(tmp / "voice-ai-0.1.0.nbt"), str(public), "voice-ai",
                                  "nbt_6.5_armv7"], check=True, capture_output=True, text=True).stdout
            self.assertIn("app=voice-ai\n", out)
            if FORM == "native":
                self.assertIn("bridge=1.19\n", out)
                self.assertIn("bridge-uses=show,most,mic\n", out)
                self.assertIn("bridge-optional=status,live-settings,hold,controller,car-data\n", out)
                self.assertIn("bridge-most=rx:15.*.*\n", out)
                self.assertIn("bridge-cds=driving.odometer,sensors.fuel,"
                              "sensors.temperatureExterior,sensors.temperatureInterior,"
                              "climate.driverSettings,driving.speedActual\n", out)
                self.assertIn("setting=mode|Mode|status|status,answer,loopback,probe\n", out)
            else:
                self.assertIn("bridge=1.7\n", out)
                self.assertIn("bridge-uses=show,controller,runner\n", out)
                self.assertIn("bridge-optional=status,live-settings\n", out)


class NoticeTest(unittest.TestCase):
    def test_the_notices_are_current(self):
        if not (SDK_DIR / "tools/third_party_notices.py").exists():
            self.skipTest("no SDK checkout for its notices")
        check = subprocess.run([sys.executable, str(ROOT / "tools/make_notice.py"), "--check"],
                               env=dict(os.environ, NBT_SDK_DIR=str(SDK_DIR)),
                               capture_output=True, text=True)
        if check.returncode and "no picolibc notices" in check.stderr:
            self.skipTest("no NBT toolchain for its notices")
        self.assertEqual(check.returncode, 0, check.stderr)


if __name__ == "__main__":
    unittest.main()
