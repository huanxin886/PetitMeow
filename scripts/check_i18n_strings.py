#!/usr/bin/env python3
"""
i18n strings*.xml 与 <plurals> 一致性校验及冗余清理工具。

项目的多语言结构(外壳仅交付简体中文与英文):
  - res/values/strings*.xml      默认资源 = 中文源(source of truth)
  - res/values-en/strings*.xml   英文翻译(与默认资源保持严格 1:1 文件、键与 <plurals> 对齐)
  - res/values-zh/strings.xml    历史遗留的中文冗余副本,应删除
                                 (中文 locale "zh" 会自动 fallback 到默认 values)
  - res/values-zh-rTW/           已下线的僵尸繁体目录,禁止重新引入

本脚本做三件事:
  1) 校验(默认):对比默认 values(中文)与 values-en(英文)下全部 strings*.xml(含 strings.xml、
     strings_album_sync.xml、strings_daily_checklist.xml)及全部 <plurals>,报告
       - 文件集合不一致或存在已下线的 values-zh-rTW 目录
       - key 不一致:英文漏翻 / 英文多余残留(均按错误拦截,保证严格 1:1 对齐)
       - <plurals> key 与 quantity 缺失、占位符(%1$s 等)集合不匹配
       - 英文值里残留中文(疑似漏翻,或运行时会 fallback 成中文)
       - 单文件内及跨文件重复定义的 <string> / <plurals> key
  2) 扫描 main 源码里注释以外的中文字面量:界面文案走字符串资源,日志与异常消息用英文,
     所以日志调用不跳过;确需保留的逐条登记到 scripts/chinese_literal_allowlist.tsv,
     已不在源码里的登记条目同样报错
  3) 清理(--clean):在确认零丢失后删除冗余的 values-zh。

用法:
  python scripts/check_i18n_strings.py            # 仅校验,有错误时以非零码退出(可作 CI gate)
  python scripts/check_i18n_strings.py --clean    # 先删除冗余 values-zh,再校验
  python scripts/check_i18n_strings.py --no-fail  # 校验但始终以 0 退出(只看报告)
"""

from __future__ import annotations

import argparse
import re
import sys
import xml.etree.ElementTree as ET
from collections import Counter
from pathlib import Path

# ---------- 路径 ----------
PROJECT_ROOT = Path(__file__).resolve().parent.parent
RES_DIR = PROJECT_ROOT / "app" / "src" / "main" / "res"
VALUES_DIR = RES_DIR / "values"
VALUES_EN_DIR = RES_DIR / "values-en"
VALUES_ZH_TW_DIR = RES_DIR / "values-zh-rTW"          # 已下线僵尸目录，禁止回归
VALUES_DEFAULT = VALUES_DIR / "strings.xml"           # 中文源主文件
VALUES_EN = VALUES_EN_DIR / "strings.xml"             # 英文翻译主文件
VALUES_ZH = RES_DIR / "values-zh" / "strings.xml"     # 冗余中文副本
REQUIRED_STRING_FILES = (
    "strings.xml",
    "strings_album_sync.xml",
    "strings_daily_checklist.xml",
    "strings_obs_generated.xml",
)
SOURCE_ROOT = PROJECT_ROOT / "app" / "src" / "main" / "java"
ALLOWLIST = PROJECT_ROOT / "scripts" / "chinese_literal_allowlist.tsv"
SOURCE_EXTENSIONS = {".kt", ".java"}
# 纯游戏内 OCR 鱼种/词典静态数据表（非界面文案，不纳入 UI 中文字面量扫描）
DATA_CATALOG_FILES = {
    "com/aliothmoon/maafw/aggregator/AggregatorDataCatalog.kt",
    "com/aliothmoon/maafw/bazaar/MarketImageParse.kt",
    "com/aliothmoon/maafw/blueprint/BlueprintMaterialCatalog.kt",
    "com/aliothmoon/maafw/crafting/CraftMaterialCatalog.kt",
    "com/aliothmoon/maafw/creature/CreatureDisplayFormatter.kt",
    "com/aliothmoon/maafw/crop/CropCatalog.kt",
    "com/aliothmoon/maafw/flower/FlowerCatalog.kt",
    "com/aliothmoon/maafw/flower/FlowerModels.kt",
    "com/aliothmoon/maafw/living/DreamcrownGuide.kt",
    "com/aliothmoon/maafw/living/LivingCatalog.kt",
    "com/aliothmoon/maafw/living/StarseaCatalog.kt",
    "com/aliothmoon/maafw/neighbor/NeighborGiftCatalog.kt",
    "com/aliothmoon/maafw/neighbor/NeighborGiftPlanEngine.kt",
    "com/aliothmoon/maafw/stats/FishRarityCatalog.kt",
    "com/aliothmoon/maafw/stats/HarvestCatalog.kt",
    "com/aliothmoon/maafw/stats/NeighborHandbookStore.kt",
    "com/aliothmoon/maafw/stats/ZhTextNormalizer.kt",
    "com/aliothmoon/maafw/ui/options/ShopBuyCatalog.kt",
}
# 汉字之外带上中文标点与全角符号：单独一个「、」也会进界面
HAN_RE = re.compile(r"[\u3000-\u303f\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\uff00-\uffef]")

