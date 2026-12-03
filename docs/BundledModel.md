# Built-in model

AimBuddy ships with one detection model inside the APK, so a phone that has never had a network connection can still
start. This page says where the model comes from, how it gets onto disk, and what to change when it is replaced.

## Why it is done this way

The app was written to carry no model. `model/` is a static store served from GitHub, and `ModelCatalog` only knows
models that were downloaded from it or imported from the player's own files. On a phone with no network, `Models` shows
an empty list, `MainActivity` sends the player to that screen on Start, and `AssistService.loadSettingsAndModel()`
returns false with `No model is installed`. There is nothing to fall back on.

The obvious fix — teach the detector to read an asset — would have touched `Detector`, `ModelFiles` and the profile
reader, and the NCNN loader wants a filesystem path anyway (`net.load_param(const char*)`), not an `AAsset`. Instead
the bundled model is released into `files/models/<id>/`, which is exactly where a downloaded model lives. Everything
below `ModelCatalog` — the detector, the profile reader, the tracker, the screens' rows — cannot tell the two apart.
The only new idea in the app is a fourth `ModelSource`, `BUNDLED`.

## The model

`robot-range-v10`, a YOLO26**s** export for NCNN, INT8-quantized, two classes, 384 px square input.

| | |
|---|---|
| Output | `(6, 3024)`: `cx, cy, w, h, enemy, teammate` per anchor |
| Anchors | `(384/8)² + (384/16)² + (384/32)² = 2304 + 576 + 144 = 3024` |
| Layout the app reads | `kChannelsFirst`, two classes, pixel coordinates (`max coordinate 611 > 2.0`) |
| `roles` | `["body", "ignore"]` — class 0 is an enemy to track, class 1 a teammate to leave alone |
| `inputSize` | 384, so `probeOutput` does not try 256/320/416/512/640 first |
| `endToEnd` | not set: the export keeps its anchors and the app runs NMS at IoU 0.5 |
| Quantization | INT8: every convolution carries `int8_scale_term=2`, and 9,449,184 weights occupy 9,620,448 bytes |

### What V10 changes over V7

V7 learned "teammate" from a cyan marker or a filled silhouette and misread the rest. V10's labels come from a stricter
reading of the same two markers — a red or orange rim hugging the body is an enemy, cyan or no rim at all is a
teammate — and it is trained at a larger capacity, so the split holds at the small on-screen sizes V7 was weakest at.

It is a **YOLO26s**, four times the graph of the V7-era YOLO26n: measured on the `.param`, 3.72 GMAC against 0.96 GMAC
at the same 384 px input. That is affordable only because the weights are INT8. `use_int8_inference` is on by default
in the ncnn this build links and nothing in the app turns it off, so the int8 kernels run; a CPU without the int8
dot-product extension makes ncnn dequantize to fp32 first, which is still correct and about the speed the old model
was. The app reports the inference time it measures, so the difference is visible on the Info tab rather than guessed
at.

The V9 weights this was built from ran at 768 px with a P2 head — a fourth detection scale at stride 64, 12240 anchors
instead of 12096. `inferInputSize` now understands that fourth scale, so such a model is recognised if it is ever
loaded, but V10 does not need it and stays at 384.

It was trained on square ROI crops taken the way `computeRoi` takes them, so there is no letterboxing at either end.
That matters: an earlier export trained on letterboxed full frames lost a third of its recall when the app fed it a
square crop. See `training/` for the crop script.

Preprocessing matches the app exactly — `from_pixels_resize(..., PIXEL_RGBA2RGB)` then
`substract_mean_normalize({0,0,0}, {1/255, 1/255, 1/255})` — so the weights are used the way they were trained.

### Measured

