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
   The race camera stays the active gameplay camera during the fly-over before a race, so the
   seat also stays off while CCutsceneManager (`_Instance` 0x2ab67f0, meta 0x2ab66b0) has an
   active cutscene (+0xa0): the fly-over is then the game's own camera, head-tracked.
   The seat does exactly the same, read only, but only while the active gameplay camera (0xc4b110
   +0x58 -> 0xc4b230) is the race camera (its meta is the one at 0x2ac42e8). All these code bytes
   are checked at start; if any differ, the seat stays off and the log says where.
2. **The seat** (`ApplySeat`, `gpu/shim/bbport_vr.cpp`, game thread, at each main camera store,
   before the head). The game's view V (+0x70) is replaced by a camera at
   `kart position + seat_height x kart up + seat_forward x kart forward`, looking along the kart's
   forward. Sideways the view stays level (`seat_roll` keeps a percentage of the kart's lean; the
   PS1 mod found that the lean swings the view and defaults it to 0). The w column of V is kept.
3. **The eyes at the driver's head** (cloud.20). What the race camera follows is the driver: the
   kart is what the driver is attached to (0xc0fa60 asks CEntityAttachmentSystem, 0x2ab99b8, for
   the parent of the followed entity). The game's own scripts get a bolt point's world position
   with `getBoltWorldPositionV2_VSC` (CBoltNodes; 0x1026fc0 -> 0xc11d50 -> 0xb3b940 -> 0xb3b740);
   the seat does the same for the bolt point named `EBOLT_HEAD` (kept at 0x2ab1788) on the
   driver's model component (entity +0xb0). It follows the animated skeleton, so each character
   (custom ones too, if their skeleton has the head bone) puts the eye at its own head, with no
   per-character setting. The head's place in the kart's frame is followed over `eye_smooth`
   seconds; `eye_up` and `eye_forward` move the eye from it. The view still faces where the kart
   faces (not where the driver's head turns): only your own head turns the view. Without a head
   (the reason is logged) the seat uses `seat_height` and `seat_forward` as before.
   **Head shrink** (`hide_head=1`, off by default since cloud.26: it also shrinks the head in the shadow): while the eye is in the driver's head, the seat asks
   for the game's own head shrink, the one the TNT crate uses (CDriverAnimComponent: request
   0xe20cd0, release 0xe20d10, the component found with 0x3dbf90 and the meta at 0x2ab89e0). The
   small head then sits at the eye, inside the camera's near plane. It is given back when the race
   camera stops (intro, countdown, finish) or the seat or `seat_eye` is turned off. Log:
   `[seat] Driver's head hidden` / `shown again`.
   **Near plane in the seat** (`seat_near`, default 10, debug menu SEAT > Near clip): the game's near clip plane is 32 units
   (+0x64), so the driver's own arms, shoulders and legs closer than that to the eye were cut
   away and looked see-through. 10 keeps them and cuts away the inside of the driver's own
   full-size head around the eyes (nose, teeth), so the head keeps its size in the shadow. While the seat camera makes the view, each eye's projection gets
   its depth rows rebuilt for `seat_near` (`NearPlane`: P[10] = -f/(f-n), P[14] = -n·f/(f-n),
   far read back as f = P[14]/(1+P[10])). The camera's near field +0x64 is set to the same value:
   right after the store the camera function reads +0x64/+0x68 (0xaf73bd) for the depth constants
   the lighting, shadow and fog shaders use, and with 32 left there every shadow was shrunk
   (cloud.26). Outside the seat the
   game's own near plane is put back. Log: `[seat] First seat camera's near plane`.
   **Which character drives** (`runtime_vr_seat_character`, for per-character eye offsets): the
   local player's driver name (players list 0x2ad1160 +0x10, the first with slot +0x20 of 0..7,
   name at +0x88), letters, digits and `_` only.
4. **The head** (`ApplyView`, as in step 4a): V' = V x E^-1, so the headset's LOCAL space sits on
   the seat. Recentre the headset (hold the Meta button) while sitting as you want to sit in the
   kart.
5. **The world follows the seat camera.** The cave copies the final view into the function's stack
   view, so lighting and shadows use it (cloud.13).

## Settings (`vr\vr.ini`)

| key | default | meaning |
| --- | --- | --- |
| `seat_camera` | 1 | 0: the game's chase camera, head-tracked (step 4a). |
| `seat_height` | 70 | Game units (about cm) above the kart's origin, along the kart's up. Numpad 8 / 2: +2 / -2. |
| `seat_forward` | 0 | Game units ahead of the kart's origin, along the kart's forward. Numpad + / -: +2 / -2. |
| `seat_roll` | 0 | Percent of the kart's sideways lean the view keeps. |
| `seat_eye` | 1 | 1: the eye at the driver's head (the game's head bolt point). 0: `seat_height` / `seat_forward`. |
| `eye_up` | 0 | Game units above the driver's head point, along the kart's up. Numpad 8 / 2 with `seat_eye=1`. |
| `eye_forward` | 0 | Game units ahead of the driver's head point, along the kart's forward. Numpad + / - with `seat_eye=1`. |
| `hide_head` | 0 | 1: shrink your own driver's head (the game's TNT head shrink) while the eye is in it; shrinks it in the shadow too. |
| `seat_near` | 10 | Near clip plane (game units) of the eyes in the seat; 0 keeps the game's 32. |
| `eye_smooth` | 0.1 | Seconds the eye takes to follow the head's own movement in the kart (0: at once). |

Numpad changes take effect at once and are written to `vr.ini` a second after the last press
(the other lines are kept). The keys are read even when the game window is not in front.

## Log

- `[seat] First seat camera`: the kart's position, forward and up, the eye, and the camera's near
  plane (+0x64).
- `[seat]` every 10 s: camera stores drawn from the seat and from the game's camera (with the last
  reason, for example the countdown camera); how the kart's forward lines up with the game's own
  chase camera (cosine on the ground plane, near 1 when the forward axis is right); where the game's
  camera sits in the kart's frame (ahead, left, up); the current offsets.
- `[seat] First driver's head`: the head point in the world and in the kart's frame (ahead, left,
  up), the first time it is used.
- `[seat] Eye at the driver's head in N of the seat's stores` every 10 s: the last reason it was
  not, and the head's average place in the kart's frame.
- `[seat] Eye up 2 (numpad 8)` (or `Seat height` with `seat_eye=0`) for each press,
  `[seat] Saved to vr.ini` after.
- At start, `[seat] Driver's head off: unexpected code at ...` if the game's head code is not where
  USA 1.21 has it (the seat then keeps `seat_height`).

## Pass criteria (headset outranks logs)

- On Crash Cove, from the end of the countdown, you are in the kart: the track comes towards you
  and you face where the kart drives. Steering turns you with the kart; on hills the view tips
  with the kart; the horizon does not lean in turns.
- Looking around with your head works from the seat; karts beside you are there when you look at
  them.
- The race intro, countdown and finish show the game's own cameras.
- Known for now: you may see parts of your own driver (head, arms) from inside; that is step 8.