# Android 带序号占位符:%1$s、%2$d、%1$04d、%1$dx%2$d 等
PLACEHOLDER_RE = re.compile(r"%\d+\$[-#+ 0-9.]*[a-zA-Z]")
# CJK 统一表意文字 + 常见中日韩标点/全角符号(用于检测英文里残留的中文)
CJK_RE = re.compile(r"[㐀-䶿一-鿿　-〿！-｠]")
# 英文文案里合法含中文的 key:语言自名、专有名词等,不计入“疑似漏翻”
# 引自 MaaMeow 的同名脚本;白名单按本项目实际增补(如语言选择项用语言自身名字显示)
CJK_ALLOWED: set[str] = set()


def parse_strings(path: Path) -> tuple[dict[str, str], list[str]]:
    """解析 XML 中的 <string>,返回 ({name: text}, [重复定义的 name])。"""
    root = ET.parse(path).getroot()
    names: list[str] = []
    values: dict[str, str] = {}
    for el in root.findall("string"):
        name = el.get("name")
        if not name:
            continue
        names.append(name)
        # itertext() 兼容内嵌标签;text 为 None 时归一成空串
        values[name] = "".join(el.itertext())
    dups = sorted(n for n, c in Counter(names).items() if c > 1)
    return values, dups


def parse_plurals(path: Path) -> tuple[dict[str, dict[str, str]], list[str], list[str]]:
    """解析 XML 中的 <plurals>,返回 ({name: {quantity: text}}, [重复 name], [重复 quantity 描述])。"""
    root = ET.parse(path).getroot()
    names: list[str] = []
    plurals: dict[str, dict[str, str]] = {}
    dup_quantities: list[str] = []
    for el in root.findall("plurals"):
        name = el.get("name")
        if not name:
            continue
        names.append(name)
        qty_seen: list[str] = []
        items: dict[str, str] = {}
        for item in el.findall("item"):
            qty = item.get("quantity")
            if not qty:
                continue
            qty_seen.append(qty)
            items[qty] = "".join(item.itertext())
        for qty, cnt in Counter(qty_seen).items():
            if cnt > 1:
                dup_quantities.append(f"{name}[{qty}]")
        plurals[name] = items
    dup_names = sorted(n for n, c in Counter(names).items() if c > 1)
    return plurals, dup_names, sorted(dup_quantities)


def discover_string_files(directory: Path) -> list[str]:
    """发现目录下全部 strings*.xml 资源文件名（按字典序）。"""
    if not directory.is_dir():
        return []
    return sorted(p.name for p in directory.glob("strings*.xml") if p.is_file())


def placeholders(text: str) -> Counter:
    """提取一段文案里的带序号占位符,返回可比较的多重集合。"""
    return Counter(PLACEHOLDER_RE.findall(text))


