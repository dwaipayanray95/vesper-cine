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
            rec32 = gat_inverse(z, a, b, exact=True)
            rec16 = gat_inverse(z.astype(np.float16).astype(np.float32), a, b, exact=True)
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

    # 4. Unbiased Mäkitalo & Foi inverse: mean preservation on a flat dark patch
    #    after ideal denoising (E[gat_forward(noisy)] -> gat_inverse).
    #    Express the limit relative to noise (bias < 0.03 * sigma_DN), plus keep
    #    the absolute < 0.1 DN limit at ISO 30 / 16 DN.
    bias_rng = np.random.default_rng(42)
    max_bias_dn = 0.0
    max_bias_sigma = 0.0
    bias_summary: list[str] = []
    for iso, dn_level, abs_limit_dn in ((30.0, 16.0, 0.1), (7515.0, 64.0, None)):
        s_i, o_i = noise_params_at_iso(profile, iso)
        a_i, b_i = effective_ab(s_i, o_i, wb_gains=(1.0, 1.0, 1.0), shading_gain=1.0)
        dark_val = dn_level / 959.0
        var = np.maximum(a_i * dark_val + b_i, 1e-12)
        sigma_dn = float(np.max(np.sqrt(var))) * 959.0
        noisy_dark = dark_val + bias_rng.standard_normal(size=(256, 256, 3)).astype(np.float32) * np.sqrt(var)
        z_denoised = np.full_like(noisy_dark, np.mean(gat_forward(noisy_dark, a_i, b_i), axis=(0, 1), keepdims=True))
        rec_dark = gat_inverse(z_denoised, a_i, b_i)
        bias_dn = float(np.max(np.abs(np.mean(rec_dark, axis=(0, 1)) - dark_val))) * 959.0
        bias_sigma = bias_dn / max(sigma_dn, 1e-6)
        max_bias_dn = max(max_bias_dn, bias_dn)
        max_bias_sigma = max(max_bias_sigma, bias_sigma)
        bias_summary.append(f"ISO {int(iso)}@{int(dn_level)}DN: {bias_dn:.4f} DN ({bias_sigma:.4f} sigma)")
        assert bias_sigma < 0.03, (
            f"Unbiased GAT inverse bias too high at ISO {iso} ({dn_level} DN): "
            f"{bias_dn:.4f} DN ({bias_sigma:.4f} sigma, limit 0.03 sigma)"
        )
        if abs_limit_dn is not None:
            assert bias_dn < abs_limit_dn, (
                f"Unbiased GAT inverse bias too high at ISO {iso} ({dn_level} DN): "
                f"{bias_dn:.4f} DN (limit {abs_limit_dn:.2f} DN)"
            )

    # 5. Denoiser data path (tools/npu/denoiser.py; numpy only, no TensorFlow).
    import denoiser as dn

    zt = np.random.default_rng(3).random((37, 41, 4)).astype(np.float32) * 100
    naive = np.zeros_like(zt)
    pad = np.pad(zt, ((2, 2), (2, 2), (0, 0)), mode="edge")
    for yy in range(zt.shape[0]):
        for xx in range(zt.shape[1]):
            naive[yy, xx] = pad[yy:yy + 5, xx:xx + 5].mean(axis=(0, 1))
    assert np.max(np.abs(dn.box_mean(zt) - naive)) < 1e-3, "box mean differs from the naive 5x5 mean"
    mi = dn.model_input(zt)
    assert mi.min() >= -dn.HP_MAX and mi.max() <= dn.HP_MAX, "model input not clipped to +-HP_MAX"
    flat_img = dn.CleanImage("flat", np.full((300, 300, 4), 0.2, np.float16), 30.0, (2.0, 1.0, 1.6), 1)
    smp = dn.Sampler([flat_img], profile, patch=64, rng=np.random.default_rng(4))
    xs, ys = smp.sample(8)
    assert xs.shape == (8, 64, 64, 4) and ys.shape == xs.shape
    # Flat scene: the grain to predict is the added noise, sigma ~1 in the Anscombe domain.
    assert 0.8 < float(np.std(ys)) < 1.25, f"training target grain std {np.std(ys):.3f}, expected ~1"

    print(
        f"all NPU tool tests passed (GAT round-trip max fp32={max_fp32:.2e}, "
        f"fp16={max_fp16:.4f}, dark bias max={max_bias_dn:.4f} DN / {max_bias_sigma:.4f} sigma; "
        + ", ".join(bias_summary)
        + ")"
    )


if __name__ == "__main__":
    main()
