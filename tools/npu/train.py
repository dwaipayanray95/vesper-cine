"""Training scaffold for Vesper Cine NPU noise reduction (Phase 1C).

Data source rule:
  Use ONLY your own base-ISO static DNG bursts captured with Vesper Cine's DNG
  writer (averaged to reduce noise and downsampled to half-res quad layout).
  Do NOT use non-commercial / research-only datasets (SIDD, FiveK, etc.).

Intended to run in Google Colab with a GPU:
  pip install torch numpy rawpy
  python tools/npu/train.py --data /content/vesper_bursts --out /content/vesper_nr.pt
"""
from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np

from noise_model import load_sensor_profile, noise_params_at_iso, synthesize_anscombe_pair


def average_dng_burst_to_quad(dng_paths: list[Path]) -> np.ndarray:
    """Average a static base-ISO DNG burst and downsample to RGBA-like quad RGB."""
    try:
        import rawpy
    except ImportError as exc:
        raise SystemExit("rawpy is required to read DNG bursts: pip install rawpy") from exc

    acc = None
    for p in dng_paths:
        with rawpy.imread(str(p)) as raw:
            bayer = raw.raw_image_visible.astype(np.float32)
            black = float(np.mean(raw.black_level_per_channel))
            white = float(raw.white_level)
            norm = np.clip((bayer - black) / max(white - black, 1.0), 0.0, 1.0)
            h, w = (norm.shape[0] // 2) * 2, (norm.shape[1] // 2) * 2
            norm = norm[:h, :w]
            # RGGB quad layout -> (H/2, W/2, 3) using (R, mean(Gr, Gb), B).
            r = norm[0::2, 0::2]
            g = 0.5 * (norm[0::2, 1::2] + norm[1::2, 0::2])
            b = norm[1::2, 1::2]
            quad = np.stack([r, g, b], axis=-1)
            acc = quad if acc is None else (acc + quad)
    assert acc is not None
    return (acc / len(dng_paths)).astype(np.float32)


def train(args: argparse.Namespace) -> None:
    import torch
    import torch.nn as nn
    from model import VesperNrUNet, count_parameters

    profile = load_sensor_profile(args.profile)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    model = VesperNrUNet(in_ch=args.channels, out_ch=4, base_ch=args.base_ch).to(device)
    print(f"VesperNrUNet parameters: {count_parameters(model):,} (device={device})")

    # Load burst folders if provided; otherwise run a smoke step with synthetic patches.
    burst_dirs = sorted(p for p in args.data.iterdir() if p.is_dir()) if args.data and args.data.exists() else []
    targets: list[np.ndarray] = []
    for bd in burst_dirs:
        dngs = sorted(bd.glob("*.dng"))
        if len(dngs) >= 2:
            targets.append(average_dng_burst_to_quad(dngs))
    if not targets:
        print("No DNG burst folders found — running synthetic scaffold check only.")
        rng = np.random.default_rng(42)
        targets.append(rng.uniform(0.02, 0.85, size=(256, 256, 3)).astype(np.float32))

    opt = torch.optim.AdamW(model.parameters(), lr=args.lr)
    loss_fn = nn.L1Loss()
    rng = np.random.default_rng(0)
    isos = [float(e["iso"]) for e in profile["shotNoise"]]

    for epoch in range(1, args.epochs + 1):
        clean_rgb = targets[epoch % len(targets)]
        h, w, _ = clean_rgb.shape
        ph = min(args.patch, h)
        pw = min(args.patch, w)
        y0 = int(rng.integers(0, max(1, h - ph + 1)))
        x0 = int(rng.integers(0, max(1, w - pw + 1)))
        patch = clean_rgb[y0 : y0 + ph, x0 : x0 + pw]
        iso = float(rng.choice(isos))
        s, o = noise_params_at_iso(profile, iso)
        noisy_gat, clean_gat = synthesize_anscombe_pair(patch, s, o, rng=rng)

        alpha = np.full((ph, pw, 1), 0.1, dtype=np.float32)
        inp = np.concatenate([noisy_gat, alpha], axis=-1)
        tgt = np.concatenate([clean_gat, alpha], axis=-1)
        if args.channels == 5:
            sigma_map = np.full((ph, pw, 1), float(np.sqrt(s * 0.18 + o)), dtype=np.float32)
            inp = np.concatenate([inp, sigma_map], axis=-1)

        xt = torch.from_numpy(inp.transpose(2, 0, 1)).unsqueeze(0).to(device)
        yt = torch.from_numpy(tgt.transpose(2, 0, 1)).unsqueeze(0).to(device)

        opt.zero_grad()
        pred = model(xt)
        loss = loss_fn(pred, yt)
        loss.backward()
        opt.step()
        if epoch == 1 or epoch % max(1, args.epochs // 5) == 0:
            print(f"epoch {epoch:4d}/{args.epochs}  ISO={iso:6.0f}  L1={loss.item():.5f}")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    torch.save({"state_dict": model.state_dict(), "in_ch": args.channels, "base_ch": args.base_ch}, args.out)
    print(f"Saved checkpoint: {args.out}")


def main() -> None:
    ap = argparse.ArgumentParser(description="Train VesperNrUNet on base-ISO DNG burst targets.")
    ap.add_argument("--data", type=Path, default=None, help="Directory of static burst subfolders with .dng files")
    ap.add_argument("--profile", type=Path, default=Path("assets/sensor_profiles/pixel10_cam0.json"))
    ap.add_argument("--out", type=Path, default=Path("vesper_nr.pt"))
    ap.add_argument("--epochs", type=int, default=5)
    ap.add_argument("--patch", type=int, default=128)
    ap.add_argument("--base-ch", type=int, default=32)
    ap.add_argument("--channels", type=int, choices=[4, 5], default=4)
    ap.add_argument("--lr", type=float, default=2e-4)
    train(ap.parse_args())


if __name__ == "__main__":
    main()
