# CTR NF VR step 4a: head tracking on the game's camera

Goal: you look around in the game's 3D world with your head. Each eye sees the game drawn from
that eye's own position, rotation and field of view, so the scale and depth are real. The camera
still follows the kart (the game's chase camera). The first-person seat comes in step 4b, and
the HUD is still drawn into the view (step 9).

## How it works

1. **Camera hook** (`src/runtime_vr_stereo.c`). The main camera's translation store at 0xaf7326
   (USA 1.21) jumps to a cave that does the store and, for the pass named `"main"`, counts it and
   calls `BbVr::CameraHook(camera, store)`. The call uses the Windows x64 convention, and every
   register the game may still use is saved (rdx, r8-r11, ymm0-15). A Linux harness runs the
   cave on the real image bytes and checks the registers, the stack alignment and the other
   passes.
2. **Head** (`LocateHead`, VR thread). After each `xrWaitFrame`, it reads the eyes' views at the
   predicted display time (`xrLocateViews`, LOCAL space).
3. **Eye per store** (`CameraHook`, game thread). Even stores draw the left eye and odd stores
   the right. The game's view matrix V (+0x70, world to camera, row vectors) becomes
   `V * E^-1`, with the headset's LOCAL space laid onto the game camera and scaled by
   `world_scale` game units per metre. The projection (+0xb0) gets the eye's asymmetric field of
   view: P[0] = 2/(r-l), P[5] = 2/(u-d), P[8] = (r+l)/(r-l), P[9] = (u+d)/(u-d), keeping the
   game's depth terms. The pose each store was drawn with goes into a ring of 128.
4. **Tag** (`GuestFlip` / `FlipEye`). The drawn store goes with each flip, through
   `Frame::vr_store`, to the mirror of its eye.
5. **Show** (VR thread). When both eyes' newest frames have their drawn pose, they go out as one
   projection layer: each view has that pose and field of view and points at its part of the
   side-by-side swapchain image. The runtime corrects for head motion since the frame was drawn.
   Otherwise the flat screen is shown, as in step 2.

**In game only.** The headset drives the camera only while a level other than the front end runs
(races, battles, the adventure hub: the game state `in <level>`). The start screen and its menus
(`octane_*` levels) and loading screens are made for a flat screen, so there the camera is the
game's own and the picture stays on the flat screen (user request, 2026-12-01).

**Fixes after the first race test (cloud.13).**
- *Lighting and shadows per eye.* The camera function keeps a copy of the view on its stack
  (saved at 0xaf72e2..0xaf730c, before the hooked store) and writes it into the frame's view
  constants after the store (0xaf765c..0xaf7683). The shaders that rebuild world positions from
  depth (lighting, shadows, fog) used that copy, so each eye was lit as if seen from the game's
  camera. The cave now writes the hooked view into the stack copy too.
- *HUD.* Each eye is drawn with a field of view centred on its own forward direction (the wider
  side of the headset's field, mirrored), so the middle of both pictures is straight ahead and
  the HUD is in the same direction for both eyes. While head-tracked, the draws of the two HUD
  vertex programs (0xd4aaf527, 0x08948e32) are scaled toward the middle through their viewport
  and scissor to span `hud_width` degrees.
- *Monitor.* Right-eye frames go to the headset only; the window shows the left eye.

## Settings (`vr\vr.ini`)

| key | default | meaning |
| --- | --- | --- |
| `head_tracking` | 1 | 0 shows the flat screen (no head tracking, no stereo offset) instead. |
| `world_scale` | 100 | Game units per metre. |
| `hud_width` | 60 | Degrees the race HUD spans across, centred ahead (its 16:9 shape kept). |
| `eye_height` | 2160 | Pixels tall of each eye's picture (width 16:9). |
| `eye_square` | 0 | Pixels on each side of a square eye picture (1 = 2880, or 1440 to 2880 in steps of 8; 0 = 16:9). Needs Internal resolution 2160. See [eye-square.md](eye-square.md). |
| `mip_bias` | 0 | Added to the texture detail level of the scene's surfaces in VR (-2 to 0). Negative values are sharper but shimmer more. Debug menu GRAPHICS > Texture sharpness, live. |
| `pace` | 1 | In races, one left+right pair per headset frame (see below). |
| `lod_distance_scale` | 2 | In races, the game's shader detail distance times this (1 = the game's own). Numpad 0 switches it off and on live. |
| `swap_eyes` | 0 | The flip shows the store before the newest one. Holding the right stick click for 1 s toggles it. |

## Log (every 10 s)

- `[head]`: camera stores drawn from the headset, and how many were left to the game. Also
  headset frames shown as true views or as the flat screen, and why.
- `[head] First head-tracked camera`: the first eye's position and field of view, and the
  camera translation before and after.
- `[stereo]`: the flip tagging, as in step 3.

## Pass criteria (headset outranks logs)

- On Crash Cove, turning your head looks around the track. The world stays put while your head
  moves, and nothing swims or doubles.
- The size feels right: the karts look kart-sized. If not, `world_scale` changes.
- Eye order: with the right one, depth is comfortable. If the eyes are swapped, it hurts at once,
  and holding the right stick click fixes it.

## Lossless eye copy (cloud.18)

Before, the game's 3840x2160 display buffer was scaled into a window-sized frame (2560x1440),
then copied into a 2560x1440 eye. Now, in VR, the presenter makes its frame the display
buffer's own size, and each eye is `eye_height` tall (default 2160, so 3840x2160). The frame
reaches the eye pixel for pixel (nearest-filter blit that only reorders channels). The window
still gets the frame scaled to fit.

- A new display size is taken at once the first time, then only after it holds for 30 frames
  in a row, so a stray buffer of another size doesn't remake every frame image.
- Log: `[xr] Eye copy: game frame WxH into the WxH eye picture as WxH (1:1, not resampled)`,
  once per frame size. `[xr] Runtime's recommended eye size` records what the runtime would
  render each eye at.

## Pacing: one pair per headset frame (cloud.19)

The game used to draw as many frames as it could (about 200 a second in races, so ~100 per eye)
while the headset shows 72. Most were never seen, and each cost GPU time. With `pace=1`
(default) in races, the game waits before each left-eye camera store until the VR thread has
timed a headset frame (xrWaitFrame and the eyes' views) that no pair has started from yet. So
each left+right pair is drawn from the newest views, one pair per headset frame.

- The wait is at most 11 ms, then the pair goes ahead anyway. It is never between the two eyes.
- Menus are not paced.
- Log every 10 s: `[pace] Pairs started N, waited for the headset N (avg, max), gave up after 11 ms N`.
- `pace=0` in vr.ini turns it off.

## Far detail: measuring first (cloud.19)

The game's reflection data names the race camera's detail fields (CKartCamera's camera base
class): `_depthOfFieldEnabled` +0x134, `_focusPlanes` +0x140, `_distanceCullSettings` +0x160
(distance culling start and fade per importance, small-object culling) and
`_vfxCullRadiusScale` +0x190. Every 10 s in races, `[far]` logs them, read only. What they hold
in a race decides the fix (depth of field off in VR, a longer cull distance); nothing is
changed yet.

## Shader detail distance (cloud.21)

The cloud.19 race ruled out depth of field (`_depthOfFieldEnabled` 0 in races) and the race
camera's distance culling (`_distanceCullSettings` is null). The next cause: each scene pass
gives its render view a shader detail distance (`igRenderLodParameters._shaderLodDistance`,
copied at 0x35985b into the view's +0x150, which the shaders read as `ig_shader_lod`). Past it,
surfaces get the cheap shading. From the seat, you see much farther ahead than the chase camera,
so that line is close.

- src/runtime_vr_lod.c jumps from those two moves to a few instructions that keep the game's
  distance for the log and multiply a positive one by the scale (ymm1 saved around it). -1 or 0
  (none) stays as it is. Tested in the Linux harness with the real image bytes: 1500 x2 -> 3000,
  -1 and 0 unchanged, the fade and ymm1 kept.
- The scale is `lod_distance_scale` (2) in VR races and 1 in menus, after the session ends,
  or after numpad 0.
- Log every 10 s: `[far] Shader detail distance: the game's newest D, set N times since the last
  line, scaled (xS)`.
