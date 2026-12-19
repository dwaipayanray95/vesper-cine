"""Evaluation helpers comparing NPU NR vs the current GPU chroma NR (clean.comp).

Ports clean.comp's 5x5 luma-guided cross-bilateral chroma NR to numpy so RMS
error vs truth and texture preservation can be measured on identical inputs.
"""
from __future__ import annotations

import argparse
from pathlib import Path
from typing import Tuple

import numpy as np

from noise_model import load_sensor_profile, noise_params_at_iso, synthesize_noise


def gpu_chroma_nr(
    rgb: np.ndarray,
    noise_s: float,
    noise_o: float,
    strength: float = 0.5,
    wb_gains: Tuple[float, float, float] = (1.0, 1.0, 1.0),
    shading_gain: float = 1.0,
) -> np.ndarray:
    """Exact numpy port of clean.comp's 5x5 cross-bilateral chroma NR."""
    rgb = np.asarray(rgb, dtype=np.float32)
    h, w, _ = rgb.shape
    g = np.asarray(wb_gains, dtype=np.float32) * shading_gain
    var = g * g * np.maximum(noise_s * np.maximum(rgb, 0.0) / g + noise_o, 1e-7)
    luma_var = 0.0625 * var[..., 0] + 0.125 * var[..., 1] + 0.0625 * var[..., 2] + 1e-12
    s = 2.0 * np.sqrt(luma_var) + 1e-4

    y0 = 0.25 * rgb[..., 0] + 0.5 * rgb[..., 1] + 0.25 * rgb[..., 2]
    pad = np.pad(rgb, ((2, 2), (2, 2), (0, 0)), mode="edge")
    chroma_sum = np.zeros_like(rgb)
    w_sum = np.zeros((h, w), dtype=np.float32)
    denom = 8.0 * s * s
    for dy in range(-2, 3):
        for dx in range(-2, 3):
            n = pad[2 + dy : 2 + dy + h, 2 + dx : 2 + dx + w]
            yn = 0.25 * n[..., 0] + 0.5 * n[..., 1] + 0.25 * n[..., 2]
            t = np.maximum(1.0 - (yn - y0) ** 2 / denom, 0.0)
            t = t * t
            wt = t * t
            chroma_sum += wt[..., None] * (n - yn[..., None])
            w_sum += wt
    avg_chroma = chroma_sum / np.maximum(w_sum[..., None], 1e-12)
    orig_chroma = rgb - y0[..., None]
    out_chroma = orig_chroma + strength * (avg_chroma - orig_chroma)
    return (y0[..., None] + out_chroma).astype(np.float32)


def rms_error(pred: np.ndarray, truth: np.ndarray) -> float:
    diff = np.asarray(pred, dtype=np.float64) - np.asarray(truth, dtype=np.float64)
    return float(np.sqrt(np.mean(diff * diff)))


def texture_score(pred: np.ndarray, truth: np.ndarray) -> float:
    """High-pass luma gradient ratio (1.0 = identical fine texture to truth)."""
    def grad_rms(img: np.ndarray) -> float:
        y = 0.25 * img[..., 0] + 0.5 * img[..., 1] + 0.25 * img[..., 2]
        gx = np.diff(y, axis=1)
        gy = np.diff(y, axis=0)
        return float(np.sqrt(0.5 * (np.mean(gx * gx) + np.mean(gy * gy))))
    denom = grad_rms(truth)
    return grad_rms(pred) / denom if denom > 1e-9 else 1.0


def main() -> None:
    ap = argparse.ArgumentParser(description="Benchmark NR quality against GPU clean.comp chroma NR.")
    ap.add_argument("--profile", type=Path, default=Path("assets/sensor_profiles/pixel10_cam0.json"))
    ap.add_argument("--iso", type=float, default=1919.0)
    args = ap.parse_args()

    profile = load_sensor_profile(args.profile)
    s, o = noise_params_at_iso(profile, args.iso)
    yy, xx = np.mgrid[0:128, 0:128].astype(np.float32)
    clean = np.stack([
        0.15 + 0.1 * np.sin(xx * 0.4) * np.cos(yy * 0.3),
        0.15 + 0.1 * np.sin(xx * 0.4) * np.cos(yy * 0.3),
        0.15 + 0.1 * np.sin(xx * 0.4) * np.cos(yy * 0.3),
    ], axis=-1)
    noisy = synthesize_noise(clean, s, o, rng=np.random.default_rng(7))
    gpu = gpu_chroma_nr(noisy, s, o, strength=0.5)
    print(f"ISO {args.iso:.0f} (S={s:.4g}, O={o:.4g})")
    print(f"  noisy:         RMS={rms_error(noisy, clean):.5f}  texture={texture_score(noisy, clean):.3f}")
    print(f"  GPU chroma NR: RMS={rms_error(gpu, clean):.5f}  texture={texture_score(gpu, clean):.3f}")


if __name__ == "__main__":
    main()
