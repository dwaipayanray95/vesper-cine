"""Vesper NPU denoiser: data, model, training, 8-bit export (TensorFlow / Keras).

Design (from the Pixel 10 NPU tests, docs/NPU_PLAN.md):
- Only plain 3x3 convolutions in 8-bit run fast on the Tensor G5 NPU
  (4 -> 16 -> 16 -> 4 channels on the 2000x1128 quad = 7.8 GMAC: ~22 ms compute).
  U-Nets and space_to_depth were slower, so the network is exactly that shape.
- Input: the app's quad image (R, Gr, Gb, B; normalised raw, white-balanced,
  lens-shading corrected) after the Generalised Anscombe Transform with the
  calibrated noise model, so the noise has sigma ~= 1 at every brightness and
  ISO. Values are clipped to [0, Z_MAX] for the fixed 8-bit input scale.
- Output: the NOISE (residual) in that domain, not the clean picture: 8 bits
  are too coarse for the picture (1 step ~ 1 sigma) but fine for the residual.
  The GPU subtracts it in fp16 and applies the unbiased inverse Anscombe.

Training data: clean pictures from Google Camera RAW (HDR+ merged DNGs) of the
same sensor, shot in daylight. Grain matching the calibration
(assets/sensor_profiles/pixel10_cam0.json) is added on the fly at random ISOs,
brightness and lens-shading gains. Photos stay in the owner's private Drive:
never commit them (the repository is public).

Used by tools/npu/train_denoiser.ipynb (Google Colab). Tested in tools/npu/test_npu.py.
"""
from __future__ import annotations

import json
import math
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from noise_model import effective_ab, gat_forward, noise_params_at_iso

Z_MAX = 255.0  # fixed 8-bit input range in the Anscombe domain (sigma = 1 units)
# The network outputs grain / GRAIN_SCALE clipped to [-1, 1] (a fused RELU_N1_TO_1 activation, no extra op):
# a fixed, small output range makes the 8-bit step 6/127 = 0.047 sigma. Without it the converter
# picked a 0.8-sigma step from rare outliers and the 8-bit model lost most of the gain (trial, 24 Dec).
GRAIN_SCALE = 6.0
# Input: detail + grain only, z - (5x5 box mean of z), clipped to +-HP_MAX (computed by the GPU in
# npu_pack). Grain in the Anscombe domain doesn't depend on brightness, so the network doesn't need
# the absolute level, and the 8-bit input step becomes 2*24/255 = 0.19 sigma instead of 1 sigma
# (feeding z itself cost 2-4 dB in the 8-bit model, trial of 24 Dec).
HP_MAX = 24.0
BOX = 5


def box_mean(z: np.ndarray, k: int = BOX) -> np.ndarray:
    """k x k box mean per channel with edge replication (H x W x C); the GPU does the same."""
    r = k // 2
    p = np.pad(z, ((r, r), (r, r), (0, 0)), mode="edge").astype(np.float64)
    c = np.cumsum(np.cumsum(p, axis=0), axis=1)
    c = np.pad(c, ((1, 0), (1, 0), (0, 0)))
    h, w = z.shape[:2]
    s = c[k:k + h, k:k + w] - c[0:h, k:k + w] - c[k:k + h, 0:w] + c[0:h, 0:w]
    return (s / (k * k)).astype(np.float32)


def channel_ab(s: float, o: float, wb: tuple, shade: float = 1.0) -> tuple[np.ndarray, np.ndarray]:
    """Per-channel (a, b) of Var(x) = a*x + b for the engine quad (R, G, B, unused):
    gain g = white balance x lens shading; the quad's G is the mean of two photosites (half the variance).
    Matches clean.comp channelVar() and ai_pack.comp."""
    gains = np.array([wb[0], 1.0, wb[2], 1.0], np.float32) * shade
    half = np.array([1.0, 0.5, 1.0, 1.0], np.float32)
    return (s * gains * half).astype(np.float32), np.maximum(o * gains ** 2 * half, 1e-7).astype(np.float32)


def model_input(z: np.ndarray) -> np.ndarray:
    """What the network sees: the Anscombe-domain picture minus its local mean, clipped."""
    return np.clip(z - box_mean(z), -HP_MAX, HP_MAX).astype(np.float32)
WIDTH = 16
QUAD_SHAPES = {"16x9": (1128, 2000), "4x3": (1504, 2000)}


# --- data --------------------------------------------------------------------

