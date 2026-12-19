"""Build tiny 3-conv NPU Probe models for Vesper Cine's fixed quad shapes.

Shapes:
  - 16:9 crop mode: [1, 1128, 2000, 4]
  - 4:3  crop mode: [1, 1504, 2000, 4]

Usage (in Google Colab or a Python env with torch + ai-edge-torch):
  python tools/npu/make_probe_model.py --out-dir probe_models
  # Once you have Google Tensor SDK beta access:
  python tools/npu/make_probe_model.py --out-dir probe_models --aot-target Tensor_G5
"""
from __future__ import annotations

import argparse
from pathlib import Path

SHAPES = {
    "16x9": (1, 1128, 2000, 4),
    "4x3": (1, 1504, 2000, 4),
}


def build_probe_tflite(shape: tuple[int, int, int, int], out_path: Path, aot_target: str | None) -> None:
    import torch
    import torch.nn as nn

    try:
        import ai_edge_torch
    except ImportError as exc:
        raise SystemExit(
            "ai-edge-torch is not installed. Run in Google Colab:\n"
            "  pip install torch ai-edge-torch"
        ) from exc

    class ProbeNet(nn.Module):
        def __init__(self, ch: int):
            super().__init__()
            self.net = nn.Sequential(
                nn.Conv2d(ch, 16, 3, padding=1),
                nn.ReLU(inplace=True),
                nn.Conv2d(16, 16, 3, padding=1),
                nn.ReLU(inplace=True),
                nn.Conv2d(16, ch, 3, padding=1),
            )

        def forward(self, x_nhwc: torch.Tensor) -> torch.Tensor:
            x = x_nhwc.permute(0, 3, 1, 2)
            y = x + self.net(x)
            return y.permute(0, 2, 3, 1)

    _, h, w, c = shape
    model = ProbeNet(c).eval()
    sample = torch.zeros((1, h, w, c), dtype=torch.float32)
    edge_model = ai_edge_torch.convert(model, (sample,))
    edge_model.export(str(out_path))
    print(f"Exported probe model: {out_path}  shape={list(shape)}")

    if aot_target:
        print(
            f"TODO(Tensor SDK): run LiteRT AOT compiler for target '{aot_target}' on {out_path}:\n"
            f"  litert_aot_compile --input={out_path} --output={out_path.with_suffix('.aot.tflite')} --target={aot_target}"
        )


def main() -> None:
    ap = argparse.ArgumentParser(description="Build tiny NPU Probe .tflite models.")
    ap.add_argument("--out-dir", type=Path, default=Path("probe_models"))
    ap.add_argument("--aot-target", type=str, default=None, help="e.g. Tensor_G5 or Tensor_G6")
    args = ap.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    for name, shape in SHAPES.items():
        build_probe_tflite(shape, args.out_dir / f"probe_{name}.tflite", args.aot_target)


if __name__ == "__main__":
    main()
