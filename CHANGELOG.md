# Changelog

All notable changes to AimBuddy. Format inspired by [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added — the aim steps when the picture does

The aim loop ran `AimController` on its own clock, 125 steps a second, and read whatever the tracker happened to hold at
that instant. A result the detector finished 1 ms after a step waited the other 7 ms for the next one: on average half a
control period of every result's life was spent asleep, on top of the detector's own latency, at every frame. It is worst
exactly where it is felt most — the first step after a target appears, which is when the reaction that makes the aim look
like a hand is paid.

`core/frame_sync.h` and the pipeline now decide when a step is worth taking. Every finished result is numbered
(`DetectionBatch::sequence`) and announced through `DetectionPipeline::setFrameSink`, which wakes the aim loop's sleep;
everything else about its cadence is unchanged, so the PID still sees even steps. The loop acts on a new result once —
two results of one picture are one picture — never within 2 ms of the last step, and never on a result already older than
40 ms, because a picture acted on *at once* after a stall is worse than one acted on at the next tick with its real age.

`AimLoop::Stats::frameLagMs` and `frameSteps` report how long a picture waited and how many steps answered one, and a log
line writes them about once a second. That is what a run on a phone can be judged by.

### Added — the floating button is the player's picture, and it follows the hand

The button was a round monogram in a corner it had been left in. It is now the image the player supplied
(`res/drawable-nodpi/overlay_bubble.png`), it opens at the **centre** of the screen, and it moves with the way the device
is held:

- past about 6° of roll it **turns towards the eye**, by a little over half the roll, capped at 32°;
- it **slides away from the lowered side** — the side the hand holding the phone is on — towards the middle of the
  screen, by up to 16% of the screen's shorter side, always kept whole on screen;
- below 6° nothing happens, because that is how differently two people hold the same phone; the correction fades in
  between 6° and 26°, so there is no jump at the threshold.

The geometry is `core/overlay_lean.h`, which is pure arithmetic with eight tests; `BubblePlacement` in Kotlin mirrors it
so the window can be moved without a JNI call per display frame, and a unit test pins the constants together. The device
is read by `TiltReader`, which fuses the accelerometer with the gyroscope where there is one — the accelerometer alone is
shaken by several degrees by the thumb dragging the button — and is registered only while the button is on screen.

`StaticBubbleView` is gone; `LeanBubbleView` draws the picture. A drag still moves the button and a hold still stops the
assist.

### Changed — the target is chosen by the app, from what it can measure

"Target pick" (nearest / biggest / most certain) and "Switching targets" (sticky / balanced / quick) are gone from both
the app's settings screen and the in-game menu. Six presets were six ways to be wrong about a decision the player had no
numbers for: the distance to the crosshair, how sure the detector is, how many times a box has been seen, and how large
it is on screen.

`targetCost` now ranks candidates as one number — the distance, multiplied by what doubt, inexperience and smallness are
worth as *shares* of it. The shares are bounded on purpose (0.75, 0.9 and 0.5), so a box the detector is unsure of, or
one seen once, never outweighs a target that is simply closer.

The switching policy is derived the same way by `switchPolicyFor`: how much closer a rival must be, and for how long,
comes from how much better it actually is, whether it has been proven, how well the current target is known, and whether
the crosshair is in the middle of a correction. A rival half as far is taken at once; one only slightly nearer has to
stay so for longer; one that is barely nearer is not taken at all. `AimSettings::setSwitching` still pins the old numbers
and still turns the derived policy off, so every existing measurement of the old behaviour remains meaningful.

### Changed — the aim like a hand is scaled by how large the target is

`HumanAim` reacted and flicked the same way whatever it was reaching for. A hand does not: picking a figure forty pixels
tall out of scenery takes longer than seeing someone filling a quarter of the view, and a thumb does not throw itself as
far past something it can barely see. The reaction is now up to 45% longer and the flick's overshoot up to 60% smaller
for a small target, both scaled by the amount the player set, so a distant target is reached for the way a person reaches
for it.

### Tests

`frame_sync_test.cpp`, `overlay_lean_test.cpp` and `aim_target_pick_test.cpp` are new; 21 new native tests and 9 new
Kotlin tests. The native suite is 474 tests. The eleven that fail on this machine are the same eleven that failed before
any of this was written, and all are environmental: nine `screenrecord` tests that need a phone's script environment, one
touch-ID expectation that differs on-device, and one camera-calibration confidence assertion. Every test selected by
`aim_`, `human_aim`, `frame_sync`, `overlay_lean` and `target_pick` passes.

### Fixed — volume up opens the floating menu directly

Volume down hides the floating windows without stopping the run. Volume up restores the windows if needed and opens
the menu without another tap. A separate press of volume up can also reopen a menu dismissed on screen; it is no longer
filtered by a cached visibility value. Configuration and reconnection do not open or close any windows.

The volume-key switch and press/release choice are live settings. `KeysConfigSync` sends them whenever they change
and on every new helper connection. A request the socket refuses is retried on the next step instead of being lost.
Holding both volume keys still gives back the touchscreen, independent of the shortcut setting.

### Fixed — the PID's brake no longer cancels the lead the feed-forward gives a running target

The brake is taken on the target's own screen velocity and is subtracted from the command, while the feed-forward adds
that same velocity divided by the camera's gain. A brake taken on the whole of it therefore does not damp the arrival
at all — it takes back the lead, and the faster the target the more it takes back. Measured on the project's simulated
game at 15 detections a second with boxes a few pixels off: a target running at 300 px/s held 16 px of RMS error with
the brake off and 37 px with a brake of 1.0; at 900 px/s, 52 px became 85 px. The shipped defaults were not immune —
`autoTune` gives a moving target a brake of about 0.5, which cost 5% at 300 px/s and 3% at 900.

The brake now acts on the share of that velocity the feed-forward is *not* already answering, so a straight runner keeps
its lead while the brake still resists the carry-over a strafe's reversal produces. Under the same conditions the brake
at 1.0 now gives 3.1 → 2.4 px on a still target, 118.2 → 116.2 px on a violent strafe, 16.1 → 17.7 px on a runner, and
52.4 → 55.0 px at 900 px/s: it finally helps where it is meant to, and no longer costs what it used to.

Two alternatives were tried and rejected on measurement, not on taste. A brake on the *error's* rate — the textbook D
term — gave 385 px of RMS error against 118 px on a violent strafe, because at 125 control steps a second a difference
of two errors is mostly three pixels of detector noise. And gating the brake on `movingShare` alone, without the
remainder, changed nothing: the feed-forward was being cancelled whenever that share was positive.

Three regression tests in `aim_brake_test.cpp` pin the property down — the brake may never make a runner harder to hold
than no brake, must not change where a straight runner is aimed, and must not cost a reversing target either. They fail
on the previous code and pass now. `aim_does_not_brake_on_a_velocity_it_does_not_believe` covers the same hazard for a
speed estimate the tracker will not vouch for.

The native suite was run against production C++ on the device. All 59 tests selected by `aim_` pass. The complete suite
is 443 tests with 12 failures, the same twelve that fail without these changes: a missing legacy int8 fixture, one
camera-calibration confidence assertion, nine `screenrecord` tests that need a phone's script environment, and a
touch-ID expectation that differs on-device.

### Added — the aim moves the way a hand does

A perfectly tuned feedback law is, unfortunately, also a recognisable one: it leaves the moment a target appears,
always after the same delay, closes at an even pace, and then holds the finger absolutely still. A thumb does none of
those things. `core/human_aim.h` now gives the aim the shape of one:

- **a reaction** of 55 to 210 ms before it starts moving, paid once per target rather than once per step, so a new
  target is reached for the way a person reaches for it;
- **a flick** that comes in over a tenth of a second and slightly too hard, followed by the smaller correction a person
  makes — capped, because an overshoot big enough to be visible is a worse aim, not a more human one;
- **an uneven closing speed**, wandering slowly around one, so no two gaps are closed in quite the same time;
- **short pauses** of 40 to 120 ms while the crosshair is already close, because a person re-reads the screen.

It only ever scales what the loop decides (about 0.65 to 1.15) plus a moment of holding still, never replaces it, so
the loop's stability margins are not spent on it. With the setting off — and with the amount at zero — every trait is
exactly neutral, which is what keeps the whole measured test suite describing what a run actually does.

The other half of looking human is in the touch layer: a finger the app is holding still used to be reported at the
same coordinate again and again, which is the plainest signature a script leaves. `TouchMux::nudgeAim()` now re-reports
it wandering a unit or two around the place the app asked for, at most every 120 ms, so a held aim keeps moving the way
a thumb resting on glass does. With the humanisation off nothing nudges anything, so the exact-value tests are
untouched.

`humanAim` and `humanAimAmount` are both saved, and both are in the overlay menu and the app's settings screen.

### Changed — the assist's finger keeps reporting while it is held still

See above: `TouchMux::aimDown` and `aimMove` remember the place the app asked for, and the helper's timer nudges the
reported position around it. A move that follows a nudge still ends at the place the app asked for, so the drift cannot
walk the finger away from the target.

## [0.3.6] - 2026-12-02

### Fixed — the recording size is only scaled when the saving is worth the resampling

`screenrecord` was told to record at `modelSize / regionSide` of the display whenever that was below 1.0. At the
defaults — a 400 px square against a 384 px input — that is 0.96, so the display was recorded at 1536x2458, the square
came back at 384 px, and this side scaled it **up** to 400 px with nearest neighbour. The detector then scaled it down
to 384 again.

Three resamplings for a 4% size difference, one of them nearest-neighbour, to save 8% of a readback. The picture is
damaged and nothing is gained — and a model fed a picture that has been through that stops finding what it should,
which is what "the model is not recognising anything" was.

The scale now only engages below 0.75, where the recorded area is at most 56% of the display's and the saving is
nearly half. `--no-scaled-record` still turns it off entirely for measuring.

### Fixed — NCNN's options were set the slow way round for ARM

Two options in `applyCommonOptions` were costing more than everything else put together:

- `use_fp16_arithmetic` was **on**. On ARM there is no fp16 arithmetic unit ncnn can use for it, so every operation
  converts to fp32 and back. It is a win on x86 and a large loss here. A 0.58 GFLOP model was taking 44 ms on a
  3.3 GHz core, which is 13 GFLOPS — a fifth of what the hardware does. It is off now; `use_fp16_storage` and
  `use_fp16_packed` stay on, because those are about how weights are held, which ARM does support.
- `lightmode` was **on**. It frees each intermediate buffer as soon as the layer that made it is done, which saves
  memory on a one-shot run and costs a malloc/free per layer on every frame of a live one. This network runs at a fixed
  input size for as long as the assist is on, so the buffers should be kept. It is off now.

### Changed — the GPU is used unless the CPU is clearly better

`kGpuMustBeFasterBy` was 0.80: the GPU had to beat the CPU by 20% or it was rejected. On this phone that meant Vulkan
was measured, found to be close to the CPU, and thrown away — leaving a 44 ms CPU inference as the whole bottleneck of
a route whose capture is 25 ms. It is 0.95 now: the GPU is used unless the CPU is clearly better. A GPU that is
actually slower is still refused, and the answer-agreement check still catches a fast-and-wrong driver.

### Changed — inference may use five fast cores, not three

The cap exists so the game keeps cores of its own, and it still does: on this phone's six-core cluster, five leaves one
for the game and the system. Three ran the network on half the fast cores it had.

### Added — the readout says how long the capture took

`grab <ms>` now sits beside the frame age, and `Pipeline:` lines in the log split the age into the time spent waiting
for a frame and the time spent in the network. A frame age of 190 ms says nothing about *which* half is slow, and three
rounds of work went into the capture without knowing.

## Unreleased

### Fixed — int8 inference is on, which fixes both the crash and the model

V10's weights are int8 and every one of its 102 weighted layers carries an `int8_scale_term`. The app was reading them
with `use_int8_inference` off, so ncnn took one byte per weight as four and every layer after the first read from the
wrong offset. That is what produced both symptoms that were reported as separate problems:

- **the app crashed on start** — `SIGSEGV / SEGV_ACCERR` inside `load_model`, from `loadModelFiles`, before a frame;
- **the model detected nothing** — when it did load, the class scores came out at 0.0002 and the boxes were noise.

An earlier attempt at this set `use_int8_storage` and `use_int8_arithmetic` along with the inference flag. Those two
are in ncnn's *"options for gpu inference"* group; setting them on a CPU net is what made that attempt crash, and the
conclusion drawn from it — "int8 crashes this build, leave it off" — was wrong. Only `use_int8_inference` is set.

This was settled by running the model through this exact `libncnn.a` on a host, not by reasoning about it:

| | result |
|---|---|
| int8 off | `SIGSEGV`, exit 139, inside `load_model` |
| int8 on | loads, runs, output `(6, 3024)`, no NaN |
| int8 on, real game frame | 12 anchors above 0.35 for the teammate class, highest 0.6675; none for the enemy class |

The frame used was a screenshot of the game with one cyan-rimmed character in it — a teammate by this model's own rule
— and the model called it a teammate and nothing else. That is the behaviour the model card describes, from the model
as shipped.

Two earlier conclusions in this file were wrong and are corrected here: that the model package was inconsistent, and
that int8 could not be enabled. Both came from testing on a synthetic image and from a crash caused by the GPU-only
flags. The offsets do add up — the file holds 102 int8 convolutions plus two `MemoryData` constant tables, and the
per-layer layout is a 4-byte tag, the int8 weights, `2 * out` float32 scales and one bias scale.

### Changed — V10 ships with both classes as bodies, and a new `model.json`

The V10 package was reissued with a different profile: `roles: ["body", "body"]` rather than `["body", "ignore"]`, and
`model.json` grew from 288 to 341 bytes. Its `.param` and `.bin` are byte for byte the same as before, so the int8
problem below is unchanged.

The role change matters on its own. `ignore` makes the decoder drop a box with `coveredByIgnored` — right for a model
whose second class means "this is the player's own character", wrong for this one, where class 1 is a teammate the
tracker should keep. A teammate is now a body; which of the two is aimed at is the rim colour's business, not the
class index.

### Fixed — the lead was being cut off at 150 ms, which is one dropped frame

The tracker refuses to project a position more than `maxExtrapolateNs` ahead, as a guard against a stale track being
carried across the screen on a guess. At 150 ms that guard was binding in normal play: the projection the aim needs is
the frame's own age plus the camera's delay, and at 16 detections a second a 125 ms old frame plus a 50 ms camera is
175 ms. So 25 ms of lead was silently thrown away — 22 px at 900 px/s — and two dropped frames lost 87 ms, or 78 px,
which is a whole distant body.

180 ms covers one dropped frame with the camera's delay on top. It is not more than that: 200 ms and 260 ms were both
measured and both break `the_camera_is_calibrated_while_the_player_turns_it_by_hand`, because a longer projection
carries more of the tracker's speed uncertainty into the fit that measures the camera's gain. 180 ms is the largest
value that passes every test.

### Added — a short tracker that watches the locked target between detections

The filter only learns from detections, so between two of them it carries a target forward at the speed it last
measured. A target that reverses, stops, or breaks into a sprint does something else. Measured against a simulation,
over one 62 ms interval at 16 detections a second:

| case | constant-velocity error | with the short tracker |
|---|---|---|
| steady 900 px/s | 0 px | ~1 px |
| reverses 900 → −900 | 56 px | ~1 px |
| accelerates 300 → 1500 | 38 px | ~1 px |
| stops 900 → 0 | 28 px | ~1 px |
| sprints 600 → 1200 | 19 px | ~1 px |

`ShortTracker` keeps the locked target's box as a small grey template at quarter resolution and searches for it in a
window around where the filter says it should be. Three things keep it cheap enough to run beside the detector: the
quarter scale (a correction of a few pixels is what is wanted, and a quarter-scale search resolves finer than the box
noise it corrects), a fixed template size (a 300 px body and a 40 px body cost the same), and a search window of a
tenth of the box each way.

It steps the search one full-resolution pixel at a time and downsamples only the template. Stepping by the template's
own stride was the first attempt and was wrong: at a 40 px box the stride is 4 px, so a 6 px move was reported as 12 px
and the tracker moved the box twice as far as the target did.

The correction reaches the filter through `Tracker::nudgeFromPicture`, as a position update with a variance of 400
square pixels — a standard deviation of 20 px, a whole distant body. It is a hint that bends the box a little, never an
observation that can outvote a detection. The aim loop reports the lock through a callback, so it still knows nothing
about the pipeline.

A patch that matches everywhere about equally is refused: when every candidate scores the same, there is no evidence
for any position, and reporting a confident zero correction on no evidence is the worst available answer.

### Unchanged — V10's weights are still int8 read as float32

Reissuing the model did not change its `.bin`. Int8 inference is still off because enabling it crashes this build of
ncnn during `loadModelFiles`, and the model therefore still does not detect correctly. That is the open item.

### Fixed — the app no longer crashes on start, and int8 is off until its fault is understood

Turning on `use_int8_inference` for V10 made the app die before it could show a frame. The device log is explicit:

```
F libc : Fatal signal 11 (SIGSEGV), code 2 (SEGV_ACCERR) in tid (aimbuddy-assist)
F DEBUG: #07 pc ... libesp_native.so (Java_com_aimbuddy_NativeBridge_loadModelFiles+376)
```

It faults inside ncnn during `loadModelFiles`, with no frame of ours in between, so the failure is in reading the
weights rather than in anything the app does with them.

Two explanations were checked and are both wrong, which is worth recording because they are the obvious ones:

- **The int8 kernels are missing from the vendored `libncnn.a`.** They are not: `convolution_packed_int8_asimddp`,
  `convolution_im2col_gemm_int8_asimddp` and their i8mm counterparts are all defined symbols.
- **The phone does not have the dot-product instructions.** It does: `/proc/cpuinfo` lists `asimddp` and `i8mm`.

What is still unknown is which layer ncnn faults on and why. So int8 inference is off again — a model that loads and
detects nothing is better than an app that cannot start — and the quantisation marker is still detected and logged, so
the situation is visible rather than silent:

```
W Model is int8 quantised (102 weighted layers carry int8_scale_term) but int8 inference is off:
  enabling it crashes this build of ncnn on load, so the weights are read as float32 and the detections will be wrong.
```

`NcnnDetector::setAllowInt8(true)` turns it back on at runtime for an experiment without a rebuild.

The honest state of V10 is therefore: **the crash is fixed, and the model still does not work.** Its weights are int8
and are being read as float32. Either the ncnn int8 path needs fixing, or V10 needs exporting as float32 — those are
the two ways forward, and neither is a setting.

### Fixed — the model is read as int8 when its weights are int8, which is why V10 did nothing

Robot Range V10 is a quantised model: every one of its 102 weighted layers carries an `int8_scale_term` — the `8=`
field on the layer line, `1` for per-layer scales and `2` for per-channel — and its `.bin` therefore holds one byte per
weight rather than four. The app never set `use_int8_inference`, so ncnn read those bytes as float32, took four times
as many weights as each layer declared, and every layer after the first read from the wrong offset.

Nothing failed. The network loaded, ran, and returned a `(6, 3024)` tensor of exactly the right shape. The tensor was
nonsense. From the outside that is "the model has no effect", which is what it was reported as, and it is the worst
shape a bug can take: everything that could have complained did not.

The numbers that pin it down, from the two models this project has shipped:

| | weighted layers with `8=` | declared weights | as float32 | `.bin` |
|---|---|---|---|---|
| V7 | 0 of 102 | 2,373,888 | 9.5 MB | 9.60 MB — float32, matches |
| V10 | 102 of 102 | 9,449,184 | 37.8 MB | 9.62 MB — one byte each, matches int8 |

V10's `.bin` read as float32 begins `1.221e-39, 130.8, -1.013e+04, 1.914e-23`; V7's begins `0, -3.233, 0.8444,
3.318`. The first is not weights. The second is.

`useInt8IfTheModelWantsIt` now reads the `.param` before the net is loaded, counts the weighted layers that carry the
marker, and turns on `use_int8_inference`, `use_int8_storage` and `use_int8_arithmetic` when there are any. It applies
to both backends, because the weights are the same bytes whichever reads them, and it logs which of the two it found so
a future model swap that changes the answer says so in the log rather than in a bug report.

`int8_param_test.cpp` pins the decision against both real `.param` files, so a swap that flips the answer fails a test
instead of shipping.

### Changed — the shipped model is Robot Range V10

Same graph as V7 — 320 layers, 3024 anchors, two classes — with new weights, so the decoding is unchanged. What
changes is how a teammate is recognised: V10 keys on the rim the game draws, **red or orange means an enemy, cyan or
no rim means a teammate**, rather than on appearance. Appearance does not transfer between teams or maps; the rim is a
property of the game.

Its weights were trained with INT8 quantisation-aware training. The file holds float32 and the `.param` carries no
`int8_scale` entries, so nothing in the inference path changes for it — `use_int8_inference` stays off, and the 9.62 MB
`.bin` is the same size on disk as V7's.

V7 is retired.

### Fixed — the recoil reach was measured in pixels, so a distant target got almost none of it

While the scene is being pushed by recoil, a locked target is allowed to stay reachable further out, and the finger is
allowed more travel per step. Both grew with how fast the push was — but "fast" was compared against a flat 2000 px/s.
A distant target is small on screen, so the same kick moves it far fewer pixels a second, and it earned a small
fraction of the growth a close target earned. The detection threshold had already been fixed to be a share of the
target's height; the reach and the travel cap had not.

Both now use `pushStrength()`, which measures the push in body heights per second. A push that moves the scene 1.5 body
heights a second is the same violent kick whether the body is 400 px tall or 40.

### Measured, and deliberately left alone

Three changes were tried against the simulated game and reverted, because the measurements said they did nothing or
made things worse. They are recorded here so the next person does not spend the same time on them:

| Tried | Result |
|---|---|
| `kSettleConstantScale` 1.0 → 2.2 | Pure loss. Settle time 0.659 s → 1.172 s, moving RMS 22.4 px → 31.4 px, overshoot stays 0.0 at every value. The dead zone already prevents the overshoot this was meant to stop. |
| `kMinHitsForFeedForward` 4 → 1 | Identical to the last decimal on every scenario. `movingShareOf`'s signal-to-noise test is what decides whether a speed is believed; this counter only rules out a velocity from a single detection, which cannot exist. |
| A feed-forward term for the push itself | Cuts the burst trail from 278 px to 185 px, but makes the loop swing: 4 zero crossings and >40 px overshoot in the delay-settle test, and it fires on a camera gain change that is not a recoil. Needs to be built on a push estimate that is not confused by a gain change, which is not a one-line change. |

The honest summary is that the recoil behaviour is the same as it was, except that the reach now scales with distance
the way the detection threshold already did.

### Fixed — the recording size is only scaled when the saving is worth the resampling

`screenrecord` was told to record at `modelSize / regionSide` of the display whenever that was below 1.0. At the
defaults — a 400 px square against a 384 px input — that is 0.96, so the display was recorded at 1536x2458, the square
came back at 384 px, and this side scaled it **up** to 400 px with nearest neighbour. The detector then scaled it down
to 384 again.

Three resamplings for a 4% size difference, one of them nearest-neighbour, to save 8% of a readback. The picture is
damaged and nothing is gained — and a model fed a picture that has been through that stops finding what it should,
which is what "the model is not recognising anything" was.

The scale now only engages below 0.75, where the recorded area is at most 56% of the display's and the saving is
nearly half. `--no-scaled-record` still turns it off entirely for measuring.

### Fixed — NCNN's options were set the slow way round for ARM

Two options in `applyCommonOptions` were costing more than everything else put together:

- `use_fp16_arithmetic` was **on**. On ARM there is no fp16 arithmetic unit ncnn can use for it, so every operation
  converts to fp32 and back. It is a win on x86 and a large loss here. A 0.58 GFLOP model was taking 44 ms on a
  3.3 GHz core, which is 13 GFLOPS — a fifth of what the hardware does. It is off now; `use_fp16_storage` and
  `use_fp16_packed` stay on, because those are about how weights are held, which ARM does support.
- `lightmode` was **on**. It frees each intermediate buffer as soon as the layer that made it is done, which saves
  memory on a one-shot run and costs a malloc/free per layer on every frame of a live one. This network runs at a fixed
  input size for as long as the assist is on, so the buffers should be kept. It is off now.

### Changed — the GPU is used unless the CPU is clearly better

`kGpuMustBeFasterBy` was 0.80: the GPU had to beat the CPU by 20% or it was rejected. On this phone that meant Vulkan
was measured, found to be close to the CPU, and thrown away — leaving a 44 ms CPU inference as the whole bottleneck of
a route whose capture is 25 ms. It is 0.95 now: the GPU is used unless the CPU is clearly better. A GPU that is
actually slower is still refused, and the answer-agreement check still catches a fast-and-wrong driver.

### Added — the readout says how long the capture took

`grab <ms>` now sits beside the frame age, and `Pipeline:` lines in the log split the age into the time spent waiting
for a frame and the time spent in the network.

This exists because three rounds of work on the capture route were aimed without it. A frame age of 190 ms says
nothing about *which* half is slow: a 190 ms age with a 30 ms inference means frames are arriving 160 ms apart, and the
same age with a 180 ms inference means the capture is fine and the network is the whole problem. The two are now
reported apart, and `RingHeader::grabNs` carries the capture's own cost so the app can show it without depending on a
log buffer that has rolled.

### Changed — inference may use five fast cores, not three

The cap exists so the game keeps cores of its own, and it still does: on this phone's six-core cluster, five leaves one
for the game and the system. Three ran the network on half the fast cores it had. `fastCoreThreadCount` never asks for
more cores than the phone has.

### Changed — the recording size is now a switch, so the two can be measured

`--no-scaled-record` makes the helper record at the display's own size. A recording that is not the display's size also
makes SurfaceFlinger scale every frame into the virtual display, and on some phones that costs more than the smaller
readback saves. Which is true here is worth measuring rather than assuming, and this is the switch that measures it.

### Verified — OpenMP is linked, and NCNN's threads are real

The vendored NCNN archives reference five OpenMP symbols, and `libomp.so` is in the built APK, so the CPU backend
does run its convolutions across threads. This was checked rather than assumed: an earlier attempt to "fix" a
suspected missing link turned out to add a second, keyword-signature `target_link_libraries` call that CMake refuses
to mix with the plain ones already there, and the build failed at configure time. It was reverted; the existing link
is correct and sufficient.

### Changed — the shipped model is Robot Range V7

V6 knew a teammate by the marker the game drew on it — a solid silhouette or a faint outline. With **no marker at
all** it fell back on general appearance and got it badly wrong: 613 teammates labelled as enemies on the new footage.
That is the worst error this app can make, because it only suppresses a box when the model says "teammate".

V7 is trained on an 848-frame capture where teammates are mostly shown with no outline. Its labels come from two
markers, each trusted only when actually drawn — cyan silhouette means teammate, a faint red rim hugging the body means
enemy — and frames with neither are left unlabelled rather than guessed.

At confidence 0.35 on that footage: enemy F1 0.747 → 0.950, teammate F1 0.124 → 0.950, teammates labelled as enemies
613 → 6. On the older 10,682-image set it gives up about eight points of teammate recall (0.795 → 0.718); the trade is
explicit and it is the right way round for the footage this build is for.

The `.param` is byte for byte V6's, so the graph and the decoding are unchanged. V6 is retired.

### Fixed — the stream is recorded at the size the detector needs, not at the display's

This is the change that makes the root route worth using, and it is worth being exact about why the earlier work did
not.

Measured on the development machine, our side of the capture path — reading a frame off a pipe, cutting the square
out, converting RGB to RGBA — costs **3.3 ms a frame** at 1600x2560, which is 579 fps. Everything else in that
budget belongs to `screenrecord`, and what it does per frame is a `glReadPixels` of the whole recorded surface
(15.6 MB), a per-pixel RGBA-to-RGB reduction, and a write of 11.7 MB. All of it is proportional to the recorded area,
and almost all of that area is screen the detector never looks at.

So `screenrecord` is now told to record smaller. The scale is `modelSize / regionSide` — enough that the square
arrives with at least the pixels the network reads, and no more, because past that point the detector resizes it down
again anyway. At the defaults that is a 400 px square against a 384 px input, so the display's 1600x2560 is recorded
at 1536x2458: the square arrives at 384 px, and `screenrecord`'s readback and reduction drop from 15.6 MB to 14.4 MB
per frame while its output shrinks from 11.7 MB to 11.3 MB.

The saving is real but modest at the default detection radius, and that is the honest number: the scale is capped at
1.0 because recording *larger* than the display is meaningless, so the win only grows as the square shrinks relative
to the display. A player who narrows the detection zone gets a proportionally larger saving — at a 200 px square the
scale is 1.92 and `screenrecord`'s work falls to about a quarter. The log line `screenrecord --raw-frames 1536x2458
(display 1600x2560)` says what was chosen.

The square is cut from the recorded picture at its scaled position and written back out **at the caller's size**,
because the caller's buffer is that big and every consumer downstream reads it at that size. Nearest neighbour on the
way back, deliberately: the detector resizes to the network's input regardless, so a smoother filter would cost time
and be thrown away by the next resize.

### Fixed — the capture ring's handshake, properly this time

The ring tore a frame intermittently — roughly one run in six — from the day it was written. Two earlier attempts at
it were wrong, and both are worth recording because they are the obvious wrong answers:

1. **Skipping the newest slot and the one being read.** Not enough. The reader read `published` and *then* wrote
   `readingSlot`, and in that gap the writer could publish and pick the slot the reader had just chosen.
2. **A consistent two-word snapshot of `consumed` and `readingSlot`, plus a `writingSlot` marker.** Closer, but the
   marker was checked by the reader *after* it claimed the slot, and between that check and the pixels being copied
   the writer could finish publishing and start again on the same slot.

What works is a handshake in which both sides claim and then check, so exactly one of them can be last:

- the reader claims `readingSlot`, then checks the slot's sequence and that `writingSlot` is not this slot;
- the writer claims `writingSlot`, then checks that `readingSlot` is not this slot, and drops the frame if it is;
- `release()` advances `consumed` before clearing `readingSlot`, so a writer that sees the slot as free also sees the
  frame as consumed.

Twenty-five consecutive runs of `ring_never_tears_a_frame_between_two_threads` now report 0 torn frames; before, it
failed about one run in six.

### Fixed — the root route reads the stream through a pipe, not a terminal

The streaming capture used a pseudo-terminal, on the belief that `screenrecord` refuses to write its raw frames
anywhere else. It does not: `prepareRawOutput()` calls `isatty()` and, when the answer is yes, *best-effort*
reconfigures the terminal with `cfmakeraw()`; when the answer is no it does nothing and writes the stream unchanged. A
pipe is the case the program already handles.

The cost of getting this wrong was measured, moving a 13.18 MB frame on the development machine:

| transport | per frame | throughput |
|---|---|---|
| pty | 290.5 ms | 45 MB/s |
| pipe | 5.7 ms | 2324 MB/s |

Fifty-one times slower. That put a hard ceiling of about 3.4 frames a second on the whole capture route no matter what
else was tuned, and it is the reason the root route read as a high ceiling with low throughput: the ceiling was real,
and it was this line. A pty copies every byte through the line discipline and wakes the reader for each chunk; a pipe
is a ring buffer between two file descriptors.

The square is also read in chunks of a few rows rather than a row at a time. The row-at-a-time version was written to
avoid holding a whole frame, and it made 3200 `read()` calls per frame on a 1440-pixel-wide display — where the cost of
a `read` is the syscall and the wake-up, not the bytes, so it was slower than the version it replaced while looking
like an optimisation.

### Fixed — the aim was led by the picture's age twice

`PlayerInput::frameAgeS` was added to the camera's delay when projecting where to aim, but the frame's age was already
in the projection: a track's filters describe the instant of its last detection, which is the frame's *capture* time,
so `snapshot(nowNs)` projects forward by exactly that age on its own. The result was a target projected twice as far
into the future as it should have been.

Measured on a target running at 900 px/s on a 30 Hz capture: 11.9 px of final error with no frame age, 45.7 px with a
0.10 s frame age — and 45.7 px again at 0.29 s, the two being identical because both requests had run into
`maxExtrapolateNs` and been cut to the same 150 ms. A double-counted lead does not merely fail to help: the crosshair is
driven to where the target will not be, and the feedback then chases that place. The lead is now the camera's delay
alone, and the age is the tracker's business.

### Fixed — the capture ring could tear a frame

`RingWriter::beginFrame` skipped only the newest slot and the one being read. That is not enough: `RingReader::take`
read `published` and then wrote `readingSlot`, and in the gap between those two statements the writer could publish a
newer frame and pick the slot the reader had just chosen — writing pixels the reader was in the middle of copying.
The sequence check in `take` did not save it, because that check happens before the pixels are handed out.

Two changes. The reader now claims the slot *before* inspecting it, which closes the window. The writer now treats
every frame numbered between `consumed` and `published` as off limits, not just the newest, and when no slot is free it
gives up on the oldest frame the reader has not taken rather than ever touching the one it is inside. The counter
`dropped` says how often that happened.

This was intermittent — about one run in six of `ring_never_tears_a_frame_between_two_threads` — and it had been
intermittent since the ring was written. Fifteen consecutive runs now report 0 torn frames.

### Changed — a far target is aimed at as closely as a near one

The head point sits a tenth of the way down the box, with a floor of `kMinAimInsetPx` = 3 px so it does not land on the
ground above a small figure. On a 24 px box that floor is 12% of the body, and the crosshair lands on the ground above
the head about as often as on it — which is what "not precise at distance" looks like from the player's side.

The floor is now a share of the box as well as a fixed number of pixels, so it stays on the figure at every size.
Measured in the simulator across four target sizes (220, 90, 44 and 24 px tall), the final error in body heights is
0.002, 0.012, 0.035 and 0.072 — the last being the detector's own 2 px of box jitter expressed as a share of a 24 px
figure, which no aim can beat.

### Changed — the shipped model is Robot Range V6

V5 only learned a teammate when the game drew a **filled silhouette**. In real matches the marker is often a faint
green outline with the character visible through it, and V5 scored those as enemies — the one error this app is
punished hardest for, because a box is only suppressed when the model says "teammate".

V6 learns both forms, with teammate labels merged from two detectors: a colour scan of the whole frame for silhouettes,
and a classifier inside each person box for the outlines the scan misses. On the same 10,682-image validation set at
confidence 0.35, teammate F1 rises from 0.667 to 0.795, teammate recall from 0.743 to 0.837, and enemy F1 from 0.763
to 0.788; teammates misread as enemies falls to one, and to none at 0.45.

The `.param` is byte for byte V5's, so the graph, the output layout and the decoding are unchanged. `Settings::confidence`
now defaults to **0.35**, which is where the model card puts the balance between the two classes.

V5 and V4 are retired rather than kept alongside V6: both misread teammates more often, and a player who stayed on one
would keep the error this build removes. Their folders and catalog entries are deleted on the first start after the
upgrade.

### Changed — the CPU and the network work on different frames at the same time

A frame went through the detector as one call: resize and normalise on the CPU, run the network, decode the answer —
back to back. Those three steps cost roughly 1 : 10 : 1, so the CPU sat idle for the whole inference and the network sat
idle for both ends of it, and every frame waited for the one before it to finish completely.

`Detector` is now three calls — `prepare`, `infer`, `decode` — and the pipeline runs them on two threads. While the
network works on frame N, the CPU prepares N+1 and decodes N-1. The newest frame is still what gets detected, so this
does not raise the frame rate; what it shortens is the age of each result, because the two ends of the pipeline no
longer queue behind the middle. `detect()` still runs all three back to back for callers with no second frame in flight,
and a colour detector, a test scene, or a network thread that could not be started all take that single-threaded path.

Two frames are inside the detector at once, which is what its two stage slots are for. Slot ownership moves strictly
one way — the CPU thread fills a slot and hands it over, the network thread runs it and hands it back — so neither
thread ever touches a slot the other has. A wait for the network is bounded by a stop, never by a timeout that would
reuse a slot still being written.

### Fixed — the root route no longer asks for a screen capture permission it does not use

Choosing the root helper still went through the MediaProjection dialog, and on Android 14+ that is not merely pointless:
the service declared `mediaProjection` as its only foreground type, so `startForeground` with it is refused unless a
projection has been granted. The root helper reads the display itself and has no projection at all.

The service now declares `mediaProjection|specialUse` and asks for the type its route actually needs, and the start
flow skips the dialog entirely when the settings pin the route to root and root is granted. Every other case — including
"Automatic", which can fall back to the projection — still goes through the dialog, because that is the route that has
to work everywhere. A pinned-root run that then finds the helper unusable reports the helper's own reason instead of
asking for a permission the player was never shown.

### Fixed — the streaming root route works, because it is given a terminal and told where its pixels go

Three things about `screenrecord --raw-frames` are not in its help text, and each of them, got wrong, is a route that
produces nothing at all or nothing usable:

- **It requires a file name.** `main()` ends with `if (optind != argc - 1) { usage; return 2; }`, so with no positional
  argument it prints its usage and exits before a single frame. It is given `-`, the one name it treats as "the raw
  stream goes to standard output".
- **A frame is three bytes a pixel, not four.** `FrameOutput::copyFrame` reads GL_RGBA and then runs `reduceRgbaToRgb`
  over the buffer, so a raw frame is `width * height * 3` bytes of RGB. Reading at a stride of four desynchronised on
  the first frame and every picture after it was noise.
- **The rows run bottom-up.** `Program::blit` is called with `invert = true`, so the first row written is the bottom row
  of the display. A reader that took row 0 from row 0 fed the detector an upside-down picture: the model ran, found
  nothing where the player was looking, and said nothing about why.

The pseudo-terminal is also put into raw mode **before** the fork, on the terminal itself. A pty starts with the usual
line discipline, and ONLCR turns every 0x0A byte the child writes into 0x0D 0x0A — one corrupted byte in every picture,
and a reader desynchronised for the rest of the run. Setting it on the master after the fork raced with the child's
first write, so the corruption appeared on some runs and not others.

### Changed — the square is read row by row, and the frame-rate cap is honest

`grabSquare` used to read the whole frame into a buffer and then copy the square out of it: an 18 MB allocation and an
18 MB copy per frame, to end up with a 1.8 MB square, paid for rows the detector never looks at. It now reads one row
into a reusable line buffer, converts the columns inside the square and drops the ones outside it where they land. The
bytes still come off the terminal — there is no seeking in a stream — but they are never all held at once.

`MAX_CAPTURE_FPS` was 12, on the reasoning that `screencap` costs a process per frame. That no longer applies to the
streaming route, which starts no process per frame, so the number was not a limit on what the phone could do — it was
the limit on what the route was allowed to do, and it is why the root route read as a higher ceiling with lower
throughput. It is 60 now: a cap, not a promise. The helper publishes what it can produce, and the ring's `dropped`
counter says how much the app did not reach.

### Fixed — the streaming root route works, because it is given a terminal

`screencap` costs a process per picture, which is most of a frame's budget. `screenrecord --raw-frames` writes frames
for as long as it runs, so it was the obvious replacement — and it produced nothing, because it configures its output
as a terminal (`isatty()`, then `cfmakeraw()`) and a pipe is not one. The helper then waited at start-up for a frame
that would never come: a run that loaded a model and then did nothing.

The reader gives it a **pseudo-terminal** now — `posix_openpt`, `grantpt`, `unlockpt`, the slave made the child's
controlling terminal, raw mode set on the master — which is a terminal by every test `screenrecord` applies. The
route is on by default, and `screencap` stays as the fallback so a phone where any of this does not hold still gets a
working run rather than a slow or broken one.

A stream that ends on its own — a rotation, a protected layer coming on top, the system reclaiming the process — is
started again, up to five times, instead of leaving the run reading a dead terminal for the rest of its life. That is
the difference between a route that works and one that worked once. A test stands a program in that fails unless its
output really is a terminal (`test -t 1`), so going back to a pipe would fail it.

### Fixed — the root route loaded a model and then did nothing

The streaming route added in the last build started `screenrecord --raw-frames` with its output on a pipe. That
program configures its raw output as a terminal — it calls `isatty()` and `cfmakeraw()` — and a pipe is not one, so
on a phone that takes that path it never writes. The helper then waited for a first frame that would never come, at
start-up, before announcing anything: a run that loaded the model and then sat there.

The route is off by default now and `screencap` is what a run starts with, which is what worked. The wait for a first
frame is bounded by `poll()` rather than being unbounded, so even with the route switched on a phone that does not
write gets a reason instead of a hang. A receive timeout would not have done it: that is a socket option and a pipe
ignores it.

### Changed — the aim is projected past the age of the picture, not only past the camera's delay

The assist aims where a finger it moves now will have taken effect, and that moment was calculated from the camera's
delay alone. But the boxes it is aiming from came from a picture that is already old: on the per-picture root route a
frame costs about a tenth of a second, and a target running at 300 px/s covers a third of a body in that. Aiming at
where that picture shows the target is aiming where the target was.

`PlayerInput::frameAgeS` carries the age from the pipeline's own measurement into the projection, so the lead is the
camera's delay plus the picture's age. A test feeds a runner and checks the aim moves the distance it covers in that
time — 16.8 px for 60 ms at 300 px/s.

### Changed — the root route streams frames instead of starting a process per picture

`screencap` does one picture per process: fork, exec, dynamic link, bring up a binder thread pool, capture, write the
whole display, exit. The capture itself is a compositor read — the same one MediaProjection does — so the great
majority of what a frame cost was starting up. `screenrecord --raw-frames` is started once, mirrors the display
itself, and writes raw frames to its standard output for as long as it runs. The per-frame cost becomes the capture
and one read from a pipe.

`ScreenSource::openWithScreenrecord` is that route. It is tried first, and `screencap` remains as the fallback for a
phone where it does not work. The helper also reports how its time is spent — frames a second, milliseconds a frame,
and how much of that was the read against the ring's own work — so the next change can be aimed at the part that
costs it instead of guessed at.

The raw frame layout is not documented, so the first frame is read and checked rather than assumed: a picture of a
real display varies within its first row, and a stream that does not is refused with a reason instead of feeding the
detector a picture shifted by a header for the rest of the run. Four tests cover the streaming reader with a stand-in
program: consecutive frames at the right offsets, the square cut out of the middle, a stream that ends mid-frame, and
a square that does not fit.

### Changed — the assist's finger no longer looks like a script

A finger added by a program is perfectly regular: the same coordinates rounded the same way, a pressure and a
contact size identical to the last one, a new contact landing on exactly the same pixel every time. None of that
happens with a thumb. `TouchMux::Humanisation` now adds a couple of raw units of position jitter to a touch-down and
half that to each move, and draws a fresh contact size and pressure for each contact, held for as long as it lasts.
The defaults are far below anything a player would notice and far above what a fixed coordinate pattern would be.

The generator is a seeded xorshift32 rather than `rand()`, so the values are identical on every machine and a test
can pin what it does. `setHumanisation` is switched off in the bookkeeping tests, which compare exact values, and
three tests cover the humanisation itself.

### Fixed — the settings screen no longer stutters under a finger

A slider called back on every step of a drag, and that path runs a JNI call, serialises the whole settings file and
rebuilds the settings view. One drag across the track did hundreds of those. The thumb now keeps its own value while
it is held and commits once, on release, which is the only time the settings file is written.

### Changed — the root helper reads the detector's square instead of the whole display

`screencap` writes the entire display every frame, and the helper read all of it into a buffer, then copied the
square out. That is two passes over about ten megabytes a frame for the few hundred kilobytes the detector looks at,
plus a fresh sixteen-megabyte allocation per frame. The square is now read straight into the ring's slot
(`ScreenSource::grabSquare`), the buffer the child writes into is kept between frames, and the rows above and below
are dropped rather than copied.

### Changed — a burst can be held down on a distant target

Two things kept the crosshair from being held on a small, far target. The travel cap — how much the finger may move
in one step — is a fixed few hundred pixels, written for a first cautious move while the camera's response is still
unknown; a held burst needs a long steady drag, and the further away the target the longer the drag for the same
correction. The cap now grows while the scene is being pushed. Separately, a push was recognised at a fixed
260 px/s, and a distant target moves the scene by far fewer pixels per second for the same recoil, so its climb was
never treated as a push at all; the threshold is now also a share of the target's own height.

### Fixed — turning the phone no longer loses every target on the root route

The root route had no `CaptureSession`, and `onDisplayChanged()` read the capture size from it. That read produced
`(0, 0)`, a geometry with a zero capture grid fails `isValid()`, so `computeRoi()` returned nothing and detection
stopped — starting in portrait and turning to landscape lost the model, and the other way round too. The capture grid
on that route is the whole display, so it is taken from the display now.

The helper also kept cropping the square it had measured at start-up. After a turn the display's shape is the other
way round, every frame it read had the wrong size, and `ScreenSource::grab()` refused all of them. The route is
restarted when the display changes shape, which makes the helper measure the display again; it takes a few hundred
milliseconds, once per turn, and a flag keeps the several callbacks a turn produces from starting it more than once.

### Fixed — a distant target is aimed at as closely as a near one

The dead zone — how close to the aim point counts as on target — had a floor of two screen pixels. That is a fair
share of a target filling a quarter of the screen and a tenth of one twenty pixels tall, and on a target that small
the head is only two or three pixels across: the crosshair settled beside the part it was aiming at and stayed there.
The floor is now a share of the target's height, so every target gets the same 4% dead zone.

The aim point itself had the same trouble from the other side. The head share is a tenth of the body, which on a
twenty-pixel figure is two pixels below the top edge — less than a detection box moves between frames, so the point
landed on the ground above the head as often as on it. It is held at least three pixels inside the box now. That
floor is in pixels, not as a share, so a target large enough to see a head on is not changed at all.

### Fixed — the detector was fed a picture with the wrong channel order

`screencap`'s raw header is `width, height, format, [dataspace]`, and the parser read only the first two words. The
third was dropped on the floor. That mattered because the format is not always RGBA_8888: RGBX_8888 (2) and
BGRA_8888 (5) also occur, and all three are four bytes per pixel — so the size check that decides the header length
passed for every one of them and the pixels went to the detector in whatever order the display happened to use. A
BGRA picture fed to a model trained on RGB has its red and blue exchanged, and the network then finds nothing while
reporting no error at all: it looks like the model failed to load, when in fact it loaded and was shown a picture
with the colours swapped.

The format word is read now, and RGBX and BGRA are converted to RGBA once per frame, in `ScreencapSource`. RGBX's
fourth byte is padding rather than alpha, so it is set opaque instead of copied — a transparent value there would
turn the whole picture black. Which format the display uses is written to the helper's error stream once, so the
first thing to check when a picture looks wrong is in the log.

`screencap_format_test.cpp` covers it with a stand-in program: RGBA passes through, BGRA and RGBX are swapped, a
12-byte header is read, and a picture that is two bytes short is refused rather than padded from the buffer.

### Fixed — the root capture route now actually connects

The route never worked on a phone with SELinux enforcing, and the app blamed the wrong thing when it failed.

- **The handshake was forbidden by SELinux.** The helper created a `memfd`, listened on an abstract Unix socket and
  passed the descriptor with `SCM_RIGHTS`. The helper runs in the `su` domain and the app in `untrusted_app`, and the
  policy grants `untrusted_app` no `connectto` on `su`, so the app's `connect()` failed with `EACCES` before a single
  byte was exchanged. The ring is now a plain file in the app's own `filesDir`, created and sized by the app
  (`rootCapturePrepare`) and opened by the helper as root, which needs no policy exception. `ring_transport.{h,cpp}`
  and its four tests are gone; `root_ring_test.cpp` covers the file route with two real processes.
- **A root failure was reported as "screen capture was not allowed".** `beginCapture()` called
  `fail(CAPTURE_DENIED, reason)` when the route was pinned to root, so a player who had granted screen capture was
  told to grant screen capture. `AssistState.Failure.ROOT_CAPTURE_FAILED` exists now, `Snapshot.detail` carries the
  helper's own words, and the home screen shows that sentence instead of the generic one.
- **The helper cropped as if every model were 384 px wide.** It read a setting called `modelInputSize` that nothing
  ever wrote. `NativeBridge.modelInputSize()` reports the loaded detector's real input size, and the helper's
  largest square is sized from it.
- **The detection-zone radius had no effect on the root route.** It was read with `toIntOrNull()`, so any fractional
  value failed to parse and the helper silently fell back to 200. It is read as a float now.

# Changelog

All notable changes to AimBuddy. Format inspired by [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

Dates are in ISO-8601 (YYYY-MM-DD).

## [Unreleased]

### Added
- The aim pulls the crosshair back down after a burst of recoil. Holding the trigger lifts the view and the target
  climbs away from the crosshair; past the field of view the assist used to drop it and stop pulling, which is exactly
  when it was needed. A locked target's reach now grows while the scene is being pushed, up to 8× the field of view, so
  the assist keeps dragging the view down through the whole burst. Separately, `fingerAnswered()` no longer calls a
  finger "ignored" when something else is clearly moving the picture — under sustained fire the net slide of the scene
  is small next to the finger's travel, which read as "the game is ignoring this finger" and made the assist lift its
  finger and wait while the muzzle kept climbing. Measured in the simulator: error at the end of a two-second burst and
  one second after it stops was 160→6 px at 900 px/s of recoil, 278→6 at 1600, and 392→6 at 2400, where before 2400
  never recovered at all. `app/src/test/native/recoil_test.cpp` holds four tests for it.
- Four native tests for the ring and the transport had been added in the previous change; with the recoil tests the
  suite is now 315.

### Changed
- The bundled model is **Robot Range V4**, two classes: class 0 an enemy to track, class 1 a teammate to leave alone.
  Same output shape as V2 (`(6, 3024)` at 384 px) with retrained weights, so no decode code changed. V2 is retired on
  upgrade, as V1 was.

### Fixed
- The root capture route worked in none of its four parts. The capture grid was set to the helper's square instead of
  the display, so `hasScreenShape()` was false, `computeRoi()` returned nothing and every box landed at the top left
  corner; `AssistService` then overwrote the geometry with the square's size again; the helper was never told which
  square to crop, so the detection-area setting did nothing on this route; and the route deadlocked, because `start()`
  waited for the app to connect while the line that tells the app where to connect was printed only after `start()`
  returned. `acceptClient()` also used `SO_RCVTIMEO` to bound `accept()`, which does not work on Linux. All four are
  fixed and the helper now does the same region arithmetic as `computeRoi()`. `docs/RootCapture.md` records each one.

### Added
- A second way to read the screen, for rooted phones. A helper process reads the display itself, crops the square the
  detector looks at, and keeps a shared-memory ring of it that the app maps — so the app never receives the system's
  second composite of the whole screen, and only the square is ever copied. `MediaProjection` remains the default and
  the fallback; the choice is Settings → Detection → Read the screen with, where "Root helper" reports a failure
  instead of falling back silently and "Automatic" falls back with the reason logged. `docs/RootCapture.md` says what
  the route actually saves, how the ring avoids tearing, and what is still unmeasured.
- `capture/` gained a three-slot lock-free ring (`frame_ring.h`), the descriptor handover that gives it to the app
  (`ring_transport.{h,cpp}`), a display reader built on `screencap`'s raw output with both the Android 12 and the
  Android 13+ header layouts (`screen_source.{h,cpp}`), and the helper itself (`root_capture.{h,cpp}`,
  `aimcapture_main.cpp`). `RoiCapture::ingestRegion()` lets a pre-cropped square enter the pipeline through the same
  door a locked `AHardwareBuffer` does.
- Twelve native tests for the above, run by `app/src/test/native/run.sh` with the rest: ring correctness, the
  region it carries, taking a formatted mapping over without resetting it, no tearing under two threads, the
  descriptor crossing to another process, refusals arriving as reasons, and `screencap`'s two header layouts.

### Changed
- The bundled model is **Robot Range V2**, two classes: class 0 an enemy to track, class 1 a teammate to leave alone.
  Output `(6, 3024)` at 384 px, read as `kChannelsFirst` with `roles: ["body", "ignore"]` — which is what makes the
  decoder drop a body box that a surer ignored box sits on, so a teammate is boxed and not aimed at. No decode code
  changed. The single-class `robot-range-384` of the previous build is retired on upgrade rather than left on the
  list, selectable and unupdatable.

### Added
- A detection model inside the APK. `robot-range-384` — an NCNN export of a single-class YOLO26n detector, 384 px
  square input — is released from the APK's assets into `files/models/robot-range-384/` the first time the app needs
  it, which is where a downloaded model lives. AimBuddy used to carry no model at all: the store is a static folder on
  GitHub, so on a phone with no network `Models` came up empty, Start sent the player to that screen, and the service
  reported "No model is installed". Now the app has a floor under it. The release is idempotent — a folder matching
  the recorded sizes and SHA-256s is left alone, so the cost on a normal start is three size checks — and it goes
  through the store's own download-then-swap, so a failure halfway keeps the working copy. `docs/BundledModel.md` has
  the layout, the release path, and how to replace or re-verify the model.
- A fourth model source, `BUNDLED`, shown as "Comes with the app" in the models list. A bundled model becomes the one
  in use only when nothing else can be: a player who chose a downloaded model keeps it. Deleting a bundled model marks
  it as one the player does not want, so the next refresh does not put it back; choosing it again restores it.

### Added
- TFLite models. A `.tflite` export of a YOLO detector can be imported under Models, Import, as one file, beside the NCNN `.param` and `.bin` pair. It runs through LiteRT 1.4.2: on the CPU through XNNPACK, or through LiteRT's GPU delegate (OpenCL, half precision) when that is more than 20% faster on the phone and gives the CPU's answer to a test picture, the rule the Vulkan path already follows. The app reads from the model whether it takes its picture pixel by pixel (Ultralytics before 8.4.83) or as colour planes (8.4.83 and later), and whether its tensors hold floats or 8-bit integers. On the emulator, with a photo of two people on screen, two YOLO26n exports from Ultralytics' own Android releases, one of each layout, found both people, with scores within 0.04 of Ultralytics' own LiteRT inference on the frame the app read. `docs/Training.md` says how to export a model that keeps up with a game.

- More `.tflite` models run. One exported with an open input size (Ultralytics' `dynamic=True`) runs at the size its description gives, or 320 px. One with 8-bit inputs for raw pixels (0 to 255) or for -1 to 1 is given colours in that range; only inputs for 0 to 1 were accepted before.
- `sh app/src/test/native/bench/run.sh crowd` measures the aim among enemies close together: two or three standing side by side, one running past one who stands, two strafing together, with the detector drawing one box round two that overlap in some frames. It counts how often the lock goes from one to another, how much of the time some head is under the crosshair, and how far the assist turns the camera once it is on them.
- `training/universal/` builds the next models: one for first-person shooters (the four PC sets and Standoff 2) and one for third-person shooters (Free Fire and PUBG Mobile). Standoff 2 comes from DragonData-4, screenshots labelled by people and split by day, and from match recordings labelled by the teacher models with a Standoff 2 teacher of its own, trained on DragonData, which decides who is a player there. `docs/Training.md` says how to build them.

### Changed
- The APK is 2.9 MB larger (10.6 MB), which is LiteRT's runtime and GPU delegate. The app opens them only when a `.tflite` model is loaded, so with an NCNN model they are never loaded and detection runs as before.
- The model is released when the assist stops. Every Start loads it again, so the copy held after a Stop only took memory while the game ran.

### Fixed
- Enemies standing close together no longer pull the aim back and forth. A detector often draws one box round two people who overlap; that box was taken for one of them, which moved its target to the middle of the pair and doubled its width, so the box jumped and the aim followed. Such a box now keeps every target inside it where it was, and moves none of them. In the simulated game, with two enemies 50 px apart boxed as one in 30% of the frames, some head was under the crosshair 100%, 100% and 99.5% of the time at 60, 30 and 15 detections a second, instead of 96.2%, 94.6% and 85.3%, and the assist turned the camera 0, 1 and 11 px a second instead of 29, 26 and 31. The gameplay clips score the same as before.

## [0.3.5-beta.3] - 2026-11-05

AimBuddy General 2 in the model store, targets followed more closely through turns, cover and missed frames, touch access through Shizuku 13.6.0 on Tecno, Infinix and itel phones, and fixes for screen stretching apps.

### Added
- The line to the nearest target can start at the top or the bottom of the screen instead of the crosshair (Visuals, Line starts at). From an edge it runs to the side of the box that faces it.
- `training/universal/`, the scripts that build AimBuddy General 2: they cut squares from gameplay video and PC screenshots the way the app cuts them, label the videos with two teacher models, train, export to NCNN and score the result on the PC sets' test pictures. Six tests in `training/tests` hold the labelling rules: where a third-person game draws the player, and which broadcast squares show a face card.
- The benchmark times one more step of a frame, decoding a three-class model's output: about 5 µs on a laptop processor, where running the model takes about 8 ms.
- `sh app/src/test/native/bench/run.sh cover` measures how the aim does on targets that go behind cover now and then, stop or start behind it, show only in part, or are found in some frames only.
- `training/universal/clip_frames.py`, `app/src/test/native/bench/replay.sh` and `training/universal/score_clips.py` replay stretches of gameplay video through the app's own decoder, camera motion estimator and tracker, and score the targets drawn against the players in each frame: how much of the time a player in view has a target on it, and how soon after coming out from cover.
- Two more benchmark runs. `sh app/src/test/native/bench/run.sh follow` measures how closely the aim follows targets that strafe, run and stop, on phones that detect 60, 30 and 15 times a second. `sh app/src/test/native/bench/run.sh camera` runs the simulated cameras alone, and each row of that table is now the average of five runs: with one run per row, the tracker change below looked like it cost 0.14 s of settling at a camera gain of 1.5, where five runs show 0.02 s.

### Changed
- AimBuddy General 2 in the model store, offered as an update to everyone with version 1. It learned from Free Fire and PUBG Mobile footage as well as four PC shooters, and it has a class for the player's own character, which the app leaves out, so a third-person game no longer gets the player boxed. It reads the same 256 px square as version 1 and takes as long: 8.1 ms a frame against 8.6 ms, on a laptop processor with the two run in turn. On 602 views from Free Fire and PUBG Mobile videos it was never trained on, holding 57 players counted by eye, at the default confidence it found 30 players where version 1 found 13, and it boxed the own character in none of the views where version 1 did in 111. It drew 6 boxes on things that are not people where version 1 drew 2. The scripts that build it are in `training/universal/`, and `docs/Training.md` lists its sources and how it was judged.
- Targets that turn, stop or start are followed more closely. Each target is now tracked by two filters side by side, a steady one for a target standing still or running straight and an agile one that finds a new speed within a frame or two, blended by how well each explains the boxes. A box much further off than even a sharp turn explains is trusted less, so one stray box cannot fling a target across the screen. In the simulated game the aim's error on a target strafing at 400 px/s and turning every half second went from 50.5 to 46.2 px at 60 detections a second and from 81.6 to 76.8 px at 15, and a target running at 300 px/s seen 15 times a second was under the crosshair 36% of the time instead of 9%. On a still target the aim settles 0.02 to 0.04 s later at most camera gains and 0.10 s later with a 110 ms delay.
- Targets that go behind cover, or that the detector misses in a frame or two, are followed more closely. A missed target keeps its pace until the hold time is up, in the box drawn and in the aim, where before it slowed at every frame that missed it. When it shows again, its speed is taken from how far it went while unseen. One forgotten after 350 ms is known again for a second after, when a box shows on its path, and is shown at once. In the simulated game a runner at 300 px/s hidden for 0.3 s out of every 1.2 s was under the crosshair 70% of the time instead of 54% at 60 detections a second and 60% instead of 37% at 30, a runner seen 30 times a second (one frame in ten missed) 98% instead of 79%, and a target strafing at 400 px/s and turning every half second 16% instead of 9% at 30 a second. A runner that stops behind cover is reached again 0.21 s after it shows instead of 0.11 s at 60 a second.

### Fixed
- A body box on the player's own character could come through next to the own-character box of the same figure. The model reads each place of the picture on its own, and neighbouring places on one figure can disagree; the own-character boxes were left out before duplicates were merged, so a weaker reading of the own character as an enemy was kept as a target. A body box that a surer own-character box overlaps by more than half is now dropped as well.
- When a player's box jumped further than a target can be matched (a quick move, or the detector boxing the player another way), a second target was started there while the first one coasted on, drawn, where the player had been, and steering locked on it followed the empty spot. A box that first shows right after a target was last seen, within one and a half box heights of its path, now keeps that target's identity when it is first drawn. On the tuning clips, targets drawn where no player was went from 1.76 to 1.06 a second at 30 detections a second and from 1.88 to 1.18 at 60, with players covered as often as before (82.5% of the time against 82.6%).
- When another app started a screen recording or a cast, Android ended AimBuddy's screen capture and AimBuddy stopped with nothing said over the game: the reason was only on its home screen. A message now says so over the game, and the home screen explains that Android lets one app capture the screen at a time.
- The in-game menu did not say what the touch area is for. It now says that the extra finger touches the screen inside it: placed over the fire button, the finger pressed it and the gun fired by itself.
- Steering could give up on a real target as if it were stuck to the screen like the player's own weapon, on phones that detect 60 times a second, when the camera stood still. To tell such a box from a target it watches whether the box stays put while the camera sweeps past, and it measured the sweep by adding up every slide between frames, so the small error in measuring a still camera counted as a sweep. It now takes the span the camera covered. In the simulated game, with the game ignoring the extra finger and a still target about 270 px from the crosshair, the target was given up on within 20 s before and is not now.
- With "Once on target" set to one correction, a target the lock left for another and then came back to got no new correction, because its first landing still counted. A lock that moves to another target now starts its landing afresh.
- The boxes steering had given up on, the player's own weapon for example, were remembered by number across a Stop and Start. Targets are numbered from 1 again in each run, so a real target of the new run could be passed over. They are forgotten at each Start now.
- When the list of given-up boxes was full, a box given up on for the first time took over the oldest entry along with that box's count, and was left alone for 6 to 12 s instead of 3.
- After the camera stood still while something that was not a target moved in view, such as a teammate or a muzzle flash, the next turn was misread or not read at all, and targets were shifted by the wrong amount as the player turned. The camera reader notes which parts of the picture stay put (the game's buttons, the own character seen from behind), and it took any frame in which 1.2% of the picture changed as one in which the scene slid. It now waits until a third of the picture's detail has changed. In a test scene, the turn after three seconds of standing still is read from its second frame, where before none of its first eight frames was. On the tuning clips, targets drawn where no player was went from 2.06 to 1.76 a second at 30 detections a second, and players were covered as often as before (82.6% of the time against 82.5%).
- The camera reader kept what it had learned about the picture when the region it reads changed size (another zone or model), so parts of the new picture stayed left out.
- After a stall a frame could carry an earlier time than the one before it, and part of the camera's turn was then counted twice.
- A Stop while AimBuddy was timing the graphics card at Start threw away the card's copy of the model, so the next Start had to load it again.
- A finger put down while the extra finger was in use could reach the game with the size, pressure or position of an earlier finger in its slot. A touchscreen reports only the values that changed since the last finger in a slot, and that finger may have touched before AimBuddy took the screen over. On a screen that reports the same pressure for every touch, the game could get a pressure of 0, which Android takes for a finger hovering. A new finger now gets every value its slot holds.
- When the touchscreen lost events part of the way through a group, the part already passed on (a finger lifting, for example) was never finished, and Android saw that finger down until the next touch event.
- A touchscreen that declares no range for its finger numbers (0 to 0) left the extra finger only the numbers 0 and 1, which two of the player's fingers could already hold, and Android then took two fingers for one. The merged screen now declares numbers 0 to 65535 and gives them out from that range.
- When the app could not hand the touch helper a lift of the extra finger (the link between them was full for a moment), the next touch-down slid the finger that was still down across the screen, and the camera turned as far. It now lifts the finger and touches down afresh.
- The merged screen copied the touchscreen's fuzz, so the kernel filtered the player's moves a second time and held back the extra finger's smaller steps. It declares none now.
- A touch that the system took back (another window or a system gesture claimed it) reached the in-game menu as a finger lifting, so it could press the control under it, Stop AimBuddy included. Such a touch now lets go of whatever it pressed without a click, in the menu and in the touch area editor.
- Closing the in-game menu with the floating button or the notification while AimBuddy asked for a colour to learn left the request on screen for good, over the game and in the picture the colour finder reads, with a Cancel button that no longer answered. The request now goes away with the menu.
- When the overlay's drawing surface could not be set up, what had been made for it before the failure was never released, once for each try.
- With "Once on target" set to one correction, steering did not let go of a target that kept moving. The correction counted as done only within 2 px of the target, which a strafing target never allows, so the finger stayed down. It now counts as done within a share of the target's size that grows with its speed, and in the simulation the finger lifted 1.2 s after reaching a strafing target instead of 3.5 s.
- A setting changed while AimBuddy was still reading its settings file, and a colour or camera response learned at that moment, were queued as references to values that no longer existed when the change was applied, so the setting could end up with a garbage value. The queued change keeps a copy now.
- Frames captured in the screen's old shape, which arrive for a moment after the phone turns between portrait and landscape, were mapped with the new screen size, so marks and the aim point were placed for the wrong shape. Such frames are left out now.
- Turning the phone from one landscape side to the other kept the targets that were on screen before the turn, at the places where their mirror images were. Targets are forgotten on any change of rotation now, as they already were when the screen size changed.
- Pressing Start right after a Stop that came during a Start could load a model into the detector from two threads at once, because a Stop does not interrupt a load that has begun. Loads take turns now.
- On a touchscreen that numbers fingers 0 to 9 instead of counting up, the player's next finger could arrive with the number the extra finger was using, and Android treats two contacts with one number as one finger. The merger now gives such a finger a number of its own, so the two stay apart.
- Cancelling a model download that had stalled did not end it if the store fetched a model's picture in the meantime: Cancel then closed the picture's connection, or none once the picture had arrived, instead of the model's. Pictures are now fetched outside what Cancel closes.
- A store list made for a newer version of AimBuddy was reported as no connection. The Models page now says the store needs a newer version of AimBuddy.
- On a screen set to another shape than the panel's (`wm size`, which screen stretching apps use), the extra finger touched the wrong place. Android shows such a screen in a frame centred on the panel, with bars beside it, and takes touches only inside that frame, while the finger was placed as if the screen filled the panel. On an emulator with a 1080 by 2400 panel set to 1080 by 1206 and turned to landscape, the game saw no movement from a drag of 200 by 120 px; it now sees 204 by 121 px, and 203 by 123 px with no size set.
- When another program held the touchscreen, for example a screen stretching app's fullscreen touch, switching steering on did nothing and the Home screen did not say why. It now says that another program is holding the touchscreen, and the message goes once that program lets go. The two cannot work at once: only one program can hold the touchscreen.
- On Tecno, Infinix and itel phones with Shizuku 13.6.0, the touch helper could fail to start through Shizuku, and the touch test said only that it could not be started. Shizuku started it inside a service of its own, and that service dies on these phones while it starts (Shizuku issue 2048). Shizuku now runs the helper directly, without that service. When the helper still cannot be started, the test now shows why under the message.
- Pressing Stop while the root prompt was open could bring up a second prompt, and AimBuddy then counted root as unavailable for as long as it ran.
- A new target needed three detections in a row before steering took it up, and one missed frame started the count again. In the simulated game, with a player running at 300 px/s, found in 60% of frames, at 15 detections a second, one run in five never took the target up before it was out of reach. A new target now keeps through one missed frame. Over the five runs the aim's average error went from 327 px to 39 px, and the other simulated cases moved by less than 2 px.

## [0.3.5-beta.2] - 2026-10-29

Colour detection that needs no model, two choices for what steering does on a target, a Touch access screen with a test button, and the fixes that five independent reviews of the code turned up.

### Added
- Two aim choices, in the app's Settings and in the in-game menu (English, Chinese and Russian). "Once on target" is what steering does when the crosshair is on a target: keep following it, as before, or make one correction, lift the finger and leave the aiming to the player until the next target (or until the same one has left the reach and come back). In the simulation the one correction landed on a still target 300 px away in under a second, and it did not follow a target swinging 140 px to either side afterwards, which is the point of it. "Switching targets" is how readily the lock moves to a target that has come closer to the crosshair: Sticky (the rival must be 45% closer and stay so for 0.3 s), Balanced (30% closer for 0.15 s, as before) or Quick (15% closer for 0.06 s, which moves from one player to the next almost at once).
- Colour detection, a way to find targets with no model (experimental). Under Settings, Detection, choose Colour for Find targets with, and press Start. Open the in-game menu, press Learn colour and tap the colour of an enemy's outline inside the blue square. AimBuddy takes the most vivid colour round the tap and looks in the square for patches of that hue (the tolerance is 14 degrees and can be set from 4 to 40). It closes the small gaps that scenery makes in an outline, joins the head and the body of one player, and keeps the patches that are shaped like a person and at least 40 screen pixels tall (10 to 300 can be set). Every patch is reported at 90% and tracked like a model's box. The overlay turns its own marks away from the colour looked for, because they are in the picture too, and the performance readout says Colour where it says CPU or GPU. A colour that is also in the scenery or on the game's buttons gives false targets. On the development emulator the finder took 6.6 to 9.8 ms a frame over a minute, and its targets were 20 to 28 ms old when they were ready.
- A Touch access screen, opened from the Touch access row on Home and from Settings, Touch (English, Chinese and Russian). It holds the choice of route (Automatic, Shizuku or root), shows where Shizuku stands (Ready, Tap to allow, Not running or Not installed, each with the tap that does the next step) and whether root has been allowed, which is only known once it has been asked for, and has a Test touch access button. The test starts the touch helper by the chosen route the way Start does, says "Works through Shizuku" (or root) or why not, and stops the helper again; it is off while AimBuddy runs, and a press of Start is refused with a message until it has finished. It replaces the dialog that the Home row used to open, and the choice of route moved from Settings to this screen. On the emulator the test passed through Shizuku with the choice Automatic and with the choice Shizuku, said "Root was not granted" for root (the app is not allowed to run `su` there), and left no helper process behind.
- A download from the store shows how much has arrived, how fast and how long is left, and can be cancelled at any moment: the read ends at once, even on a connection that has gone quiet, and nothing is left behind. A download that fails says why under the model (no connection, a damaged file, no space) and offers Try again, where it used to say so once in a message that went away. When the store cannot be reached, the list saved by the last visit is shown with a note that it is old.
- A benchmark program, `sh app/src/test/native/bench/run.sh`. It times the per-frame steps (the colour finder, the camera look, the tracker, one step of the aim controller, the touch merger and the overlay's fingerprint) and runs the aim controller against simulated games whose camera gain and delay differ from what it was told. The README shows its figures.

### Changed
- Streamer mode no longer blacks out the whole screen while the menu is open. The secure window now covers only the menu's column of the display (see-through, as wide as the menu with a margin, as tall as the screen), and the full screen overlay window is never secure. On an emulator, a screenshot taken with the menu open was 49.5% solid black in landscape (2400x1080, in x 136 to 1320) and 80.4% in portrait (1080x2400, where the menu fills most of the width), and the rest was the game; the earlier design gave 97.3% black in portrait. With the menu closed nothing is black and nothing of AimBuddy is drawn: no boxes, no outlines for the fields of view, no touch area, no labels, no readout, no button. Streamer mode also no longer draws the guides while the menu is open, the menu cannot be resized in it, and "Move or resize on screen" and "Learn colour" are dimmed with a note, because they draw over the game and the colour is read from the screen. If the system refuses the secure window, the menu stays shut and a message says why. An open menu is closed when the screen turns.
- The detector gets a frame before the camera motion is measured on it, and no longer waits for it. The measurement (the camera look, at most 30 a second) ran on the capture thread before the frame was handed over, so every frame it was made on reached the detector late by as long as it took. On the emulator, in a scripted scene where the extra finger turns the camera the same way every time, the frame age (from the frame being on screen to its result being ready) was 37.3 and 32.4 ms in two runs before the change and 12.0 and 16.7 ms in two runs after it, while a look took 1.5 to 21 ms on average in those runs. The emulator runs the app's arm64 code through translation, so these are not a phone's figures.
- The camera look is about 28% faster. It compared the length of a gradient with a library call (`hypot`) where the squares give the same answer, and it read five neighbouring samples in each step of its refinement from five separate places where one set of pixels serves. Replaying 778 looks recorded on the emulator through the estimator on a desktop processor, fastest of seven passes for each: 0.84 ms on average before, 0.61 ms after, and the slowest 4.0 ms before and 2.2 ms after. The answers differ by at most 0.00001. The log line `Camera:` says how long a look took, on average and at most.
- The overlay leaves a frame out when it looks like the last one it drew. The screen capture only delivers a frame when the screen changes, and the overlay is on the screen, so an overlay that redrew itself 60 times a second kept the detector running on a still picture. On the emulator, with AimBuddy running over the app's own home screen, the app's threads used 214% and 203% of a core in two runs before the change and 46.6% and 2.6% in two runs after it (the readout was still settling in the first). A moving game is not affected: its frames change.
- The in-game menu was redrawn. Sliders show their name and value above a thin track, and a drop down list has its name above it. The tabs stay in view while a page scrolls, and a page scrolls when you drag a finger up or down on it (a finger that moves sideways still drags a slider). The page buttons are pills as wide as the page, and Close and Stop AimBuddy are two full width pills under a divider, Stop in red. The colour detection settings are in a card, and the prompt for learning a colour is a rounded bar in the menu's colours, with a dot that shows whether the colour was found.
- Settings fit more on a phone held sideways. In a window shorter than 480 dp the rows sit closer (a slider row is 72 dp tall instead of 87, a choice row 89 instead of 99, a switch row 49 instead of 56), the gap between groups is 21 dp instead of 34, and the top bar slides away as the page scrolls forward and comes back at the first swipe the other way. A window about 1100 dp wide or more gets a third column. The ends of a slider's track now sit under the ends of the text above it, where they had been 15 dp inside. Measured on screenshots of the emulator at 2400 by 1080 (the third column at 1200 dp wide); portrait is unchanged.

### Removed
- The Touch access list in the in-game menu. It changed a setting that is only read when AimBuddy starts, so it did nothing while AimBuddy ran. It is on the app's Touch access screen.

### Fixed
- Pressing Stop within a few seconds of Start crashed the app when Shizuku was running: Stop interrupts the thread that waits for Shizuku to start the touch helper, and nothing caught the interruption. The wait now gives up quietly and the stop finishes. Found in 0.3.5-beta.1.
- Start did nothing for a player who had said no to the notification permission twice: the app asked again as fast as the system answered (50 times in 4 seconds on an emulator) and never reached the screen capture step. It asks once for each press of Start now.
- A model whose description file was unreadable or gave a network input of an absurd size could take the app down while it started. A size outside 32 to 2048 pixels is now left for the detector to work out, an unreadable description is ignored, and a failure while the model or the touch helper starts ends in a message instead of a crash.
- The model store showed an older list, or said it could not be read, when the list had been fetched fine but the copy kept for offline use could not be written (a full phone). The fresh list is used and only the copy is skipped.
- A download and an import that finished at the same moment could leave one of the two models off the list, though its files were there. Changes to the list are made one at a time now; a test that adds 300 models from two threads loses some without it.
- Starting the touch helper through Shizuku again soon after it had been stopped could hang for the whole 10 second wait and fail (the second of two restarts 12 seconds apart did, on an emulator). Shizuku keeps one record for each service, and the new start joined the one that was still being taken down. Each start asks for a service of its own now.
- The Home screen went on showing the touch helper as connected after it had gone away (the system stopped it, the touchscreen's device vanished, or the player held both volume keys). The app now notices within half a second, starts the helper again up to three times a minute (not after the volume keys, which the player pressed on purpose), and then says why steering is not available. Killing the helper on an emulator three times in 40 seconds brought it back each time in about three seconds.
- A damaged line in `settings.cfg` cost its setting more than its value: an empty or text value was read as 0 (10% detection confidence, camera sensitivity 0.1, a switch turned off) instead of keeping the default, `nan` got through the range limits to the aim, and a number too big for its type wrapped round to a valid-looking one. Such lines are ignored now, and a file whose last write failed is no longer put in place of the good one.
- A game that took no notice of the extra finger was touched again and again when the finger kept reaching the edge of its touch area. Each new touch started the wait for an answer over, so the game was never judged to be ignoring it: in a 20 second simulation the finger went down 172 times and was never lifted for a wait. The wait is counted over the whole run of touches now, and the same run ends with 6 waits that grow and 90 touches.
- The training pipeline split its frames into train, validation and test by hashing each frame's name, so frames cut from the same video, which look almost the same, landed on both sides. The validation score and the choice of `best.pt` then measured how well the model remembered its training frames. The split hashes the name of the video now and keeps all of its frames together. A test with 200 videos of 6 frames each finds every video in one split (it does not with the old rule). A dataset that was split by frame before keeps the frames it has where they are, and the frames added later follow their video. With only a few videos the validation split can come out empty, because each video goes to one split: the script says so and stops (training needs a validation set), and `--by-frame` gives the old frame by frame split for a tiny dataset, with an optimistic score.
- Switching steering off and on again, or turning the screen, kept the wait the game had earned by ignoring the finger before. After four ignored fingers the next touch was two seconds away, and stayed so across the restart. A restart forgets it now.
- The performance readout went on showing the last detection rate after the screen stopped changing, and a pause pulled the average down only slowly (a 10 second pause counted as one reading of 0.1 a second among the 20 or so that make up the average). It reads 0 once no result has come for a second, and the average starts again with the next results. On the emulator the readout said `0/s` 25 seconds after AimBuddy was started over a still screen.
- Two equal frames of a picture with no edges in it (the sky, a plain wall, a view filled by one enemy) were taken as proof that the camera had not moved, with full trust. In front of a plain wall the camera could turn while the measured slide stayed zero, and the finger could be judged ignored for it. Such a pair of frames earns trust in proportion to the edges it holds now, and none when the picture is flat.
- A touch area placed near the edge of the screen could be larger than the room it had. The touch helper holds a finger at the edge when it is sent past it, while the controller counted the whole move, so the camera measurements and the check for an ignored finger saw a turn that never happened. The area is cut back to the nearest edge now, and the overlay and the editor draw the circle the controller really uses (76 px for an area at 93% of the width of a 1080 px screen).
- The controller pulled at full strength while the player turned the camera by hand, so the player's turn and the extra finger's pull added up. A setting for giving way already existed, but nothing told the controller when the player was turning the camera. The touch helper now reports how fast the player's fingers move (speeds only, never positions), and while the finger on the same half of the screen as the extra finger's resting place is turning the camera, the controller closes the gap at 40% of its strength and takes it back as the finger stops (it falls away over about a third of a second). On an emulator, a swipe injected through the touchscreen device was noticed 0.4 s after it began; a swipe on the other half of the screen and a finger resting on the look area were not noticed at all.
- A tap on an open list of the in-game menu, such as the language list, closed the menu instead of choosing when it landed past the menu's edge. The list takes the tap now.
- On a phone whose detector runs slower than about ten times a second, the box on a target dimmed between two results, and the controller let go of the target and the finger touched down again. The simulation put numbers on it: at 8 detections a second no box was drawn on the target for 41% of the time and the finger touched down 8 times in 10 seconds; at 5 a second, 78% and 5 times. A result that has been waited for is now taken as the newest word there is, and a target that one result missed is held, and forgotten, by how often results come. The same runs now draw a box all the time and touch down once.
- A volume key device that went away (a Bluetooth headset out of range) made the touch helper use nearly a whole processor core for as long as it ran: 182 ticks of the emulator's processor in 2 seconds, where it needs none. The helper lets the device go and says so in its log.
- The first finger put down after the touch helper took the screen over could be filed in slot 0 of the virtual touchscreen when the real one had put it in another slot, because the touchscreen does not name a slot that has not changed. A finger the emulator's touchscreen put in slot 1 showed up in slot 0 before the fix and in slot 1 after it. The helper now starts from the slot the touchscreen is at.
- The extra finger could be lifted late, or put down in the wrong order, when the touchscreen had lost events: commands that waited for the end of a group of events went out after newer ones. They go out in order once the screen has caught up.
- A touchscreen that stopped answering while the helper caught up with lost events could leave the helper reading a freed merger. It stops reading at once now.
- The touch helper says in its log when no volume key can be read, which means holding both keys will not give the touchscreen back, and it closes the key devices it could not use.
- Turning the screen left the controller remembering where it had given up on a box, and where the targets and the camera's picture had been, in the old orientation. All three are forgotten.
- A setting changed while another was being saved by AimBuddy (the learned colour, the camera it measured) could be put back to what it was, because each part took a copy of all the settings and handed it back. They change settings under the lock now, and a setting changed before the file was read is no longer lost to it.
- The detector took the GPU for being faster even if it gave a wrong answer, which some graphics drivers do (zeros, or numbers that overflowed half precision), and then saw nobody. It runs a test picture through both and uses the GPU only if its answer is the CPU's.
- A pair of model files that was imported became the model in use whatever it held, and Start then failed. The pair is loaded and run once when it is imported, and one the detector cannot read is deleted with a message, so the model in use stays as it was. Checked on the emulator with a pair of damaged files, which were refused and left nothing behind, and with a good pair, which was kept.

### Upgrade note
It installs over 0.3.5-beta.1 and keeps the settings and the downloaded model. A copy of 0.3.5-beta.1 can also take it through the app's own updater, under Settings, About, Updates.

## [0.3.5-beta.1] - 2026-10-28

A rebuilt app with a model store and updates from inside the app. The APK no longer carries a model, and a debug build is published beside the release one.

### Added
- Updates from inside the app. It reads the project's releases on GitHub and offers a newer one on the Home screen and in Settings. Before it installs anything it checks the SHA-256, the package name, that the version is newer and that the signing certificate matches the installed copy, then hands the file to Android's installer. If an update is signed with another key, the app says so and links to the releases page. This is the first release that can do this, so it has to be installed by hand once.
- A model store. `model/index.json` lists the models in the `model` folder and the Models screen installs them. Each file is checked against its size and SHA-256, the old model stays until the new one is complete, and updates are offered. AimBuddy General is published there. A first run opens on the Models page with a short guide to downloading a model or importing your own; when the first one is in, the page says so and points back to Start. Pressing Start with no model leads there too.
- A touch helper, `libaimtouch.so`, started through Shizuku or root. It takes the real touchscreen over, passes your touches to a virtual copy and adds the assist's finger as one more contact. It takes the screen only when no finger is on it, needs a heartbeat from the app, and gives the screen back when both volume keys are held or when it dies.
- Measuring the game's camera while you play: how far the picture slid between frames, and from that the camera's gain and delay. The aim controller plans through that delay, starts with small moves until the camera is known, and lifts and puts the finger down again when the game ignores it.
- Ten box colors, ten accent colors, a performance readout, a Menu button in the notification, and a notice on the first run that the app is free and open source.
- Two outlines for the fields of view: a blue square for the area the detector looks at and a red circle for how far the assist reaches. They are drawn while you play, each with a switch in the app and in the in-game menu, and always while the menu is open.
- Detection eases off when the phone reports that it is getting hot: at most 30 detections a second when it is warm and 15 when it is hot, and full speed again once it has cooled down.
- A launcher icon made of TV static, edge to edge in every layer, so it fills whatever shape the launcher cuts. Each build draws its own (`-Paimbuddy.iconSeed` repeats one). The floating button is a bubble of the same static, drawn anew each time it appears.
- A debug APK beside the release one on every release, `AimBuddy-v<version>-debug.apk`. It installs as a separate app (`com.aimbuddy.debug`), is signed with the same key, and updates itself from the debug file of later releases.
- Labelling training frames with a model made for your game and exported to ONNX (`--teacher-onnx`). The model reads the frame in tiles at the pixel size it was trained on.
- Tests for the tracker, the aim controller against a simulated game and a simulated person steering by hand, camera motion, the touch merger, the detector's decoding, the settings, the update logic and the model store.

### Changed
- Every screen is rebuilt in Compose, with a top bar that carries the screen's title, settings in groups, tiles for the models and no splash screen.
- Detection reads only a square around the crosshair, on the CPU or the GPU, whichever is faster on the phone, and the tracker follows targets through missed detections.
- Settings live in one text file, `settings.cfg`, and are saved a moment after each change. The assist starts off on every run.
- Streamer mode draws nothing over the game and makes the floating button invisible, and the menu is secure only while it is open. The old design blacked out the game in recordings.
- The overlay draws in a `TextureView`.
- The app carries no model. The release APK is 7.2 MB, down from 12.7 MB, and AimBuddy General (9.2 MB) is downloaded from the store the first time.
- Debug builds install beside the release build as `com.aimbuddy.debug`.
- The release workflow builds both APKs, signs them with the upload key and checks them before it publishes: that the signatures verify, that both use the key of the previous release, that each has the right package and version, and that neither carries a model.
- The training pipeline writes `model.param`, `model.bin` and `model.json` to `training/outputs/export/` and no longer writes into the app's assets.
- The documentation is rewritten to match.

### Removed
- The old aim settings: presets, stabilization filters, velocity lead, anti overshoot and damping. The closed loop controller needs none of them.
- The old target renderer and overlay window.

### Fixed
- Pressing Stop soon after Start froze the app until the CPU and GPU timing that runs at the start had finished. On an emulator that took 54 seconds and Android showed the app as not responding. Stop now ends the timing at its next step, and a Vulkan device that is only the CPU (an emulator's) is left out of it, which brings the timing there down to 3 seconds.
- Boxes trailed the targets while the player turned the camera, by about 45 px in a simulated match. The camera is now read on the captured frames up to 30 times a second, not only on the frames the detector looks at, and the player's own turn is carried a little past the newest frame. The same match now shows about 7 px.
- Ghost boxes: a box the detector reported for a single frame was drawn for a moment. A new target is now drawn from its third sighting on, or at once when the detector is at least 90 percent sure.
- Boxes of still targets wandered about 6 px between screen refreshes. They are smoothed harder now (about 3 px), and only the part of a target's speed the tracker is sure of is carried forward.
- The assist stayed timid whenever the player turned the camera by hand: it could not measure how far the game's camera moves per finger pixel, found a gain and delay that were wrong with a confidence of about a third, and was therefore allowed only small moves. In 60 simulated matches with a swinging player it now finds the gain within 15 percent in 57 of them (23 percent off at worst) and the delay within 5 ms. Before, it found the gain within 15 percent in 1 of the 60, and was 88 percent off at worst.
- Boxes came and went because the app's own outlines changed what the detector saw: the overlay is part of the captured picture, and on frames of a free shooter a full outline close to a target moved the model's confidence in it by 0.28 on average and lost one target in five. Targets are now marked with corner brackets a good way off them, which moved it by 0.09 to 0.13 and lost none (ten boxes, measured offline).
- The assist chased a box stuck to the screen (the player's own weapon or character taken for an enemy) for ever: in a simulated match it turned the camera more than 13,000 px in 12 seconds and lost the real enemy. It now gives up on such a target for a few seconds, longer each time, and the overlay stops drawing the box.
- Touches did not reach the game through the overlay on Android 12 and newer.
- The app crashed when the touch helper's output was cut short.
- The first assist touch after the touchscreen changed hands was ignored by the system. The app now waits 700 ms.
- A model that fails to download, or a damaged model list, no longer harms the model in use.
- A model's description in the store was cut off after two lines. It now gets three.
- Chinese text used half-width punctuation.

### Upgrade note
- This release installs over beta 2 and beta 3 without uninstalling, because all three are signed with the same key. The settings were rebuilt, so they start at their defaults. The app no longer carries a model, so after the update it opens on the Models page once, where you download AimBuddy General or import your own.

---

## [0.3.0-beta.3] - 2026-08-09

Release signing fix, correct in-app version reporting, and a 61% smaller APK.

### Fixed
- Installing a release APK failed with "App not installed as package conflicts with an existing package". The release build type was signed with `signingConfigs.debug`, whose keystore is per-machine and is regenerated from scratch on a clean CI runner, so every build carried a different signing certificate. Android keys an installed app on (`applicationId`, certificate), so no two AimBuddy APKs could be installed over one another. Release builds now use a dedicated, stable keystore supplied through `keystore.properties` or the `AIMBUDDY_KEYSTORE_*` environment variables.
- The ImGui window title and the Info tab reported `v0.0.0-dev` in every build. Gradle passed `AIMBUDDY_VERSION` to CMake as a cache variable, which the compiler never sees, and `CMakeLists.txt` never promoted it to a preprocessor define, so `utils/i18n.h` always fell through to its default. CMake now defines it for the compiler and warns if Gradle fails to supply it.

### Performance
- Release APK shrank from 32.59 MB to 12.66 MB. `proguard-rules.pro` carried a blanket `-keep class androidx.compose.** { *; }`, which disabled R8 shrinking across every Compose artifact and pinned the whole of `material-icons-extended` into the dex. The app references nine icons; dex dropped from 21.64 MB to 2.07 MB with all nine retained.
- Dropped v1 (JAR) signing. It is only consulted below API 24 and `minSdk` is 30, so its per-entry digests in `MANIFEST.MF` and `CERT.SF` were roughly 93 KB of dead weight. v2 and v3 remain enabled.

### Changed
- The release workflow now requires the signing secrets and fails instead of publishing an unsigned or debug-signed APK, verifies the APK signature after building, and prints the signer's SHA-256 fingerprint to the job summary so certificate drift is caught before release.
- Release assets are named `AimBuddy-v<version>.apk`; the misleading `-signed`/`-unsigned` suffix is gone.
- Local release builds without a configured keystore still fall back to the debug key for convenience, but now warn that the APK must not be distributed; the same fallback is a hard error when `CI` is set.

### Upgrade note
- Because earlier APKs were signed with throwaway keys, this release cannot be installed over an existing AimBuddy build. Uninstall the old version first (`adb uninstall com.aimbuddy`, or long-press the app icon → Uninstall). Subsequent releases will upgrade in place.

---

## [0.3.0-beta.2] - 2026-06-04

UX overhaul and critical APK installation fix.

### Added
- Premium Compose-based Model Store UI replacing legacy Alert Dialogs. Features tabs for browsing available models from GitHub and managing installed models with options to download, switch, and delete models.
- Support for deleting downloaded/imported model files through the UI.

### Fixed
- Fixed immersive landscape layout breaking/shifting by implementing an in-window animated menu overlay for the 3-dot dropdown, avoiding system bar visibility toggles caused by system PopupWindows.
- Fixed APK installation failure ("package is invalid") on modern Android devices by automatically signing release builds using the debug signing configuration when no custom release keystore is provided.

### Changed
- Redesigned home screen into a landscape-optimized side-by-side panel layout, grouping Status and Active Model information on the left and primary actions with input backend chips on the right.
- Enhanced launcher status reporting by mapping internal JNI status strings to professional, descriptive titles and subtitles (e.g., translating "Model Loading" to "Initializing Model" with detailed buffer allocation details) for better user feedback.

---

## [0.3.0-beta.1] - 2026-05-31

Tooling, docs, and release-automation pass on top of 0.2.0-beta.1.

### Added
- Beginner-friendly Shizuku setup guide at `docs/ShizukuSetup.md` covering wireless-debugging pairing, ADB start, root start, permission grant, post-reboot behavior, OEM battery-saver workarounds, and troubleshooting.
- GitHub Actions release workflow at `.github/workflows/release.yml`. Triggered on every push to `master` that modifies `CHANGELOG.md`; reads the top non-Unreleased version heading, verifies it matches the `aimbuddy.versionName` Gradle property and is not already tagged, builds the release APK with the Android SDK action, optionally signs with a keystore from repository secrets, and publishes a GitHub Release with the changelog section as the body and the APK attached.
- Centralized version metadata. `aimbuddy.versionName` and `aimbuddy.versionCode` live in the root `gradle.properties` and are consumed by `app/build.gradle` (APK metadata + `BuildConfig.AIMBUDDY_VERSION`), by the native side through a new `-DAIMBUDDY_VERSION=...` CMake define, and by the release workflow when validating that the changelog matches the build. The ImGui menu title and Info tab now read from that single source rather than hardcoded literals.

### Changed
- Updated mermaid diagrams across `docs/Architecture.md`, `docs/Performance.md`, and `docs/Training.md` to reflect the 4-slot ring buffer, event-driven aim loop, Shizuku permission branch, and the new `automate.py` end-to-end pipeline.

---

## [0.2.0-beta.1] - 2026-05-29

Major feature release. Touch parity, streamer mode, Chinese UI, redesigned launcher, full training-pipeline overhaul, and a significant runtime memory/CPU pass.

### Added
- Streamer mode toggle in the Visuals tab that sets `FLAG_SECURE` on the overlay and floating-icon windows and calls `SurfaceView.setSecure(true)` on the GL surface so the overlay is stripped from MediaProjection, screen recorders, screenshots, and mirroring while still visible on the user's own screen.
- Chinese (`中文`) UI language alongside English. New `utils/i18n.h` holds the per-key translation table. CJK font loading tries `/system/fonts/NotoSansCJK-Regular.ttc` and other vendor fallbacks first (works on every modern Android with no APK bloat), then falls back to `assets/fonts/cjk.ttf` if a user-bundled font is present. Language is persisted in `UnifiedSettings.language` and chosen from the Visuals tab.
- Redesigned launcher screen built on Material3: `CenterAlignedTopAppBar` with an overflow menu (Import model / Model store / GitHub), a status card with a colored state pill (grey idle, amber waiting, green running, red error), backend-readiness `AssistChip`s for Root and Shizuku, and a single primary `FilledTonalButton` that toggles between Start and Stop. New dark palette tuned for the launcher.
- Teacher-driven auto-labelling pipeline (`training/src/auto_label.py` + `scripts/08_auto_label.bat`) that runs a large COCO-pretrained YOLO (default `yolov8x.pt` at `imgsz=1280`) over `raw_frames/` and emits YOLO-format enemy labels - replaces hours of manual box-drawing with minutes of spot-checking.
- Hard-negative mining (`training/src/mine_negatives.py` + `scripts/09_mine_negatives.bat`) for empty-label samples from `raw_frames/negatives/`, used to suppress false positives on menus, vehicles, friendly NPCs, etc.
- Active-learning sweep (`training/src/active_learning.py` + `scripts/10_active_learning.bat`) that scores unlabelled frames by uncertainty and teacher-student disagreement and surfaces the top-N for review.
- Stable hash-based train/valid/test split (`training/src/split_dataset.py`) that never moves a frame between splits, so re-running the pipeline as new data lands stays leak-free.
- End-to-end automation script (`training/src/automate.py` + `scripts/00_automate.bat`) that runs setup -> extract -> auto-label -> mine negatives -> split -> validate -> train -> NCNN export -> active-learning, checkpointing to `outputs/reports/automate_state.json` so a re-run resumes from the last failure.
- Separate train-time and runtime image sizes: train at `imgsz=640` for distant-target recall, export NCNN at `runtime_imgsz=256` for mobile latency. New `[augmentation]` block in `config/config.ini` (mosaic, mixup, copy-paste, HSV, perspective) so the model generalizes across maps/outfits/poses.

### Changed
- Touch backends rebuilt for true user+aim parallelism:
  - **uinput (root):** removed `EVIOCGRAB` on the real touchscreen and the reader thread that mirrored events back through uinput. The steering now owns a separate `aimbuddy-virtual-touch` device with its own slot 0 and tracking id (`0x7000`); the kernel reports both devices to InputDispatcher, so finger and aim contact dispatch as parallel streams.
  - **Shizuku (non-root):** synthetic `MotionEvent` carries `deviceId = -1` and pointer id `19`, keeps its own `downTime`, and uses `INJECT_MODE_ASYNC` so InputDispatcher routes the synthetic gesture as a parallel stream rather than merging it into the user's pointer history.
- Aim controller smoothed for less shake: heavier blend when locked, cubic ramp-to-zero below 2 px, derivative gain attenuated near lock, removed `usleep()` calls from `applyMovement`. Velocity-lead lookahead now scales with measured pipeline delay (capped at 80 ms) and the default `velocityLeadFactor`/`velocityLeadClamp` were tripled so running targets are actually predicted.
- Aim loop is now event-driven: condition-variable wakeup from `updateTargets()` triggers the first touch within one inference cycle of acquisition; sleeps for 120 ms when the steering is off instead of polling.
- Target tracker resets EMA/Kalman filter state when a track is re-acquired after being lost, eliminating ghost-box drag.
- Runtime crop ceiling reduced from 480 px to **320 px** (`Config::CROP_SIZE`). Smaller resize ratio into the model (1.25x vs 1.875x) cuts per-frame CPU; the smaller FOV also matches what `imgsz=256` actually resolves cleanly.
- Frame ring buffer reduced from 8 slots to **4 slots** (`Config::RING_BUFFER_CAPACITY`). Halves peak AHardwareBuffer footprint (~28 MB -> ~14 MB). The inference loop drains-to-latest each iteration, so deeper buffering only added latency.
- ImGui overlay render now capped to 60 FPS (90 FPS while the menu is open), preventing 120/144 Hz panels from redrawing the overlay twice per inference frame.
- Frame extraction default `--source-crop` changed from 480 to 320 to keep train/runtime preprocessing geometrically identical.
- Stronger training augmentations enabled by default (`mosaic=1.0`, `mixup=0.15`, `copy_paste=0.30`, wider `scale=0.6`, larger `hsv_v=0.45`); `close_mosaic` bumped to 15 so mosaic stays active longer in the schedule.
- ImGui tab labels, presets, sliders, and footer translated through `T(Key::...)`; per-frame language sync so a toggle takes effect immediately.

### Fixed
- The user's finger and the steering finger can now run simultaneously on both backends - previously one would cancel or replace the other depending on backend.
- Aim no longer flicks toward stale "ghost" boxes after target re-acquisition.
- `usleep()` calls inside the aim loop no longer stall the controller mid-move.

### Docs
- `CHANGELOG.md` (this file).
- `docs/Architecture.md`: rewrote the Input Injection section to describe the parallel-stream design; added Streamer Mode section; updated the threading diagram to event-driven aim loop.
- `docs/Performance.md`: documented the 320 px crop ceiling, 4-slot ring buffer, runtime memory budget, and overlay render cap.
- `docs/SettingsGuide.md`: updated lead defaults; documented `streamerMode`; refreshed preset tables.
- `docs/Training.md`: added "Skipping Manual Labelling" section covering teacher auto-labelling, negative mining, active learning, and the high-train / low-runtime imgsz split.
- `app/src/main/assets/fonts/README.md`: documents the system-font-first CJK loading strategy and when a user would need to drop their own font.

---

## [0.1.0-beta.1] - 2026-04-25

Public-facing beta tag - corresponds to `bf93b26 feat: add Shizuku support for non-root input backend and enhance touch handling`. This is the first build that runs end-to-end on devices without root.

### Added
- Shizuku non-root input backend (`ShizukuInputInjector.kt`) using the hidden `IInputManager.injectInputEvent` API surfaced through Shizuku's binder wrapper. Adds the second supported touch path beside the root/uinput one.
- Backend toggle in the Aim tab and persisted `touchBackend` setting (0 = uinput, 1 = Shizuku).
- Permission flow: `requestShizukuThenMediaProjection()` mirrors the existing root flow, with binder listeners that auto-detect connect/disconnect.

### Changed
- Touch handler abstracted behind `TouchHelper::setBackend()` so the native aim controller calls a single API and `TouchHelper` dispatches to uinput or the Shizuku JNI bridge.

---

## [0.1.0-alpha.4] - 2026-04-16

Maps to `6223d76 feat: implement model store functionality with GitHub integration and local model management`.

### Added
- In-app model store (`ModelStoreRepository.kt`) that fetches model metadata from a GitHub repo branch, lists available models with size/description, and downloads/unpacks them into `filesDir/models/<id>/`.
- Installed-model catalog (`ModelCatalog.kt`) that tracks bundled, locally-imported, and store-downloaded models; the active model selection is reflected in the main-activity status text.
- Switcher dialog to choose between installed models, with hot-reload via `nativeShutdown` + `nativeInit` when the app is idle.

### Changed
- `nativeSetModelPaths(param, bin)` lets the native detector pick up store/local model files instead of always loading from assets.

---

## [0.1.0-alpha.3] - 2026-04-07

Maps to `933f7d0 feat: enhance model loading and import functionality in MainActivity`.

### Added
- Local model import via `OpenDocument` activity - pick a `.param` then the matching `.bin` and they are copied into the app's private models directory.
- Legacy single-import migration so users who imported a model under the older single-slot scheme are not stranded.

### Changed
- Status text now reflects the active model (`Model: <title> (<source>)`).

---

## [0.1.0-alpha.2] - 2026-04-06

Spans `eb21245`, `84e7627`, `a7b296d`, `b93d8c5` - overlay UX polish, GitHub Pages site, and richer docs.

### Added
- Overlay groundwork for the "menu visible" state machine - visibility check that suppresses aim while the menu is open.
- Initial GitHub Pages scaffolding under `site/` and a deploy workflow.

### Changed
- Improved enemy detection / menu-visibility checks in `eb21245` make the aim controller stop cleanly the moment the menu opens.
- Main layout dimensions updated to align the floating icon with the overlay coordinate space.

---

## [0.1.0-alpha.1] - 2026-03-25

Foundational milestone. Five commits land on a single day: `79438a8` (initial), `2669072` (root permission handling), `5f8ccbe` (menu UX + native stability), `9d2dd69` (base model download script + setup), `c0eaae7` (initial steering tuning + perf), `946f8de` (initial docs pass).

### Added
- Initial repository: Android app shell (Kotlin + Compose), native C++ runtime, NCNN-Vulkan detector wired to YOLOv26n, target overlay with ImGui, basic settings menu, target tracker, aim controller with smooth/snap/magnetic modes, uinput-based touch injection, MediaProjection capture pipeline, training Python pipeline (extract -> validate -> train -> export -> deploy).
- Hardened root permission handling with timeout (`RootUtils`).
- Polished menu UX (tabs, presets, save-on-edit) and native overlay stability fixes.
- Base model download script + setup instructions so `yolo26n.pt` is recoverable when missing.
- Initial documentation set: README, Architecture, Performance, SettingsGuide, Training, Troubleshooting, Contributing.