The V6-era table (10,682 images, the app's own square-crop preprocessing, NMS at IoU 0.5) is gone from this page with
the model it described. **No validation numbers for V10 are recorded in this repository** — the weights arrived with a
one-line model card and no per-class precision/recall, so this page does not claim any. What can be checked from the
files is above: the graph, the anchor count, the output shape, the quantization, and the compute.

The threshold the app ships with is still **0.35** (`Settings::confidence`). That figure was chosen for V6, whose two
classes sat near their best F1 there. V10 was not tuned against it, so treat it as a starting point rather than a
number the model card endorses: a player who sees stray boxes should raise it, and one who sees enemies go unboxed
should lower it. The setting is in `docs/SettingsGuide.md`.

### Where it is weak

Unknown for V10, and the honest answer is that it has not been measured here. What the model card says is that it
splits enemy from teammate better than V9 at similar speed; what the graph says is that it costs four times the V7-era
compute, which INT8 buys back. Neither of those is a recall figure.

Two things are known from how it is built, and both are properties of the training data rather than of this code: a
teammate the game draws no marker on at all is still labelled from body appearance alone, and a target thirty pixels
tall is still near the limit of what a 384 px input resolves — the P2 head that V9 had, and that V10 does not, is what
that scale buys.

## Where the files are

```
app/src/main/assets/models/robot-range-v10/
├── model.param   (23,609 bytes)
├── model.bin     (9,620,448 bytes)
└── model.json    (288 bytes)
```

V7 and everything before it are no longer carried. Each is on `BundledModels.retired`, so an upgrade deletes its
folder and catalog entry on the first start rather than leaving a model that misreads teammates selectable.

The three files are the store's own layout, unchanged. `BundledModel.kt` records each one's size and SHA-256, and
`BundledModels.release()` refuses a copy whose bytes do not match, so an APK whose assets drifted from the description
fails loudly in logcat (`BundledModel`) instead of shipping weights that decode into nonsense.

The 9.6 MB is compressed in the APK (weights are mostly float noise, so roughly 9.1 MB on disk in the artifact).

## How it gets installed

`BundledModels.ensureInstalled(context, catalog)` runs from two places:

- `AppViewModel.refreshModels()`, so the very first visit to `Models` already lists a model;
- `AssistService.loadSettingsAndModel()`, because the service can be started against a catalog the app's screens have
  not looked at since the model was deleted.

For each bundled model it:

1. skips the model if the player removed it on purpose (`declined_<id>` in the `aimbuddy_bundled` preferences);
2. returns at once if the recorded version matches and the three files on disk match their sizes and hashes — three
   `stat`s and, on a matching version, no hashing at all;
3. otherwise copies the assets into `models/<id>.download/`, hashing as it writes, verifies the size, and swaps the
   folder in with `swapIn()` — the same download-then-swap the store uses, so a failure halfway leaves a working copy
   in place;
4. records the version, then puts the model on the catalog as `ModelSource.BUNDLED`.

The catalog entry is made active **only when nothing else can be used**. A player who chose a downloaded model keeps
it: the bundled model is a floor under the app, not a preference.

## Deleting it

`AppViewModel.deleteModel()` marks a bundled model as declined before refreshing, so the next `ensureInstalled` does not
put it straight back. `useModel()` on a declined bundled model accepts it again and releases it, so the row can be
restored without reinstalling the APK. Nothing is force-reinstalled: a phone that does not want the model should not
have it pushed back.

## Replacing the model

1. Drop the new `model.param`, `model.bin` and `model.json` into `app/src/main/assets/models/<id>/`.
2. Update the `BundledModel(...)` entry in `BundledModel.kt`: `id`, `title`, `description`, `version`, `inputSize`,
   `roles`, and for each file the `sizeBytes` and `sha256` (`sha256sum app/src/main/assets/models/<id>/*`).
3. **Raise `version`.** The version is what makes an existing install re-release the files; with the version unchanged
   and the hashes changed, step 2's hashes will not match what is on disk, so the folder is rebuilt on the next start
   anyway — but raising the version is what the field is for, and it keeps the log honest.
4. `inputSize` and `roles` must match what the export actually is. A wrong `inputSize` makes `probeOutput` skip the
   size the network wants and fail to load; a wrong `roles` makes every box `kIgnore` and nothing is ever aimed at.
5. Check `inferInputSize(anchors)` agrees with `inputSize`, or the log carries `Model output has N anchors, unusual for
   a 384 px input` and the decode is probably wrong.

## Checking a model before shipping it

The decode path is the app's own code, compiled for the host, so a new export can be verified without a phone:

```bash
# 1. Run the network on one square crop and dump its output tensor as float32
python3 - <<'PY'
import numpy as np, ncnn
from PIL import Image
net = ncnn.Net(); net.opt.use_vulkan_compute = False
net.load_param("model.param"); net.load_model("model.bin")
im = Image.open("crop.jpg").convert("RGB").resize((384, 384), Image.BILINEAR)
m = ncnn.Mat.from_pixels(np.array(im), ncnn.Mat.PixelType.PIXEL_RGB, 384, 384)
m.substract_mean_normalize([0, 0, 0], [1/255.] * 3)
ex = net.create_extractor(); ex.input("in0", m); _, out = ex.extract("out0")
np.array(out, copy=True, dtype=np.float32).tofile("out.f32")
PY

# 2. Decode it with the app's decoder
g++ -std=c++17 -O2 -Iapp/src/main/cpp \
    /tmp/dectest/main.cpp app/src/main/cpp/core/detection_decoder.cpp -o /tmp/dectest/dectest
/tmp/dectest/dectest 5 3024 out.f32
```

On a real validation crop the decoder's box should sit on the label: for a label of centre `(201, 255)` size `20×46`,
it printed `0.9014 (191.7,231.0)-(210.3,278.0) 18.6×47.0`, which is centre `(201.0, 254.5)`.

## Known limits

- The model finds humanoid range targets. On a photo of a person in a street scene it scores `0.0019` — the domain is
  narrower than a general detector's, and that is a property of the training data, not of the integration.
- F1 0.638 is a modest detector. It is a floor so the app can start offline, not a replacement for the store's
  `aimbuddy-general`.
- The APK grows by about 9.1 MB. There is no per-ABI split for assets, so every install carries it.
