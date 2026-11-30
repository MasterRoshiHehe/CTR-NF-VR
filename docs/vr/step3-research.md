# Step 3 research notes (proofs before head tracking)

Working notes; facts checked against the USA 1.21 prepared image (out/boot.bin of OCTR-VR).

## Measured (cloud.4/cloud.5 logs, 2026-11-30)
- OCTR renders unlocked: about 370 game frames/s on the title screen, 175-220 in a race
  (Sewer Speedway, Inferno Island), RTX 4080 SUPER, upscaler off. Headset (VDXR) at 72 Hz.
- So alternate-eye stereo (one eye per game frame) would give roughly 90-110 frames per eye in
  a race: above 72 Hz. Per the Sims lessons: alternate-eye first, measure before two-pass.

## Alchemy render camera (class with _fov; reflected_fields(b'_fov'))
_up 24, _lookAtPos 36, _pos 48, _fov 60 (0x3c, horizontal deg), _aspect 64, _left 68, _right 72,
_bottom 76, _top 80, _viewportX 84, _viewportY 88, _viewportWidth 92, _viewportHeight 96,
_near 100, _far 104, _mode 108, _viewMatrix 112 (0x70), _projectionMatrix 176 (0xb0),
_fixedViewport 240, _updateProjectionOnSizeChange 241, _enabled 242.
- _left/_right/_bottom/_top + _mode: the camera has an explicit-frustum form, the likely route for
  the headset's asymmetric (off-centre) eye FOV (proof 3).
- runtime_frontend.c: +0x70 forward, +0x80 sideways, +0x90 vertical rows, +0xa0 position
  (camera-to-world matrix inside _viewMatrix's storage), written each frame by the
  CPreRenderUpdatePass update; the position store is vmovups [rbx+0xa0],xmm3
  (patches.py FRONTEND_POSITION_STORE). Offsetting it there moves the rendered view (title
  screen lowering works that way), the natural per-eye offset point.

## CPreRenderUpdatePass (reflected_fields(b'_cameraName'))
_cameraName 208 (0xd0) in igRenderPass base; the pass's _renderCamera at 0x168, _cameraName at 0x138
in CPreRenderUpdatePass (patches.py frontend_state). Base igRenderPass also has _camera 296,
_sceneCamera 304, _viewportID 344.

## Kart camera
CKartCamera update 0xc890c0 (rdi camera, xmm0 dt): place +0x100 (x,y,z; z up), angles +0x10c
(roll, pitch, yaw rad). Hooked only by elimination mode (runtime_elimination.c).

## Split screen
Works in OCTR (second pad joins). Each player's view is its own camera with viewport rect.
Kept as the fallback route if alternate-eye fails.

## Open
- runtime_frontend.c finds the pass via /proc/self/maps: Linux only; a Windows port is needed.
- Eye tag: which presented frame was drawn with which eye (sequence number from the camera
  update to Present).
