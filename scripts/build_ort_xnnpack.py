#!/usr/bin/env python3
"""Reproducible Android cross-build for libonnxruntime.so with XNNPACK (+ KleidiAI on arm64-v8a) and NNAPI disabled.

Designed to stay 100% ABI-compatible with MaaXYZ MaaFramework / FastDeploy (v1.29.0 / VERS_1.29.0).
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

DEFAULT_ORT_REPO = "https://github.com/microsoft/onnxruntime.git"
DEFAULT_ORT_TAG = "v1.29.0"
DEFAULT_API_LEVEL = 28
def resolve_default_ndk() -> str:
    for env_key in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME"):
        val = os.environ.get(env_key)
        if val and Path(val).is_dir():
            return val
    sdk_roots = [
        os.environ.get("ANDROID_HOME"),
        os.environ.get("ANDROID_SDK_ROOT"),
        str(Path(os.environ["LOCALAPPDATA"]) / "Android" / "Sdk") if os.environ.get("LOCALAPPDATA") else None,
    ]
    for root in sdk_roots:
        if not root:
            continue
        ndk_parent = Path(root) / "ndk"
        if ndk_parent.is_dir():
            versions = sorted((p for p in ndk_parent.iterdir() if p.is_dir()), reverse=True)
            if versions:
                return str(versions[0])
    return ""


DEFAULT_NDK = resolve_default_ndk()
ALLOWED_NEEDED = {"libdl.so", "liblog.so", "libm.so", "libc++_shared.so", "libc.so"}
SUPPORTED_ABIS = ("arm64-v8a", "x86_64")


def parse_abis(raw: str) -> list[str]:
    text = raw.strip()
    if not text or text == "all":
        return list(SUPPORTED_ABIS)
    abis: list[str] = []
    for part in text.split(","):
        abi = part.strip()
        if not abi:
            continue
        if abi == "all":
            for item in SUPPORTED_ABIS:
                if item not in abis:
                    abis.append(item)
            continue
        if abi not in SUPPORTED_ABIS:
            raise ValueError(f"Unsupported ABI: {abi!r} (expected one of {SUPPORTED_ABIS} or 'all')")
        if abi not in abis:
            abis.append(abi)
    if not abis:
        raise ValueError(f"No valid ABIs specified in {raw!r}")
    return abis


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def find_patch_executable() -> str:
    found = shutil.which("patch")
    if found:
        return found.replace("\\", "/")
    candidates = [
        Path(r"C:\Program Files\Git\usr\bin\patch.exe"),
        Path(r"C:\Program Files (x86)\Git\usr\bin\patch.exe"),
    ]
    git_exe = shutil.which("git")
    if git_exe:
        git_root = Path(git_exe).resolve().parent.parent
        candidates.insert(0, git_root / "usr" / "bin" / "patch.exe")
    for c in candidates:
        if c.is_file():
            return str(c).replace("\\", "/")
    raise FileNotFoundError("patch executable not found in PATH or Git for Windows usr/bin")


def find_ca_bundle() -> str | None:
    for env_key in ("SSL_CERT_FILE", "CMAKE_TLS_CAINFO", "CURL_CA_BUNDLE"):
        val = os.environ.get(env_key)
        if val and Path(val).is_file():
            return val.replace("\\", "/")
    candidates = [
        Path(r"C:\Program Files\Git\mingw64\etc\ssl\certs\ca-bundle.crt"),
        Path(r"C:\Program Files\Git\usr\ssl\certs\ca-bundle.crt"),
    ]
    git_exe = shutil.which("git")
    if git_exe:
        git_root = Path(git_exe).resolve().parent.parent
        candidates.insert(0, git_root / "mingw64" / "etc" / "ssl" / "certs" / "ca-bundle.crt")
    for c in candidates:
        if c.is_file():
            return str(c).replace("\\", "/")
    return None


def find_readelf(ndk_dir: Path | None) -> Path:
    if ndk_dir is not None and ndk_dir.is_dir():
        for prebuilt in ("windows-x86_64", "linux-x86_64", "darwin-x86_64"):
            for name in ("llvm-readelf.exe", "llvm-readelf"):
                p = ndk_dir / "toolchains" / "llvm" / "prebuilt" / prebuilt / "bin" / name
                if p.is_file():
                    return p
    for name in ("llvm-readelf", "readelf"):
        found = shutil.which(name)
        if found:
            return Path(found)
    raise FileNotFoundError(f"llvm-readelf/readelf not found under NDK ({ndk_dir}) or PATH")


def run_cmd(cmd: list[str], cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=env, check=True)


def ensure_ort_source(src_dir: Path, repo: str, tag: str) -> None:
    if (src_dir / "cmake" / "CMakeLists.txt").is_file():
        ver = (src_dir / "VERSION_NUMBER").read_text(encoding="utf-8").strip()
        print(f"Using existing ORT source at {src_dir} (VERSION_NUMBER={ver})", flush=True)
        return
    src_dir.parent.mkdir(parents=True, exist_ok=True)
    run_cmd(["git", "clone", "--depth", "1", "--branch", tag, repo, str(src_dir)])


def apply_resize_oob_patch(src_dir: Path) -> None:
    """Fix upstream ORT v1.29.0 XNNPACK Resize OOB gsl::span crash when opset 11+ passes empty scales/sizes."""
    resize_cc = src_dir / "onnxruntime" / "core" / "providers" / "xnnpack" / "tensor" / "resize.cc"
    txt = resize_cc.read_text(encoding="utf-8")
    marker = "ONNX opset 11+ allows an empty scales initializer"
    if marker in txt:
        return
    old = """    if (scale_tensor) {
      const Initializer scale_val(graph_viewer.GetGraph(), *scale_tensor, node_unit.ModelPath());
      const auto scales = scale_val.DataAsSpan<float>();
      if (scales[1] != 1.0F) {
        break;
      }

      // downsampling output seems to require the output size to be a factor of the input to match ONNX
      if (scales[2] < 1.0f || scales[3] < 1.0f) {
        // we also require input_shape to be known to check
        int64_t h_in = x_shape->dim(2).dim_value();
        int64_t w_in = x_shape->dim(3).dim_value();
        if (h_in < 0 || w_in < 0) {
          break;
        }

        float scale_h = scales[2];
        float scale_w = scales[3];
        if (!utils::ReciprocalIsAFactorOfN(h_in, scale_h) ||
            !utils::ReciprocalIsAFactorOfN(w_in, scale_w)) {
          break;
        }
      }
    }

    if (size_tensor) {
      const Initializer size_val(graph_viewer.GetGraph(), *size_tensor, node_unit.ModelPath());
      if (size_val.DataAsSpan<int64_t>()[1] != x_shape->dim(1).dim_value()) {
        break;
      }
    }"""
    new = """    bool has_valid_scale = false;
    if (scale_tensor) {
      const Initializer scale_val(graph_viewer.GetGraph(), *scale_tensor, node_unit.ModelPath());
      const auto scales = scale_val.DataAsSpan<float>();
      // ONNX opset 11+ allows an empty scales initializer when sizes is provided; avoid gsl::span OOB terminate.
      if (!scales.empty()) {
        if (scales.size() != 4 || scales[1] != 1.0F) {
          break;
        }

        // downsampling output seems to require the output size to be a factor of the input to match ONNX
        if (scales[2] < 1.0f || scales[3] < 1.0f) {
          // we also require input_shape to be known to check
          int64_t h_in = x_shape->dim(2).dim_value();
          int64_t w_in = x_shape->dim(3).dim_value();
          if (h_in < 0 || w_in < 0) {
            break;
          }

          float scale_h = scales[2];
          float scale_w = scales[3];
          if (!utils::ReciprocalIsAFactorOfN(h_in, scale_h) ||
              !utils::ReciprocalIsAFactorOfN(w_in, scale_w)) {
            break;
          }
        }
        has_valid_scale = true;
      }
    }

    bool has_valid_size = false;
    if (size_tensor) {
      const Initializer size_val(graph_viewer.GetGraph(), *size_tensor, node_unit.ModelPath());
      const auto sizes = size_val.DataAsSpan<int64_t>();
      if (!sizes.empty()) {
        if (sizes.size() != 4 || sizes[1] != x_shape->dim(1).dim_value()) {
          break;
        }
        has_valid_size = true;
      }
    }

    if (!has_valid_scale && !has_valid_size) {
      break;
    }"""
    newline = "\r\n" if "\r\n" in txt else "\n"
    old_n = old.replace("\n", newline)
    new_n = new.replace("\n", newline)
    if old_n not in txt:
        raise RuntimeError(f"Expected Resize::IsOnnxNodeSupported snippet not found in {resize_cc}")
    resize_cc.write_text(txt.replace(old_n, new_n, 1), encoding="utf-8")
    print(f"Applied XNNPACK Resize empty-scales/sizes guard to {resize_cc}", flush=True)


def build_cmake_args(
    src_dir: Path,
    build_dir: Path,
    ndk_dir: Path,
    abi: str,
    api_level: int,
    patch_exe: str,
    ninja_exe: str,
) -> list[str]:
    toolchain = ndk_dir / "build" / "cmake" / "android.toolchain.cmake"
    if not toolchain.is_file():
        raise FileNotFoundError(f"Android toolchain not found: {toolchain}")

    is_arm64 = abi == "arm64-v8a"
    kleidi_flag = "ON" if is_arm64 else "OFF"
    # Non-legacy Android toolchain can drop default -O3 -DNDEBUG; set explicitly to match MaaDeps.
    release_flags = "-O3 -DNDEBUG"
    shared_linker_flags = "-Wl,-z,max-page-size=16384 -Wl,-s"

    return [
        "-S", str(src_dir / "cmake"),
        "-B", str(build_dir),
        "-G", "Ninja",
        f"-DCMAKE_MAKE_PROGRAM={ninja_exe}",
        f"-DCMAKE_TOOLCHAIN_FILE={toolchain}",
        f"-DANDROID_ABI={abi}",
        f"-DANDROID_PLATFORM=android-{api_level}",
        "-DANDROID_STL=c++_shared",
        "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON",
        "-DANDROID_USE_LEGACY_TOOLCHAIN_FILE=OFF",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_FLAGS_RELEASE={release_flags}",
        f"-DCMAKE_CXX_FLAGS_RELEASE={release_flags}",
        f"-DCMAKE_SHARED_LINKER_FLAGS={shared_linker_flags}",
        # CMake 4.x compatibility for older FetchContent subprojects (e.g. fxdiv/pthreadpool/protobuf).
        "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
        f"-DPatch_EXECUTABLE={patch_exe}",
        f"-DPython_EXECUTABLE={sys.executable.replace(chr(92), '/')}",
        "-Donnxruntime_BUILD_SHARED_LIB=ON",
        "-Donnxruntime_CROSS_COMPILING=ON",
        "-Donnxruntime_USE_VCPKG=OFF",
        "-Donnxruntime_USE_NNAPI_BUILTIN=OFF",
        "-Donnxruntime_USE_XNNPACK=ON",
        f"-Donnxruntime_USE_KLEIDIAI={kleidi_flag}",
        f"-DXNNPACK_ENABLE_KLEIDIAI={kleidi_flag}",
        "-Donnxruntime_ENABLE_CPUINFO=ON",
        "-Donnxruntime_USE_EXTENSIONS=OFF",
        "-Donnxruntime_ENABLE_MICROSOFT_INTERNAL=OFF",
        "-Donnxruntime_ENABLE_BITCODE=OFF",
        "-Donnxruntime_ENABLE_PYTHON=OFF",
        "-Donnxruntime_ENABLE_EXTERNAL_CUSTOM_OP_SCHEMAS=OFF",
        "-Donnxruntime_ENABLE_MEMORY_PROFILE=OFF",
        "-Donnxruntime_ENABLE_LAZY_TENSOR=OFF",
        "-Donnxruntime_DISABLE_RTTI=OFF",
        "-Donnxruntime_DISABLE_ABSEIL=OFF",
        "-Donnxruntime_DISABLE_ML_OPS=ON",
        "-Donnxruntime_DISABLE_SPARSE_TENSORS=ON",
        "-Donnxruntime_DISABLE_FLOAT8_TYPES=ON",
        "-Donnxruntime_BUILD_OPSCHEMA_LIB=OFF",
        "-Donnxruntime_ENABLE_TRAINING_OPS=OFF",
        "-Donnxruntime_BUILD_UNIT_TESTS=OFF",
        "-Donnxruntime_BUILD_BENCHMARKS=OFF",
        "-Donnxruntime_RUN_ONNX_TESTS=OFF",
        "-Donnxruntime_USE_TELEMETRY=OFF",
        "-Donnxruntime_USE_MEMORY_EFFICIENT_ATTENTION=OFF",
        "--compile-no-warning-as-error",
    ]


def verify_elf(so_path: Path, readelf: Path, abi: str, expected_ver: str) -> None:
    if not so_path.is_file():
        raise FileNotFoundError(f"Built library missing: {so_path}")

    size_bytes = so_path.stat().st_size
    print(f"ELF verify: {so_path} ({size_bytes / (1024 * 1024):.2f} MB, {size_bytes} bytes)", flush=True)

    dyn = subprocess.check_output([str(readelf), "-d", str(so_path)], text=True, encoding="utf-8", errors="replace")
    sonames = re.findall(r"\(SONAME\).*\[([^\]]+)\]", dyn)
    needed = re.findall(r"\(NEEDED\).*\[([^\]]+)\]", dyn)
    print(f"  SONAME: {sonames}", flush=True)
    print(f"  NEEDED: {needed}", flush=True)
    if sonames != ["libonnxruntime.so"]:
        raise RuntimeError(f"Unexpected SONAME: {sonames}")
    bad_needed = set(needed) - ALLOWED_NEEDED
    if bad_needed:
        raise RuntimeError(f"Disallowed DT_NEEDED entries: {sorted(bad_needed)}")

    ph = subprocess.check_output([str(readelf), "-lW", str(so_path)], text=True, encoding="utf-8", errors="replace")
    load_lines = [ln.strip() for ln in ph.splitlines() if re.match(r"^\s*LOAD\s+", ln)]
    if not load_lines:
        raise RuntimeError("No PT_LOAD segments found")
    for ln in load_lines:
        print(f"  {ln}", flush=True)
        align_tok = ln.split()[-1]
        try:
            align_val = int(align_tok, 16)
        except ValueError as exc:
            raise RuntimeError(f"Unable to parse PT_LOAD alignment from: {ln}") from exc
        if align_val != 0x4000:
            raise RuntimeError(f"PT_LOAD segment is not 16KB (0x4000) aligned: {ln}")

    syms = subprocess.check_output(
        [str(readelf), "--dyn-syms", str(so_path)], text=True, encoding="utf-8", errors="replace"
    )
    req_syms = [
        f"OrtGetApiBase@@VERS_{expected_ver}",
        f"OrtSessionOptionsAppendExecutionProvider_CPU@@VERS_{expected_ver}",
    ]
    for s in req_syms:
        if s not in syms:
            raise RuntimeError(f"Missing required versioned export: {s}")
        print(f"  EXPORT OK: {s}", flush=True)
    if "OrtSessionOptionsAppendExecutionProvider_Nnapi" in syms:
        raise RuntimeError("NNAPI symbol unexpectedly exported!")
    print("  NNAPI EXPORT ABSENT: OK", flush=True)

    blob = so_path.read_bytes()
    xnn_hits = len(re.findall(rb"xnn_[a-z0-9_]+", blob))
    kai_hits = len(re.findall(rb"kai_[a-z0-9_]+", blob))
    print(f"  Binary marker counts: xnn_*={xnn_hits}, kai_*={kai_hits}", flush=True)
    if xnn_hits == 0:
        raise RuntimeError("No xnn_* markers found in built binary; XNNPACK may not be linked!")
    if abi == "arm64-v8a" and kai_hits == 0:
        raise RuntimeError("No kai_* markers found in arm64-v8a binary; KleidiAI may not be linked!")


def overlay_to_jnilibs(so_path: Path, jnilibs_dir: Path, abi: str) -> Path:
    target_dir = jnilibs_dir / abi
    target_dir.mkdir(parents=True, exist_ok=True)
    dst = target_dir / "libonnxruntime.so"
    src_sha = sha256_file(so_path)
    shutil.copy2(so_path, dst)
    dst_sha = sha256_file(dst)
    if dst_sha != src_sha:
        raise RuntimeError(f"Overlay SHA-256 mismatch for {dst}: {dst_sha} != {src_sha}")
    print(f"Overlay OK: {dst} (sha256={dst_sha[:16]}...)", flush=True)
    return dst


def verify_apk_ort(apk_path: Path, readelf: Path, expected_ver: str, expected_abis: list[str] | None = None) -> None:
    if not apk_path.is_file():
        raise FileNotFoundError(f"APK missing: {apk_path}")
    with zipfile.ZipFile(apk_path, "r") as zf:
        ort_entries: dict[str, str] = {}
        for name in zf.namelist():
            m = re.fullmatch(r"lib/([^/]+)/libonnxruntime\.so", name)
            if m:
                ort_entries[m.group(1)] = name
        if not ort_entries:
            raise RuntimeError(f"No lib/<abi>/libonnxruntime.so found inside {apk_path}")
        if expected_abis:
            missing = [abi for abi in expected_abis if abi not in ort_entries]
            if missing:
                raise RuntimeError(f"APK {apk_path.name} missing libonnxruntime.so for ABIs: {missing}")
        target_abis = expected_abis or sorted(ort_entries.keys())
        with tempfile.TemporaryDirectory(prefix="ort-apk-verify-") as tmp:
            tmp_dir = Path(tmp)
            for abi in target_abis:
                extracted = tmp_dir / f"{abi}-libonnxruntime.so"
                extracted.write_bytes(zf.read(ort_entries[abi]))
                verify_elf(extracted, readelf, abi, expected_ver)
    print(f"APK ORT ELF verification passed: {apk_path.name} (ABIs={target_abis})", flush=True)


def build_abi(args: argparse.Namespace, abi: str, patch_exe: str, ninja_exe: str, cmake_exe: str, readelf: Path, out_root: Path) -> Path:
    work_dir = Path(args.work_dir).resolve()
    src_dir = work_dir / "onnxruntime"
    build_dir = work_dir / f"build-{abi}"
    ndk_dir = Path(args.ndk_dir).resolve()
    ver = (src_dir / "VERSION_NUMBER").read_text(encoding="utf-8").strip()

    cmake_args = build_cmake_args(src_dir, build_dir, ndk_dir, abi, args.api_level, patch_exe, ninja_exe)
    env = os.environ.copy()
    patch_dir = str(Path(patch_exe).parent)
    path_parts = env.get("PATH", "").split(os.pathsep)
    if patch_dir and patch_dir not in path_parts:
        env["PATH"] = patch_dir + os.pathsep + env.get("PATH", "")
    # WinLibs CMake ships curl+GnuTLS without default trust anchors; point to a real CA bundle.
    ca_bundle = find_ca_bundle()
    if ca_bundle:
        env.setdefault("SSL_CERT_FILE", ca_bundle)
        env.setdefault("CURL_CA_BUNDLE", ca_bundle)
        cmake_args.append(f"-DCMAKE_TLS_CAINFO={ca_bundle}")
        print(f"Using TLS CA bundle: {ca_bundle}", flush=True)

    run_cmd([cmake_exe, "--version"], env=env)
    run_cmd([cmake_exe, *cmake_args], env=env)
    if args.configure_only:
        return build_dir / "libonnxruntime.so"

    build_cmd = [cmake_exe, "--build", str(build_dir), "--target", "onnxruntime", "--parallel"]
    if args.jobs > 0:
        build_cmd.append(str(args.jobs))
    run_cmd(build_cmd, env=env)

    so_path = build_dir / "libonnxruntime.so"
    verify_elf(so_path, readelf, abi, ver)

    out_dir = out_root / abi
    out_dir.mkdir(parents=True, exist_ok=True)
    dst = out_dir / "libonnxruntime.so"
    shutil.copy2(so_path, dst)
    print(f"Copied verified artifact to {dst}", flush=True)
    if args.clean_build_dir:
        shutil.rmtree(build_dir, ignore_errors=True)
        print(f"Cleaned temporary build dir: {build_dir}", flush=True)
    return dst


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", default="arm64-v8a", help="Target ABI: arm64-v8a, x86_64, all, or comma-separated")
    parser.add_argument("--ndk-dir", default=DEFAULT_NDK)
    parser.add_argument("--api-level", type=int, default=DEFAULT_API_LEVEL)
    parser.add_argument("--ort-repo", default=DEFAULT_ORT_REPO)
    parser.add_argument("--ort-tag", default=DEFAULT_ORT_TAG)
    parser.add_argument("--work-dir", default=str(Path(__file__).resolve().parent))
    parser.add_argument("--out-dir", default="", help="Output root for <abi>/libonnxruntime.so (default: <work-dir>/out)")
    parser.add_argument("--overlay-jnilibs", default="", help="Optional jniLibs root to overlay verified .so files")
    parser.add_argument("--skip-clone", action="store_true")
    parser.add_argument("--configure-only", action="store_true")
    parser.add_argument("--verify-only", action="store_true")
    parser.add_argument("--verify-apk", default="", help="Verify lib/<abi>/libonnxruntime.so embedded inside an APK")
    parser.add_argument("--clean-build-dir", action="store_true", help="Remove build-<abi> after copying verified .so")
    parser.add_argument("--jobs", type=int, default=0)
    args = parser.parse_args()

    work_dir = Path(args.work_dir).resolve()
    out_root = Path(args.out_dir).resolve() if args.out_dir else (work_dir / "out")
    src_dir = work_dir / "onnxruntime"
    ndk_dir = Path(args.ndk_dir).resolve() if args.ndk_dir else None
    readelf = find_readelf(ndk_dir)
    abis = parse_abis(args.abi)

    ver_file = src_dir / "VERSION_NUMBER"
    expected_ver = ver_file.read_text(encoding="utf-8").strip() if ver_file.is_file() else args.ort_tag.lstrip("v")

    if args.verify_apk:
        verify_apk_ort(Path(args.verify_apk).resolve(), readelf, expected_ver, abis if args.abi else None)
        return 0

    if args.verify_only:
        for abi in abis:
            so_path = out_root / abi / "libonnxruntime.so"
            verify_elf(so_path, readelf, abi, expected_ver)
            if args.overlay_jnilibs:
                overlay_to_jnilibs(so_path, Path(args.overlay_jnilibs).resolve(), abi)
        return 0

    if ndk_dir is None or not ndk_dir.is_dir():
        raise FileNotFoundError(f"Valid --ndk-dir is required for building: {args.ndk_dir!r}")

    cmake_exe = shutil.which("cmake")
    ninja_exe = shutil.which("ninja")
    if not cmake_exe or not ninja_exe:
        raise FileNotFoundError("cmake and ninja must be on PATH")
    patch_exe = find_patch_executable()

    if not args.skip_clone:
        ensure_ort_source(src_dir, args.ort_repo, args.ort_tag)
    apply_resize_oob_patch(src_dir)

    for abi in abis:
        dst = build_abi(args, abi, patch_exe, ninja_exe, cmake_exe, readelf, out_root)
        if not args.configure_only and args.overlay_jnilibs:
            overlay_to_jnilibs(dst, Path(args.overlay_jnilibs).resolve(), abi)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
