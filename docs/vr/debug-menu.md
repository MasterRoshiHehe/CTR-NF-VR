# CTR NF VR: the in-headset debug menu

Goal: every VR setting can be changed in the headset, live, while the game runs, and is kept for
the next run, so testing never needs the keyboard or a text editor. The same design as the
player's other VR mods (the Sims 4 VR B-button debug menu, the CTR PS1 VR menu pages).

## Using it

| Do | What happens |
| --- | --- |
| **Hold the left trigger, press B** | Opens the menu about 80 cm ahead of where you look, a little below eye level. It stays there (it does not follow your head) until you close it. Left trigger + B again closes it. |
| **B** | Also closes it. |
| Point the **right controller** | A light blue beam and dot; the row you point at lights up and its tip shows at the bottom. |
| **Right trigger** | Chooses: a tab, a switch (ON/OFF), the `-` / `+` buttons, a spot on a slider's bar, or a button. |
| **Right stick left / right** | On a slider: one step smaller / bigger, repeating while held. On a switch: OFF / ON. |

While the menu is open the game gets nothing from the VR controllers (the kart coasts); open it
from the pause menu if you are in a race. After closing, the game gets the controllers back once
everything is let go.

Every change applies at once and is saved to `vr\vr.ini` a second after the last change (rows marked
"(next start)" apply when the game starts again). Numpad 8/2 and +/- (seat) and holding the right
stick click (swap eyes) are saved the same way and show in the menu.

## Menu paths

Rows in *italics* are developer rows, hidden when PERF > Developer rows is OFF.

**VIEW**
- VIEW > Head tracking (`head_tracking`): the headset drives the game's camera; OFF = the game's camera on the flat screen.
- VIEW > Swap eyes (`swap_eyes`)
- VIEW > HUD width (`hud_width`, 20-120 degrees, step 5)
- VIEW > One pair per headset frame (`pace`)
- *VIEW > World scale* (`world_scale`, 50-200 game units per metre, step 5)
- VIEW > Flat screen distance (`screen_distance`, 0.5-10 m, step 0.25)
- VIEW > Flat screen width (`screen_width`, 0.5-10 m, step 0.25)
- *VIEW > Monitor view width* (`monitor_fov`, 40-150 degrees, step 5)
- *VIEW > Eye picture height (next start)* (`eye_height`, 1080-2160 px, step 180)

**GRAPHICS**
- GRAPHICS > Internal resolution (next start): 1080p, 1440p, 1620p or 2160p, saved to `bbport.ini` `render_res`. It is the same setting as the launcher's Internal resolution. 2160p gives each eye the 4K picture 1:1.
- GRAPHICS > Game MSAA (2x) (next start): saved to `bbport.ini` `msaa`. It is the same setting as the launcher's Game MSAA (2x).
- GRAPHICS > Square eye picture (next start) (`eye_square`, 1 = 2880x2880 per eye). It needs Internal resolution 2160p. See [eye-square.md](eye-square.md).
- GRAPHICS > Texture sharpness (`mip_bias`, -2 to 0, step 0.25, live). This is added to the texture detail level of the scene's surfaces. Negative values are sharper but shimmer more; 0 is the game's own.

