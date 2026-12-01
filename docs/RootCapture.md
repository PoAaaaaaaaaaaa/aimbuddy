# Root capture

AimBuddy can read the screen two ways. `MediaProjection` is the supported one and works on every phone. The root
helper is the faster one, and this page says what it actually buys, how it is built, and where it is unproven.

## What the projection route costs

`MediaProjection` is the only way an ordinary app can see the screen, and it is slow in a way the app cannot fix from
its side:

1. The system composites a **second copy of the whole display** into a virtual display the app owns. At 1440×3200
   that is about 18 MB per frame, drawn by the same GPU the game is using.
2. Every frame is copied into the app's `ImageReader`.
3. `RoiCapture` locks the buffer and copies out only the square the detector wants — at most 448 px, so roughly
   0.8 MB of the 18 MB.

Steps 1 and 2 are the cost, and they are paid for pixels the app throws away. Step 3 is unavoidable either way.

## What the root route changes

A helper process, running as root, does steps 1 and 3 itself:

- it reads the display through `screencap`'s raw output, which is the same compositor read `MediaProjection`
  performs, but without a virtual display in between;
- it crops the detector's square immediately, so only that square is ever copied;
- it writes the square into a shared-memory ring the app has mapped.

The app then reads one small square per frame instead of receiving a full-screen copy. What it saves is the
second full-screen composite and the full-frame copy into the app's process; what it still pays is one read of the
display and one crop, both of which now happen in the helper.

It is worth being precise about the claim: this removes the app-side cost of a full-screen mirror. It does **not**
make reading the display free, and `screencap` itself spawns a process per frame, which is a real cost the projection
route does not have. Whether the trade wins on a given phone is measurable from the app's own readout, and the
honest answer is: it should win on a large display where the mirror is expensive, and it may not on a small one.

## How the pieces fit

| File | What it is |
|---|---|
| `capture/frame_ring.h` | A three-slot single-producer/single-consumer ring in shared memory. No locks. |
| `capture/screen_source.{h,cpp}` | Reads the display. `screencap`'s raw output, parsed for either header length. |
| `capture/root_capture.{h,cpp}` | The helper: open the display, crop, publish. |
| `capture/root_capture_client.{h,cpp}` | The app: map the ring, take frames, hand them to the pipeline. |
| `capture/aimcapture_main.cpp` | The helper program, built as `libaimcapture.so`. |

`RoiCapture::ingestRegion()` is the join point: a pre-cropped square enters the pipeline through the same door a
locked `AHardwareBuffer` does, so the detector, the tracker and the aim loop cannot tell which route fed them.

### Why the ring is three slots

The writer must not overwrite a frame the reader is using, and must not overwrite the newest frame the reader has not
taken yet. That is two slots off limits, so three is the minimum that always leaves one to write. The writer picks a
slot that is neither the newest nor the one the reader has announced it is inside (`readingSlot` in the header).

This was not the first design: the original writer simply advanced past the newest frame, which with three slots
lands exactly on the slot a slow reader is in. The test `ring_never_tears_a_frame_between_two_threads` caught it —
every byte of a test frame carries its sequence number's low byte, so a frame mixing two writes shows up immediately.
That test fails on the old code and passes now.

### Why the ring is a file the app makes, and not a socket

The first version had the helper create a `memfd`, listen on an abstract Unix socket, and pass the descriptor to the
app with `SCM_RIGHTS`. That never worked on a real phone. SELinux forbids the transition in the direction the
handshake needs: the helper runs in the `su` domain and the app in `untrusted_app`, and `untrusted_app` has no
`connectto` permission on `su`, so the app's `connect()` returned `EACCES` before a single byte was exchanged. The
touch helper appeared to work by contrast only because it uses a localhost TCP port, which the policy allows.

The ring is now a plain file in the app's own `filesDir`, created and sized by the app (`rootCapturePrepare`), with
its path passed on the helper's command line. The helper opens it as root, which needs no policy exception at all,
and both sides `mmap` it `MAP_SHARED`. Nothing crosses a socket, there is no descriptor to pass, and there is no
domain transition to arrange. The file is truncated on each start, so a ring left by a crashed helper cannot be
mistaken for a live one, and it is deleted when the run ends.

The cost is that the ring is a named file rather than anonymous memory. It lives in internal storage under the app's
own uid with mode `0600`, so nothing else on the phone can read it.

## Choosing the route

Settings → Detection → **Read the screen with**:

- **Automatic** — tries root, falls back to the projection, and logs why when it does. It always asks for the screen
  capture permission, because it can fall back and a fallback with no permission to fall back on is a start that fails
  for a reason the player did not cause.
- **Screen capture** — never tries root.
- **Root helper** — tries root and, if it fails, reports the failure instead of silently falling back. A player who
  pinned the choice should be told it is not working.

