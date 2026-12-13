#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/sync_contributors.py 的离线单元测试。"""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sync_contributors as mod


class SyncContributorsTest(unittest.TestCase):
    def test_is_bot_account_filters_bots_and_copilot(self) -> None:
        self.assertTrue(mod.is_bot_account({"login": "dependabot[bot]", "type": "Bot"}))
        self.assertTrue(mod.is_bot_account({"login": "github-actions[bot]", "type": "User"}))
        self.assertTrue(mod.is_bot_account({"login": "Copilot", "type": "User"}))
        self.assertTrue(mod.is_bot_account({"login": "copilot-swe-agent", "type": "Bot"}))
        self.assertTrue(mod.is_bot_account({"login": "some-ci-helper", "type": "Bot"}))
        self.assertTrue(mod.is_bot_account({"login": "   ", "type": "User"}))
        self.assertFalse(mod.is_bot_account({"login": "huanxin886", "type": "User"}))

    def test_normalize_avatar_url_strips_size_and_supports_append(self) -> None:
        self.assertEqual(
            mod.normalize_avatar_url("https://avatars.githubusercontent.com/u/100?v=4&s=64", "dev"),
            "https://avatars.githubusercontent.com/u/100?v=4",
        )
        self.assertEqual(
            mod.normalize_avatar_url("https://avatars.githubusercontent.com/u/100?size=200", "dev"),
            "https://avatars.githubusercontent.com/u/100",
        )
        self.assertEqual(
            mod.normalize_avatar_url(None, "dev"),
            "https://avatars.githubusercontent.com/dev",
        )
        self.assertEqual(
            mod.avatar_url_with_size("https://avatars.githubusercontent.com/u/100?v=4", 128),
            "https://avatars.githubusercontent.com/u/100?v=4&s=128",
        )
        self.assertEqual(
            mod.avatar_url_with_size("https://avatars.githubusercontent.com/u/100", 128),
            "https://avatars.githubusercontent.com/u/100?s=128",
        )

    def test_merge_dedup_and_sorting_order(self) -> None:
        petitmeow = [
            {
                "login": "Alice",
                "type": "User",
                "contributions": 10,
                "avatar_url": "https://avatars.githubusercontent.com/u/1?v=4&s=40",
                "html_url": "https://github.com/Alice",
            },
            {
                "login": "Bob",
                "type": "User",
                "contributions": 10,
                "avatar_url": "https://avatars.githubusercontent.com/u/2?v=4",
                "html_url": "https://github.com/Bob",
            },
            {
                "login": "dependabot[bot]",
                "type": "Bot",
                "contributions": 99,
            },
            {
                "login": "Copilot",
                "type": "User",
                "contributions": 5,
            },
        ]
        upstream = [
            {
                "login": "alice",
                "type": "User",
                "contributions": 2,
                "avatar_url": "https://avatars.githubusercontent.com/u/1?v=4",
                "html_url": "https://github.com/alice",
            },
            {
                "login": "bob",
                "type": "User",
                "contributions": 8,
                "avatar_url": "https://avatars.githubusercontent.com/u/2?v=4",
                "html_url": "https://github.com/bob",
            },
            {
                "login": "charlie",
                "type": "User",
                "contributions": 300,
                "avatar_url": "https://avatars.githubusercontent.com/u/3?v=4",
                "html_url": "https://github.com/charlie",
            },
            {
                "login": "alpha",
                "type": "User",
                "contributions": 50,
                "avatar_url": "https://avatars.githubusercontent.com/u/4?v=4",
                "html_url": "https://github.com/alpha",
            },
            {
                "login": "Zed",
                "type": "User",
                "contributions": 50,
                "avatar_url": "https://avatars.githubusercontent.com/u/5?v=4",
                "html_url": "https://github.com/Zed",
            },
            {
                "login": "github-actions[bot]",
                "type": "Bot",
                "contributions": 40,
            },
        ]

        merged = mod.merge_contributors(petitmeow, upstream)
        self.assertEqual([c["login"] for c in merged], ["Bob", "Alice", "charlie", "alpha", "Zed"])

        bob = merged[0]
        self.assertEqual(bob["petitmeow_commits"], 10)
        self.assertEqual(bob["upstream_commits"], 8)
        self.assertEqual(bob["total_commits"], 18)
        self.assertEqual(bob["sources"], ["petitmeow", "upstream"])

        alice = merged[1]
        self.assertEqual(alice["avatar_url"], "https://avatars.githubusercontent.com/u/1?v=4")
        self.assertEqual(alice["total_commits"], 12)
        self.assertEqual(alice["sources"], ["petitmeow", "upstream"])

        charlie = merged[2]
        self.assertEqual(charlie["petitmeow_commits"], 0)
        self.assertEqual(charlie["upstream_commits"], 300)
        self.assertEqual(charlie["sources"], ["upstream"])

    def test_fetch_repo_contributors_follows_link_pagination(self) -> None:
        calls: list[str] = []

        def fake_http_get(url: str, _headers: dict[str, str], _timeout: int) -> tuple[int, dict[str, str], bytes]:
            calls.append(url)
            if "page=2" not in url:
                body = json.dumps([{"login": "user1", "type": "User", "contributions": 5}]).encode("utf-8")
                headers = {
                    "link": '<https://api.github.com/repos/o/r/contributors?per_page=100&anon=false&page=2>; rel="next"'
                }
                return 200, headers, body
            body = json.dumps([{"login": "user2", "type": "User", "contributions": 3}]).encode("utf-8")
            return 200, {"link": '<https://api.github.com/repos/o/r/contributors?page=1>; rel="prev"'}, body

        items = mod.fetch_repo_contributors("o/r", token="dummy", http_get=fake_http_get)
        self.assertEqual(len(calls), 2)
        self.assertEqual([i["login"] for i in items], ["user1", "user2"])

    def test_sync_idempotency_json_schema_and_markdown_wall(self) -> None:
        # 8 位贡献者确保头像墙拆成 7 + 1 两行（每行 6~8 个头像）
        petitmeow_page = [
            {
                "login": "core_dev",
                "type": "User",
                "contributions": 42,
                "avatar_url": "https://avatars.githubusercontent.com/u/10?v=4",
                "html_url": "https://github.com/core_dev",
            }
        ]
        upstream_page = [
            {
                "login": f"up_dev_{idx}",
                "type": "User",
                "contributions": 20 - idx,
                "avatar_url": f"https://avatars.githubusercontent.com/u/{20 + idx}?v=4",
                "html_url": f"https://github.com/up_dev_{idx}",
            }
            for idx in range(7)
        ]

        def make_http_get(pm_data: list[dict], up_data: list[dict]):
            def _http_get(url: str, _headers: dict[str, str], _timeout: int) -> tuple[int, dict[str, str], bytes]:
                if "owner/petit" in url:
                    return 200, {}, json.dumps(pm_data).encode("utf-8")
                return 200, {}, json.dumps(up_data).encode("utf-8")

            return _http_get

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            payload1 = mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                http_get=make_http_get(petitmeow_page, upstream_page),
                generated_at="2026-12-13T01:00:00Z",
            )
            json_file = root / mod.DEFAULT_JSON_REL_PATH
            md_file = root / mod.DEFAULT_MD_REL_PATH
            self.assertTrue(json_file.is_file())
            self.assertTrue(md_file.is_file())

            raw_json1 = json_file.read_bytes()
            raw_md1 = md_file.read_bytes()
            self.assertFalse(raw_json1.startswith(b"\xef\xbb\xbf"))
            self.assertFalse(raw_md1.startswith(b"\xef\xbb\xbf"))

            parsed = json.loads(raw_json1.decode("utf-8"))
            self.assertEqual(parsed["schema_version"], 1)
            self.assertEqual(parsed["generated_at"], "2026-12-13T01:00:00Z")
            self.assertEqual(parsed["repos"], {"petitmeow": "owner/petit", "upstream": "owner/upstream"})
            self.assertEqual(parsed["stats"], {"total": 8, "petitmeow": 1, "upstream": 7, "both": 0})
            self.assertEqual(len(parsed["contributors"]), 8)

            md_text = raw_md1.decode("utf-8")
            self.assertIn("<table>", md_text)
            self.assertEqual(md_text.count("<tr>"), 2)
            self.assertIn("border-radius: 50%;", md_text)
            self.assertIn("?v=4&amp;s=128", md_text)
            self.assertIn("## 本项目核心与贡献者", md_text)
            self.assertIn("## 上游源版贡献者", md_text)
            self.assertIn("[core_dev](https://github.com/core_dev)", md_text)

            # 第二次传入不指定 generated_at，且数据完全一致：必须保留旧 generated_at 实现 0 diff
            payload2 = mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                http_get=make_http_get(petitmeow_page, upstream_page),
            )
            self.assertEqual(payload2["generated_at"], payload1["generated_at"])
            self.assertEqual(json_file.read_bytes(), raw_json1)
            self.assertEqual(md_file.read_bytes(), raw_md1)

            # 贡献数变更时，重新生成新的时间戳并更新文件
            updated_pm = [
                {
                    "login": "core_dev",
                    "type": "User",
                    "contributions": 43,
                    "avatar_url": "https://avatars.githubusercontent.com/u/10?v=4",
                    "html_url": "https://github.com/core_dev",
                }
            ]
            payload3 = mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                http_get=make_http_get(updated_pm, upstream_page),
            )
            self.assertNotEqual(payload3["generated_at"], "2026-12-13T01:00:00Z")
            self.assertEqual(payload3["contributors"][0]["petitmeow_commits"], 43)


if __name__ == "__main__":
    unittest.main()
