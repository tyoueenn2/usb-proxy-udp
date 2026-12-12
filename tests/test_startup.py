"""Exercise startup failures on the actual proxy binary without a USB gadget."""
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time
import unittest


PROXY = Path(__file__).resolve().parents[1] / "usb-proxy"


class ProxyStartup(unittest.TestCase):
    def test_help_and_config_check_leave_no_recording(self):
        with tempfile.TemporaryDirectory() as directory:
            recording = Path(directory) / "capture.jsonl"
            rules = Path(directory) / "rules.json"
            rules.write_text("{}")
            for args in (["-h"], ["--help"], ["--check-config", "--enable_injection",
                         "--injection_file", rules, "--record_usb", recording]):
                run = subprocess.run([PROXY, *args], cwd=directory, capture_output=True, text=True, timeout=5)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("UDP 12345", run.stdout)
                self.assertFalse(recording.exists())
            run = subprocess.run([PROXY, "--check-config", "--enable_injection",
                                  "--injection_file", rules], capture_output=True, text=True, timeout=5,
                                 env=dict(os.environ, USB_PROXY_BIND="bad-ip"))
            self.assertEqual(run.returncode, 1)
            self.assertIn("Invalid USB_PROXY_BIND", run.stderr)
            rules.write_text('{"control":{"modify":[{"enable":"false"}]}}')
            run = subprocess.run([PROXY, "--check-config", "--enable_injection",
                                  "--injection_file", rules], capture_output=True, text=True, timeout=5)
            self.assertEqual(run.returncode, 1)
            self.assertIn("control.modify[0].enable", run.stderr)
            rules.write_text("{")
            run = subprocess.run([PROXY, "--check-config", "--enable_injection",
                                  "--injection_file", rules], capture_output=True, text=True, timeout=5)
            self.assertEqual(run.returncode, 1)
            self.assertIn("Invalid JSON", run.stderr)

    def test_rejects_malformed_options_before_opening_hardware(self):
        with tempfile.TemporaryDirectory() as directory:
            recording = Path(directory) / "capture.jsonl"
            missing = Path(directory) / "missing.json"
            for option, values in {
                "--vendor_id": ("GG", "10000", "-1", "1234suffix"),
                "--product_id": ("", "10000", "-1", "1234suffix"),
                "--debug_level": ("huge", "2suffix", "4"),
            }.items():
                for value in values:
                    with self.subTest(option=option, value=value):
                        run = subprocess.run(
                            [PROXY, "--record_usb", recording, "--enable_injection",
                             "--injection_file", missing, option, value],
                            capture_output=True, text=True, timeout=5,
                        )
                        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
                        self.assertIn(f"Invalid {option}", run.stderr)
                        self.assertFalse(recording.exists(), "invalid options created a recording")

    def test_sigterm_ends_device_search(self):
        # No USB hardware or raw gadget is needed to exercise the retry loop.
        with subprocess.Popen(
            ["stdbuf", "-oL", PROXY, "-v", "--vendor_id", "0xffff", "--product_id", "ffff"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True,
        ) as process:
            try:
                output = bytearray()
                deadline = time.monotonic() + 8
                while output.count(b"Target device not found") < 3:
                    remaining = deadline - time.monotonic()
                    self.assertGreater(remaining, 0, output[-4096:].decode(errors="replace"))
                    readable, _, _ = select.select([process.stdout], [], [], remaining)
                    self.assertTrue(readable, output.decode(errors="replace"))
                    data = os.read(process.stdout.fileno(), 4096)
                    self.assertTrue(data, output.decode(errors="replace"))
                    output.extend(data)
                process.terminate()
                remaining, _ = process.communicate(timeout=4)
                output.extend(remaining)
                self.assertEqual(process.returncode, 0, output.decode(errors="replace"))
                self.assertNotIn(b"Device opened successfully", output)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=4)
