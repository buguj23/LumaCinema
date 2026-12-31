#!/usr/bin/env python3
"""Unit tests for LumaCinema stress & HIL benchmark harnesses.

Covers:
  - Versioned benchmark JSON schema and committed reference templates
  - Diff math, regression thresholds, and exit codes
  - Cross-machine host-mismatch refusal and --allow-host-mismatch override
  - llvmpipe / software-decode certification guardrails
  - /proc/<pid>/smaps_rollup RSS/PSS parsing & missing-file fallbacks
  - Linux RAPL (/sys/class/powercap) and /sys/class/power_supply sampling & unavailable fallbacks
  - QML matte-only blur capability detection & cold-start probe normalization
  - CLI flags, bash -n syntax, pipefail safety (no early-closing pipes), and shellcheck (if installed)
"""

from __future__ import annotations

import copy
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import benchmark_utils as bu  # noqa: E402
import performance_stress as ps  # noqa: E402

SCHEMA_PATH = TESTS_DIR / "benchmark_schema.json"
STRESS_TEMPLATE = TESTS_DIR / "baselines/stress_template.json"
HIL_TEMPLATE = TESTS_DIR / "baselines/hil_template.json"
HIL_SCRIPT = REPO_ROOT / "scripts/luma-hil-check.sh"
STRESS_SCRIPT = TESTS_DIR / "performance_stress.py"


class SchemaAndTemplatesTests(unittest.TestCase):
    def test_schema_and_templates_validate_cleanly(self) -> None:
        self.assertTrue(SCHEMA_PATH.is_file())
        self.assertTrue(STRESS_TEMPLATE.is_file())
        self.assertTrue(HIL_TEMPLATE.is_file())

        for tpl_path in (STRESS_TEMPLATE, HIL_TEMPLATE):
            doc = json.loads(tpl_path.read_text(encoding="utf-8"))
            self.assertTrue(doc["template"], f"{tpl_path.name} must have template=true")
            errs = bu.validate_benchmark_document(doc, SCHEMA_PATH)
            self.assertEqual(errs, [], f"{tpl_path.name} failed schema validation: {errs}")

    def test_invalid_documents_rejected(self) -> None:
        base = json.loads(STRESS_TEMPLATE.read_text(encoding="utf-8"))

        bad_ver = copy.deepcopy(base)
        bad_ver["schema_version"] = 99
        self.assertTrue(any("schema_version" in e for e in bu.validate_benchmark_document(bad_ver)))

        bad_host = copy.deepcopy(base)
        del bad_host["host"]["gpu_device"]
        self.assertTrue(any("gpu_device" in e for e in bu.validate_benchmark_document(bad_host)))

        bad_blur = copy.deepcopy(base)
        bad_blur["metrics"]["blur_ab"]["status"] = "bogus"
        self.assertTrue(any("blur_ab.status" in e for e in bu.validate_benchmark_document(bad_blur)))

        bad_soak = copy.deepcopy(base)
        bad_soak["metrics"]["soak"]["mode"] = "invalid_mode"
        self.assertTrue(any("soak.mode" in e for e in bu.validate_benchmark_document(bad_soak)))


