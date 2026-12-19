"""Pixel 10 sensor noise model and Generalised Anscombe Transform (GAT).

Matches android/app/src/main/cpp/shaders/npu_pack.comp and npu_unpack.comp
exactly so models trained in Python behave identically on the phone.
"""
from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Tuple

import numpy as np


def load_sensor_profile(path: str | Path) -> dict:
    """Load a vesper-sensor-profile/1 JSON file."""
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    if data.get("format") != "vesper-sensor-profile/1":
        raise ValueError(f"Unsupported sensor profile format: {data.get('format')}")
    return data


def _interp_log_iso(entries: list[dict], key: str, iso: float) -> float:
    pts = sorted(((float(e["iso"]), float(e[key])) for e in entries), key=lambda p: p[0])
    if not pts:
        raise ValueError(f"No entries for key '{key}'")
    if iso <= pts[0][0]:
        return pts[0][1]
    if iso >= pts[-1][0]:
        return pts[-1][1]
    log_iso = math.log(max(iso, 1.0))
    for (i0, v0), (i1, v1) in zip(pts, pts[1:]):
        if i0 <= iso <= i1:
            t = (log_iso - math.log(i0)) / (math.log(i1) - math.log(i0))
            return v0 + t * (v1 - v0)
    return pts[-1][1]


def noise_params_at_iso(profile: dict, iso: float) -> Tuple[float, float]:
    """Return calibrated (S, O) for the requested ISO (in normalised raw units)."""
    s = _interp_log_iso(profile["shotNoise"], "S", iso)
    o = _interp_log_iso(profile["darkNoise"], "O", iso)
    return s, max(o, 1e-7)


def effective_ab(
    noise_s: float,
    noise_o: float,
    wb_gains: Tuple[float, float, float] = (1.0, 1.0, 1.0),
    shading_gain: float | np.ndarray = 1.0,
) -> Tuple[np.ndarray, np.ndarray]:
    """Effective (a, b) in Var(x) = a*x + b for white-balanced, shaded RGB."""
    g = np.asarray(wb_gains, dtype=np.float32) * np.asarray(shading_gain, dtype=np.float32)
    a = noise_s * g
    b = np.maximum(noise_o * g * g, 1e-7)
    return a.astype(np.float32), b.astype(np.float32)


def gat_forward(x: np.ndarray, a: np.ndarray, b: np.ndarray) -> np.ndarray:
    """Generalised Anscombe Transform so noise sigma ~= 1 everywhere."""
    x = np.asarray(x, dtype=np.float32)
    a = np.asarray(a, dtype=np.float32)
    b = np.asarray(b, dtype=np.float32)
    use_gat = a > 1e-8
    a_safe = np.where(use_gat, a, 1.0)
    gat = (2.0 / a_safe) * np.sqrt(np.maximum(a_safe * x + 0.375 * a_safe * a_safe + b, 0.0))
    lin = x / np.sqrt(np.maximum(b, 1e-12))
    return np.where(use_gat, gat, lin).astype(np.float32)


def gat_inverse(
    z: np.ndarray,
    a: np.ndarray,
    b: np.ndarray,
    *,
    exact: bool = False,
) -> np.ndarray:
    """Invert the Generalised Anscombe Transform.

    When exact=True, applies the algebraic inverse (exact for noise-free values,
    used for forward/inverse round-trip tests).
    When exact=False (default), implements the closed-form unbiased inverse of
    Mäkitalo & Foi (2013), "Optimal Inversion of the Generalized Anscombe
    Transformation for Poisson-Gaussian Noise", IEEE TIP 22(10), matching
    android/app/src/main/cpp/shaders/npu_unpack.comp.
    With z = (2/a)*sqrt(a*x + 3/8*a^2 + b), D = z directly in Poisson units.
    """
    z = np.asarray(z, dtype=np.float32)
    a = np.asarray(a, dtype=np.float32)
    b = np.asarray(b, dtype=np.float32)
    use_gat = a > 1e-8
    a_safe = np.where(use_gat, a, 1.0)
    if exact:
        t = 0.5 * a_safe * np.maximum(z, 0.0)
        gat = np.maximum((t * t - 0.375 * a_safe * a_safe - b) / a_safe, 0.0)
    else:
        sigma2 = b / (a_safe * a_safe)
        d = np.maximum(z, 0.0)
        d_min = 2.0 * np.sqrt(0.375 + sigma2)
        d_safe = np.where(d > d_min, d, np.maximum(d_min, 1e-6))
        inv_d = 1.0 / d_safe
        inv_d2 = inv_d * inv_d
        sqrt32 = math.sqrt(1.5)
        yp = (
            0.25 * d_safe * d_safe
            + 0.25 * sqrt32 * inv_d
            - 1.375 * inv_d2
            + 0.625 * sqrt32 * inv_d2 * inv_d
            - 0.125
            - sigma2
        )
        gat = np.where(d > d_min, np.maximum(a_safe * yp, 0.0), 0.0)
    lin = np.maximum(z * np.sqrt(np.maximum(b, 1e-12)), 0.0)
    return np.where(use_gat, gat, lin).astype(np.float32)


def synthesize_noise(
    clean_rgb: np.ndarray,
    noise_s: float,
    noise_o: float,
    wb_gains: Tuple[float, float, float] = (1.0, 1.0, 1.0),
    shading_gain: float | np.ndarray = 1.0,
    rng: np.random.Generator | None = None,
) -> np.ndarray:
    """Add heteroscedastic Gaussian noise matching Var(x) = a*x + b."""
    if rng is None:
        rng = np.random.default_rng(0)
    x = np.asarray(clean_rgb, dtype=np.float32)
    a, b = effective_ab(noise_s, noise_o, wb_gains=wb_gains, shading_gain=shading_gain)
    var = np.maximum(a * np.maximum(x, 0.0) + b, 1e-12)
    noisy = x + rng.standard_normal(size=x.shape).astype(np.float32) * np.sqrt(var)
    return np.clip(noisy, 0.0, 1.0).astype(np.float32)


def synthesize_anscombe_pair(
    clean_rgb: np.ndarray,
    noise_s: float,
    noise_o: float,
    wb_gains: Tuple[float, float, float] = (1.0, 1.0, 1.0),
    shading_gain: float | np.ndarray = 1.0,
    rng: np.random.Generator | None = None,
) -> Tuple[np.ndarray, np.ndarray]:
    """Return (noisy_gat, clean_gat) in the Anscombe domain with unit noise."""
    a, b = effective_ab(noise_s, noise_o, wb_gains=wb_gains, shading_gain=shading_gain)
    noisy_rgb = synthesize_noise(clean_rgb, noise_s, noise_o, wb_gains, shading_gain, rng=rng)
    return gat_forward(noisy_rgb, a, b), gat_forward(clean_rgb, a, b)