**SEAT**
- SEAT > Seat camera (`seat_camera`)
- SEAT > Eyes at the driver's head (`seat_eye`)
- SEAT > Character: whose eye offsets the next three rows change.
- SEAT > Eye up / down (`eye_up`, -200 to +200, step 1; also numpad 8 / 2)
- SEAT > Eye forward / back (`eye_forward`, -200 to +200, step 1; also numpad + / -)
- SEAT > Eye left / right (`eye_left`, -200 to +200, step 1)
- SEAT > Eye smoothing (`eye_smooth`, 0-1 s, step 0.05)
- SEAT > Kart lean kept (`seat_roll`, 0-100 %, step 10)
- SEAT > Reset eye offsets (button: this character's three offsets to 0)
- *SEAT > Seat height (no head)* (`seat_height`, -500 to 500, step 2)
- *SEAT > Seat forward (no head)* (`seat_forward`, -500 to 500, step 2)

**HANDS** (step 10a, docs/vr/step10a-hands.md)
- HANDS > Arms follow controllers (`hands_arms`)
- HANDS > Fingers follow buttons (`hands_fingers`)
- HANDS > Hand angle (`hand_pitch`, -60 to +60 degrees, step 5)
- HANDS > Hand forward / back (`hand_forward`, -15 to +15 cm, step 1)
- HANDS > Hand up / down (`hand_up`, -15 to +15 cm, step 1)
- HANDS > Hands now: what the hands do now, or why they are the game's (refreshed every second).

**PERF** (numbers of the last second, refreshed every second)
- PERF > Headset: headset frames per second and the average xrWaitFrame wait.
- PERF > New pictures: eye pictures the game finished per second (pairs = half).
- PERF > Repeated frames: headset frames with no new picture from the game (lower is smoother).
- PERF > Game frame (one pair): average and worst time from one left-eye camera store to the next, in races.
- *PERF > Pacing*: pacing waits and give-ups.
- PERF > Camera now: what drives the camera (seat at the head, fixed seat, the game's camera and why).
- PERF > Build
- PERF > MARK (button): a numbered mark in the log, as the right stick click or F8.
- PERF > Developer rows (`menu_dev`)

## Per-character eye offsets

The three eye offsets are kept per character: when another driver is in the seat, the offsets in
use are stored for the previous one and the new driver's come out (a character with none starts
from the default). vr.ini keeps the default as `eye_up`, `eye_forward`, `eye_left` and one line per
character, `eye_offset.<name>=up forward left`. The character's name comes from
`runtime_vr_seat_character()` (`src/runtime_vr_seat.c`); until the seat camera work fills it in it
returns NULL and everyone shares the default offsets (SEAT > Character says "not known yet").

## How it works (`gpu/shim/bbport_vr_menu.inc`)

- **Our own panel, not the game's UI.** The panel is drawn with GDI (Segoe UI, antialiased) into a
  1024x768 picture and copied (staging buffer, queue 1, fenced) into its own OpenXR swapchain,
  shown as a quad layer 0.75 m wide in the LOCAL space, on top of the game's layer. Nothing of the
  game's picture is cropped and no game code is hooked, so game and OCTR updates cannot break it.
  It is drawn and uploaded only when something on it changed (pointing at another row or button,
  a value changing, the PERF numbers once a second); otherwise the runtime reuses the last image.
- **The laser** is the right controller's aim pose (`/user/hand/right/input/aim/pose`, an action
  space located at each frame's display time) intersected with the panel's plane. The beam (3 mm,
  turned to face the head) and the dot are two more quad layers with an 8x8 one-colour swapchain.
- **Rows** are a table (`Pages()`): label, kind (switch, slider, button, readout), vr.ini key,
  range and step, developer flag, "next start" flag, get/set functions and the tip. Pages hold at
  most 10 rows.
- **Live settings.** The values the menu changes are atomics in `State` (`head_tracking`, `pace`,
  `hud_width`, `seat_eye`, ...), read by the game thread (CameraHook, ApplySeat), the present
  thread (MonitorView) and the VR thread; `Settings` keeps what vr.ini said at start. Head tracking
  on/off sets or clears the camera hook at once.
- **Saving.** `SaveIni` rewrites vr.ini with every menu key at its current value, keeping the other
  lines and comments; keys that were missing are added at the end with a comment naming the menu
  path. One `[menu] Saved to vr.ini: ...` line per save.
- **Log.** `[menu]` lines for opening and closing (and how), every change (`SEAT > Eye up: +0 cm ->
  +2 cm (right stick)`), and any failure, which turns only the menu off (`Debug menu off: ...`);
  VR and the game go on.