def clean_redundant_zh() -> bool:
    """删除冗余的 values-zh。删除前确认其所有 key 都在默认 values 中(零丢失)。

    返回 True 表示已删除或本就不存在;False 表示因可能丢失内容而跳过。
    """
    if not VALUES_ZH.exists():
        print("  values-zh 不存在,无需清理。")
        return True

    default_vals, _ = parse_strings(VALUES_DEFAULT)
    zh_vals, _ = parse_strings(VALUES_ZH)

    lost = sorted(k for k in zh_vals if k not in default_vals)
    if lost:
        print("  [跳过删除] values-zh 含默认 values 缺失的 key,删除会丢内容:")
        for k in lost:
            print(f"    - {k}")
        print("  请先把这些 key 同步进 res/values/strings.xml 再清理。")
        return False

    # 同 key 但中文文案不同的,提示但不阻止(默认 values 视为权威来源)
    diff_text = sorted(
        k for k, v in zh_vals.items()
        if k in default_vals and default_vals[k] != v
    )

    VALUES_ZH.unlink()
    print(f"  已删除 {VALUES_ZH.relative_to(PROJECT_ROOT).as_posix()}")

    # 目录若已空,一并移除,使 values-zh 彻底消失
    parent = VALUES_ZH.parent
    if not any(parent.iterdir()):
        parent.rmdir()
        print(f"  已删除空目录 {parent.relative_to(PROJECT_ROOT).as_posix()}/")

    if diff_text:
        print(
            f"  注:有 {len(diff_text)} 条文案与默认 values 不同,已统一以默认 values 为准"
            f"(例:{diff_text[0]})。"
        )
    return True