@dataclass
class CleanImage:
    name: str
    quad: np.ndarray  # H x W x 4 float16, white-balanced normalised raw (R, Gr, Gb, B)
    iso: float
    wb: tuple  # (R, G, B) gains applied
    scale: int  # 1 = native quad, 2 = additionally 2x2-averaged (cleaner, for grainy photos)


def _tag_floats(tags, name: str, code: int):
    t = tags.get(f"Image {name}") or tags.get(f"Image Tag 0x{code:04X}")
    if t is None:
        return None
    return [float(v.num) / float(v.den) if hasattr(v, "num") else float(v) for v in t.values]


def _neutral_from_white_xy(tags):
    """Camera-space neutral from AsShotWhiteXY (DNG spec): ColorMatrix (interpolated between the two
    calibration illuminants by inverse colour temperature) times the white's XYZ."""
    xy = _tag_floats(tags, "AsShotWhiteXY", 0xC629)
    cm1, cm2 = _tag_floats(tags, "ColorMatrix1", 0xC621), _tag_floats(tags, "ColorMatrix2", 0xC622)
    if not xy or not cm1:
        return None
    x, y = xy[:2]
    xyz = np.array([x / y, 1.0, (1 - x - y) / y])
    n = (x - 0.3320) / (0.1858 - y)  # McCamy's CCT approximation
    cct = 449 * n ** 3 + 3525 * n ** 2 + 6823.3 * n + 5520.33
    temps = {17: 2856.0, 21: 6504.0, 23: 5003.0, 20: 5503.0, 22: 7504.0}
    i1 = _tag_floats(tags, "CalibrationIlluminant1", 0xC65A)
    i2 = _tag_floats(tags, "CalibrationIlluminant2", 0xC65B)
    m = np.array(cm1[:9]).reshape(3, 3)
    if cm2 and i1 and i2:
        t1, t2 = temps.get(int(i1[0]), 2856.0), temps.get(int(i2[0]), 6504.0)
        w = np.clip((1 / cct - 1 / t2) / (1 / t1 - 1 / t2), 0, 1)
        m = w * m + (1 - w) * np.array(cm2[:9]).reshape(3, 3)
    neutral = m @ xyz
    return list(neutral / neutral[1])


def dng_to_quad(path: str | Path) -> tuple[np.ndarray, float, tuple]:
    """Bayer DNG -> half-resolution quad (R, Gr, Gb, B), normalised and white-balanced."""
    import exifread
    import rawpy

    with open(path, "rb") as fh:
        tags = exifread.process_file(fh, details=False)
    iso = float(str(tags.get("EXIF ISOSpeedRatings", "0")).split(",")[0] or 0)
    with rawpy.imread(str(path)) as r:
        raw = r.raw_image_visible.astype(np.float32)
        black = np.asarray(r.black_level_per_channel, dtype=np.float32)
        white = float(r.white_level)
        pat = np.asarray(r.raw_pattern)
        daylight = np.asarray(r.daylight_whitebalance[:3], dtype=np.float32)
    # rawpy reports [0, 1, 0, 0] as the camera white balance for Pixel HDR+ DNGs (R and B would be
    # zeroed, 24 Dec): use the DNG's own AsShotNeutral tag (wb gain = 1 / neutral), else daylight.
    wb = None
    neutral = _tag_floats(tags, "AsShotNeutral", 0xC628)
    if neutral is None:
        neutral = _neutral_from_white_xy(tags)  # Pixel DNGs store AsShotWhiteXY instead
    if neutral is not None and len(neutral) >= 3 and all(v > 0 for v in neutral[:3]):
        wb = 1.0 / np.asarray(neutral[:3], dtype=np.float32)
    if wb is None or not np.all(np.isfinite(wb)) or wb[1] <= 0:
        wb = daylight
    h, w = raw.shape[0] // 2 * 2, raw.shape[1] // 2 * 2
    raw = raw[:h, :w]
    planes = {}
    for dy in (0, 1):
        for dx in (0, 1):
            c = int(pat[dy, dx])  # rawpy colour index: 0 R, 1 G, 2 B, 3 G2
            planes[(dy, dx)] = (c, (raw[dy::2, dx::2] - black[c]) / (white - black[c]))
    r_pos = next(p for p, (c, _) in planes.items() if c == 0)
    b_pos = next(p for p, (c, _) in planes.items() if c == 2)
    greens = [p for p, (c, _) in planes.items() if c in (1, 3)]
    gr = next(p for p in greens if p[0] == r_pos[0])  # green on the red row
    gb = next(p for p in greens if p != gr)
    wb = wb / wb[1]
    # The engine's quad (unpack.comp): R, mean(Gr, Gb), B (white-balanced); the 4th channel is unused (0)
    # so the model keeps the 4-channel shape measured on the NPU.
    g = 0.5 * (planes[gr][1] + planes[gb][1])
    quad = np.stack([planes[r_pos][1] * wb[0], g, planes[b_pos][1] * wb[2], np.zeros_like(g)], axis=-1)
    return np.clip(quad, 0.0, None), iso, (float(wb[0]), 1.0, float(wb[2]))