class DiffAndGatingTests(unittest.TestCase):
    def _make_pair(self) -> tuple[dict, dict]:
        base = json.loads(STRESS_TEMPLATE.read_text(encoding="utf-8"))
        base["template"] = False
        base["host"]["gpu_device"] = "NVIDIA GeForce RTX 4060"
        base["host"]["renderer"] = "vulkan"
        base["host"]["is_software_rasterizer"] = False
        base["host"]["software_decode"] = False
        cur = copy.deepcopy(base)
        return cur, base

    def test_matching_host_pass_and_improvement(self) -> None:
        cur, base = self._make_pair()
        cur["metrics"]["scenarios"]["page100_c1"]["p50_ms"] = 1.0  # improved from 1.2
        cur["metrics"]["cold_start"]["first_composited_frame_ms"] = 1050.0  # improved from 1100
        res = bu.compare_benchmarks(cur, base)
        self.assertTrue(res["passed"])
        self.assertEqual(res["exit_code"], 0)
        self.assertEqual(res["gating_status"], "passed")
        self.assertFalse(res["gating_refused"])
        self.assertTrue(res["host_compatibility"]["certification_eligible"])
        statuses = {d["metric"]: d["status"] for d in res["diffs"]}
        self.assertEqual(statuses["scenarios.page100_c1.p50_ms"], "improved")
        self.assertEqual(statuses["cold_start.first_composited_frame_ms"], "improved")

    def test_regression_breaches_fail_with_exit_code_1(self) -> None:
        cur, base = self._make_pair()
        cur["metrics"]["scenarios"]["page100_c1"]["p95_ms"] = 4.0  # +60% > 20%
        cur["metrics"]["soak"]["rss_peak_mb"] = 950.0  # +164 MB & +20.9% > 64 MB & 15%
        cur["metrics"]["soak"]["fd_peak"] = 120  # +28 > 16
        res = bu.compare_benchmarks(cur, base)
        self.assertFalse(res["passed"])
        self.assertEqual(res["exit_code"], 1)
        self.assertEqual(res["gating_status"], "regressed")
        regressed = {d["metric"] for d in res["regressions"]}
        self.assertIn("scenarios.page100_c1.p95_ms", regressed)
        self.assertIn("soak.rss_peak_mb", regressed)
        self.assertIn("soak.fd_peak", regressed)

    def test_host_mismatch_refuses_gating_without_override(self) -> None:
        cur, base = self._make_pair()
        cur["host"]["gpu_device"] = "AMD Radeon RX 7800 XT"
        res = bu.compare_benchmarks(cur, base, allow_host_mismatch=False)
        self.assertFalse(res["passed"])
        self.assertTrue(res["gating_refused"])
        self.assertEqual(res["gating_status"], "refused_host_mismatch")
        self.assertEqual(res["exit_code"], 2)
        self.assertFalse(res["host_compatibility"]["compatible"])
        text = bu.format_comparison_text(res)
        self.assertIn("HOST MISMATCH", text)
        self.assertIn("--allow-host-mismatch", text)

    def test_host_mismatch_override_evaluates_thresholds(self) -> None:
        cur, base = self._make_pair()
        cur["host"]["gpu_device"] = "AMD Radeon RX 7800 XT"
        res = bu.compare_benchmarks(cur, base, allow_host_mismatch=True)
        self.assertTrue(res["passed"])
        self.assertFalse(res["gating_refused"])
        self.assertEqual(res["gating_status"], "evaluated_with_override")
        self.assertEqual(res["exit_code"], 0)
        self.assertFalse(res["host_compatibility"]["certification_eligible"])

    def test_llvmpipe_never_certification_eligible(self) -> None:
        base = json.loads(STRESS_TEMPLATE.read_text(encoding="utf-8"))
        base["template"] = False
        cur = copy.deepcopy(base)
        res = bu.compare_benchmarks(cur, base)
        self.assertTrue(res["passed"])
        self.assertFalse(res["host_compatibility"]["certification_eligible"])
        self.assertTrue(res["host_compatibility"]["is_software_rasterizer"])
        self.assertTrue(any("llvmpipe" in w for w in res["host_compatibility"]["warnings"]))