**The root route does not ask for a screen capture permission, because it does not use one.** The helper reads the
display as root; there is no projection, and on Android 14+ a foreground service declaring `mediaProjection` cannot
even start without one. So the service declares `mediaProjection|specialUse`, asks for the type its route needs, and
the start flow skips the dialog entirely when the settings pin the route to root and root is granted. A pinned-root run
that then finds the helper unusable reports the helper's own reason rather than a permission the player was never
shown.

| Route | Foreground service type | Screen capture dialog |
|---|---|---|
| Projection | `mediaProjection` | yes |
| Root, pinned | `specialUse` | no |
| Automatic | `specialUse` while trying root, `mediaProjection` once it falls back | yes |

The type is decided before the notification is shown and re-declared if the route changes under it, because
`startForeground` with a type the run cannot justify throws rather than being ignored.

The fallback logs through `Log.w(TAG, ...)` with `TAG = "RootCapture"` or `"AssistService"`, and the reason is shown
in the assist's failure state when the route was pinned.

## What the helper does per frame

```
screenrecord --raw-frames ──► RGB rows, bottom-up ──► the square's rows ──► ring slot ──► publish
```

The square is read row by row straight into the shared slot's pixels: the rows above and below it come off the
terminal and are dropped where they land, never held. No intermediate buffer, no scaling — one row's worth of scratch
is the whole of the helper's working memory. The region is chosen once at start — the detector's square, centred by
default, or the one the app asks for — and recorded in the ring header so the app maps a box back to the screen with
the same numbers the helper cropped with, rather than recomputing a region that could come out differently.

`screenrecord` is started once and writes frames for as long as it runs, which is why the route no longer costs a
process per picture. Three things about it are not in its help text, and each one, got wrong, is a route that produces
nothing at all or nothing usable:

| What | Why it matters |
|---|---|
| It needs a file name. | `main()` ends with `if (optind != argc - 1) { usage; return 2; }`. With no positional argument it prints its usage and exits before a single frame. It is given `-`, the one name that means "the raw stream goes to standard output". |
| A frame is **three** bytes a pixel. | `FrameOutput::copyFrame` reads GL_RGBA, then runs `reduceRgbaToRgb` over the buffer before writing. A frame is `width * height * 3` bytes of RGB. Reading at a stride of four desynchronises on frame one and every picture after it is noise. |
| The rows run **bottom-up**. | `Program::blit` is called with `invert = true`, so the first row written is the bottom row of the display. The square's rows are therefore taken from the other end; a reader that does not flip feeds the detector an upside-down picture, which runs, finds nothing where the player is looking, and says nothing about why. |

The pseudo-terminal is put into raw mode **before** the fork, on the terminal itself. A pty starts with the usual line
discipline in place, and ONLCR turns every `0x0A` byte the child writes into `0x0D 0x0A`: one corrupted byte in every
picture, and a reader desynchronised for the rest of the run. Setting it on the master after the fork raced with the
child's first write, so the corruption appeared on some runs and not others.

The frame-rate cap is 60, not 12. Twelve was chosen when every frame cost a `screencap` process; the streaming route
starts no process per frame, so the cap was not a limit on what the phone could do but on what the route was allowed
to do. It is a cap and not a promise: the helper publishes what it can produce, and the ring's `dropped` counter says
how much of it the app did not reach.

## What was wrong with the first version

The route shipped broken in four separate ways. They are written down here because each one is a mistake worth not
repeating, and because the tests that now cover them only make sense against the failures.

**The square was treated as a grid.** `CaptureGeometry` holds two grids — the screen's and the capture image's — and
`hasScreenShape()` requires them to have the same shape. The root route set the capture grid to the helper's square,
which does not have the display's shape, so `computeRoi()` returned an empty region and `mapToScreen()` put every box
at `(0, 0)`. The square is a *region inside* the display, not a grid of its own: the capture grid must be the
display's own size.

**AssistService then overwrote the geometry again**, passing the square's size as the capture size — so even a
corrected JNI would have been undone one call later.

**The helper was never told which square to crop.** It cropped the largest centred square the display allowed,
whatever the player's detection radius said, so the detection-area setting did nothing on this route. It now takes
`--model-size` and `--zone-radius` and does the same arithmetic as `computeRoi()`; the two agree across nine
display/setting combinations, which is what `/tmp/roi_agree.cpp` in the development notes checks.

**It deadlocked.** `RootCapture::start()` waited for the app to connect, and the `listening …` line that tells the app
where to connect was printed by `main()` only after `start()` returned. Neither side could move, so the route always
timed out. The wait is now `serveClient()`, called after the announcement.

A fifth, smaller one: `acceptClient()` used `SO_RCVTIMEO` to bound `accept()`. That does not work on Linux — the call
returned immediately, so the helper gave up before any app could connect. It uses `poll()` now.

### And four more, which is why it still did not work after that

