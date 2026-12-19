"""Unit tests for Vesper Cine NPU noise model, Anscombe round trip, and GPU chroma NR port."""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

from eval_nr import gpu_chroma_nr, rms_error, texture_score
from noise_model import (
    effective_ab,
    gat_forward,
    gat_inverse,
    load_sensor_profile,
    noise_params_at_iso,
    synthesize_noise,
)


def main() -> None:
    profile_path = ROOT / "assets" / "sensor_profiles" / "pixel10_cam0.json"
    profile = load_sensor_profile(profile_path)

    # 1. Anscombe round trip (fp32 and fp16) across representative ISOs and shading gains.
    x = np.linspace(0.0, 1.0, 256, dtype=np.float32).reshape(16, 16, 1)
    x = np.repeat(x, 3, axis=-1)
    max_fp32 = 0.0
    max_fp16 = 0.0
    for iso in (30.0, 239.0, 959.0, 7515.0):
        s, o = noise_params_at_iso(profile, iso)
        for shade in (1.0, 2.0):
            a, b = effective_ab(s, o, wb_gains=(1.8, 1.0, 1.5), shading_gain=shade)
            z = gat_forward(x, a, b)
            rec32 = gat_inverse(z, a, b)
            rec16 = gat_inverse(z.astype(np.float16).astype(np.float32), a, b)
            max_fp32 = max(max_fp32, float(np.max(np.abs(rec32 - x))))
            max_fp16 = max(max_fp16, float(np.max(np.abs(rec16 - x))))
    assert max_fp32 < 1e-4, f"GAT fp32 round-trip error too high: {max_fp32}"
    assert max_fp16 < 5e-3, f"GAT fp16 round-trip error too high: {max_fp16}"

    # 2. Variance stabilisation: noise std in the Anscombe domain should be ~= 1.
    s, o = noise_params_at_iso(profile, 1919.0)
    a, b = effective_ab(s, o, wb_gains=(1.6, 1.0, 1.4), shading_gain=1.5)
    rng = np.random.default_rng(123)
    for level in (0.05, 0.2, 0.6):
        flat = np.full((128, 128, 3), level, dtype=np.float32)
        noisy = synthesize_noise(flat, s, o, wb_gains=(1.6, 1.0, 1.4), shading_gain=1.5, rng=rng)
        z = gat_forward(noisy, a, b)
        stds = np.std(z, axis=(0, 1))
        assert np.all((stds > 0.85) & (stds < 1.15)), f"GAT std not ~1 at level {level}: {stds}"

    # 3. GPU chroma NR port reduces chroma RMS on a flat noisy patch while leaving luma intact.
    flat = np.full((64, 64, 3), 0.18, dtype=np.float32)
    noisy = synthesize_noise(flat, s, o, rng=rng)
    cleaned = gpu_chroma_nr(noisy, s, o, strength=1.0)
    assert rms_error(cleaned, flat) < rms_error(noisy, flat), "GPU chroma NR should reduce RMS on flat patch"
    y_noisy = 0.25 * noisy[..., 0] + 0.5 * noisy[..., 1] + 0.25 * noisy[..., 2]
    y_clean = 0.25 * cleaned[..., 0] + 0.5 * cleaned[..., 1] + 0.25 * cleaned[..., 2]
    assert float(np.max(np.abs(y_noisy - y_clean))) < 1e-5, "GPU chroma NR must not alter luma"
    tex = texture_score(cleaned, noisy)
    assert tex > 0.9, f"Expected near-1 texture score on flat patch, got {tex}"

    print(f"all NPU tool tests passed (GAT round-trip max fp32={max_fp32:.2e}, fp16={max_fp16:.4f})")


if __name__ == "__main__":
    main()