def check() -> int:
    """校验默认 values(中文)与 values-en(英文)全部 strings*.xml 及 <plurals>,打印报告,返回错误条数。"""
    errors = 0
    warns = 0

    # 0) 防止已下线的 values-zh-rTW 僵尸目录回流
    if VALUES_ZH_TW_DIR.exists():
        errors += 1
        print(f"[错误] 检测到已下线目录 {VALUES_ZH_TW_DIR.relative_to(PROJECT_ROOT).as_posix()}/，外壳仅维护 values/ 与 values-en/。")

    zh_files = set(discover_string_files(VALUES_DIR))
    en_files = set(discover_string_files(VALUES_EN_DIR))

    for req_file in REQUIRED_STRING_FILES:
        if req_file not in zh_files:
            errors += 1
            print(f"[错误] values/{req_file} 缺失。")
        if req_file not in en_files:
            errors += 1
            print(f"[错误] values-en/{req_file} 缺失。")

    missing_en_files = sorted(zh_files - en_files)
    extra_en_files = sorted(en_files - zh_files)
    if missing_en_files:
        errors += len(missing_en_files)
        print(f"[错误] values-en 缺失对应的 strings*.xml 文件共 {len(missing_en_files)} 个: {missing_en_files}")
    if extra_en_files:
        errors += len(extra_en_files)
        print(f"[错误] values-en 多余的 strings*.xml 文件共 {len(extra_en_files)} 个: {extra_en_files}")

    total_zh_strings = 0
    total_en_strings = 0
    total_zh_plurals = 0
    total_en_plurals = 0
    zh_string_owners: dict[str, str] = {}
    en_string_owners: dict[str, str] = {}
    zh_plural_owners: dict[str, str] = {}
    en_plural_owners: dict[str, str] = {}

    common_files = sorted(zh_files & en_files)
    for fname in common_files:
        zh_path = VALUES_DIR / fname
        en_path = VALUES_EN_DIR / fname
        zh, zh_dups = parse_strings(zh_path)
        en, en_dups = parse_strings(en_path)
        zh_plurals, zh_p_dups, zh_q_dups = parse_plurals(zh_path)
        en_plurals, en_p_dups, en_q_dups = parse_plurals(en_path)

        total_zh_strings += len(zh)
        total_en_strings += len(en)
        total_zh_plurals += len(zh_plurals)
        total_en_plurals += len(en_plurals)

        # 1) 单文件内重复 key / 跨文件重复 key
        for label, dups in ((f"values/{fname}", zh_dups), (f"values-en/{fname}", en_dups)):
            if dups:
                errors += len(dups)
                print(f"[错误] {label} 重复定义 {len(dups)} 个 <string> key:")
                for k in dups:
                    print(f"    - {k}")
        for label, dups in ((f"values/{fname}", zh_p_dups), (f"values-en/{fname}", en_p_dups)):
            if dups:
                errors += len(dups)
                print(f"[错误] {label} 重复定义 {len(dups)} 个 <plurals> key:")
                for k in dups:
                    print(f"    - {k}")
        for label, dups in ((f"values/{fname}", zh_q_dups), (f"values-en/{fname}", en_q_dups)):
            if dups:
                errors += len(dups)
                print(f"[错误] {label} <plurals> 内重复定义 quantity 共 {len(dups)} 处:")
                for k in dups:
                    print(f"    - {k}")

        for k in sorted(zh):
            if k in zh_string_owners:
                errors += 1
                print(f"[错误] values 跨文件重复定义 <string> key: {k} ({zh_string_owners[k]} 与 {fname})")
            else:
                zh_string_owners[k] = fname
        for k in sorted(en):
            if k in en_string_owners:
                errors += 1
                print(f"[错误] values-en 跨文件重复定义 <string> key: {k} ({en_string_owners[k]} 与 {fname})")
            else:
                en_string_owners[k] = fname
        for k in sorted(zh_plurals):
            if k in zh_plural_owners:
                errors += 1
                print(f"[错误] values 跨文件重复定义 <plurals> key: {k} ({zh_plural_owners[k]} 与 {fname})")
            else:
                zh_plural_owners[k] = fname
        for k in sorted(en_plurals):
            if k in en_plural_owners:
                errors += 1
                print(f"[错误] values-en 跨文件重复定义 <plurals> key: {k} ({en_plural_owners[k]} 与 {fname})")
            else:
                en_plural_owners[k] = fname

        # 2) <string> 严格 1:1 key 对齐（漏翻与多余残留均为错误）
        missing_in_en = sorted(set(zh) - set(en))
        extra_in_en = sorted(set(en) - set(zh))
        if missing_in_en:
            errors += len(missing_in_en)
            print(f"[错误] {fname} 英文漏翻(values-en 缺失,运行时会 fallback 成中文)共 {len(missing_in_en)} 条:")
            for k in missing_in_en:
                print(f"    - {k}")
        if extra_in_en:
            errors += len(extra_in_en)
            print(f"[错误] {fname} 英文多余残留(values-en 未与 values 1:1 对齐)共 {len(extra_in_en)} 条:")
            for k in extra_in_en:
                print(f"    - {k}")

        # 3) <string> 占位符不匹配 / 英文里残留中文
        ph_mismatch: list[str] = []
        cjk_in_en: list[str] = []
        for k in sorted(set(zh) & set(en)):
            if placeholders(zh[k]) != placeholders(en[k]):
                ph_mismatch.append(k)
            if k not in CJK_ALLOWED and CJK_RE.search(en[k]):
                cjk_in_en.append(k)

        if ph_mismatch:
            errors += len(ph_mismatch)
            print(f"[错误] {fname} 占位符不匹配(中英文 %n$X 不一致,格式化可能崩溃)共 {len(ph_mismatch)} 条:")
            for k in ph_mismatch:
                print(f"    - {k}")
                print(f"        zh: {zh[k]}")
                print(f"        en: {en[k]}")
        if cjk_in_en:
            warns += len(cjk_in_en)
            print(f"[警告] {fname} 英文值里含中文(疑似漏翻)共 {len(cjk_in_en)} 条:")
            for k in cjk_in_en:
                print(f"    - {k}: {en[k]}")

        # 4) <plurals> 严格 1:1 key 对齐、quantity 完整性与占位符一致
        missing_plurals = sorted(set(zh_plurals) - set(en_plurals))
        extra_plurals = sorted(set(en_plurals) - set(zh_plurals))
        if missing_plurals:
            errors += len(missing_plurals)
            print(f"[错误] {fname} <plurals> 英文漏翻共 {len(missing_plurals)} 条:")
            for k in missing_plurals:
                print(f"    - {k}")
        if extra_plurals:
            errors += len(extra_plurals)
            print(f"[错误] {fname} <plurals> 英文多余残留共 {len(extra_plurals)} 条:")
            for k in extra_plurals:
                print(f"    - {k}")

        plural_ph_mismatch: list[tuple[str, str, str, str]] = []
        plural_cjk_in_en: list[tuple[str, str, str]] = []
        for k in sorted(set(zh_plurals) & set(en_plurals)):
            zh_items = zh_plurals[k]
            en_items = en_plurals[k]
            if "other" not in zh_items:
                errors += 1
                print(f"[错误] values/{fname} <plurals name=\"{k}\"> 缺少 quantity=\"other\"")
                continue
            if "other" not in en_items:
                errors += 1
                print(f"[错误] values-en/{fname} <plurals name=\"{k}\"> 缺少 quantity=\"other\"")
            zh_other_ph = placeholders(zh_items["other"])
            for qty, en_text in sorted(en_items.items()):
                if placeholders(en_text) != zh_other_ph:
                    plural_ph_mismatch.append((k, qty, zh_items["other"], en_text))
                if k not in CJK_ALLOWED and CJK_RE.search(en_text):
                    plural_cjk_in_en.append((k, qty, en_text))

        if plural_ph_mismatch:
            errors += len(plural_ph_mismatch)
            print(f"[错误] {fname} <plurals> 占位符不匹配共 {len(plural_ph_mismatch)} 条:")
            for k, qty, zh_t, en_t in plural_ph_mismatch:
                print(f"    - {k}[{qty}]")
                print(f"        zh[other]: {zh_t}")
                print(f"        en[{qty}]: {en_t}")
        if plural_cjk_in_en:
            warns += len(plural_cjk_in_en)
            print(f"[警告] {fname} <plurals> 英文值里含中文共 {len(plural_cjk_in_en)} 条:")
            for k, qty, en_t in plural_cjk_in_en:
                print(f"    - {k}[{qty}]: {en_t}")

    # 5) 校验 Kotlin ObservabilityErrorCode 全量 obs_* userHintKey / nextActionKey 在双语生成 XML 中 100% 存在
    obs_xml_zh = VALUES_DIR / "strings_obs_generated.xml"
    obs_xml_en = VALUES_EN_DIR / "strings_obs_generated.xml"
    if obs_xml_zh.is_file() and obs_xml_en.is_file():
        errors += check_obs_error_string_keys(obs_xml_zh, obs_xml_en)

    print()
    print(
        f"校验完成:覆盖 {len(common_files)} 个资源文件({', '.join(common_files)}), "
        f"<string> 中文 {total_zh_strings} / 英文 {total_en_strings}, "
        f"<plurals> 中文 {total_zh_plurals} / 英文 {total_en_plurals}; "
        f"错误 {errors},警告 {warns}。"
    )
    return errors


