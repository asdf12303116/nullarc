#!/usr/bin/env python3
"""Offline tests for transient zero-copy watchdog recovery in phx-zerocopy.sh."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "launchd" / "phx-zerocopy.sh"

FAKE_SYSCTL = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
p = Path(os.environ["ZC_STATE"])
state = json.loads(p.read_text()) if p.exists() else {}
if sys.argv[1] == "-n":
    key = sys.argv[2]
    print(state.get(key, "0"))
    sys.exit(0)
if sys.argv[1] == "-w":
    key, value = sys.argv[2].split("=", 1)
    state[key] = value
    if key == "debug.phxfb_zerocopy" and value == "1" and os.environ.get("ZC_TRIP") == "1":
        state["debug.phx_hang_kills"] = "1"
    p.write_text(json.dumps(state))
    sys.exit(0)
sys.exit(1)
'''

FAKE_IOREG = r'''#!/bin/bash
if [ "$1" = "-rc" ] && [ "$2" = "NMXAccel" ]; then echo "+-o NMXAccel"; exit 0; fi
if [ "$1" = "-rc" ] && [ "$2" = "PhxAMDFB" ]; then echo "class PhxAMDFB"; exit 0; fi
exit 0
'''


class ZerocopyAutoRecoveryTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.state = self.tmp / "state.json"
        self.off = self.tmp / "phxzc-off"
        self.auto = self.tmp / "phxzc-auto"
        self.log = self.tmp / "phx-zerocopy.log"
        self.dr = self.tmp / "dr"
        self.dr.mkdir()
        for name, body in (("sysctl", FAKE_SYSCTL), ("ioreg", FAKE_IOREG)):
            path = self.bin / name
            path.write_text(body)
            path.chmod(0o755)
        for name, body in (("pgrep", '#!/bin/bash\necho 200\n'),
                           ("id", '#!/bin/bash\necho 0\n')):
            path = self.bin / name
            path.write_text(body)
            path.chmod(0o755)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def reset_state(self, **overrides: str) -> None:
        state = {
            "kern.safeboot": "0",
            "debug.nvaccel_iop_ok": "100",
            "debug.phx_surfshare": "0",
            "debug.nvaccel_iop_flip": "0",
            "debug.phxfb_zerocopy": "0",
            "debug.phxfb_zc_async": "0",
            "debug.phxfb_hwcursor": "0",
            "debug.phxfb_zc_faults": "0",
            "debug.phx_hang_kills": "0",
            "debug.phx_uma_vram_faults": "0",
            "debug.phxfb_zc_flips": "0",
            "debug.nvaccel_iop_async_flips": "0",
        }
        state.update(overrides)
        self.state.write_text(json.dumps(state))

    def run_script(self, *, trip: bool = False, watch_max: int = 0,
                   auto_clear: int = 0) -> subprocess.CompletedProcess:
        env = dict(
            os.environ,
            PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
            ZC_STATE=str(self.state),
            ZC_TRIP="1" if trip else "0",
            PHX_ZC_OFF=str(self.off),
            PHX_ZC_AUTO_MARK=str(self.auto),
            PHX_ZC_LOG=str(self.log),
            PHX_ZC_DR=str(self.dr),
            PHX_ZC_MARK=str(self.tmp / "phxzc.pending"),
            PHX_ZC_PHXBOOT_MARK=str(self.tmp / "phxboot.pending"),
            PHX_ZC_SYSCTL_BIN=str(self.bin / "sysctl"),
            PHX_ZC_IOREG_BIN=str(self.bin / "ioreg"),
            PHX_ZC_PGREP_BIN=str(self.bin / "pgrep"),
            PHX_ZC_V2_GATE=str(self.tmp / "no-gate"),
            PHX_ZC_WAIT_MAX="2",
            PHX_ZC_GUARD_S="0",
            PHX_ZC_WATCH_INTERVAL="0.05",
            PHX_ZC_WATCH_MAX=str(watch_max),
            PHX_ZC_AUTO_CLEAR_S=str(auto_clear),
        )
        return subprocess.run(["/bin/bash", str(SCRIPT)], env=env,
                              capture_output=True, text=True, timeout=20)

    def test_first_fault_is_transient_and_second_escalates(self) -> None:
        self.reset_state()
        first = self.run_script(trip=True)
        self.assertEqual(first.returncode, 1, first.stderr)
        self.assertTrue(self.off.exists())
        self.assertTrue(self.auto.exists())
        log = self.log.read_text()
        self.assertIn("first zero-copy fault", log)
        self.assertEqual(json.loads(self.state.read_text())["debug.phxfb_zerocopy"], "0")

        # The orchestrator clears the kill switch for one retry; the retry boot trips again.
        self.off.unlink()
        self.reset_state()
        second = self.run_script(trip=True)
        self.assertEqual(second.returncode, 1, second.stderr)
        self.assertTrue(self.off.exists())
        self.assertFalse(self.auto.exists())
        self.assertIn("repeated zero-copy fault", self.log.read_text())

    def test_manual_kill_switch_stays_persistent(self) -> None:
        self.reset_state()
        self.off.touch()
        result = self.run_script(trip=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.off.exists())
        self.assertFalse(self.auto.exists())
        self.assertIn("kill switch present", self.log.read_text())

    def test_stable_retry_clears_auto_marker(self) -> None:
        self.reset_state()
        self.auto.touch()
        result = self.run_script(trip=False, watch_max=1, auto_clear=0)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.auto.exists())
        log = self.log.read_text()
        self.assertIn("AUTO-RETRY COMMITTED", log)
        self.assertIn("ZEROCOPY OK", log)


if __name__ == "__main__":
    unittest.main(verbosity=2)
