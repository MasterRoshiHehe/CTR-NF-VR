# CTR NF VR step 3, proof 1: alternate-eye stereo

Goal: prove that the game's own camera can be moved per frame and that every frame reaches the
eye it was drawn for. The game still shows on the flat screen from step 2, but each eye now sees
its own picture, so the screen gains real depth (like a 3D cinema screen). Head tracking comes in
step 4.

## How it works

1. **Camera** (`src/runtime_vr_stereo.c`). The render camera's position store
   `vmovups [rbx+0xa0], xmm3` at 0xaf7326 (USA 1.21) jumps to a few instructions next to the
   image. For the pass whose `_cameraName` (+0x138) is `"main"` they count the store, stamp it with
   the TSC, keep the camera's address, and add `(+half, 0, 0)` for even store numbers (left eye)
   and `(-half, 0, 0)` for odd (right eye). Camera +0x70 is the view matrix (world to camera, row
   vectors, z-up world) and +0xa0 its translation in camera space, so this moves the camera along
   its own left-right axis. cloud.8 added a multiple of the row at +0x80 instead: that is world y
   seen from the camera, so its eyes were apart along world y (sideways only when looking along
   world x). Fixed in cloud.9. Other passes (shadow, reflection,
   etc.) are left alone. The offset is applied only while the headset session runs; before and
   after, the camera is the game's own. A wrong byte at the site turns stereo off with a log line.
2. **Tag** (`BbVr::GuestFlip`, called from `sceGnmSubmitAndFlipCommandBuffers(ForWorkload)` and
   `sceVideoOutSubmitFlip`). On the game's render thread, when it submits a drawn frame, the
   store count's parity gives the eye: even = left, odd = right, flipped by `swap_eyes` (which covers the case that the flipped frame was drawn from the store before the newest). The
   `(flip_arg, eye)` pair goes into a FIFO.
3. **Carry** (`VideoOutDriver::SubmitFlipInternal`). Where the flip is queued for presenting,
   `BbVr::FlipEye(flip_arg)` takes the matching entry and sets `Frame::vr_eye`. Every frame
   starts untagged (`-1`, both eyes) in `Presenter::GetRenderFrame`.
4. **Show** (`BbVr::RecordMirror(..., eye)`). Six mirror images: each eye has its own newest
   image, and an untagged frame updates both. The VR thread copies the left eye's newest image
   into the left half of one side-by-side swapchain image and the right eye's into the right
   half. It then submits two quad layers at the same pose, `eyeVisibility` LEFT and RIGHT.

## Settings (`<port>\vr\vr.ini`)

| key | default | meaning |
| --- | --- | --- |
| `eye_separation` | 6.4 | Distance between the two cameras, in game units (6.4 if the units are cm). |
| `swap_eyes` | 0 | Which store parity is the left eye. |

Holding the right stick click for 1 second swaps the eyes live (logged as `[stereo] Eyes
swapped`). A short click is still the mark.

## What the log answers (every 10 s, tag `stereo`)

- **Camera stores since the previous flip.** All `1:` means exactly one main-camera frame per
  flip, so the tagging is stable. `0:` or `2+:` counts mean that frames and camera updates are
  not one to one, and eyes can be mixed up.
- **Newest store before the flip (µs).** This is how far the camera store runs ahead of the flip
  that uses it. If the minimum is near 0, the render thread may flip before the main thread
  stores the next camera, and a race is possible.
- **Out of order / not noted.** These are flips whose eye was lost. They should stay at 0.
- **Mirrored left / right / both.** These should be about equal for left and right, with both
  near 0 during play.
- **Main camera.** Its world position and its right, up and look axes, read from the view matrix.

## Pass criteria (headset outranks logs)

- In the headset, the screen shows depth: the kart and the track sit behind the screen plane, in
  the correct order. There is no shimmering or doubled image, and nothing looks inside out.
- If the depth looks inside out, holding the right stick click fixes it, and the log says which
  setting worked. That setting becomes the default.
- The log shows `1:` for nearly all flips, and 0 flips out of order or not noted.
