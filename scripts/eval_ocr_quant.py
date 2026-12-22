#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PP-OCRv6 离线量化试验、资产一致性核验与 CER/延迟基准评估工具。

顶层仅导入标准库与 ``_common``，确保 ``--dry-run`` 与 ``--eval-labels`` 零 ML 依赖运行；
仅在 ``--quantize`` / ``--benchmark`` 时按需延迟导入 ``onnx`` / ``onnxruntime`` / ``numpy``。
"""
from __future__ import annotations

import argparse, importlib.util, json, math, os, statistics, sys, tempfile
from collections import Counter
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from _common import atomic_write_text_lf, measure_zip_deflate_size, sha256_file  # noqa: E402

PROTECTED_RESOURCE_ROOT = REPO_ROOT / "resource" / "resource"
DEFAULT_OCR_DIR = PROTECTED_RESOURCE_ROOT / "model" / "ocr"
DEFAULT_MANIFEST_PATH = REPO_ROOT / "resource" / "manifest.json"
OCR_REQUIRED_FILES: Tuple[str, ...] = ("det.onnx", "rec.onnx", "keys.txt")
OCR_MODEL_FILENAMES: Tuple[str, ...] = ("det.onnx", "rec.onnx")
FASTDEPLOY_FILENAME_CONSTRAINT = "MaaFramework 原生 libfastdeploy_ppocr.so 按固定文件名加载 resource/model/ocr/{det.onnx,rec.onnx,keys.txt}；现役资产为 FP16-B（存储期 FP16、加载期常量折叠回 FP32），严禁原地覆盖实验性 INT8 产物。"


class MissingDependencyError(RuntimeError):
    """缺少离线量化/推理所需的第三方 ML 依赖。"""
    def __init__(self, missing_packages: Sequence[str]) -> None:
        self.missing_packages = tuple(missing_packages)
        super().__init__(
            f"缺少离线 OCR 量化/推理所需依赖: {', '.join(self.missing_packages)}。"
            f"请在独立 Python 环境中安装后重试: pip install {' '.join(self.missing_packages)}"
        )


def check_ocr_quant_dependencies(*, require_onnx: bool = True) -> Dict[str, bool]:
    """探测离线量化与基准所需的可选依赖（不提前触发真实 import）。"""
    pkgs = ("onnx", "onnxruntime", "numpy") if require_onnx else ("onnxruntime", "numpy")
    return {pkg: importlib.util.find_spec(pkg) is not None for pkg in pkgs}


def _is_same_or_inside(candidate: Path, root: Path) -> bool:
    """判断 candidate 是否与 root 相同或位于其子目录内（跨平台大小写无关，兼容跨盘符）。"""
    c_norm = os.path.normcase(str(candidate)).lower()
    r_norm = os.path.normcase(str(root)).lower()
    if c_norm == r_norm:
        return True
    try:
        if os.path.commonpath([c_norm, r_norm]) == r_norm:
            return True
    except ValueError:
        pass
    if candidate.exists() and root.exists():
        try:
            return os.path.samefile(candidate, root)
        except OSError:
            return False
    return False


def guard_output_dir(out_dir: Path, ocr_dir: Path = DEFAULT_OCR_DIR) -> Path:
    """强守门：拦截现役 OCR 目录、自定义 ocr_dir、打包资产树及其祖先目录。"""
    resolved_out = out_dir.expanduser().resolve(strict=False)
    resolved_ocr = ocr_dir.expanduser().resolve(strict=False)
    resolved_default_ocr = DEFAULT_OCR_DIR.expanduser().resolve(strict=False)
    resolved_res_root = PROTECTED_RESOURCE_ROOT.expanduser().resolve(strict=False)

    # 1) 始终封堵落入当前 ocr_dir、仓库现役 DEFAULT_OCR_DIR 或 resource/resource/ 资产树（含子目录）
    for protected_root in (resolved_ocr, resolved_default_ocr, resolved_res_root):
        if _is_same_or_inside(resolved_out, protected_root):
            raise ValueError(
                f"安全守门拦截：严禁输出路径落入受保护 OCR/资产目录或其子目录 "
                f"(out_dir={resolved_out}, protected={protected_root})。请改为独立输出目录（如 build/ocr_quant_exp）。"
            )
    # 2) 禁止指向 ocr_dir 或现役 DEFAULT_OCR_DIR 的祖先目录，避免实验产物污染资源包资产树
    for ocr_target in (resolved_ocr, resolved_default_ocr):
        if _is_same_or_inside(ocr_target, resolved_out):
            raise ValueError(
                f"安全守门拦截：严禁输出路径指向 OCR 模型目录的祖先目录 "
                f"(out_dir={resolved_out}, ocr_dir={ocr_target})。请改为独立输出目录（如 build/ocr_quant_exp）。"
            )
    return resolved_out


def inspect_active_ocr_assets(
    ocr_dir: Path = DEFAULT_OCR_DIR, manifest_path: Path = DEFAULT_MANIFEST_PATH
) -> Dict[str, Any]:
    """校验现役 OCR 文件的磁盘体积/SHA-256 与 resource/manifest.json 一致性。"""
    if not manifest_path.is_file():
        raise FileNotFoundError(f"manifest.json 不存在: {manifest_path}")
    doc = json.loads(manifest_path.read_text(encoding="utf-8"))
    m_map = {str(e.get("path", "")): e for e in doc.get("models", []) if isinstance(e, dict)}
    assets, all_matched, total_raw, total_zip = [], True, 0, 0
    for name in OCR_REQUIRED_FILES:
        fp, m_key = ocr_dir / name, f"resource/model/ocr/{name}"
        me = m_map.get(m_key)
        m_size = int(me["size"]) if me and "size" in me else None
        m_sha = str(me.get("sha256", "")).lower() if me else None
        reasons: List[str] = ["missing_in_manifest"] if me is None else []
        raw_b, zip_b, sha = (measure_zip_deflate_size(fp) + (sha256_file(fp),)) if fp.is_file() else (0, 0, None)
        if sha is None:
            reasons.append("missing_on_disk")
        else:
            total_raw, total_zip = total_raw + raw_b, total_zip + zip_b
            if me is not None and m_size != raw_b:
                reasons.append(f"size_mismatch(disk={raw_b},manifest={m_size})")
            if me is not None and m_sha != sha:
                reasons.append("sha256_mismatch")
        matched = not reasons
        all_matched = all_matched and matched
        assets.append({
            "name": name, "manifest_path": m_key, "exists": sha is not None, "raw_bytes": raw_b, "zip_bytes": zip_b,
            "sha256": sha, "manifest_size": m_size, "manifest_sha256": m_sha, "matches_manifest": matched, "mismatch_reasons": reasons,
        })
    return {
        "ocr_dir": str(ocr_dir), "manifest_path": str(manifest_path), "manifest_version": str(doc.get("version", "")),
        "all_matched": all_matched, "total_raw_bytes": total_raw, "total_zip_bytes": total_zip,
        "fastdeploy_constraint": FASTDEPLOY_FILENAME_CONSTRAINT,
        "dependencies": check_ocr_quant_dependencies(require_onnx=True), "assets": assets,
    }


def levenshtein_distance(ref: str, hyp: str) -> int:
    """标准 Unicode 字符级 Levenshtein 编辑距离（O(min(m, n)) 滚动空间）。"""
    if ref == hyp:
        return 0
    if len(ref) < len(hyp):
        ref, hyp = hyp, ref
    if not hyp:
        return len(ref)
    prev = list(range(len(hyp) + 1))
    for i, rc in enumerate(ref, start=1):
        curr = [i] + [0] * len(hyp)
        for j, hc in enumerate(hyp, start=1):
            curr[j] = min(prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + (0 if rc == hc else 1))
        prev = curr
    return prev[-1]


def compute_cer(expected: str, predicted: str) -> float:
    """计算单条样本字符错误率（CER）；空真值遇空预测为 0.0，遇非空预测记 1.0。"""
    return (0.0 if not predicted else 1.0) if not expected else levenshtein_distance(expected, predicted) / float(len(expected))


def compute_percentile(values: Sequence[float], pct: float) -> Optional[float]:
    """线性插值百分位数（p50 等价于标准中位数，空序列返回 None）。"""
    if not values:
        return None
    if not (0.0 <= pct <= 100.0):
        raise ValueError(f"percentile 必须在 [0, 100] 区间内，收到 {pct}")
    ordered = sorted(float(v) for v in values)
    pos = (len(ordered) - 1) * (pct / 100.0)
    lo, hi = int(math.floor(pos)), int(math.ceil(pos))
    return ordered[lo] if lo == hi else ordered[lo] + (ordered[hi] - ordered[lo]) * (pos - lo)


def load_eval_jsonl(path: Path, predictions_path: Optional[Path] = None) -> List[Dict[str, Any]]:
    """读取 JSONL 标注集，可选按 image 键关联独立预测文件。"""
    def _parse(p: Path, req: str, tag: str) -> List[Dict[str, Any]]:
        if not p.is_file():
            raise FileNotFoundError(f"{tag}文件不存在: {p}")
        out: List[Dict[str, Any]] = []
        for idx, raw in enumerate(p.read_text(encoding="utf-8").splitlines(), start=1):
            if not raw.strip():
                continue
            obj = json.loads(raw)
            if not isinstance(obj, dict) or req not in obj:
                raise ValueError(f"{tag}文件第 {idx} 行缺少有效 JSON 对象或 {req} 字段")
            out.append(obj)
        return out

    pred_map = {str(it["image"]): it for it in _parse(predictions_path, "image", "预测")} if predictions_path else {}
    return [
        {**item, **{k: pred[k] for k in ("predicted", "latency_ms") if k not in item and k in pred}}
        if (pred := pred_map.get(str(item.get("image", "")))) else dict(item)
        for item in _parse(path, "expected", "标注")
    ]


def summarize_eval_records(records: Sequence[Mapping[str, Any]]) -> Dict[str, Any]:
    """汇总 CER、完全匹配率及延迟分位数（p50/p95）。"""
    evaluated = unpredicted = exact_matches = total_edits = total_ref_chars = 0
    sample_cers, latencies = [], []
    for rec in records:
        if rec.get("expected") is None:
            raise ValueError("评估记录缺少 expected 字段")
        expected = str(rec["expected"])
        if rec.get("latency_ms") is not None:
            lat_f = float(rec["latency_ms"])
            if lat_f < 0.0 or not math.isfinite(lat_f):
                raise ValueError(f"非法 latency_ms 值: {rec['latency_ms']}")
            latencies.append(lat_f)
        if rec.get("predicted") is None:
            unpredicted += 1
            continue
        predicted = str(rec["predicted"])
        evaluated += 1
        edits = levenshtein_distance(expected, predicted)
        exact_matches += int(edits == 0)
        total_edits, total_ref_chars = total_edits + edits, total_ref_chars + len(expected)
        sample_cers.append(compute_cer(expected, predicted))

    def _round_opt(val: Optional[float], digits: int) -> Optional[float]:
        return round(val, digits) if val is not None else None

    micro = ((0.0 if total_edits == 0 else 1.0) if total_ref_chars == 0 else total_edits / float(total_ref_chars)) if evaluated else None
    macro = statistics.fmean(sample_cers) if evaluated else None
    exact_rate = (exact_matches / float(evaluated)) if evaluated else None
    return {
        "total_samples": len(records), "evaluated_samples": evaluated, "unpredicted_samples": unpredicted,
        "exact_matches": exact_matches, "exact_match_rate": _round_opt(exact_rate, 6),
        "total_edit_distance": total_edits, "total_ref_chars": total_ref_chars,
        "cer": _round_opt(micro, 6), "mean_sample_cer": _round_opt(macro, 6),
        "latency_ms": {
            "count": len(latencies), "p50": _round_opt(compute_percentile(latencies, 50.0), 3),
            "p95": _round_opt(compute_percentile(latencies, 95.0), 3),
            "mean": _round_opt(statistics.fmean(latencies) if latencies else None, 3),
            "min": _round_opt(min(latencies) if latencies else None, 3),
            "max": _round_opt(max(latencies) if latencies else None, 3),
        },
    }


def classify_arm64_fastdeploy_risk(op_counts: Mapping[str, int]) -> Dict[str, Any]:
    """根据量化图算子分布预判 ARM64 FastDeploy/ORT 算子回退与性能风险。"""
    qlinear = sum(cnt for op, cnt in op_counts.items() if op.startswith("QLinear"))
    dyn = int(op_counts.get("DynamicQuantizeLinear", 0))
    int_ops = int(op_counts.get("ConvInteger", 0)) + int(op_counts.get("MatMulInteger", 0))
    fp_ops = sum(int(op_counts.get(op, 0)) for op in ("Conv", "MatMul", "Gemm"))
    if dyn > 0 or int_ops > 0:
        level, reason = "high", f"含 {dyn} 个 DynamicQuantizeLinear 与 {int_ops} 个整数核算子，ARM64 FastDeploy 易回退，须真机核验延迟与生僻字 CER。"
    elif qlinear > 0:
        level, reason = "medium", f"含 {qlinear} 个 QLinear 算子，需在 ARM64 真机确认 MLAS 融合与长文本识别精度。"
    else:
        level, reason = "low", "未发现 INT8 量化算子（或全部回退为 FP32），请核对压缩比是否符合预期。"
    return {
        "risk_level": level, "qlinear_ops": qlinear, "dynamic_quantize_linear_ops": dyn,
        "int_kernel_ops": int_ops, "fp_conv_matmul_gemm_ops": fp_ops, "reason": reason,
    }


def _fold_fp16b_weight_casts(model: Any) -> int:
    """折叠 FP16-B 解包残留的 Cast(fp32_init -> w, to=FLOAT)，避免 quantize_dynamic 跳过权重。"""
    from onnx import TensorProto, numpy_helper  # type: ignore[import-not-found]

    fp32_inits = {i.name: i for i in model.graph.initializer if i.data_type == TensorProto.FLOAT}
    existing = {i.name for i in model.graph.initializer}
    added, kept_nodes, folded = [], [], 0
    for node in model.graph.node:
        to_attr = next((a for a in node.attribute if a.name == "to"), None)
        if (
            node.op_type == "Cast" and len(node.input) == 1 and len(node.output) == 1
            and to_attr is not None and to_attr.i == TensorProto.FLOAT
            and node.input[0] in fp32_inits and node.output[0] not in existing
        ):
            added.append(numpy_helper.from_array(numpy_helper.to_array(fp32_inits[node.input[0]]), name=node.output[0]))
            existing.add(node.output[0])
            folded += 1
            continue
        kept_nodes.append(node)
    if folded:
        model.graph.ClearField("node")
        model.graph.node.extend(kept_nodes)
        used = {inp for node in kept_nodes for inp in node.input}
        kept_inits = [i for i in model.graph.initializer if i.name in used] + added
        model.graph.ClearField("initializer")
        model.graph.initializer.extend(kept_inits)
    return folded


def _benchmark_synthetic_pair(ref_path: Path, cand_path: Path, name: str, *, threads: int, runs: int) -> Dict[str, Any]:
    """复用 quantize_fish_det.benchmark_model_latency 对比 FP16-B 与 INT8 的 CPU 延迟。"""
    import numpy as np  # type: ignore[import-not-found]
    import quantize_fish_det as qfd  # noqa: E402

    shape = (1, 3, 640, 640) if "det" in name else (1, 3, 48, 320)
    sample = np.random.default_rng(42).uniform(-1.0, 1.0, size=shape).astype(np.float32)
    ref_s = qfd.benchmark_model_latency(ref_path, sample, threads_list=(threads,), warmup_runs=2, benchmark_runs=runs, ep_mode="cpu")[str(threads)]
    cand_s = qfd.benchmark_model_latency(cand_path, sample, threads_list=(threads,), warmup_runs=2, benchmark_runs=runs, ep_mode="cpu")[str(threads)]
    return {"input_shape": list(shape), "threads": threads, "runs": runs, "fp16b": ref_s, "int8": cand_s, "p50_speedup": round(ref_s["p50_ms"] / cand_s["p50_ms"], 3) if cand_s["p50_ms"] > 0 else None}


def quantize_ocr_models(
    out_dir: Path, *, ocr_dir: Path = DEFAULT_OCR_DIR, models: Sequence[str] = OCR_MODEL_FILENAMES,
    conv_only: bool = False, per_channel: bool = True, run_benchmark: bool = False, threads: int = 2, benchmark_runs: int = 10,
) -> Dict[str, Any]:
    """将现役 FP16-B OCR 模型还原 FP32 后输出实验性 dynamic-int8 产物并分析算子风险。"""
    safe_out = guard_output_dir(out_dir, ocr_dir)
    if missing := [pkg for pkg, ok in check_ocr_quant_dependencies(require_onnx=True).items() if not ok]:
        raise MissingDependencyError(missing)
    import onnx  # type: ignore[import-not-found]
    from onnxruntime.quantization import QuantType, quantize_dynamic  # type: ignore[import-not-found]
    from quantize_onnx_models import canonicalize_fp16_model_to_fp32  # noqa: E402

    safe_out.mkdir(parents=True, exist_ok=True)
    op_types, results = (["Conv"] if conv_only else ["Conv", "MatMul", "Gemm"]), []
    for filename in models:
        src_path = ocr_dir / filename
        if not src_path.is_file():
            raise FileNotFoundError(f"源 OCR 模型不存在: {src_path}")
        dst_path = safe_out / f"{src_path.stem}_int8.onnx"
        src_raw, src_zip = measure_zip_deflate_size(src_path)
        with tempfile.TemporaryDirectory(prefix=".tmp_ocr_quant_", dir=str(safe_out)) as td:
            fp32_p, tmp_q = Path(td) / f"{src_path.stem}_fp32.onnx", Path(td) / f"{src_path.stem}_int8.onnx"
            model, was_fp16 = canonicalize_fp16_model_to_fp32(onnx.load(str(src_path)))
            folded = _fold_fp16b_weight_casts(model)
            onnx.save(model, str(fp32_p))
            fp32_raw = int(fp32_p.stat().st_size)
            quantize_dynamic(str(fp32_p), str(tmp_q), weight_type=QuantType.QInt8, per_channel=per_channel, op_types_to_quantize=op_types)
            onnx.checker.check_model(str(tmp_q))
            os.replace(str(tmp_q), str(dst_path))
        out_raw, out_zip = measure_zip_deflate_size(dst_path)
        out_model = onnx.load(str(dst_path))
        sorted_ops = dict(sorted(Counter(n.op_type for n in out_model.graph.node).items(), key=lambda kv: (-kv[1], kv[0])))
        entry: Dict[str, Any] = {
            "source_model": filename, "output_path": str(dst_path), "output_sha256": sha256_file(dst_path),
            "source_was_fp16": was_fp16, "folded_fp16b_casts": folded, "op_types_to_quantize": op_types,
            "size": {
                "fp16b_raw_bytes": src_raw, "fp16b_zip_bytes": src_zip, "fp32_raw_bytes": fp32_raw,
                "int8_raw_bytes": out_raw, "int8_zip_bytes": out_zip, "saved_vs_fp16b_bytes": src_raw - out_raw,
                "ratio_vs_fp16b_raw": round(out_raw / max(1, src_raw), 4), "ratio_vs_fp32_raw": round(out_raw / max(1, fp32_raw), 4),
            },
            "total_nodes": len(out_model.graph.node), "op_distribution": sorted_ops,
            "arm64_fastdeploy_risk": classify_arm64_fastdeploy_risk(sorted_ops),
        }
        if run_benchmark:
            entry["benchmark"] = _benchmark_synthetic_pair(src_path, dst_path, filename, threads=threads, runs=benchmark_runs)
        results.append(entry)
    return {"mode": "dynamic-int8", "conv_only": conv_only, "per_channel": per_channel, "out_dir": str(safe_out), "models": results}


def render_markdown_report(report: Mapping[str, Any]) -> str:
    """将资产核验、实验量化与 CER 评估结果渲染为可读 Markdown 报告。"""
    lines = ["# PP-OCRv6 离线量化与基准评估报告", ""]
    if dr := report.get("dry_run"):
        lines += [
            f"## 现役 FP16-B 资产一致性校验（`{'PASS' if dr['all_matched'] else 'MISMATCH'}`，manifest `{dr['manifest_version']}`）",
            "", f"> {dr['fastdeploy_constraint']}", "",
            "| 文件 | 磁盘 Bytes | ZIP Bytes | Manifest 一致 | SHA-256（前 16 位） |", "| :--- | ---: | ---: | :---: | :--- |",
            *(
                f"| `{it['name']}` | `{it['raw_bytes']}` | `{it['zip_bytes']}` | "
                f"{'OK' if it['matches_manifest'] else 'FAIL (' + ', '.join(it['mismatch_reasons']) + ')'} | `{(it['sha256'] or '-')[:16]}` |"
                for it in dr["assets"]
            ),
            "", f"- 现役 OCR 资产合计：`{dr['total_raw_bytes']}` Bytes（ZIP `{dr['total_zip_bytes']}` Bytes）",
            f"- 本机依赖探测：`{json.dumps(dr['dependencies'], ensure_ascii=False)}`", "",
        ]
    if q := report.get("quantize"):
        lines += [
            f"## 实验性 Dynamic-INT8 量化结果（`conv_only={q['conv_only']}`）", "", f"- 安全输出目录：`{q['out_dir']}`",
            "| 模型 | FP16-B Bytes | INT8 Bytes | 相对 FP16-B | 相对 FP32 | QLinear / DynQuant / IntKernel | ARM64 风险 |",
            "| :--- | ---: | ---: | ---: | ---: | :---: | :---: |",
            *(
                f"| `{it['source_model']}` | `{it['size']['fp16b_raw_bytes']}` | `{it['size']['int8_raw_bytes']}` "
                f"| `{it['size']['ratio_vs_fp16b_raw']:.4f}x` | `{it['size']['ratio_vs_fp32_raw']:.4f}x` "
                f"| `{it['arm64_fastdeploy_risk']['qlinear_ops']} / {it['arm64_fastdeploy_risk']['dynamic_quantize_linear_ops']} / {it['arm64_fastdeploy_risk']['int_kernel_ops']}` "
                f"| `{it['arm64_fastdeploy_risk']['risk_level']}` |"
                for it in q["models"]
            ), "",
        ]
    if ev := report.get("eval_summary"):
        lat = ev["latency_ms"]
        lines += [
            "## OCR 标签集精度与延迟统计", "", "| 指标 | 数值 |", "| :--- | ---: |",
            f"| 总样本 / 已评估 / 未预测 | `{ev['total_samples']} / {ev['evaluated_samples']} / {ev['unpredicted_samples']}` |",
            f"| 字符错误率 CER（Micro / Macro） | `{ev['cer']} / {ev['mean_sample_cer']}` |",
            f"| 完全匹配率 Exact Match | `{ev['exact_match_rate']}` (`{ev['exact_matches']}/{ev['evaluated_samples']}`) |",
            f"| 延迟 p50 / p95 (ms) | `{lat['p50']} / {lat['p95']}` (`n={lat['count']}`) |", "",
        ]
    return "\n".join(lines).rstrip() + "\n"


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="eval_ocr_quant.py", description="PP-OCRv6 离线量化试验、资产校验与 CER/延迟评估工具。")
    p.add_argument("--ocr-dir", type=Path, default=DEFAULT_OCR_DIR, help="现役 OCR 模型目录（只读输入）")
    p.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST_PATH, help="resource/manifest.json 路径")
    p.add_argument("--dry-run", action="store_true", help="默认安全模式：核验现役 FP16-B 资产与 manifest 一致性")
    p.add_argument("--quantize", action="store_true", help="执行 FP16-B->FP32->dynamic-int8 实验量化（需 --out-dir）")
    p.add_argument("--out-dir", type=Path, default=None, help="实验量化输出目录（严禁指向现役 OCR 目录）")
    p.add_argument("--conv-only", action="store_true", help="dynamic-int8 仅量化 Conv 算子")
    p.add_argument("--no-per-channel", action="store_true", help="关闭权值逐通道量化")
    p.add_argument("--benchmark", action="store_true", help="量化后使用合成输入对比 FP16-B 与 INT8 推理延迟")
    p.add_argument("--threads", type=int, default=2, help="基准测速线程数（默认 2）")
    p.add_argument("--benchmark-runs", type=int, default=10, help="基准测速轮数（默认 10）")
    p.add_argument("--eval-labels", type=Path, default=None, help="JSONL 标注集路径（每行含 image/expected）")
    p.add_argument("--predictions", type=Path, default=None, help="可选独立预测结果 JSONL（按 image 关联）")
    p.add_argument("--format", choices=("markdown", "json"), default="markdown", help="标准输出格式（默认 markdown）")
    p.add_argument("--report-json", type=Path, default=None, help="将结构化 JSON 报告写入指定路径")
    p.add_argument("--report-md", type=Path, default=None, help="将 Markdown 报告写入指定路径")
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    # Windows 子进程默认代码页常为 GBK；主动配置标准流 UTF-8 避免中文报错与报告乱码。
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    args = build_arg_parser().parse_args(argv)
    run_dry = args.dry_run or (not args.quantize and args.eval_labels is None)
    report, exit_code = {}, 0
    try:
        if args.out_dir is not None:
            guard_output_dir(args.out_dir, args.ocr_dir)
        for report_path in (args.report_json, args.report_md):
            if report_path is not None:
                resolved_rp = report_path.expanduser().resolve(strict=False)
                guard_output_dir(resolved_rp.parent, args.ocr_dir)
                guard_output_dir(resolved_rp, args.ocr_dir)
        if run_dry:
            report["dry_run"] = inspect_active_ocr_assets(args.ocr_dir, args.manifest)
            exit_code = 0 if report["dry_run"]["all_matched"] else 1
        if args.quantize and not args.dry_run:
            if args.out_dir is None:
                raise ValueError("--quantize 模式必须显式指定安全的 --out-dir（严禁指向现役 OCR 目录）")
            report["quantize"] = quantize_ocr_models(
                args.out_dir, ocr_dir=args.ocr_dir, conv_only=args.conv_only, per_channel=not args.no_per_channel,
                run_benchmark=args.benchmark, threads=args.threads, benchmark_runs=args.benchmark_runs,
            )
        if args.eval_labels is not None:
            report["eval_summary"] = summarize_eval_records(load_eval_jsonl(args.eval_labels, args.predictions))
    except (MissingDependencyError, ValueError, FileNotFoundError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1 if isinstance(exc, FileNotFoundError) else 2
    json_text, md_text = json.dumps(report, indent=2, ensure_ascii=False) + "\n", render_markdown_report(report)
    if args.report_json is not None:
        atomic_write_text_lf(args.report_json, json_text)
    if args.report_md is not None:
        atomic_write_text_lf(args.report_md, md_text)
    sys.stdout.write(json_text if args.format == "json" else md_text)
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
