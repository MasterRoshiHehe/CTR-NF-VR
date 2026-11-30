# Step 2: OpenXR session and the flat screen

The game's finished frame on a flat screen in the headset, through OpenXR on the game's own Vulkan
device. Nothing in the game changes yet (no head tracking of the camera, no stereo): this step
proves the session, the frame loop, the copy into the headset and a clean shutdown.

## Turning it on

`<port>\vr\vr.ini` (the folder above `bin\`):

```ini
enabled=1
; metres in front of where the head was when the session started
screen_distance=2.5
; metres; the height follows 16:9
screen_width=3.0
```

No file, or `enabled=0`: VR stays off and the game runs as without the mod.
`bin\openxr_loader.dll` (Khronos loader 1.1.65, built by `tools/vr/xbuild/setup-deps.sh`) must be
beside the exe. The active OpenXR runtime (Virtual Desktop's VDXR, SteamVR, Meta) must be running
with the headset connected before the game starts.

## How it works (`gpu/shim/bbport_vr.cpp`)

- Before the windowed Vulkan instance: OpenXR instance (`XR_KHR_vulkan_enable`), the headset
  (`xrGetSystem`), the runtime's Vulkan requirements and instance/device extension lists. Every
  extension the PC lacks turns VR off instead of failing.
- The GPU is the one `xrGetVulkanGraphicsDeviceKHR` names. The device gets a second queue in the
  game's graphics family: queue 0 stays the game's, queue 1 belongs to the VR thread and the
  runtime. `vkDeviceWaitIdle` (swapchain recreation) takes the VR queue lock, since it needs every
  queue of the device.
- Session, LOCAL reference space, one sRGB swapchain (2560x1440, 16:9), three mirror images, a
  timeline semaphore, a command pool/buffer/fence on queue 1.
- Present thread: after the game's frame is blitted to the window, it is also blitted
  (letterboxed) into a free mirror, and the present submission signals the timeline with the
  mirror's number.
- Colour: the game's frame is the window swapchain's UNORM format holding sRGB-encoded values.
  The mirrors are UNORM in the headset swapchain's channel order, so neither the blit nor the
  copy into the sRGB headset image re-encodes them (cloud.4 used sRGB mirrors and looked washed
  out).
- VR thread: events (READY -> xrBeginSession, STOPPING -> xrEndSession), xrWaitFrame,
  xrBeginFrame, copy of the newest mirror into the swapchain image on queue 1 after the timeline
  wait (fence, bounded), xrEndFrame with one quad layer. Stats every 10 s.
- Watchdog: an OpenXR call that has not returned after 1.5 s is logged, and again when it returns.
- Shutdown (window closed): xrRequestExitSession, wait for STOPPING, xrEndSession, destroy; at most
  3 s, then the process exits anyway. Vulkan objects are never destroyed (the process ends with
  `_Exit`), so a VR stop mid-game cannot pull an image from the present thread.
- Not covered yet: the in-game restart path (`runtime_restart`) ends the process without ending
  the session; the runtime cleans up after the process.

## Log lines (`vr\logs\vr.log`, tag `xr`)

`vr.ini: ...`, `OpenXR runtime: ...`, `Headset: ...`, `Runtime renders on: ...`,
`Screen swapchain: ...`, `VR ready ...`, `Session state: ...`, `Session running ...`,
`Last 10s: N headset frames, M with the screen ...`, `stall: ...`, `VR off: <reason>`,
`Game closing ...`, `VR shut down cleanly`.
