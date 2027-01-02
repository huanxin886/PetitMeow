#!/usr/bin/env python3
"""`scripts/build_docs_ssot.py` 单元测试与确定性回归验证。"""

from __future__ import annotations

import gzip
import json
import shutil
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import build_docs_ssot as ssot


def _make_synthetic_error_entry(
    *,
    code: str,
    domain: str,
    source: str,
    user_hint_key: str,
    next_action_key: str,
    action_type: str = "EXPORT_DIAG_BUNDLE",
    severity: str = "error",
    zh_hint: str | None = None,
    en_hint: str | None = None,
    zh_action: str | None = None,
    en_action: str | None = None,
) -> dict:
    # 共享 key 时按 key 生成一致文案，避免触发同 key 冲突校验
    resolved_zh_hint = zh_hint if zh_hint is not None else f"提示：{user_hint_key or code}"
    resolved_en_hint = en_hint if en_hint is not None else f"Hint: {user_hint_key or code}"
    resolved_zh_act = zh_action if zh_action is not None else (
        "" if next_action_key == "obs_action_none" and action_type == "NONE" else f"动作：{next_action_key or action_type}"
    )
    resolved_en_act = en_action if en_action is not None else (
        "" if next_action_key == "obs_action_none" and action_type == "NONE" else f"Action: {next_action_key or action_type}"
    )
    return {
        "code": code,
        "source": source,
        "severity": severity,
        "userHintKey": user_hint_key,
        "nextActionKey": next_action_key,
        "actionType": action_type,
        "actionTarget": "",
        "docSlug": "troubleshooting",
        "zh": {
            "title": f"标题 {code}",
            "hint": resolved_zh_hint,
            "nextActionLabel": resolved_zh_act,
            "cause": f"原因说明 {code}",
            "steps": [f"步骤 1：{code}"],
        },
        "en": {
            "title": f"Title {code}",
            "hint": resolved_en_hint,
            "nextActionLabel": resolved_en_act,
            "cause": f"Cause for {code}",
            "steps": [f"Step 1 for {code}"],
        },
    }


def _populate_synthetic_errors_dir(errors_dir: Path, catalog: ssot.KotlinCatalogSnapshot) -> None:
    """基于真实 Kotlin catalog 生成合法的 4 域合成词典，供隔离沙箱单测使用。"""
    errors_dir.mkdir(parents=True, exist_ok=True)
    grouped: dict[str, list[dict]] = {
        "runtime": [],
        "cross_end": [],
        "storage_and_config": [],
        "precheck_and_visit": [],
    }
    for code, meta in sorted(catalog.entries.items()):
        if meta.source_file.endswith("ObservabilitySchema.kt"):
            domain = "runtime"
            source = "ObservabilityErrorCode"
        elif meta.source_file.endswith("CrossEndErrorCodes.kt"):
            domain = "cross_end"
            source = "CrossEndErrorCodes"
        elif meta.source_file.endswith("StorageErrorCode.kt"):
            domain = "storage_and_config"
            source = "StorageErrorCode"
        else:
            domain = "storage_and_config"
            source = "PiConfigErrorCode"

        action_type = "NONE" if meta.next_action_key == "obs_action_none" else "EXPORT_DIAG_BUNDLE"
        severity = "info" if meta.next_action_key == "obs_action_none" else "error"
        grouped[domain].append(
            _make_synthetic_error_entry(
                code=code,
                domain=domain,
                source=source,
                user_hint_key=meta.user_hint_key,
                next_action_key=meta.next_action_key,
                action_type=action_type,
                severity=severity,
            )
        )

    grouped["runtime"].append(
        _make_synthetic_error_entry(
            code="UNKNOWN",
            domain="runtime",
            source="ObservabilityErrorCode",
            user_hint_key=catalog.fallback_user_hint_key,
            next_action_key=catalog.fallback_next_action_key,
            action_type="EXPORT_DIAG_BUNDLE",
        )
    )
    grouped["precheck_and_visit"].append(
        _make_synthetic_error_entry(
            code="SAMPLE_PRECHECK_WARN",
            domain="precheck_and_visit",
            source="DeviceConfigIssueCode",
            user_hint_key="",
            next_action_key="",
            action_type="OPEN_DEVELOPER_SETTINGS",
            severity="warn",
        )
    )

    for domain, entries in grouped.items():
        payload = {"schema_version": 1, "domain": domain, "entries": entries}
        with (errors_dir / f"{domain}.json").open("w", encoding="utf-8", newline="\n") as fp:
            json.dump(payload, fp, ensure_ascii=False, indent=2)
            fp.write("\n")


