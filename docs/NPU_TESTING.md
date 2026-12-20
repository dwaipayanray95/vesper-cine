# Testing the Pixel 10 AI chip (NPU) with NPU Probe

NPU Probe times a small AI model on the phone's main processor (CPU), its
graphics chip (GPU) and its AI chip (NPU). The NPU number decides whether AI
noise reduction can keep up with video (it needs to finish well inside one
frame: 40 ms at 25 fps, 33 ms at 30 fps). Your video is never changed by this.

## Step 1: compile the model for the AI chip (once, ~10 minutes)

The AI chip only runs models that were translated ("compiled") for it on a
computer, with Google's Tensor SDK compiler. Google shared that compiler with
your Google account when you were accepted into the beta.

1. Open `tools/npu/compile_tensor.ipynb` in Google Colab: on
   https://colab.research.google.com choose *File → Open notebook → GitHub*,
   paste `dwaipayanray95/vesper-cine` and pick `tools/npu/compile_tensor.ipynb`.
2. *Runtime → Run all*. When asked, sign in with **the Google account whose
   Drive has the compiler file** (`litert_plugin_compiler.tar.gz`) and allow
   Drive access (it only reads that file). If the beta went to another account,
   download the file there and upload it to your own Drive (My Drive, not
   shared with anyone); the notebook finds it by name.
3. At the end your browser downloads `probe_16x9_tensor_g5.tflite` and
   `probe_4x3_tensor_g5.tflite` (small files). Send them to Claude in the chat.
   Claude adds them to the app.

Never upload the compiler itself (`litert_plugin_compiler.tar.gz`) to GitHub or
share it: Google licenses it to you only.

## Step 2: install a test build

- GitHub → Actions → **BUILD MASTER** → *Run workflow*: build mode **profile**,
  developer tools **on**. Install the APK from the run's release on the Pixel.
  (No Play Store needed: the AI-chip driver is built into test builds.)

## Step 3: run the probe

1. Open Vesper Cine, wait for the picture.
2. Settings › Developer › **NPU Probe**. An amber line on top says it is running; it takes about 30 seconds.
3. You get one line each for CPU, GPU and NPU:
   - `median` = typical time for one frame, `p95` = a slow frame,
     `with copies` = including moving the picture in and out;
   - the NPU line must say **fully on NPU**. If it says **PROBABLY CPU**, the
     AI chip was not really used.
4. Settings › Developer › App log › **Copy**, and paste the log to Claude.

## What the numbers mean

- NPU median under ~15 ms at 1080p: AI noise reduction fits easily. Go ahead.
- 15–30 ms: it fits at 24/25 fps with careful scheduling.
- Over the frame time, or "PROBABLY CPU": not usable yet; we look at smaller
  models or different settings before building more.
