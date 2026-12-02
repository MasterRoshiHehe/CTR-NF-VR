# CTR NF VR: square eye picture (`eye_square`)

## Why

The Quest 3's eye through Virtual Desktop is about as tall as it is wide: about 102 x 104 degrees,
and VDXR asks for 2764 x 2940 pixels per eye (cloud.19 log). The game draws 16:9. At Internal
resolution 2160 each eye gets 3840 x 2160, which is plenty across but only 2160 rows for 104
degrees down, about 73% of what the runtime asks for. Things look sharper across than up and
down, and the pixels are not square in the headset.

2880 x 2880 is the same 8.3 million pixels as 3840 x 2160, so it costs about the same GPU time and
memory. It gives each eye a third more rows (2880 instead of 2160, 98% of the request) and 75% of
the columns (104% of the request).

## What changes (`vr\vr.ini`: `eye_square=1`, or the debug menu's GRAPHICS > Square eye picture)

`src/runtime_vr_shape.c`, at start after the game's patches. Only with VR on and Internal
resolution 2160 (the render plan's `mov eax,2.0` at image 0x13aa662). Every site is checked byte
for byte first. If one differs nothing is written, and the `[shape]` log line says why.

- **Display buffer.** The Pro path doubles the 1920x1080 output size into the display buffer's
  size at 0x13aa648 (26 bytes). This becomes `mov ecx,N; mov [r14+0x540],ecx; mov r8d,N;
  mov [r14+0x544],r8d; nop`, so the buffer is N x N.
- **3D targets.** These are the authored 1920x1080 sizes times the render scale getter
  0x13e2eb0. Its four callers each call it twice, first for x and then for y:
  0x248f6b/0x248f80, 0x32fdd8/0x32fdf2, 0x330875/0x33088f, 0xc8d27c/0xc8d294. The x calls go
  through a few instructions that multiply the result by N/3840, and the y calls by N/2160.
- **Settings output size.** It stays 1920x1080, so menus, the HUD and the game's own 3D camera
  are still laid out for 16:9 and only stretched into the square.
  - In races, the projection comes from the headset's field of view (`bbport_vr.cpp` ApplyView),
    so the 3D picture is right.
  - The HUD is scaled by angles (`hud_width`), so it keeps its 16:9 shape.
  - The headset's flat screen (menus) shows the square frame at 16:9 again.
  - The window on the monitor also shows it at 16:9.
- **Headset screen.** `bbport_vr.cpp` reads `eye_square` too and makes each eye's half of the
  headset swapchain big enough for either frame: 3840 x 2880 with the default `eye_height`.
  - The swapchain is made before the game's patches run, so it must also fit the 16:9 frame in
    case the square picture could not be set up.
  - Each frame is copied 1:1 into the middle of its half.
  - The headset is told which part holds the picture.

## Log lines to check

- `[shape] Square eye picture: display buffer and 3D targets 2880x2880 ...`: it is on.
- `[xr] Eye copy: game frame 2880x2880 into the 3840x2880 eye picture as 2880x2880 (1:1, not resampled)`.
- `[xr] vr.ini: ... eye_square=2880`.
- `[shape] Eye picture 16:9: ...`: it is off, and the line says why. For example, it needs
  Internal resolution 2160.

## Pass criteria (headset outranks logs)

- **Races.** The world looks the same shape as before: round things are round, and the horizon
  is level and in the same place. It is sharper up and down. The HUD has the same shape and
  position as before.
- **Menus.** The flat screen and the monitor window show menus at 16:9, not stretched.
- **Performance.** Races hold the same frame rate as 3840 x 2160 (the same pixel count).

## Off

Turn GRAPHICS > Square eye picture OFF, set `eye_square=0`, or remove the line (0 is the default). `eye_square=1` means 2880, and any other value from 1440 to 2880 in steps of 8 sets that size.
