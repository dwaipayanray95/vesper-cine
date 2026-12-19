# Vesper Cine — NPU Noise Reduction Tools (Phase 1C)

These scripts prepare data, train, evaluate, and export a small noise-reduction AI model for the **Pixel 10 (Tensor G5)** and **Tensor G6** NPU.

They are designed to run in **Google Colab** (free or paid GPU) so you don't need to install PyTorch locally.

> **Important licence rule:** Only train on **your own photos/bursts** captured with Vesper Cine (or genuinely permissive datasets like CC0/Apache-2.0). Do **not** use SIDD, FiveK, or other research-only / non-commercial datasets.

## Files in this folder

| File | What it does |
|---|---|
| `noise_model.py` | Loads `assets/sensor_profiles/pixel10_cam0.json`, implements the exact same Generalised Anscombe Transform (GAT) as the GPU shaders (`npu_pack.comp` / `npu_unpack.comp`), and adds realistic Pixel 10 sensor noise. |
| `model.py` | A small U-Net (~0.5 M parameters) built only from fast, fp16-friendly NPU ops (`conv`, `relu`, `add`, `concat`, bilinear/nearest resize, `pixel_shuffle`). |
| `make_probe_model.py` | Builds tiny 3-conv test models for **NPU Probe** at the app's exact crop shapes (`[1, 1128, 2000, 4]` for 16:9 and `[1, 1504, 2000, 4]` for 4:3) and prints the command to AOT-compile them for `Tensor_G5`. |
| `train.py` | Training script: takes averaged clean base-ISO quad frames, adds synthetic noise across ISOs, and trains the U-Net in the Anscombe domain. |
| `export_tflite.py` | Converts a trained PyTorch checkpoint to `.tflite` using AI Edge Torch, then optionally AOT-compiles it for Tensor G5/G6 once you have Google Tensor SDK access. |
| `eval_nr.py` | Compares a denoised result against the current GPU chroma NR (`clean.comp` ported to numpy) using RMS error vs truth and a texture-preservation score. |
| `test_npu.py` | Unit tests for the noise model, Anscombe round trip (fp32 + fp16), variance stabilisation, and the numpy chroma NR port. Runs automatically in `test/native/run_tests.sh`. |

## Step-by-step guide (for Google Colab)

### 1. Capture clean training bursts on your Pixel 10
- Put the phone on a **tripod** (completely still).
- Open Vesper Cine at **base ISO** (ISO 30–59) in good light.
- Capture a short static burst of **8–16 DNGs** per scene using **Settings › Developer › Calibration Frame** (saved to `Download/Vesper Calibration`).
- Aim for ~30–100 varied scenes (faces, fabric, foliage, brick, dark shadows, bright skies).
- Upload the DNG folders to your Google Drive.

### 2. Run training in Google Colab
```bash
pip install torch numpy rawpy ai-edge-torch
python tools/npu/train.py --data /content/drive/MyDrive/vesper_bursts --out /content/vesper_nr.pt --epochs 50
```

### 3. Evaluate against the current GPU noise reduction
```bash
python tools/npu/eval_nr.py --profile assets/sensor_profiles/pixel10_cam0.json
```

### 4. Export `.tflite` (and AOT-compile for Tensor G5/G6)
```bash
python tools/npu/export_tflite.py --ckpt /content/vesper_nr.pt --out vesper_nr_16x9.tflite --height 1128 --width 2000
```
Once Google approves your **LiteRT Google Tensor SDK beta** sign-up, add `--aot-target Tensor_G5` to compile the model ahead of time for the Pixel 10 NPU. Models ship to the app via a **Google Play AI Pack** (not sideloaded APKs).

### 5. Build the tiny NPU Probe model (Phase 1A)
```bash
python tools/npu/make_probe_model.py --out-dir probe_models
```
This creates `probe_16x9.tflite` (`[1, 1128, 2000, 4]`) and `probe_4x3.tflite` (`[1, 1504, 2000, 4]`).
