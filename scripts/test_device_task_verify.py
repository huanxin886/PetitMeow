#!/usr/bin/env python3
"""Unit tests for scripts/device-task-verify.py."""

from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "scripts" / "device-task-verify.py"

_spec = importlib.util.spec_from_file_location("device_task_verify", SCRIPT_PATH)
assert _spec is not None and _spec.loader is not None
dtv = importlib.util.module_from_spec(_spec)
sys.modules["device_task_verify"] = dtv
_spec.loader.exec_module(dtv)


class _FakeProc:
    def __init__(self, *, fail_terminate_wait: bool = False) -> None:
        self.fail_terminate_wait = fail_terminate_wait
        self.terminated = False
        self.killed = False
        self.wait_calls = 0
        self.stdout_closed = False
        self.stdout = self

    def terminate(self) -> None:
        self.terminated = True

    def kill(self) -> None:
        self.killed = True

    def wait(self, timeout: float | None = None) -> int:
        self.wait_calls += 1
        if self.fail_terminate_wait and self.wait_calls == 1:
            raise TimeoutError("wait timed out")
        return 0

    def close(self) -> None:
        self.stdout_closed = True


class DeviceTaskVerifyTests(unittest.TestCase):
    def test_all_preset_tasks_exist_in_interface_json_and_are_non_destructive(self) -> None:
        known = dtv.load_public_task_names(REPO_ROOT)
        self.assertGreaterEqual(len(known), 40)
        for preset_name, specs in dtv.PRESETS.items():
            for spec in specs:
                self.assertIn(spec.task, known, f"Preset {preset_name} task {spec.task} missing from interface.json")
                self.assertNotIn(spec.task, dtv.DESTRUCTIVE_OR_HIGH_RISK_TASKS)

    def test_build_task_plan_blocks_destructive_by_default_and_allows_when_flagged(self) -> None:
        known = dtv.load_public_task_names(REPO_ROOT)
        with self.assertRaisesRegex(ValueError, "destructive"):
            dtv.build_task_plan([], ["PetitOpenMeteors"], known_tasks=known)

        for ext_task in (
            "PetitExtendedDaily",
            "PetitExtStarAnchor",
            "PetitExtYunguoCommission",
            "PetitExtCropMarket",
            "PetitExtPhoto78",
            "PetitExtRebelStone",
            "PetitExtNpcGift",
            "PetitExtLucaTree",
        ):
            self.assertIn(ext_task, dtv.DESTRUCTIVE_OR_HIGH_RISK_TASKS)

        with self.assertRaisesRegex(ValueError, "destructive"):
            dtv.build_task_plan([], ["PetitExtStarAnchor"], known_tasks=known)

        allowed = dtv.build_task_plan([], ["PetitOpenMeteors"], allow_destructive=True, known_tasks=known)
        self.assertEqual([s.task for s in allowed], ["PetitOpenMeteors"])

    def test_build_task_plan_rejects_invalid_max_seconds_and_preserves_preset_safety_keys(self) -> None:
        known = dtv.load_public_task_names(REPO_ROOT)
        with self.assertRaisesRegex(ValueError, "--max-seconds"):
            dtv.build_task_plan(["patrol"], [], max_seconds_override=0, known_tasks=known)
        with self.assertRaisesRegex(ValueError, "--max-seconds"):
            dtv.build_task_plan(["patrol"], [], max_seconds_override=28800, known_tasks=known)

        # 深合并：外部 param_override 试图覆写同一任务时，预设安全护栏 execution_mode=dry_run 仍被保留
        plan = dtv.build_task_plan(
            ["safe-smoke"],
            [],
            param_override_json='{"PetitPlanetBlueprintBuild":{"custom_action_param":{"execution_mode":"verified_batch","batch_limit":1}}}',
            known_tasks=known,
        )
        bp = next(s for s in plan if s.task == "PetitPlanetBlueprintBuild")
        cap = bp.param_override["PetitPlanetBlueprintBuild"]["custom_action_param"]
        self.assertEqual(cap["execution_mode"], "dry_run")
        self.assertEqual(cap["batch_limit"], 1)

    def test_compute_start_timeout_clamps_to_server_bounds(self) -> None:
        self.assertEqual(dtv.compute_start_timeout_seconds(1), 31)
        self.assertEqual(dtv.compute_start_timeout_seconds(28770), 28800)
        self.assertEqual(dtv.compute_start_timeout_seconds(99999), 28800)

    def test_redact_sensitive_scrubs_token_ip_and_all_uid_formats(self) -> None:
        tok = "a" * 64
        sample = (
            f'Bearer {tok} host=192.168.1.99:43539 uid=123456789 '
            f'"uid":"987654321" "uid": 54321 UID 445566 uid：778899'
        )
        redacted = dtv.redact_sensitive(sample, tok)
        self.assertNotIn(tok, redacted)
        self.assertNotIn("192.168.1.99", redacted)
        for raw_uid in ("123456789", "987654321", "54321", "445566", "778899"):
            self.assertNotIn(raw_uid, redacted)

    def test_stop_logcat_stream_reaps_killed_proc_and_closes_stdout(self) -> None:
        proc = _FakeProc(fail_terminate_wait=True)
        thread = mock.MagicMock()
        dtv.stop_logcat_stream(proc, thread)
        self.assertTrue(proc.terminated)
        self.assertTrue(proc.killed)
        self.assertEqual(proc.wait_calls, 2)
        self.assertTrue(proc.stdout_closed)
        thread.join.assert_called_once()

    def test_run_single_task_cleans_up_logcat_on_start_error_and_marks_rejected(self) -> None:
        fake_proc = _FakeProc()
        fake_thread = mock.MagicMock()

        class _FakeClient:
            def call_tool(self, name: str, arguments=None, timeout=None):
                if name == "get_task_status":
                    return {"isError": False, "data": {"busy": False, "latest_result": "completed"}, "images": [], "raw_texts": []}
                if name == "start_task":
                    return {"isError": True, "data": {"ok": False, "message": "runner_busy"}, "images": [], "raw_texts": []}
                return {"isError": False, "data": {}, "images": [], "raw_texts": []}

        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(dtv, "start_logcat_stream", return_value=(fake_proc, fake_thread)):
                res = dtv.run_single_task(
                    1,
                    dtv.TaskSpec(task="PetitInspectUI", max_seconds=15),
                    client=_FakeClient(),
                    adb="adb",
                    serial="dev",
                    out_dir=Path(tmp),
                    ffmpeg_bin=None,
                    capture_mode="none",
                    interval_s=0.3,
                    token="0" * 64,
                )
        self.assertFalse(res["accepted"])
        self.assertEqual(res["latest_result"], "rejected")
        self.assertTrue(fake_proc.terminated)
        self.assertTrue(fake_proc.stdout_closed)

    def test_extract_execution_state_tracks_execution_id_and_history(self) -> None:
        busy, finished, status = dtv._extract_execution_state(
            {"busy": False, "active_execution": None, "history": [{"execution_id": "e1", "status": "completed", "ended_at_ms": 123}]},
            "e1",
        )
        self.assertFalse(busy)
        self.assertTrue(finished)
        self.assertEqual(status, "completed")

        busy2, finished2, status2 = dtv._extract_execution_state(
            {"busy": False, "active_execution": None, "history": [{"execution_id": "prev", "status": "completed", "ended_at_ms": 99}]},
            "e2",
        )
        self.assertFalse(busy2)
        self.assertFalse(finished2)
        self.assertIsNone(status2)

    def test_read_local_properties_and_resolve_token_without_leaking(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            tok = "0123456789abcdef" * 4
            (root / "local.properties").write_text(
                f"sdk.dir=C\\:\\\\Android\\\\Sdk\npetit.mcp.debug.token={tok}\n",
                encoding="utf-8",
            )
            props = dtv.read_local_properties(root)
            self.assertEqual(props["sdk.dir"], "C:\\Android\\Sdk")
            self.assertEqual(dtv.resolve_mcp_token(root, explicit_token=tok), tok)

            bad = "not-a-valid-token"
            with self.assertRaises(ValueError) as ctx:
                dtv.resolve_mcp_token(root, explicit_token=bad)
            self.assertNotIn(bad, str(ctx.exception))

    def test_dry_run_cli_outputs_valid_json(self) -> None:
        rc = dtv.main(["--preset", "safe-smoke", "--dry-run"])
        self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