def check_obs_error_string_keys(zh_obs_xml: Path, en_obs_xml: Path) -> int:
    """校验 ObservabilityErrorCode 声明的全部 userHintKey 与 nextActionKey 在双语 strings_obs_generated.xml 中齐全。"""
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    import build_docs_ssot

    catalog = build_docs_ssot.extract_kotlin_observability_catalog(PROJECT_ROOT)
    required_keys = catalog.all_user_hint_keys | catalog.all_next_action_keys
    zh_vals, _ = parse_strings(zh_obs_xml)
    en_vals, _ = parse_strings(en_obs_xml)

    errs = 0
    missing_zh = sorted(required_keys - set(zh_vals))
    missing_en = sorted(required_keys - set(en_vals))
    if missing_zh:
        errs += len(missing_zh)
        print(f"[错误] values/strings_obs_generated.xml 缺失 {len(missing_zh)} 个 obs_* 键: {missing_zh[:10]}")
    if missing_en:
        errs += len(missing_en)
        print(f"[错误] values-en/strings_obs_generated.xml 缺失 {len(missing_en)} 个 obs_* 键: {missing_en[:10]}")

    obs_kt = PROJECT_ROOT / "app" / "src" / "main" / "java" / "com" / "aliothmoon" / "maafw" / "diagnostics" / "ObsErrorStrings.kt"
    if not obs_kt.is_file():
        errs += 1
        print("[错误] 缺少强类型映射文件 app/src/main/java/com/aliothmoon/maafw/diagnostics/ObsErrorStrings.kt")
    else:
        kt_src = obs_kt.read_text(encoding="utf-8")
        missing_kt_refs = sorted(k for k in required_keys if f"R.string.{k}" not in kt_src)
        if missing_kt_refs:
            errs += len(missing_kt_refs)
            print(f"[错误] ObsErrorStrings.kt 缺少 {len(missing_kt_refs)} 个 R.string.obs_* 静态引用: {missing_kt_refs[:10]}")
    return errs