**The handshake never happened in a debug build.** `RootShell.start()` merges the helper's error output into its
standard output, and a debug build runs the helper with `--verbose`. The helper's own log line about its socket
therefore arrived *before* the real announcement, `HelperProcess` completed its wait on the first line matching a
loose `listening .+`, and the caller's strict pattern then failed to parse that line — so the route reported
"announced something unusable" and fell back. Release builds were unaffected, which is why it looked intermittent.
The pattern is now handed to `HelperProcess` before the output is read, so only a line it accepts completes the wait;
lines seen before that are buffered and re-checked; and the verbose line no longer begins with the word `listening`.
`app/src/test/native/announce_test.cpp` holds three tests for exactly this.

**It ran on the main thread.** `beginCapture()` called `RootCapture.start()`, which asks the superuser binary for
root — a prompt the player may sit on — and then waits up to 8 seconds for the helper to announce its ring. On the
main thread that is an ANR, every time on a phone where root answers slowly. The root route now starts on the
service's worker thread and its outcome is passed into `beginCapture()`.

**The frame sink used a stale geometry.** It captured a copy of `CaptureGeometry` at start-up, while
`configureDisplay()` is called immediately afterwards with the app's own reading of the display size. Any difference
between the two — a panel resized with `wm size`, a display mid-turn — made every box map through the wrong grid for
the rest of the run. The sink reads the live geometry on each frame now.

**`ingestRegion()` refused frames it should have taken.** It required the frame's square to equal the region's side,
which is false for a moment when the display is turned between the helper's announcement and a frame arriving. It
now uses the frame's own size — the pixels are the truth about how big the square is — and logs the mismatch.

## Where it is unproven

This is the part to read before trusting it.

- **Nothing ran on a phone.** The Kotlin and the Android build are compiled by CI; the native capture code is
  compiled and tested on the host. `pm install` and `am start` are blocked by this environment's device policy, and
  the NDK's `clang` cannot execute on an arm64 host, so no APK was ever installed from here.
- **`screencap` was exercised through stand-in programs**, not on the device's own display. Both header layouts
  (three `uint32` up to Android 12, four from 13) are tested, as are the failure modes, but the binary itself was
  never run under the helper.
- **The latency claim is reasoned, not measured.** The argument is that removing a full-screen second composite and
  a full-frame copy has to help. That is a strong argument and not a measurement. The app's own performance readout
  shows frame age (`21 ms` in the example); comparing that number with the route set to Screen capture and again
  with Root helper, on the same phone and the same game, is the measurement that settles it.
- **The per-frame process spawn is a real cost** the projection route does not have, and it may outweigh the saving
  on a small display.
- **Android 16 was never tested against.** `screencap`'s raw format has been stable for a decade, but that is history,
  not a guarantee.

## If it does not work on a phone

The log says which part failed:

| Message | What it means |
|---|---|
| `capture failed: screencap: screencap wrote no header` | The binary is missing, or not executable by the helper. |
| `screencap's picture is not a usable size` | The output format changed. |
| `The region the app asked for does not fit the display` | The display is smaller than the requested square. |
| `Could not open the capture ring at …` | The helper could not open the file the app made. SELinux or a storage problem. |
| `The capture ring is N bytes but a M px square needs K` | The app sized the ring for a smaller square than the helper chose. |
| `The capture helper did not fill its ring.` | The helper announced itself but never formatted the ring — it was killed mid-start. |
| `Root was not granted, …` | The superuser prompt was refused or timed out. |

Setting the route to **Screen capture** makes the app ignore the helper entirely, which is the way back to a known
good state without reinstalling.

## Recoil, and why the crosshair would not come back

Holding the trigger lifts the view. The target climbs away from the crosshair, and on the old code the assist let go
of it once it passed the field of view — `rankTargets()` dropped any target further out than `fovRadiusPx * 1.2`, and
a target that has been dropped is never pulled back. So the one moment the assist was needed, it stopped working.

Two changes, both in `aim_controller.cpp`:

- A locked target's reach grows while the scene is being pushed: up to 8× the field of view, reached at 2000 px/s of
  push. The assist keeps dragging the view back down through the whole burst instead of dropping the target the
  moment the recoil outruns it.
- `CameraMotion::fingerAnswered()` no longer calls a finger "ignored" when something else is clearly moving the
  picture. Under sustained fire the recoil pushes the scene one way while the assist pulls the other, so the net
  slide is small next to the finger's travel; that read as "the game is ignoring this finger", and the assist lifted
  its finger and waited — during which the muzzle kept climbing.

Measured in the simulator (`app/src/test/native/recoil_test.cpp`), error at the end of a two-second burst and one
second after it stops:

| Recoil | At the end of the burst | One second later |
|---|---|---|
| 900 px/s | 160 px | 6 px |
| 1600 px/s | 278 px | 6 px |
| 2400 px/s | 392 px | 6 px |

Before the change, 2400 px/s never recovered: the target left the field of view and the assist stopped following it.

A third idea was tried and removed. Feeding the measured scene drift forward to cancel the push directly looked
right and measured wrong: separating the push from the assist's own share of the drift needs the game's delay, and a
frame or two of error there subtracts the wrong amount of a large fast finger movement — it reported 1424 px/s for a
900 px/s push, and every ordinary tracking test broke. The two changes above need no such separation.
