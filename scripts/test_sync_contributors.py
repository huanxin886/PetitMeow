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

    def test_fetch_repo_contributors_rejects_untrusted_link_and_redirects(self) -> None:
        untrusted_next_urls = [
            "http://api.github.com/repos/o/r/contributors?page=2",
            "https://evil.example.com/repos/o/r/contributors?page=2",
            "https://api.github.com.evil.example/repos/o/r/contributors?page=2",
            "https://user:pass@api.github.com/repos/o/r/contributors?page=2",
            "https://api.github.com:8443/repos/o/r/contributors?page=2",
            "//evil.example.com/repos/o/r/contributors?page=2",
            r"https://api.github.com\@evil.example.com/repos/o/r/contributors?page=2",
        ]
        for bad_url in untrusted_next_urls:
            calls: list[str] = []

            def fake_http_get(
                url: str, _headers: dict[str, str], _timeout: int, *, _bad: str = bad_url
            ) -> tuple[int, dict[str, str], bytes]:
                calls.append(url)
                body = json.dumps([{"login": "user1", "type": "User", "contributions": 5}]).encode("utf-8")
                return 200, {"link": f'<{_bad}>; rel="next"'}, body

            with self.subTest(bad_url=bad_url):
                with self.assertRaises(ValueError):
                    mod.fetch_repo_contributors("o/r", token="secret-token", http_get=fake_http_get)
                # 必须在发起下一页请求前即被拦截，绝不能向不受信任主机发送 Authorization。
                self.assertEqual(len(calls), 1)

        # 允许同源 https://api.github.com:443/... 与合法重定向，拦截跨主机/降级重定向。
        self.assertEqual(
            mod._validate_github_api_url("https://api.github.com:443/repos/o/r/contributors?page=2"),
            "https://api.github.com:443/repos/o/r/contributors?page=2",
        )
        handler = mod._SafeGitHubRedirectHandler()
        base_req = mod.urllib.request.Request(
            "https://api.github.com/repos/o/r/contributors?per_page=100",
            headers={"Authorization": "Bearer secret-token"},
            method="GET",
        )
        ok_redirect = handler.redirect_request(
            base_req, None, 301, "Moved Permanently", {}, "/repositories/123/contributors?per_page=100"
        )
        self.assertIsNotNone(ok_redirect)
        self.assertEqual(ok_redirect.full_url, "https://api.github.com/repositories/123/contributors?per_page=100")

        for bad_target in (
            "https://evil.example.com/steal",
            "http://api.github.com/repos/o/r/contributors",
            "https://api.github.com.evil.example/repos/o/r/contributors",
        ):
            with self.subTest(bad_redirect=bad_target):
                with self.assertRaises(ValueError):
                    handler.redirect_request(base_req, None, 302, "Found", {}, bad_target)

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

    def test_sync_updates_both_readmes_idempotently_and_preserves_surrounding_text(self) -> None:
        petitmeow_page = [
            {
                "login": "huanxin886",
                "type": "User",
                "contributions": 126,
                "avatar_url": "https://avatars.githubusercontent.com/u/10?v=4",
                "html_url": "https://github.com/huanxin886",
            }
        ]
        upstream_page = [
            {
                "login": "huanxin886",
                "type": "User",
                "contributions": 6,
                "avatar_url": "https://avatars.githubusercontent.com/u/10?v=4",
                "html_url": "https://github.com/huanxin886",
            },
            {
                "login": "architect9331",
                "type": "User",
                "contributions": 353,
                "avatar_url": "https://avatars.githubusercontent.com/u/11?v=4",
                "html_url": "https://github.com/architect9331",
            },
        ]

        def make_http_get(pm_data: list[dict], up_data: list[dict]):
            def _http_get(url: str, _headers: dict[str, str], _timeout: int) -> tuple[int, dict[str, str], bytes]:
                if "owner/petit" in url:
                    return 200, {}, json.dumps(pm_data).encode("utf-8")
                return 200, {}, json.dumps(up_data).encode("utf-8")

            return _http_get

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            zh_readme = root / mod.DEFAULT_README_ZH_REL_PATH
            en_readme = root / mod.DEFAULT_README_EN_REL_PATH
            zh_readme.write_text(
                "# 星布喵\n\n### 贡献者（本项目与上游源版）\n\n"
                "<!-- CONTRIBUTORS:START -->\n旧占位\n<!-- CONTRIBUTORS:END -->\n\n## 尾注\n",
                encoding="utf-8",
                newline="\n",
            )
            en_readme.write_text(
                "# PetitMeow\n\n### Contributors (PetitMeow & Upstream)\n\n"
                "<!-- CONTRIBUTORS:START -->\nold placeholder\n<!-- CONTRIBUTORS:END -->\n\n## Footer\n",
                encoding="utf-8",
                newline="\n",
            )

            mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                require_readmes=True,
                http_get=make_http_get(petitmeow_page, upstream_page),
                generated_at="2026-12-14T10:00:00Z",
            )

            all_files = (
                root / mod.DEFAULT_JSON_REL_PATH,
                root / mod.DEFAULT_MD_REL_PATH,
                zh_readme,
                en_readme,
            )
            snapshot1 = [p.read_bytes() for p in all_files]
            for raw in snapshot1:
                self.assertFalse(raw.startswith(b"\xef\xbb\xbf"))

            zh_text = zh_readme.read_text(encoding="utf-8")
            en_text = en_readme.read_text(encoding="utf-8")
            self.assertTrue(zh_text.startswith("# 星布喵\n\n### 贡献者（本项目与上游源版）\n\n"))
            self.assertTrue(zh_text.endswith("\n\n## 尾注\n"))
            self.assertIn("共 **2** 位贡献者", zh_text)
            self.assertIn("<table>", zh_text)
            self.assertIn("border-radius: 50%;", zh_text)
            self.assertIn("[huanxin886](https://github.com/huanxin886) (`126+6`)", zh_text)
            self.assertIn("[architect9331](https://github.com/architect9331) (`353`)", zh_text)
            self.assertNotIn("旧占位", zh_text)

            self.assertTrue(en_text.startswith("# PetitMeow\n\n### Contributors (PetitMeow & Upstream)\n\n"))
            self.assertTrue(en_text.endswith("\n\n## Footer\n"))
            self.assertIn("**2** contributors total", en_text)
            self.assertIn("<table>", en_text)
            self.assertIn("[huanxin886](https://github.com/huanxin886) (`126+6`)", en_text)
            self.assertIn("[architect9331](https://github.com/architect9331) (`353`)", en_text)
            self.assertNotIn("old placeholder", en_text)

            # 数据不变再次运行，4 份产物必须逐字节 0 diff
            mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                require_readmes=True,
                http_get=make_http_get(petitmeow_page, upstream_page),
            )
            snapshot2 = [p.read_bytes() for p in all_files]
            self.assertEqual(snapshot2, snapshot1)

            # 贡献数变更时，4 份产物同步刷新
            updated_up = [
                upstream_page[0],
                {**upstream_page[1], "contributions": 354},
            ]
            mod.sync_contributors(
                root,
                petitmeow_repo="owner/petit",
                upstream_repo="owner/upstream",
                require_readmes=True,
                http_get=make_http_get(petitmeow_page, updated_up),
            )
            self.assertIn("[architect9331](https://github.com/architect9331) (`354`)", zh_readme.read_text(encoding="utf-8"))
            self.assertIn("[architect9331](https://github.com/architect9331) (`354`)", en_readme.read_text(encoding="utf-8"))

    def test_replace_marked_block_and_require_readmes_fail_fast(self) -> None:
        with self.assertRaises(ValueError):
            mod.replace_marked_block("# no markers", "<!-- CONTRIBUTORS:START -->\n<!-- CONTRIBUTORS:END -->")
        with self.assertRaises(ValueError):
            mod.replace_marked_block(
                "<!-- CONTRIBUTORS:START --><!-- CONTRIBUTORS:START --><!-- CONTRIBUTORS:END -->",
                "<!-- CONTRIBUTORS:START -->\n<!-- CONTRIBUTORS:END -->",
            )
        with self.assertRaises(ValueError):
            mod.replace_marked_block(
                "<!-- CONTRIBUTORS:END -->\n<!-- CONTRIBUTORS:START -->",
                "<!-- CONTRIBUTORS:START -->\n<!-- CONTRIBUTORS:END -->",
            )

        def fake_http_get(_url: str, _headers: dict[str, str], _timeout: int) -> tuple[int, dict[str, str], bytes]:
            return 200, {}, b"[]"

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with self.assertRaises(FileNotFoundError):
                mod.sync_contributors(root, require_readmes=True, http_get=fake_http_get)


if __name__ == "__main__":
    unittest.main()
