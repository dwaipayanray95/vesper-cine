"""Build tiny 3-conv residual NPU Probe .tflite models with plain TensorFlow.

Shapes (fixed, NHWC):
  - 16:9 crop mode: [1, 1128, 2000, 4]
  - 4:3  crop mode: [1, 1504, 2000, 4]

Usage:
  pip install tensorflow
  python tools/npu/make_probe_model.py --out-dir assets/npu
  # Also emit fp16-weight variants:
  python tools/npu/make_probe_model.py --out-dir assets/npu --fp16
  # Once you have Google Tensor SDK beta access:
  python tools/npu/make_probe_model.py --out-dir assets/npu --aot-target Tensor_G5
"""
from __future__ import annotations

import argparse
from pathlib import Path

SHAPES = {
    "16x9": (1, 1128, 2000, 4),
    "4x3": (1, 1504, 2000, 4),
}


def build_probe_tflite(
    shape: tuple[int, int, int, int],
    out_path: Path,
    *,
    fp16: bool = False,
    aot_target: str | None = None,
) -> None:
    try:
        import tensorflow as tf
    except ImportError as exc:
        raise SystemExit(
            "tensorflow is not installed. Install it with:\n"
            "  pip install tensorflow"
        ) from exc

    _, h, w, c = shape
    inp = tf.keras.Input(shape=(h, w, c), batch_size=1, dtype=tf.float32, name="input")
    x = tf.keras.layers.Conv2D(16, 3, padding="same", activation="relu", name="conv1")(inp)
    x = tf.keras.layers.Conv2D(16, 3, padding="same", activation="relu", name="conv2")(x)
    delta = tf.keras.layers.Conv2D(c, 3, padding="same", name="conv3")(x)
    out = tf.keras.layers.Add(name="residual_add")([inp, delta])
    model = tf.keras.Model(inputs=inp, outputs=out, name=f"vesper_probe_{h}x{w}")

    converter = tf.lite.TFLiteConverter.from_keras_model(model)
    if fp16:
        converter.optimizations = [tf.lite.Optimize.DEFAULT]
        converter.target_spec.supported_types = [tf.float16]
    tflite_bytes = converter.convert()
    out_path.write_bytes(tflite_bytes)
    print(f"Exported probe model: {out_path}  shape={list(shape)}  fp16={fp16}  size={len(tflite_bytes)} bytes")

    if aot_target:
        print(
            f"TODO(Tensor SDK): run LiteRT AOT compiler for target '{aot_target}' on {out_path}:\n"
            f"  litert_aot_compile --input={out_path} --output={out_path.with_suffix('.aot.tflite')} --target={aot_target}"
        )


def main() -> None:
    ap = argparse.ArgumentParser(description="Build tiny NPU Probe .tflite models with TensorFlow.")
    ap.add_argument("--out-dir", type=Path, default=Path("assets/npu"))
    ap.add_argument("--fp16", action="store_true", help="Also emit fp16-quantized variants.")
    ap.add_argument("--aot-target", type=str, default=None, help="e.g. Tensor_G5 or Tensor_G6")
    args = ap.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    for name, shape in SHAPES.items():
        build_probe_tflite(shape, args.out_dir / f"probe_{name}.tflite", fp16=False, aot_target=args.aot_target)
        if args.fp16:
            build_probe_tflite(shape, args.out_dir / f"probe_{name}_fp16.tflite", fp16=True, aot_target=args.aot_target)


if __name__ == "__main__":
    main()