def load_clean_images(folder: str | Path, max_iso_native: float = 100.0, max_iso: float = 1600.0,
                      log=print) -> list[CleanImage]:
    """Loads every DNG in the folder. Native resolution only for low-ISO photos;
    grainier ones are 2x2-averaged (half the grain) and used for high-ISO training only."""
    out = []
    folder = Path(folder)
    paths = sorted(p for p in folder.iterdir() if p.suffix.lower() == ".dng")
    # .zip files (e.g. a phone's "share as zip") are unpacked next to a temporary copy; only .dng inside are used.
    zips = sorted(p for p in folder.iterdir() if p.suffix.lower() == ".zip")
    if zips:
        import tempfile
        import zipfile
        tmp = Path(tempfile.mkdtemp(prefix="vesper_dng_"))
        for z in zips:
            with zipfile.ZipFile(z) as zf:
                for member in zf.namelist():
                    name = Path(member).name
                    if name.lower().endswith(".dng") and not name.startswith("."):
                        target = tmp / name
                        with zf.open(member) as src, open(target, "wb") as dst:
                            dst.write(src.read())
                        paths.append(target)
            log(f"{z.name}: unpacked {sum(1 for _ in tmp.iterdir())} DNG files so far")
    seen = set()
    for p in paths:
        if p.name in seen:  # the same photo as a loose file and inside a zip
            continue
        seen.add(p.name)
        try:
            quad, iso, wb = dng_to_quad(p)
        except Exception as e:  # unreadable file: report and continue
            log(f"skip {p.name}: {e}")
            continue
        if quad.shape[1] < 1500:
            log(f"skip {p.name}: {quad.shape[1] * 2} px wide (low-light / binned mode, different pixel layout)")
            continue
        if iso > max_iso:
            log(f"skip {p.name}: ISO {iso:.0f} too grainy to use as a clean example")
            continue
        scale = 1 if iso <= max_iso_native else 2
        if scale == 2:
            hh, ww = quad.shape[0] // 2 * 2, quad.shape[1] // 2 * 2
            quad = quad[:hh, :ww].reshape(hh // 2, 2, ww // 2, 2, 4).mean(axis=(1, 3))
        out.append(CleanImage(p.name, quad.astype(np.float16), iso, wb, scale))
        log(f"{p.name}: ISO {iso:.0f}, {quad.shape[1]}x{quad.shape[0]} quad, "
            f"{'native' if scale == 1 else 'averaged 2x2 (grainy)'}, mean {float(quad.mean()):.3f}")
    return out


@dataclass
class Sampler:
    """Random training patches: clean image -> darker/brighter copy -> calibrated grain -> Anscombe."""
    images: list
    profile: dict
    patch: int = 128
    iso_range: tuple = (30.0, 7500.0)
    rng: np.random.Generator = field(default_factory=lambda: np.random.default_rng(0))

    def sample(self, batch: int) -> tuple[np.ndarray, np.ndarray]:
        xs = np.empty((batch, self.patch, self.patch, 4), np.float32)
        ys = np.empty_like(xs)
        for i in range(batch):
            iso = math.exp(self.rng.uniform(math.log(self.iso_range[0]), math.log(self.iso_range[1])))
            # Grainy (2x2-averaged) photos still carry some grain: only use them where the added grain dominates.
            pool = [im for im in self.images if im.scale == 1 or iso >= 400]
            im = pool[self.rng.integers(len(pool))]
            h, w, _ = im.quad.shape
            y0, x0 = self.rng.integers(0, h - self.patch), self.rng.integers(0, w - self.patch)
            clean = im.quad[y0:y0 + self.patch, x0:x0 + self.patch].astype(np.float32)
            if self.rng.random() < 0.5:
                clean = clean[:, ::-1]
            if self.rng.random() < 0.5:
                clean = clean[::-1]
            # Exposure: mostly darker (dim scenes, shadows), sometimes brighter.
            k = math.exp(self.rng.uniform(math.log(1 / 48), math.log(1.5)))
            clean = np.clip(clean * k, 0.0, 1.0)
            s, o = noise_params_at_iso(self.profile, iso)
            shade = float(self.rng.uniform(1.0, 2.0))  # lens-shading gain (corners amplify noise)
            a, b = channel_ab(s, o, im.wb, shade)
            noisy = clean + self.rng.standard_normal(clean.shape).astype(np.float32) * np.sqrt(np.maximum(a * clean + b, 1e-12))
            z_noisy = np.clip(gat_forward(np.clip(noisy, 0, None), a, b), 0, Z_MAX)
            z_clean = gat_forward(clean, a, b)
            z_noisy[..., 3] = 0.0  # unused channel: always 0 in, 0 out
            z_clean[..., 3] = 0.0
            xs[i] = model_input(z_noisy)
            ys[i] = z_noisy - z_clean  # the grain the network must predict
        return xs, ys


# --- model -------------------------------------------------------------------

def build_model(h: int | None = None, w: int | None = None, width: int = WIDTH):
    """The NPU-fast shape: 3 plain 3x3 convs, 4 -> width -> width -> 4 (residual = grain)."""
    import tensorflow as tf

    L = tf.keras.layers
    inp = tf.keras.Input(shape=(h, w, 4), batch_size=1 if h else None, name="input")
    x = L.Conv2D(width, 3, padding="same", activation="relu", name="c1")(inp)
    x = L.Conv2D(width, 3, padding="same", activation="relu", name="c2")(x)
    x = L.Conv2D(4, 3, padding="same", name="grain")(x)
    out = L.Lambda(lambda t: tf.clip_by_value(t, -1.0, 1.0), name="clip")(x)  # grain / GRAIN_SCALE
    return tf.keras.Model(inp, out, name="vesper_denoiser")


def train(sampler: Sampler, steps: int = 15000, batch: int = 32, lr: float = 2e-3, log=print, log_every: int = 500):
    import tensorflow as tf

    model = build_model()
    sched = tf.keras.optimizers.schedules.CosineDecay(lr, steps)
    opt = tf.keras.optimizers.Adam(sched)

    @tf.function
    def step(x, y):
        with tf.GradientTape() as tape:
            loss = tf.reduce_mean(tf.square(model(x, training=True) - tf.clip_by_value(y / GRAIN_SCALE, -1.0, 1.0)))
        opt.apply_gradients(zip(tape.gradient(loss, model.trainable_variables), model.trainable_variables))
        return loss

    run = 0.0
    for i in range(1, steps + 1):
        x, y = sampler.sample(batch)
        run += float(step(x, y))
        if i % log_every == 0 or i == steps:
            # Mean squared error of the grain estimate in sigma units: 1.0 = no denoising at all.
            log(f"step {i}/{steps}: remaining noise {GRAIN_SCALE * math.sqrt(run / min(log_every, i)):.3f} sigma")
            run = 0.0
    return model


# --- export ------------------------------------------------------------------

def export_int8(trained, sampler: Sampler, h: int, w: int, n_rep: int = 16) -> tuple[bytes, dict]:
    """Full-frame 8-bit TFLite model ([1, h, w, 4] int8 in and out) + its quantisation parameters."""
    import tensorflow as tf

    m = build_model(h, w)
    m.set_weights(trained.get_weights())
    rng = np.random.default_rng(1)

    def rep():
        for _ in range(n_rep):
            # Mosaic of real noisy patches covering the frame: realistic value statistics for calibration.
            tiles = sampler.sample(64)[0]
            frame = np.zeros((h, w, 4), np.float32)
            for y in range(0, h, 128):
                for x in range(0, w, 128):
                    t = tiles[rng.integers(len(tiles))]
                    frame[y:y + 128, x:x + 128] = t[:min(128, h - y), :min(128, w - x)]
            frame[0, 0, :] = HP_MAX  # make sure the input scale covers the full fixed range
            frame[0, 1, :] = -HP_MAX
            yield [frame[None]]

    conv = tf.lite.TFLiteConverter.from_keras_model(m)
    conv.optimizations = [tf.lite.Optimize.DEFAULT]
    conv.representative_dataset = rep
    conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    conv.inference_input_type = tf.int8
    conv.inference_output_type = tf.int8
    blob = conv.convert()
    from ai_edge_litert.interpreter import Interpreter
    it = Interpreter(model_content=blob)
    i, o = it.get_input_details()[0], it.get_output_details()[0]
    meta = {
        "inputScale": float(i["quantization"][0]), "inputZeroPoint": int(i["quantization"][1]),
        "outputScale": float(o["quantization"][0]), "outputZeroPoint": int(o["quantization"][1]),
        "shape": [1, h, w, 4], "grainScale": GRAIN_SCALE, "zMax": Z_MAX, "hpMax": HP_MAX, "box": BOX,
    }
    return blob, meta


def run_int8(blob: bytes, z: np.ndarray) -> np.ndarray:
    """Runs an 8-bit model on a float Anscombe-domain image (H x W x 4) on the CPU; returns the grain."""
    from ai_edge_litert.interpreter import Interpreter

    it = Interpreter(model_content=blob)
    it.allocate_tensors()
    i, o = it.get_input_details()[0], it.get_output_details()[0]
    s_in, zp_in = i["quantization"]
    s_out, zp_out = o["quantization"]
    q = np.clip(np.round(model_input(z) / s_in + zp_in), -128, 127).astype(np.int8)
    it.set_tensor(i["index"], q[None])
    it.invoke()
    return (it.get_tensor(o["index"])[0].astype(np.float32) - zp_out) * s_out * GRAIN_SCALE


def run_float(model, z: np.ndarray) -> np.ndarray:
    """The trained (float) model on an Anscombe-domain image; returns the grain."""
    return model(model_input(z)[None], training=False)[0].numpy() * GRAIN_SCALE


# --- evaluation ----------------------------------------------------------------

def evaluate(images: list, profile: dict, grain_fn, isos=(120, 960, 3800), crop: int = 512, seed: int = 5):
    """Noise before/after in linear raw units on real crops (PSNR, dB). grain_fn(z) -> predicted grain."""
    from noise_model import gat_inverse

    rng = np.random.default_rng(seed)
    rows = []
    for iso in isos:
        s, o = noise_params_at_iso(profile, iso)
        before, after = [], []
        for im in [im for im in images if im.scale == 1][:4]:
            h, w, _ = im.quad.shape
            y0, x0 = (h - crop) // 2, (w - crop) // 2
            clean = np.clip(im.quad[y0:y0 + crop, x0:x0 + crop].astype(np.float32) * 0.25, 0, 1)  # a dim scene
            a, b = channel_ab(s, o, im.wb)
            noisy = np.clip(clean + rng.standard_normal(clean.shape).astype(np.float32) * np.sqrt(a * clean + b), 0, None)
            noisy[..., 3] = 0.0
            z = np.clip(gat_forward(noisy, a, b), 0, Z_MAX)
            den = gat_inverse(z - grain_fn(z), a, b)
            psnr = lambda x: 10 * math.log10(float(clean.max()) ** 2 / max(float(np.mean((x - clean) ** 2)), 1e-12))
            before.append(psnr(noisy))
            after.append(psnr(den))
        rows.append((iso, float(np.mean(before)), float(np.mean(after))))
    return rows


def save_meta(path: str | Path, meta: dict) -> None:
    Path(path).write_text(json.dumps(meta, indent=1))


def comparison_image(images: list, profile: dict, grain_fn, path: str | Path, iso: float = 960,
                     crop: int = 320, dim: float = 0.25, seed: int = 9) -> None:
    """Saves a PNG: rows = test photos, columns = clean | with grain (ISO) | after the denoiser.
    Shown with a simple brightness curve; the app's look differs, the comparison doesn't."""
    from PIL import Image
    from noise_model import gat_inverse

    rng = np.random.default_rng(seed)
    s, o = noise_params_at_iso(profile, iso)
    rows = []
    for im in [im for im in images if im.scale == 1][:4]:
        h, w, _ = im.quad.shape
        y0, x0 = (h - crop) // 3, (w - crop) // 3
        clean = np.clip(im.quad[y0:y0 + crop, x0:x0 + crop].astype(np.float32) * dim, 0, 1)
        a, b = channel_ab(s, o, im.wb)
        noisy = np.clip(clean + rng.standard_normal(clean.shape).astype(np.float32) * np.sqrt(a * clean + b), 0, None)
        noisy[..., 3] = 0.0
        z = np.clip(gat_forward(noisy, a, b), 0, Z_MAX)
        den = gat_inverse(z - grain_fn(z), a, b)

        def show(q):
            rgb = q[..., :3] / (dim * 1.2)
            return (np.clip(rgb, 0, 1) ** (1 / 2.4) * 255).astype(np.uint8)

        rows.append(np.concatenate([show(clean), show(noisy), show(den)], axis=1))
    Image.fromarray(np.concatenate(rows, axis=0)).resize((crop * 3 * 2, crop * len(rows) * 2), Image.NEAREST).save(path)
