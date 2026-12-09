import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from neo_diagnose import analyze, render_text


class NeoDiagnoseTests(unittest.TestCase):
    def test_missing_sdl3_reports_exact_path_and_error(self):
        log = (
            "larp build neo-t1 (abc123)\n"
            'host pads: from XInput, which sees no DualShock 4 or DualSense '
            'why="SDL3.dll not loaded from '
            r'C:\LarpNeo\bin\SDL3.dll (os error 126; LARP_SDL_PATH names its folder)'
            '"\n'
        )
        report = analyze(log, path_exists=lambda _: False)
        finding = report["findings"][0]
        self.assertEqual(report["build"], "neo-t1 (abc123)")
        self.assertEqual(finding["code"], "SDL3_DLL_MISSING")
        self.assertEqual(finding["path"], r"C:\LarpNeo\bin\SDL3.dll")
        self.assertEqual(finding["win32_error"], 126)

    def test_existing_sdl3_distinguishes_dependency_failure(self):
        log = r"SDL3.dll not loaded from D:\Neo\bin\SDL3.dll (os error 126; loader)" + "\n"
        report = analyze(log, path_exists=lambda _: True)
        self.assertEqual(report["findings"][0]["code"], "SDL3_DEPENDENCY_LOAD_FAILED")
        self.assertIn("dependent runtime DLLs", report["findings"][0]["message"])

    def test_xinput_fallback_without_sdl_detail_is_warning(self):
        log = "host pads: from XInput, which sees no DualShock 4 or DualSense\n"
        report = analyze(log, path_exists=lambda _: False)
        self.assertEqual(report["findings"][0]["code"], "DUALSENSE_FALLBACK")
        self.assertEqual(report["findings"][0]["severity"], "warning")

    def test_crash_and_suspend_timeout_are_reported(self):
        log = (
            "larp: first-chance exception 0x80000003 at image+0x100\n"
            "larp: unhandled exception 0x80000003 at image+0x100\n"
            "did not finish suspending in time\n"
        )
        report = analyze(log)
        self.assertEqual(len([x for x in report["findings"] if x["code"] == "TITLE_EXCEPTION"]), 1)
        self.assertTrue(any(x["code"] == "SUSPEND_TIMEOUT" for x in report["findings"]))

    def test_unknown_log_does_not_claim_success(self):
        report = analyze("ordinary startup text\n")
        self.assertEqual(report["findings"], [])
        self.assertIn("does not prove", render_text(report))

    def test_cli_json_and_exit_code(self):
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / "play.log"
            log.write_text("larp: unhandled exception 0xC0000005\n", encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "neo_diagnose.py"), str(log), "--json"],
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(proc.returncode, 1)
        parsed = json.loads(proc.stdout)
        self.assertEqual(parsed["findings"][0]["code"], "TITLE_EXCEPTION")


if __name__ == "__main__":
    unittest.main()
