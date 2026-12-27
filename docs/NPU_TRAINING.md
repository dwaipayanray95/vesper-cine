# Training the AI noise reducer (owner guide)

The noise reducer learns from **clean daylight photos** of your Pixel 10. The
training adds grain that matches your phone's calibration (every ISO from 30 to
7500), and the model learns to remove it. Your photos are only read in your own
Colab session: they never go to GitHub or into the app. The app only gets the
finished noise reducer (a few KB of numbers, no pictures inside).

## 1. Shoot (Google Camera)

- Pixel Camera → Settings → Advanced → **RAW + JPEG** on. Optional: 4:3 instead of 16:9 (a bigger picture).
- **Main camera at 1×.** No zoom, no Night Sight, no Portrait mode.
- **Daylight**: outdoors, or right next to a big bright window. In Google Photos (swipe up on
  the photo) the ISO should be **100 or lower**. Close-ups in shade get ISO 300–1200 and are
  too grainy (they are used only as extras).
- **Hold still, tap to focus.** No moving subjects.
- **Variety beats quantity.** Aim for 25–50 photos:
  - leaves, grass, tree bark; fabric (jeans, knitwear, towels); brick, stone, wood
  - a face and hair in daylight; printed text, signs, keyboards
  - smooth things: sky, painted walls, car paint
  - fine lines: railings, window frames, wires
- One photo per scene is enough; vary the distance (close-ups and wide shots).

## 2. Put them in Google Drive

Copy the `.dng` files (phone: DCIM/Camera, ~15–25 MB each) into a folder named
**`Vesper training`** in My Drive (the same account that has the Tensor SDK file).
Don't share the folder. Zip files of DNGs work too (the notebook unpacks them); the same photo twice is used once.

## 3. Train (Google Colab, ~30–40 minutes)

1. https://colab.research.google.com → *File → Open notebook → GitHub* →
   `dwaipayanray95/vesper-cine` → `tools/npu/train_denoiser.ipynb`.
2. *Runtime → Change runtime type → T4 GPU*.
3. *Runtime → Run all*; sign in when asked.
4. It shows the photos it used, the training progress, before/after numbers and
   before/after pictures, then downloads **`vesper_denoiser.zip`**. Send it to Claude.

## What the numbers mean

- "remaining noise 0.3 sigma" during training: about 70 % of the grain is removed.
- "ISO 960: with grain 25 dB -> after 35 dB": +10 dB ≈ 3× less grain.
- The pictures: left clean, middle with grain, right after the noise reducer. Look for
  smeared texture (hair, fabric, grass); more and more varied photos help most.
