# Vesper Cine — NPU Noise Reduction Plan

This document records the full roadmap for running noise reduction (and later computational video offloads) on the Google Tensor NPU (Pixel 10 / Tensor G5 and G6).

## Background

- Google Tensor NPU access for third-party apps = **LiteRT "Google Tensor SDK" beta**, Tensor **G5 (Pixel 10) and G6 only**, **AOT-compiled models only** (no on-device compile), sign-up required (owner does this), runtime Maven artifact `com.google.ai.edge.litert:litert-npu-runtime-google-tensor` (LiteRT >= 2.3.0), models delivered via a **Google Play AI Pack**; sideloaded APKs are not a documented path. Load with `CompiledModel.create(..., Options(Accelerator.NPU, Accelerator.GPU))`. Docs: https://developers.google.com/edge/litert/next/npu . Known problem: the model can **silently fall back to CPU** (https://github.com/google-ai-edge/LiteRT/issues/11251) — we must detect it.
- Until the owner signs up and compiles a model for Tensor, everything runs with any `.tflite` on CPU/GPU (or the built-in identity stand-in when LiteRT isn't compiled in), and switches to the NPU model once one exists.
- Current GPU pipeline (Pixel 10, 1080p, 30 fps budget 33.3 ms, everything on ~28 ms): unpack 1.3 -> HQ 10.3 -> align 4.8 -> **clean.comp 7.6** (hot-pixel clamp, chroma NR = luma-guided 5x5 cross-bilateral on chroma only, temporal NR = motion-adaptive recursive filter with aligned history) -> render 4.4 ms. **There is no spatial luma NR today** — the NPU's job is better NR (spatial luma + chroma), not only saving GPU time. Quad image = half-res RGBA16F (R, Gr, Gb, B), ~2000x1128 for 16:9, alpha = 0.1 * shading gain (1 = clipped). Noise model per channel: variance = S*x + O (white-balanced, * shading gain), from SENSOR_NOISE_PROFILE scaled by the calibrated factors (`engineNoise`).

## Phases

### Phase 0 — owner (not agent)
Sign up for the Tensor SDK beta; keep the Play internal test track working; later capture training DNGs (see 1C).

### Phase 1A — NPU runtime + probe
- Add LiteRT (CompiledModel API) to the app. Prefer the native C++ API from `native_bridge` side code in a new `npu_runner.{h,cpp}` (own thread, never the camera or submit thread); if only the Kotlin API is usable, run it on a dedicated Kotlin thread and exchange `AHardwareBuffer`s with native via JNI. Keep LiteRT code compiling out cleanly (stubs in `test/native/android_stubs/` copied from real headers only).
- Add the `litert-npu-runtime-google-tensor` dependency only if it resolves from public Maven without breaking the build; otherwise leave a clearly marked TODO and a Gradle flag.
- **Developer tool "NPU Probe"** (Settings > Developer, `kDevTools` only): loads a model from app storage or assets (default: a tiny built-in test model, e.g. 3 conv layers, input `[1, 1128, 2000, 4]` and `[1, 1504, 2000, 4]` for 4:3 — fixed shapes, one model per crop mode), runs it 100x on a real quad frame, logs: init time, per-run latency (median / p95), **which accelerator actually ran** (ask LiteRT; additionally flag "probably CPU" if latency matches a CPU timing measured with CPU-only options), and fp16/int8 I/O types. Log tag `Vesper_NPU`. Include a script `tools/npu/make_probe_model.py` that builds the test models (and, when the owner has access, AOT-compiles them for `Tensor_G5`).
- Device check: add an informational line (NPU available: yes/no + chip), never a blocker.

- **LiteRT 2.3.0 AAR finding (Phase 1A):** `com.google.ai.edge.litert:litert:2.3.0` and `com.google.ai.edge.litert:litert-api:2.3.0` on Google Maven do NOT contain `prefab/` or C/C++ headers (`litert/cc/*.h`) — only `classes.jar` (Kotlin `CompiledModel` API) and `jni/*/libLiteRt.so` + `liblitert_jni.so`. On `npu/phase-1`, the Developer **NPU Probe** therefore runs the real Kotlin `CompiledModel` API on a dedicated background thread (`android/app/src/litert/kotlin/.../NpuProbe.kt`, switched via Gradle `sourceSets` with `-PenableLiteRt`, default ON for profile builds and OFF for release builds).
- **Branch split:** `npu/phase-1` is Phase 1A only (`VESPER_NPU_FRAME_PATH=0`, `kExpNpuNr` hidden from UI, P010 byte-identical to `main`). The two-stage GPU <-> NPU frame hand-off lives on branch `npu/phase-1b`.

### Phase 1A+ — the real Tensor G5 NPU (0.32.0)
- Owner accepted into the Tensor SDK beta (Dec 2026). LiteRT is **2.5.0** everywhere: app (`liteRtVersion` in `android/app/build.gradle.kts`) and the compiler (`ai-edge-litert==2.5.0`, `ai-edge-litert-sdk-google-tensor==2.5.0`). The Python compiler package downloads the SDK from a public URL that returns 404, so it needs the owner's beta file via `GOOGLE_TENSOR_SDK_BETA` (never committed, `.gitignore`). Target id: `ai_edge_litert.aot.vendors.google_tensor.target.SocModel.TENSOR_G5` = `"Tensor_G5"`.
- **No Play AI Pack needed for testing:** `litert-npu-runtime-google-tensor` (public Maven) ships `libLiteRtDispatch_GoogleTensor.so`; `BuiltinNpuAcceleratorProvider(context)` loads it from `nativeLibraryDir`, so NPU builds extract native libs (`useLegacyPackaging`). The G5-compiled probe models ship as `assets/npu/probe_<crop>_tensor_g5.tflite` and are copied to app storage before loading. AI Packs / `AiPackModelProvider` (artifact `litert-deployment`) are for the Play release later (device targeting, smaller downloads).
- `tools/npu/compile_tensor.py` compiles; NPU Probe prints CPU / GPU / NPU lines (median, p95, with copies, init), runs GPU and NPU with CPU fallback disabled, and flags "PROBABLY CPU" when LiteRT reports the model is not fully accelerated or the NPU time is within 30 % of the CPU time.
- minSdk 31 (Android 12+, owner's decision).

### First NPU result (20 Dec 2026, v0.32.2, Pixel 10, 25 fps, camera running)
Probe (3 conv, 16 ch, full 2000x1128x4, float32 I/O, fp16 compute): **fully on NPU, median 68.8 ms, of which 27.8 ms reading the float32 output** (≈ 41 ms compute), p95 74.6, init 91 ms. CPU 332 ms, LiteRT GPU 65.6 ms (the GPU is also running the camera). Worst case by design: full-resolution activations, float32 I/O, no copy-free path.
**Second test (0.33.0):** `tools/npu/make_probe_variants.py` → base / s2d (pixel-unshuffle first) / small U-Net, float32 and int8 (host CPU XNNPACK, 4 threads: base 82/53 ms, s2d 58/19, unet 281/48). Compiled in Colab together with the first probe; NPU Probe times each on the NPU. Budget: the NPU runs in parallel with the GPU, so ~30 ms at 30 fps / ~35 ms at 25 fps is usable (the earlier 15 ms target assumed serial work).

### Second NPU result (20 Dec 2026, v0.33.2, Pixel 10, 25 fps, camera running; median ms, of which reading the output)
| model | GMAC/frame | median | read | ≈ compute |
|---|---|---|---|---|
| base_f32 (first probe) | 7.8 | 70.6 | 33.7 | 37 |
| **base_i8** | 7.8 | **29.2** | 7.3 | **22** |
| s2d_f32 | 10.4 | 67.8 | 30.2 | 38 |
| s2d_i8 | 10.4 | 81.8 | 11.1 | 71 |
| unet_f32 | ~23 | 103.3 | 31.1 | 72 |
| unet_i8 | ~23 | 102.3 | 10.4 | 92 |
All "fully on NPU". CPU 279 ms, LiteRT GPU 66 ms. 0.33.1 was killed by memory (probe copies); fixed in 0.33.2.
**Reading:** 8-bit roughly halves compute on plain convolutions (base: 37 → 22 ms) and quarters the output copy; effective rate ≈ 0.35 TMAC/s int8, so the NPU is far from its rated speed on this kind of full-picture work (memory-bound). Shrink-first (space_to_depth) and the U-Net (strided conv, upsample, concat) are *slower* in 8-bit than plain convs: avoid those ops or check the compiler's partition report. **Budget for a real denoiser at 25 fps: ≤ ~8 GMAC/frame (≈ 3.5 kMAC per quad pixel), 8-bit, plain 3x3 convs**; the Kotlin API has no AHardwareBuffer path, so input write + output read (~15 ms, CPU, on the NPU thread) must be overlapped with the NPU (double buffering). 30 fps is tight. 8-bit output in the Anscombe domain is too coarse for shadows (1 step ≈ 1 σ): predict the noise residual (small range, fine scale) and subtract it on the GPU in fp16.

### Phase 1C — the noise reducer (0.33.4, 24 Dec 2026)
`tools/npu/denoiser.py` + `train_denoiser.ipynb`. Model = the measured fast shape (4->16->16->4 plain 3x3 convs, 7.8 GMAC, only CONV_2D ops in the 8-bit model). **Input** = Anscombe-domain quad minus its 5x5 box mean, clipped to ±24 σ (int8 step 0.19 σ); **output** = grain / 6 clipped to [-1, 1] (fused RELU_N1_TO_1, int8 step 0.047 σ). Feeding z itself (step 1 σ) and an unbounded output (step 0.8 σ) each cost 2–4 dB in 8-bit. Data: Google Camera HDR+ DNGs (white balance from AsShotWhiteXY + ColorMatrix; rawpy's camera WB is [0,1,0,0] for these files), ISO ≤ 100 native, ISO ≤ 1600 averaged 2x2 and used only for training ISO ≥ 400; random ISO 30–7500, exposure ×1/48–1.5, shading gain 1–2. **Trial on the owner's 24 photos (CPU, 3000 steps, dim 0.25× crops):** ISO 120 32.5 → 39.7 dB, ISO 960 24.8 → 34.8, ISO 3800 18.2 → 29.7 (8-bit within 0.1–0.4 dB of float); visibly clean flat areas and sharp edges, finest texture (hair, weave, roof ribs) softened, some low-frequency blotches left (TNR handles those across frames). **0.33.6: retrained layout = the engine quad** (unpack.comp writes R, mean(Gr, Gb), B + alpha; the first model used R, Gr, Gb, B): channels R, G, B, 0, G noise variance halved (`channel_ab`, same as clean.comp channelVar). Trial (CPU, 1500 steps): ISO 960 26.1 → 34.7 dB 8-bit. The owner's Colab model of 27 Dec (old layout) can't be used in the app. App side (to do): `npu_pack` computes z − box5(z) and quantises; `npu_unpack` subtracts strength × grain from z in fp16, skips pixels where |z − box5(z)| hit the clip, then the unbiased inverse; a strength setting trades grain for texture.

### Phase 1B — GPU <-> NPU data path (paused until the probe gives a real NPU time)
- Shared buffers: allocate our own `AHardwareBuffer`s (BLOB), import into Vulkan with `VK_ANDROID_external_memory_android_hardware_buffer` as storage buffers, hand the same AHBs to LiteRT tensor buffers (zero-copy). Fallback if import fails: host-visible staging copy (log which path is used).
- New shaders: `npu_pack.comp` (quad image -> model input: variance-stabilised with the generalised Anscombe transform using the per-channel S/O so noise sigma ~= 1 everywhere, plus a 5th channel = noise level map if the model wants it; fp16) and `npu_unpack.comp` (model output -> inverse Anscombe -> the image the render pass reads; clipped highlights (alpha = 1) pass through untouched). Compile them in `compile_shaders.sh`.
- Scheduling (option b): the NPU runs asynchronously on double-buffered inputs and outputs (2 input + 2 output buffers with explicit ownership: `Free` / `GpuPacking` / `NpuOwned` / `Ready` / `GpuUnpacking`). A pack buffer is handed to the NPU worker only after its GPU fence signals (never right after recording). Each NPU result carries its exact `frameId` and is used **only for that same frame** — if it has not arrived before that frame's `clean.comp` runs, the frame takes the normal GPU clean path and stale results are discarded and counted in `npuLate`. **Frame N's NPU output is never mixed with frame M's quad image, motion field, or TNR history.**
- Order: NPU does spatial NR on the current frame; the existing temporal NR in clean.comp still runs afterwards (with chroma NR off when the NPU path is active). Put the whole path behind a new experiment bit `kExpNpuNr` (off by default) + a developer switch "NPU Noise Reduction"; list it in `_benchExperiments` so the GPU A/B Test measures the GPU time it saves/costs.
- Tests: on lavapipe, with an **identity stand-in** (CPU copy instead of LiteRT), pack -> unpack must reproduce the quad image within fp16 rounding (state the max error), clipped pixels exactly; add to `gpu_pipeline_test.cpp` and print the max difference like other experiments.

### Phase 1C — model training tools (scaffold only)
- `tools/npu/` (numpy/PyTorch, documented in a README for a non-programmer owner running it in Google Colab):
  1. Data: clean targets from the owner's base-ISO DNG bursts captured with the app's DNG writer (average of a static burst, downsampled to quad layout); **no datasets with non-commercial licences** (SIDD, FiveK etc. are research-only).
  2. Synthetic noise from `assets/sensor_profiles/pixel10_cam0.json` (S/O per ISO + shot-noise factors), applied in the Anscombe domain the app uses.
  3. A small U-Net (~0.3–1 M params, fp16-friendly ops only: conv, relu, add, concat, nearest/bilinear resize, pixel-shuffle).
  4. Export via AI Edge Torch -> `.tflite` -> LiteRT AOT for `Tensor_G5`/`Tensor_G6`.
  5. Eval script: RMS vs truth and a texture-preservation number against the current GPU NR (port clean.comp's spatial chroma NR to numpy for the comparison).
- Unit-test the noise synthesis and Anscombe round trip in `tools/npu/test_npu.py` and hook it into `run_tests.sh`.

### Phase 1D — phone validation and default (later task, after owner sign-up)
Owner installs via the Play internal test track (AI Pack delivery). Pass criteria: NPU latency <= 15 ms at 30 fps (<= 25 ms at 24 fps), really on the NPU, 0 extra drops in a 2-minute take, GPU A/B shows a saving or quality win the owner confirms on footage. Then: default ON for Tensor G5/G6, GPU path stays the fallback everywhere else.

### Phase 2 — more offloads to the NPU (later)
Joint demosaic + denoise replacing HQ (~10 ms GPU), learned motion estimation for TNR alignment (~4.8 ms), face/subject detection for AF and exposure.

### Phase 3 — computational video (later)
Subject segmentation + monocular depth on the NPU at low resolution (check model licences: e.g. Depth Anything V2 **Small** is Apache-2.0, larger variants are non-commercial), temporally stabilised; synthetic lens blur rendered on the GPU. For Log footage, record the depth/matte as a separate file (like Cinematic mode) and only optionally bake the blur; the viewfinder can preview it.
