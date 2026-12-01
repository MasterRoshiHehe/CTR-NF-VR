# CTR NF VR step 4b: the first-person seat camera

Goal: in a race you sit in your kart. The camera is in the driver's seat, faces where the kart
faces and tips with it on slopes and bumps, and your head looks around from there (step 4a). The
intro fly-over, the countdown and the end-of-race cameras stay the game's own, head-tracked as in
step 4a. Hiding your own driver and the hands come later (steps 8 and 10).

## How it works

1. **The kart, as the race camera finds it** (`src/runtime_vr_seat.c`). The race camera's update
   (CKartCamera, 0xc890c0, USA 1.21) follows the handle at camera +0x1d0, takes that object's kart
   part (0xc0fa60 with the table at 0x2ab99b8; the camera only goes on when the part's byte +0x14c
   is 1), reads the kart's rotation (0x3dc410) and position (0x3dc720), and turns the vectors at
   0x2adb3c8 (1,0,0: forward) and 0x2adb3bc (0,0,1: up) by the rotation (0xc89282, 0xc897c7).
   The seat does exactly the same, read only, but only while the active gameplay camera (0xc4b110
   +0x58 -> 0xc4b230) is the race camera (its meta is the one at 0x2ac42e8). All these code bytes
   are checked at start; if any differ, the seat stays off and the log says where.
2. **The seat** (`ApplySeat`, `gpu/shim/bbport_vr.cpp`, game thread, at each main camera store,
   before the head). The game's view V (+0x70) is replaced by a camera at
   `kart position + seat_height x kart up + seat_forward x kart forward`, looking along the kart's
   forward. Sideways the view stays level (`seat_roll` keeps a percentage of the kart's lean; the
   PS1 mod found that the lean swings the view and defaults it to 0). The w column of V is kept.
3. **The head** (`ApplyView`, as in step 4a): V' = V x E^-1, so the headset's LOCAL space sits on
   the seat. Recentre the headset (hold the Meta button) while sitting as you want to sit in the
   kart.
4. **The world follows the seat camera.** The cave copies the final view into the function's stack
   view, so lighting and shadows use it (cloud.13).

## Settings (`vr\vr.ini`)

| key | default | meaning |
| --- | --- | --- |
| `seat_camera` | 1 | 0: the game's chase camera, head-tracked (step 4a). |
| `seat_height` | 70 | Game units (about cm) above the kart's origin, along the kart's up. Numpad 8 / 2: +2 / -2. |
| `seat_forward` | 0 | Game units ahead of the kart's origin, along the kart's forward. Numpad + / -: +2 / -2. |
| `seat_roll` | 0 | Percent of the kart's sideways lean the view keeps. |

Numpad changes take effect at once and are written to `vr.ini` a second after the last press
(the other lines are kept). The keys are read even when the game window is not in front.

## Log

- `[seat] First seat camera`: the kart's position, forward and up, the eye, and the camera's near
  plane (+0x64).
- `[seat]` every 10 s: camera stores drawn from the seat and from the game's camera (with the last
  reason, for example the countdown camera); how the kart's forward lines up with the game's own
  chase camera (cosine on the ground plane, near 1 when the forward axis is right); where the game's
  camera sits in the kart's frame (ahead, left, up); the current offsets.
- `[seat] Seat height 72 (numpad 8)` for each press, `[seat] Saved to vr.ini` after.

## Pass criteria (headset outranks logs)

- On Crash Cove, from the end of the countdown, you are in the kart: the track comes towards you
  and you face where the kart drives. Steering turns you with the kart; on hills the view tips
  with the kart; the horizon does not lean in turns.
- Looking around with your head works from the seat; karts beside you are there when you look at
  them.
- The race intro, countdown and finish show the game's own cameras.
- Known for now: you may see parts of your own driver (head, arms) from inside; that is step 8.
