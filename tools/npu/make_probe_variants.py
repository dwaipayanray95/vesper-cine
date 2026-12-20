"""Second NPU test: the same kind of work in different model shapes.

The first probe (a 3-conv net on the full 2000x1128 quad picture, float32) ran
fully on the Pixel 10 NPU at ~41 ms compute + ~28 ms to read the float32
output: a worst case. These variants show which shape a real denoiser should
take. All use the 16:9 quad shape [1, 1128, 2000, 4].

  base_f32   the first probe again (reference)
  base_i8    same, 8-bit integers (input/output int8 too: 4x less to copy)
  s2d_f32    pixel-unshuffle 2x2 first (564x1000x16), 3 convs at 32 channels, shuffle back
  s2d_i8     same, 8-bit
  unet_f32   small U-Net: unshuffle, 2 levels down (to 141x250), back up, skips
  unet_i8    same, 8-bit

Writes tools/npu/probe_variants/probe_16x9_<name>.tflite (plain models). Compile them for the
NPU with tools/npu/compile_tensor.ipynb (it compiles everything in that folder);
the compiled ones go to assets/npu/ and NPU Probe times each one on the NPU.

Usage: python tools/npu/make_probe_variants.py
"""
from __future__ import annotations

from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "tools/npu/probe_variants"
H, W, C = 1128, 2000, 4


def build(name: str):
    import tensorflow as tf

    L = tf.keras.layers
    inp = tf.keras.Input(shape=(H, W, C), batch_size=1, name="input")
    if name == "base":
        x = L.Conv2D(16, 3, padding="same", activation="relu")(inp)
        x = L.Conv2D(16, 3, padding="same", activation="relu")(x)
        x = L.Conv2D(C, 3, padding="same")(x)
        out = L.Add()([inp, x])
    elif name == "s2d":
        s = L.Lambda(lambda t: tf.nn.space_to_depth(t, 2))(inp)  # 564x1000x16
        x = L.Conv2D(32, 3, padding="same", activation="relu")(s)
        x = L.Conv2D(32, 3, padding="same", activation="relu")(x)
        x = L.Conv2D(16, 3, padding="same")(x)
        x = L.Add()([s, x])
        out = L.Lambda(lambda t: tf.nn.depth_to_space(t, 2))(x)
    elif name == "unet":
        s = L.Lambda(lambda t: tf.nn.space_to_depth(t, 2))(inp)  # 564x1000x16
        e1 = L.Conv2D(24, 3, padding="same", activation="relu")(s)
        d1 = L.Conv2D(48, 3, strides=2, padding="same", activation="relu")(e1)  # 282x500
        d2 = L.Conv2D(64, 3, strides=2, padding="same", activation="relu")(d1)  # 141x250
        b = L.Conv2D(64, 3, padding="same", activation="relu")(d2)
        u1 = L.UpSampling2D(2, interpolation="nearest")(b)
        u1 = L.Concatenate()([u1, d1])
        u1 = L.Conv2D(48, 3, padding="same", activation="relu")(u1)
        u2 = L.UpSampling2D(2, interpolation="nearest")(u1)
        u2 = L.Concatenate()([u2, e1])
        u2 = L.Conv2D(24, 3, padding="same", activation="relu")(u2)
        x = L.Conv2D(16, 3, padding="same")(u2)
        x = L.Add()([s, x])
        out = L.Lambda(lambda t: tf.nn.depth_to_space(t, 2))(x)
    else:
        raise ValueError(name)
    return tf.keras.Model(inp, out)


def convert(model, int8: bool) -> bytes:
    import tensorflow as tf

    conv = tf.lite.TFLiteConverter.from_keras_model(model)
    if int8:
        rng = np.random.default_rng(0)

        def rep():
            for _ in range(4):
                yield [rng.random((1, H, W, C), dtype=np.float32)]

        conv.optimizations = [tf.lite.Optimize.DEFAULT]
        conv.representative_dataset = rep
        conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
        conv.inference_input_type = tf.int8
        conv.inference_output_type = tf.int8
    return conv.convert()


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    for name in ("base", "s2d", "unet"):
        model = build(name)
        for int8 in (False, True):
            path = OUT / f"probe_16x9_{name}_{'i8' if int8 else 'f32'}.tflite"
            path.write_bytes(convert(model, int8))
            print(f"{path.relative_to(ROOT)}: {path.stat().st_size} bytes, {model.count_params()} params")


if __name__ == "__main__":
    main()
