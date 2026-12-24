# Vesper Cine — NPU Noise Reduction Tools (Phase 1C)

These scripts prepare data, train, evaluate, and export a small noise-reduction AI model for the **Pixel 10 (Tensor G5)** and **Tensor G6** NPU.

They are designed to run in **Google Colab** (free or paid GPU) so you don't need to install PyTorch locally.

> **Important licence rule:** Only train on **your own photos/bursts** captured with Vesper Cine (or genuinely permissive datasets like CC0/Apache-2.0). Do **not** use SIDD, FiveK, or other research-only / non-commercial datasets.

## Files in this folder

| File | What it does |
|---|---|
| `noise_model.py` | Calibrated Pixel 10 noise (assets/sensor_profiles) and the Generalised Anscombe Transform used by the GPU shaders. |
| `denoiser.py` | The AI noise reducer: Google Camera DNG -> quad, training patches with calibrated grain, the NPU-fast model (3 plain 3x3 convs, 8-bit), training, 8-bit export, evaluation, before/after pictures. |
| `train_denoiser.ipynb` | Colab notebook: trains, checks, exports and compiles the noise reducer for Tensor G5 (owner guide: `docs/NPU_TRAINING.md`). |
| `compile_tensor.py` / `compile_tensor.ipynb` | Compile any `.tflite` for the Tensor NPU (needs the owner's private Tensor SDK file). |
| `make_probe_model.py`, `make_probe_variants.py`, `probe_variants/` | NPU Probe test models (speed tests, docs/NPU_PLAN.md). |
| `eval_nr.py` | numpy port of the GPU chroma NR and quality scores (used by the tests). |
| `test_npu.py` | Unit tests (noise model, Anscombe, denoiser data path); run by `test/native/run_tests.sh`. |

Training photos stay in the owner's private Drive: **never commit them** (the repository is public).
