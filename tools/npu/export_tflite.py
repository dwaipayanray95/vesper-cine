"""Export a trained VesperNrUNet checkpoint to .tflite via AI Edge Torch.

Usage (in Google Colab):
  pip install torch ai-edge-torch
  python tools/npu/export_tflite.py --ckpt vesper_nr.pt --out vesper_nr_16x9.tflite --height 1128 --width 2000
"""
from __future__ import annotations

import argparse
from pathlib import Path


def main() -> None:
    ap = argparse.ArgumentParser(description="Export VesperNrUNet to .tflite (and optional Tensor AOT).")
    ap.add_argument("--ckpt", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--height", type=int, default=1128)
    ap.add_argument("--width", type=int, default=2000)
    ap.add_argument("--aot-target", type=str, default=None, help="e.g. Tensor_G5 or Tensor_G6")
    args = ap.parse_args()

    import torch
    from model import NHWCWrapper, VesperNrUNet

    try:
        import ai_edge_torch
    except ImportError as exc:
        raise SystemExit(
            "ai-edge-torch is not installed. Run in Google Colab:\n"
            "  pip install torch ai-edge-torch"
        ) from exc

    ck = torch.load(args.ckpt, map_location="cpu")
    in_ch = int(ck.get("in_ch", 4))
    base_ch = int(ck.get("base_ch", 32))
    core = VesperNrUNet(in_ch=in_ch, out_ch=4, base_ch=base_ch).eval()
    core.load_state_dict(ck["state_dict"])
    wrapper = NHWCWrapper(core).eval()

    sample = torch.zeros((1, args.height, args.width, in_ch), dtype=torch.float32)
    edge_model = ai_edge_torch.convert(wrapper, (sample,))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    edge_model.export(str(args.out))
    print(f"Exported TFLite model: {args.out}  input=[1, {args.height}, {args.width}, {in_ch}]")

    if args.aot_target:
        print(
            f"TODO(Tensor SDK): compile AOT for '{args.aot_target}' once Google Tensor SDK beta is active:\n"
            f"  litert_aot_compile --input={args.out} --output={args.out.with_suffix('.aot.tflite')} --target={args.aot_target}"
        )


if __name__ == "__main__":
    main()