class BuildDocsSsotTests(unittest.TestCase):
    def test_extract_real_kotlin_catalog_counts(self) -> None:
        catalog = ssot.extract_kotlin_observability_catalog(REPO_ROOT)
        self.assertEqual(87, len(catalog.entries))
        self.assertEqual(78, len(catalog.all_user_hint_keys))
        self.assertEqual(29, len(catalog.all_next_action_keys))
        self.assertEqual("obs_err_unknown", catalog.fallback_user_hint_key)
        self.assertEqual("obs_action_export_diagnostics", catalog.fallback_next_action_key)
        self.assertIn("GUARD_TOOL_BROKEN", catalog.entries)
        self.assertIn("STORAGE_DUAL_CORRUPTION", catalog.entries)
        self.assertIn("CONFIG_INVALID_ENUM", catalog.entries)

    def test_escape_android_xml_string_handles_special_chars_and_percent(self) -> None:
        escaped, no_fmt = ssot.escape_android_xml_string("""@Don't "break" <a & b>\nRate 95%""")
        self.assertTrue(no_fmt)
        self.assertTrue(escaped.startswith(r"\@"))
        self.assertIn(r"\'", escaped)
        self.assertIn(r'\"', escaped)
        self.assertIn("&lt;a &amp; b&gt;", escaped)
        self.assertIn(r"\n", escaped)
        # 确保最终生成的 XML 可被标准解析器合法解析
        xml_doc = f'<resources><string name="t" formatted="false">{escaped}</string></resources>'
        root = ET.fromstring(xml_doc)
        self.assertEqual("false", root.find("string").attrib.get("formatted"))

        plain, plain_no_fmt = ssot.escape_android_xml_string("Normal hint without percent")
        self.assertFalse(plain_no_fmt)
        self.assertEqual("Normal hint without percent", plain)

    def test_sandbox_compile_and_zero_drift_check(self) -> None:
        catalog = ssot.extract_kotlin_observability_catalog(REPO_ROOT)
        with tempfile.TemporaryDirectory() as tmp:
            sandbox = Path(tmp) / "repo"
            # 复制最小必需只读输入到沙箱
            for rel in ssot.KOTLIN_CATALOG_FILES:
                dst = sandbox / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            for rel in ("resource/interface.json", "resource/manifest.json"):
                dst = sandbox / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            if (REPO_ROOT / "resource" / "locales").is_dir():
                shutil.copytree(REPO_ROOT / "resource" / "locales", sandbox / "resource" / "locales")
            shutil.copytree(REPO_ROOT / "config" / "interface_src", sandbox / "config" / "interface_src")

            errors_dir = sandbox / "config" / "docs_src" / "errors"
            _populate_synthetic_errors_dir(errors_dir, catalog)

            wb_dir = sandbox / "config" / "docs_src" / "workbenches"
            wb_dir.mkdir(parents=True, exist_ok=True)
            (wb_dir / "workbenches.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "workbenches": [
                            {
                                "id": "aggregator",
                                "docSlug": "manual",
                                "docAnchor": "plaza",
                                "zh": {
                                    "title": "多服广场聚合",
                                    "summary": "查看跨服集市报价与路线。",
                                    "steps": ["打开广场页", "刷新报价"],
                                    "pitfalls": ["无网时仅展示本地缓存"],
                                },
                                "en": {
                                    "title": "Multi-server Plaza Hub",
                                    "summary": "Browse cross-server market quotes and routes.",
                                    "steps": ["Open Plaza tab", "Refresh quotes"],
                                    "pitfalls": ["Offline mode shows cached data only"],
                                },
                            }
                        ],
                    },
                    ensure_ascii=False,
                    indent=2,
                )
                + "\n",
                encoding="utf-8",
            )
            (wb_dir / "help_scenes.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "scenes": [
                            {
                                "id": "quick_start",
                                "docSlug": "setup-backends",
                                "actionType": "OPEN_WIZARD",
                                "zh": {
                                    "title": "90 秒快速上手",
                                    "summary": "三步完成后端配权与首套预设启动。",
                                    "steps": ["选择 Shizuku 或 Root 后端", "套用预设启动"],
                                    "tips": ["按音量减键随时急停"],
                                },
                                "en": {
                                    "title": "90s Quick Start",
                                    "summary": "Pick a backend and run your first preset in 3 steps.",
                                    "steps": ["Choose Shizuku or Root", "Apply a preset and start"],
                                    "tips": ["Press Volume Down for emergency stop"],
                                },
                            }
                        ],
                    },
                    ensure_ascii=False,
                    indent=2,
                )
                + "\n",
                encoding="utf-8",
            )

            rc_gen = ssot.main(["--repo-root", str(sandbox)])
            self.assertEqual(0, rc_gen)

            rc_chk = ssot.main(["--repo-root", str(sandbox), "--check"])
            self.assertEqual(0, rc_chk)

            # 校验 XML 合法且覆盖全部 107 键
            for rel_xml in (
                "app/src/main/res/values/strings_obs_generated.xml",
                "app/src/main/res/values-en/strings_obs_generated.xml",
            ):
                raw = (sandbox / rel_xml).read_bytes()
                self.assertFalse(raw.startswith(b"\xef\xbb\xbf"))
                self.assertNotIn(b"\r\n", raw)
                root = ET.fromstring(raw.decode("utf-8"))
                names = {el.attrib["name"] for el in root.findall("string")}
                self.assertEqual(78 + 29, len(names))
                self.assertTrue(catalog.all_user_hint_keys.issubset(names))
                self.assertTrue(catalog.all_next_action_keys.issubset(names))

            # 校验 ObsErrorStrings.kt 无反射 getIdentifier、无中文字面量污染关键映射
            kt_text = (
                sandbox / "app/src/main/java/com/aliothmoon/maafw/diagnostics/ObsErrorStrings.kt"
            ).read_text(encoding="utf-8")
            self.assertNotIn("getIdentifier", kt_text)
            self.assertIn("enum class DiagnosticAction", kt_text)
            self.assertIn("R.string.obs_err_unknown", kt_text)
            self.assertIn("R.string.obs_err_guard_tool_broken", kt_text)

            # 校验 help_index.json 无 URL、无 pipeline_override、gzip <= 30 KiB
            help_path = sandbox / "resource/resource/data/help_index.json"
            help_raw = help_path.read_text(encoding="utf-8")
            self.assertNotRegex(help_raw, r"https?://")
            self.assertNotIn("pipeline_override", help_raw)
            gz = gzip.compress(help_raw.encode("utf-8"), compresslevel=9, mtime=0)
            self.assertLessEqual(len(gz), ssot.MAX_HELP_INDEX_GZIP_BYTES)

            help_obj = json.loads(help_raw)
            self.assertEqual(1, help_obj["schema_version"])
            self.assertEqual(65, help_obj["counts"]["tasks"])
            self.assertEqual(442, help_obj["counts"]["options"])
            self.assertEqual(8, help_obj["counts"]["groups"])
            self.assertEqual(9, help_obj["counts"]["presets"])
            self.assertEqual(87, help_obj["counts"]["observability_errors"])
            self.assertEqual(1, help_obj["counts"]["workbenches"])
            self.assertEqual(1, help_obj["counts"]["help_scenes"])
            self.assertEqual("aggregator", help_obj["workbenches"][0]["id"])
            self.assertEqual("quick_start", help_obj["help_scenes"][0]["id"])
            self.assertEqual("OPEN_WIZARD", help_obj["help_scenes"][0]["actionType"])

            # 校验 tasks.md 包含 8 分组与公共模板去重统计且无未物化 $key 残留
            tasks_zh = (sandbox / "docs/zh/reference/tasks.md").read_text(encoding="utf-8")
            tasks_en = (sandbox / "docs/en/reference/tasks.md").read_text(encoding="utf-8")
            self.assertIn("PetitFixedFishing", tasks_zh)
            self.assertIn("footprints_suite", tasks_zh)
            self.assertIn("fishing_cast_strategy", tasks_zh)
            self.assertNotIn("$task.", tasks_zh)
            self.assertNotIn("$task.", tasks_en)
            self.assertNotIn("$option.", tasks_en)

            # 校验制造漂移时 --check 返回非 0
            help_path.write_text(help_raw + "\n", encoding="utf-8", newline="\n")
            self.assertEqual(1, ssot.main(["--repo-root", str(sandbox), "--check"]))

    def test_rejects_url_invalid_action_and_missing_key(self) -> None:
        catalog = ssot.extract_kotlin_observability_catalog(REPO_ROOT)
        with tempfile.TemporaryDirectory() as tmp:
            errors_dir = Path(tmp) / "errors"
            _populate_synthetic_errors_dir(errors_dir, catalog)

            # 1) 注入 https:// URL 必须硬拒
            runtime_path = errors_dir / "runtime.json"
            original_runtime = runtime_path.read_text(encoding="utf-8")
            bad_doc = json.loads(original_runtime)
            bad_doc["entries"][0]["zh"]["steps"][0] = "打开 https://petitmeow.cn 查看"
            runtime_path.write_text(json.dumps(bad_doc, ensure_ascii=False), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "URL"):
                ssot.load_and_validate_errors(errors_dir, catalog)

            # 2) 非法 actionType 必须硬拒
            bad_doc = json.loads(original_runtime)
            bad_doc["entries"][0]["actionType"] = "INVENTED_ACTION"
            runtime_path.write_text(json.dumps(bad_doc, ensure_ascii=False), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "actionType"):
                ssot.load_and_validate_errors(errors_dir, catalog)

            # 3) 共享 userHintKey 文本冲突必须硬拒
            sc_path = errors_dir / "storage_and_config.json"
            sc_doc = json.loads(sc_path.read_text(encoding="utf-8"))
            runtime_path.write_text(original_runtime, encoding="utf-8")
            # CONFIG_INVALID_JSON 与 CONFIG_TYPE_MISMATCH 共享 obs_err_config_validation_failed
            for item in sc_doc["entries"]:
                if item["code"] == "CONFIG_INVALID_JSON":
                    item["zh"]["hint"] = "故意冲突的提示文案"
                    break
            sc_path.write_text(json.dumps(sc_doc, ensure_ascii=False), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "冲突"):
                ssot.load_and_validate_errors(errors_dir, catalog)

    def test_workbenches_and_help_scenes_validation_gates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            wb_dir = Path(tmp) / "workbenches"
            wb_dir.mkdir(parents=True, exist_ok=True)

            # 1) URL 注入拦截
            (wb_dir / "workbenches.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "workbenches": [
                            {
                                "id": "home",
                                "docSlug": "manual",
                                "zh": {"title": "首页", "summary": "见 https://petitmeow.cn", "steps": ["步骤"], "pitfalls": []},
                                "en": {"title": "Home", "summary": "Overview", "steps": ["Step"], "pitfalls": []},
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "URL"):
                ssot.load_and_validate_workbenches(wb_dir)

            # 2) 英文残留中文拦截
            (wb_dir / "workbenches.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "workbenches": [
                            {
                                "id": "home",
                                "docSlug": "manual",
                                "zh": {"title": "首页", "summary": "摘要", "steps": ["步骤"], "pitfalls": []},
                                "en": {"title": "Home 首页", "summary": "Overview", "steps": ["Step"], "pitfalls": []},
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "残留中文"):
                ssot.load_and_validate_workbenches(wb_dir)

            # 3) help_scenes 非法 actionType 拦截
            (wb_dir / "workbenches.json").unlink()
            (wb_dir / "help_scenes.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "scenes": [
                            {
                                "id": "quick_start",
                                "docSlug": "setup-backends",
                                "actionType": "FAKE_ACTION",
                                "zh": {"title": "上手", "summary": "摘要", "steps": ["步骤"], "tips": []},
                                "en": {"title": "Start", "summary": "Summary", "steps": ["Step"], "tips": []},
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "actionType"):
                ssot.load_and_validate_workbenches(wb_dir)

    def test_materialize_interface_for_lang_resolves_pi_v2_dollar_keys(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            pi_root = Path(tmp) / "resource"
            locales_dir = pi_root / "locales"
            locales_dir.mkdir(parents=True, exist_ok=True)
            (locales_dir / "zh-cn.json").write_text(
                json.dumps({"task.t1.label": "定点钓鱼", "task.t1.desc": "原地自动钓鱼"}, ensure_ascii=False),
                encoding="utf-8",
            )
            (locales_dir / "en.json").write_text(
                json.dumps({"task.t1.label": "Fixed Fishing", "task.t1.desc": "Stationary auto fishing"}),
                encoding="utf-8",
            )
            iface = {
                "interface_version": 2,
                "languages": {"zh-CN": "./locales/zh-cn.json", "en": "./locales/en.json"},
                "task": [{"name": "T1", "label": "$task.t1.label", "description": "$task.t1.desc"}],
            }
            zh_mat = ssot.materialize_interface_for_lang(pi_root, iface, lang="zh")
            en_mat = ssot.materialize_interface_for_lang(pi_root, iface, lang="en")
            self.assertEqual("定点钓鱼", zh_mat["task"][0]["label"])
            self.assertEqual("Fixed Fishing", en_mat["task"][0]["label"])
            self.assertEqual("Stationary auto fishing", en_mat["task"][0]["description"])

    def test_real_repo_ssot_zero_drift_when_dictionary_present(self) -> None:
        errors_dir = REPO_ROOT / "config" / "docs_src" / "errors"
        if not errors_dir.is_dir() or not any(errors_dir.glob("*.json")):
            self.skipTest("config/docs_src/errors/*.json not yet populated")
        self.assertEqual(0, ssot.main(["--repo-root", str(REPO_ROOT), "--check"]))


if __name__ == "__main__":
    unittest.main()
