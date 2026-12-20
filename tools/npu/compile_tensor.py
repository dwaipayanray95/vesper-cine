"""Compile Vesper's NPU models ahead of time for Google Tensor (Pixel 10 = Tensor G5).

Tensor NPUs cannot compile on the phone: every model the app runs on the NPU is
compiled here first. The output goes to assets/npu/<name>_tensor_g5.tflite (and
_g6), which the app's NPU Probe loads with the Google Tensor runtime that is
packed into the APK.

Needs Google's Tensor SDK compiler (the beta download, about 350 MB,
`litert_plugin_compiler.tar.gz`). It is licensed to the owner: keep it private,
never commit it (the repo's .gitignore blocks it). Only this step needs it; the
app and the build never do.

Setup (x86_64 Linux, Python 3.11; Google Colab works too, see
tools/npu/compile_tensor.ipynb):

  python3.11 -m venv ~/npu && . ~/npu/bin/activate
  pip install "ai-edge-litert==2.5.0" tensorflow-cpu numpy
  GOOGLE_TENSOR_SDK_BETA=/path/to/litert_plugin_compiler.tar.gz \\
      pip install "ai-edge-litert-sdk-google-tensor==2.5.0"

The Python packages must match the app's LiteRT version (android/app/build.gradle.kts,
`liteRtVersion`): a model compiled by one version is not guaranteed to load in another.

Usage:
  python tools/npu/make_probe_model.py --out-dir assets/npu     # plain .tflite (CPU/GPU)
  python tools/npu/compile_tensor.py                            # probe models -> Tensor G5
  python tools/npu/compile_tensor.py --soc G5 G6 --models assets/npu/probe_16x9.tflite
"""
from __future__ import annotations

import argparse
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MODELS = [ROOT / "assets/npu/probe_16x9.tflite", ROOT / "assets/npu/probe_4x3.tflite"]


def compile_models(models: list[Path], socs: list[str], out_dir: Path, truncation: str) -> list[Path]:
    try:
        from ai_edge_litert.aot import aot_compile as aot_lib
        from ai_edge_litert.aot.vendors.google_tensor import target as gt
    except ImportError as exc:
        raise SystemExit("ai-edge-litert is not installed (see the setup at the top of this file).") from exc
    try:
        import ai_edge_litert_sdk_google_tensor  # noqa: F401  (the compiler plugin)
    except ImportError as exc:
        raise SystemExit(
            "The Google Tensor compiler is not installed. Install it with your SDK file:\n"
            "  GOOGLE_TENSOR_SDK_BETA=/path/to/litert_plugin_compiler.tar.gz "
            "pip install 'ai-edge-litert-sdk-google-tensor==2.5.0'"
        ) from exc

    written: list[Path] = []
    for model in models:
        if not model.is_file():
            raise SystemExit(f"Model not found: {model} (run tools/npu/make_probe_model.py first)")
        for soc in socs:
            soc_model = getattr(gt.SocModel, f"TENSOR_{soc.upper()}")
            target = gt.Target(soc_model=soc_model)
            kwargs = {"google_tensor_truncation_type": truncation} if truncation else {}
            with tempfile.TemporaryDirectory() as tmp:
                result = aot_lib.aot_compile(str(model), output_dir=tmp, target=[target], keep_going=True, **kwargs)
                print(result.compilation_report())  # partition stats: how much of the model runs on the NPU
                if result.failed_backends or not result.models_with_backend:
                    # One shape the NPU can't take must not stop the others (that is a result too).
                    print(f"FAILED: {model.name} -> {soc} (see the report above); continuing")
                    continue
                result.export(tmp, model_name=model.stem)
                produced = sorted(Path(tmp).glob(f"{model.stem}*.tflite"))
                if not produced:
                    print(f"FAILED: {model.name} -> {soc}: the compiler produced no model file; continuing")
                    continue
                pick = produced[0]
                dest = out_dir / f"{model.stem}_tensor_{soc.lower()}.tflite"
                shutil.copyfile(pick, dest)
                written.append(dest)
                print(f"{model.name} -> {dest.relative_to(ROOT) if dest.is_relative_to(ROOT) else dest} "
                      f"({dest.stat().st_size} bytes, truncation {truncation or 'default'})")
    return written


def main() -> None:
    ap = argparse.ArgumentParser(description="AOT-compile .tflite models for Google Tensor NPUs.")
    ap.add_argument("--models", type=Path, nargs="*", default=DEFAULT_MODELS)
    ap.add_argument("--soc", nargs="*", default=["G5"], help="G5 (Pixel 10), G6 (Pixel 11)")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "assets/npu")
    ap.add_argument("--truncation", default="half",
                    help="google_tensor_truncation_type: half (fp16, default), bfloat16, no_truncation, auto")
    args = ap.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    if not compile_models(args.models, args.soc, args.out_dir, args.truncation):
        sys.exit(1)


if __name__ == "__main__":
    main()