class RaplAndPowerSupplyTests(unittest.TestCase):
    def test_rapl_delta_and_wraparound(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            pkg = base / "intel-rapl:0"
            core = base / "intel-rapl:0:0"
            pkg.mkdir()
            core.mkdir()
            (pkg / "name").write_text("package-0\n", encoding="utf-8")
            (pkg / "max_energy_range_uj").write_text("100000000\n", encoding="utf-8")
            (pkg / "energy_uj").write_text("95000000\n", encoding="utf-8")
            (core / "name").write_text("core\n", encoding="utf-8")
            (core / "max_energy_range_uj").write_text("100000000\n", encoding="utf-8")
            (core / "energy_uj").write_text("10000000\n", encoding="utf-8")

            snap1 = bu.read_rapl_snapshot(base)
            self.assertTrue(snap1["available"])

            # Simulate wrap-around on package-0: (100_000_000 - 95_000_000) + 15_000_000 = 20_000_000 uJ = 20 J
            (pkg / "energy_uj").write_text("15000000\n", encoding="utf-8")
            # Core increased by 12_000_000 uJ = 12 J
            (core / "energy_uj").write_text("22000000\n", encoding="utf-8")

            snap2 = bu.read_rapl_snapshot(base)
            delta = bu.compute_rapl_delta(snap1, snap2, duration_s=2.0)
            self.assertEqual(delta["status"], "ok")
            self.assertAlmostEqual(delta["joules"], 20.0, places=3)
            self.assertAlmostEqual(delta["avgWatts"], 10.0, places=3)
            self.assertAlmostEqual(delta["domains"]["intel-rapl:0:0"]["joules"], 12.0, places=3)

    def test_rapl_missing_and_permission_error_fallback(self) -> None:
        snap_missing = bu.read_rapl_snapshot("/nonexistent/powercap/path")
        self.assertFalse(snap_missing["available"])
        delta = bu.compute_rapl_delta(snap_missing, snap_missing, 2.0)
        self.assertEqual(delta["status"], "unavailable")
        self.assertIsNone(delta["joules"])
        self.assertIsNone(delta["avgWatts"])

        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / "intel-rapl:0"
            pkg.mkdir()
            energy = pkg / "energy_uj"
            energy.write_text("123456\n", encoding="utf-8")
            orig_read_text = Path.read_text

            def deny_energy(self_path: Path, *args, **kwargs):
                if self_path.name == "energy_uj":
                    raise PermissionError("Operation not permitted")
                return orig_read_text(self_path, *args, **kwargs)

            with mock.patch.object(Path, "read_text", deny_energy):
                snap_denied = bu.read_rapl_snapshot(tmp)
            self.assertFalse(snap_denied["available"])
            self.assertIn("intel-rapl:0", snap_denied["reason"])

    def test_power_supply_parsing_and_missing_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            bat0 = base / "BAT0"
            bat0.mkdir()
            (bat0 / "status").write_text("Discharging\n", encoding="utf-8")
            (bat0 / "power_now").write_text("12500000\n", encoding="utf-8")  # 12.5 W

            bat1 = base / "BAT1"
            bat1.mkdir()
            (bat1 / "status").write_text("Discharging\n", encoding="utf-8")
            (bat1 / "current_now").write_text("500000\n", encoding="utf-8")  # 0.5 A
            (bat1 / "voltage_now").write_text("12000000\n", encoding="utf-8")  # 12 V -> 6.0 W

            snap = bu.read_power_supply_snapshot(base)
            self.assertTrue(snap["available"])
            summary = bu.summarize_power_supply([snap, snap])
            self.assertEqual(summary["status"], "ok")
            self.assertAlmostEqual(summary["avgWatts"], 18.5, places=3)

        missing = bu.read_power_supply_snapshot("/nonexistent/power_supply")
        self.assertFalse(missing["available"])
        summary_missing = bu.summarize_power_supply([missing])
        self.assertEqual(summary_missing["status"], "unavailable")
        self.assertIsNone(summary_missing["avgWatts"])


class SmapsBlurAndProbeTests(unittest.TestCase):
    def test_parse_smaps_rollup(self) -> None:
        sample = (
            "55a8f0000000-7fff90000000 ---p 00000000 00:00 0 [rollup]\n"
            "Rss:              512000 kB\n"
            "Pss:              409600 kB\n"
            "Private_Dirty:    307200 kB\n"
            "Anonymous:        358400 kB\n"
        )
        parsed = bu.parse_smaps_rollup(sample)
        self.assertAlmostEqual(parsed["rss_mb"], 500.0, places=2)
        self.assertAlmostEqual(parsed["pss_mb"], 400.0, places=2)
        self.assertAlmostEqual(parsed["private_dirty_mb"], 300.0, places=2)
        self.assertAlmostEqual(parsed["anonymous_mb"], 350.0, places=2)

        missing = bu.parse_smaps_rollup(Path("/nonexistent/smaps_rollup"))
        self.assertIsNone(missing["rss_mb"])
        self.assertIsNone(missing["pss_mb"])

    def test_qml_blur_capability_reports_matte_only_on_main(self) -> None:
        cap = bu.detect_qml_blur_capability(REPO_ROOT)
        self.assertFalse(cap["live_backdrop_blur_supported"])
        self.assertEqual(cap["surface_mode"], "matte_only")
        self.assertTrue(cap["reason"])

    def test_build_baseline_document_validates_against_schema(self) -> None:
        fake_report = {
            "started": "2026-12-31T10:00:00+0000",
            "revision": "deadbeef",
            "environment": bu.collect_host_metadata(qt_version="6.12.1"),
            "scenarios": [{"name": "page100_c1", "p50_ms": 1.1, "p95_ms": 2.0, "p99_ms": 3.5, "requests_per_second": 800.0, "errors": 0}],
            "gui_startup": {
                "verify_ready_ms": 500.0,
                "first_composited_frame_ms": None,
                "first_frame_status": "unavailable",
                "first_frame_reason": "hook not exposed",
                "probe_method": None,
            },
            "seek_load_cycles": {
                "cycles": 60,
                "pid_constant": True,
                "rss_start_mb": 450.0,
                "rss_peak_mb": 700.0,
                "rss_end_mb": 650.0,
                "rss_delta_mb": 200.0,
                "pss_start_mb": 380.0,
                "pss_peak_mb": 600.0,
                "pss_end_mb": 560.0,
                "pss_delta_mb": 180.0,
                "fd_start": 60,
                "fd_peak": 85,
                "fd_end": 64,
                "fd_delta": 4,
                "checkpoints": [],
            },
        }
        doc = ps.build_baseline_document(fake_report)
        errs = bu.validate_benchmark_document(doc)
        self.assertEqual(errs, [], f"Generated baseline doc invalid: {errs}")


class CliAndShellSafetyTests(unittest.TestCase):
    def test_hil_script_bash_syntax_and_no_early_closing_pipes(self) -> None:
        proc = subprocess.run(["bash", "-n", str(HIL_SCRIPT)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)

        script_text = HIL_SCRIPT.read_text(encoding="utf-8")
        # Only inspect shell lines (outside python heredocs)
        shell_lines = []
        in_py = False
        for line in script_text.splitlines():
            if "<<'PY'" in line:
                in_py = True
                continue
            if in_py:
                if line.strip() == "PY":
                    in_py = False
                continue
            shell_lines.append(line)
        shell_only = "\n".join(shell_lines)
        self.assertIsNone(re.search(r"\|\s*head\b", shell_only), "Avoid early-closing `| head` under set -o pipefail")
        self.assertIsNone(re.search(r"\|\s*grep\s+-q\b", shell_only), "Avoid early-closing `| grep -q` under set -o pipefail")

        if shutil.which("shellcheck"):
            sc = subprocess.run(["shellcheck", "-S", "warning", str(HIL_SCRIPT)], capture_output=True, text=True)
            self.assertEqual(sc.returncode, 0, sc.stdout + sc.stderr)

    def test_cli_help_and_offline_compare_exit_codes(self) -> None:
        stress_help = subprocess.run([sys.executable, str(STRESS_SCRIPT), "--help"], capture_output=True, text=True, check=True)
        for flag in ("--compare", "--write-baseline", "--allow-host-mismatch", "--force-compare", "--blur-ab", "--soak-60"):
            self.assertIn(flag, stress_help.stdout)

        hil_help = subprocess.run(["bash", str(HIL_SCRIPT), "--help"], capture_output=True, text=True, check=True)
        for flag in ("--compare", "--write-baseline", "--allow-host-mismatch", "--in-process-soak", "--soak-cycles"):
            self.assertIn(flag, hil_help.stdout)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            cur_doc = json.loads(STRESS_TEMPLATE.read_text(encoding="utf-8"))
            cur_doc["host"]["gpu_device"] = "Different GPU"
            cur_path = tmp_dir / "cur.json"
            cur_path.write_text(json.dumps(cur_doc), encoding="utf-8")

            # Host mismatch without override -> exit 2
            refused = subprocess.run(
                [sys.executable, str(STRESS_SCRIPT), "--compare-results", str(cur_path), "--compare", str(STRESS_TEMPLATE)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(refused.returncode, 2, refused.stdout + refused.stderr)
            self.assertIn("HOST MISMATCH", refused.stdout)

            # Host mismatch with override -> exit 0
            overridden = subprocess.run(
                [sys.executable, str(STRESS_SCRIPT), "--compare-results", str(cur_path), "--compare", str(STRESS_TEMPLATE), "--allow-host-mismatch"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(overridden.returncode, 0, overridden.stdout + overridden.stderr)

            # HIL --check-host-only --write-baseline produces schema-valid JSON
            hil_base = tmp_dir / "hil_base.json"
            hil_run = subprocess.run(
                ["bash", str(HIL_SCRIPT), "--check-host-only", "--out-dir", str(tmp_dir / "hil_out"), "--write-baseline", str(hil_base)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(hil_run.returncode, 0, hil_run.stdout + hil_run.stderr)
            self.assertTrue(hil_base.is_file())
            errs = bu.validate_benchmark_document(json.loads(hil_base.read_text(encoding="utf-8")))
            self.assertEqual(errs, [], f"HIL host-only baseline invalid: {errs}")


if __name__ == "__main__":
    unittest.main()