def _string_end(src: str, start: int) -> int:
    j = start
    n = len(src)
    while j < n:
        c = src[j]
        if c == "\\":
            j += 2
        elif src.startswith("${", j):
            j = _template_end(src, j + 2)
        elif c == '"' or c == "\n":
            return j
        else:
            j += 1
    return n


def _template_end(src: str, start: int) -> int:
    depth = 1
    j = start
    n = len(src)
    while j < n and depth > 0:
        c = src[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        elif c == '"':
            j = _string_end(src, j + 1)
        j += 1
    return j


def _char_end(src: str, i: int) -> int:
    start = i + 3 if src[i + 1:i + 2] == "\\" else i + 2
    close = src.find("'", start)
    return close + 1 if start <= close <= i + 8 else i + 1


def han_literals(src: str) -> list[str]:
    """注释以外、含中文的字符串字面量(引号内的源码原文);模板里嵌套的字符串算在外层那条里"""
    out: list[str] = []
    i = 0
    n = len(src)
    while i < n:
        if src.startswith("//", i):
            end = src.find("\n", i)
            i = n if end < 0 else end
        elif src.startswith("/*", i):
            end = src.find("*/", i + 2)
            i = n if end < 0 else end + 2
        elif src.startswith('"""', i):
            close = src.find('"""', i + 3)
            close = n if close < 0 else close
            end = min(close + 3, n)
            while end < n and src[end] == '"':
                end += 1
            literal = src[i + 3:max(i + 3, end - 3)]
            if HAN_RE.search(literal):
                out.append(literal)
            i = end
        elif src[i] == '"':
            close = _string_end(src, i + 1)
            literal = src[i + 1:close]
            if HAN_RE.search(literal):
                out.append(literal)
            i = close + 1
        elif src[i] == "'":
            i = _char_end(src, i)
        else:
            i += 1
    return out


def load_allowlist() -> set[tuple[str, str]]:
    entries: set[tuple[str, str]] = set()
    if not ALLOWLIST.exists():
        return entries
    for line in ALLOWLIST.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        path, sep, literal = line.partition("\t")
        if not sep:
            raise SystemExit(f"{ALLOWLIST.name} 格式应为 <路径>\\t<字面量>: {line}")
        entries.add((path, literal))
    return entries


def check_source_literals() -> int:
    """扫描 main 源码的中文字面量,返回未登记 + 登记已失效的条数"""
    found: set[tuple[str, str]] = set()
    for file in sorted(SOURCE_ROOT.rglob("*")):
        if file.suffix not in SOURCE_EXTENSIONS or not file.is_file():
            continue
        path = file.relative_to(SOURCE_ROOT).as_posix()
        if path in DATA_CATALOG_FILES:
            continue
        for literal in han_literals(file.read_text(encoding="utf-8")):
            found.add((path, literal))
    allowed = load_allowlist()
    unexpected = sorted(found - allowed)
    stale = sorted(allowed - found)
    if unexpected:
        print(f"[错误] 源码里未登记的中文字面量共 {len(unexpected)} 条"
              f"(界面文案改用字符串资源,日志与异常消息改英文,确需保留的登记到 {ALLOWLIST.name}):")
        for path, literal in unexpected:
            print(f"    {path}\t{literal}")
    if stale:
        print(f"[错误] {ALLOWLIST.name} 里这些条目已不在源码里,请删除:")
        for path, literal in stale:
            print(f"    {path}\t{literal}")
    print(f"源码扫描完成:中文字面量 {len(found)} 条,已登记 {len(found & allowed)} 条。")
    return len(unexpected) + len(stale)


def main() -> int:
    parser = argparse.ArgumentParser(description="i18n strings.xml 校验与冗余清理")
    parser.add_argument("--clean", action="store_true",
                        help="删除冗余的 values-zh(删除前确认零丢失)")
    parser.add_argument("--no-fail", action="store_true",
                        help="即使有错误也以 0 退出(仅查看报告)")
    args = parser.parse_args()

    if args.clean:
        print("== 清理冗余 values-zh ==")
        clean_redundant_zh()
        print()

    print("== 校验 values(中文) vs values-en(英文) ==")
    errors = check()
    print()
    print("== 扫描 main 源码的中文字面量 ==")
    errors += check_source_literals()

    return 1 if (errors and not args.no_fail) else 0


if __name__ == "__main__":
    sys.exit(main())
