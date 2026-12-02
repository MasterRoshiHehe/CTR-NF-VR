// SPDX-License-Identifier: GPL-2.0-or-later
// CTR NF VR, step 2: an OpenXR session (XR_KHR_vulkan_enable) on the game's own Vulkan device,
// showing the game's finished frame on a flat screen in the headset (docs/vr/step2-flat-screen.md).
// Step 3 proof 1: alternate-eye stereo: each flip is tagged with the eye its frame was drawn for.
// Step 4a: head tracking (docs/vr/step4a-head-tracking.md). Each main camera store
// (src/runtime_vr_stereo.c) is drawn from the headset's newest predicted pose of one eye, the
// even stores the left eye and the odd ones the right, with that eye's own field of view; each
// eye is shown its newest frame as a projection layer with exactly the pose it was drawn with.
//
// Off unless <port>\vr\vr.ini says enabled=1. Every failure is logged to vr\logs\vr.log and turns
// VR off for the rest of the run; the game itself goes on as without VR.
//
// The order the renderer calls these in:
//   1. InstanceExtensions()  before the windowed Vulkan instance (opens OpenXR and the headset)
//   2. InstanceCreated()     with that instance
//   3. PhysicalDevice()      the GPU the headset runtime wants (overrides the launcher's choice)
//   4. DeviceExtensions(), WantsQueue()   while the device is set up (a 2nd graphics queue)
//   5. DeviceReady()         once the device exists: session, swapchain, mirrors, the VR thread
//   6. per guest flip:       GuestFlip() on the game's thread, FlipEye() where the flip is queued
//      per presented frame:  RecordMirror() in the present command buffer, MirrorSignal() into
//                            its submission, MirrorSubmitted() after it went out
//   7. Shutdown()            before the process exits (ends the headset session cleanly)
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "video_core/renderer_vulkan/vk_common.h"

namespace BbVr {

// True until something turns VR off (no vr.ini, no headset, a failed call).
bool Active();
// The Vulkan instance VR runs on (the windowed one): the device hooks act only for it.
bool Owns(vk::Instance instance);
// Turns VR off for the rest of the run, with the reason in the log. Safe before DeviceReady only;
// later failures stop the VR thread instead.
void Disable(const char* why);

// The Vulkan instance extensions the headset runtime needs (empty when VR is off). The first call
// reads vr.ini, loads openxr_loader.dll, creates the OpenXR instance and finds the headset.
const std::vector<std::string>& InstanceExtensions();
void InstanceCreated(vk::Instance instance);
// The GPU the headset runtime renders with, or a null handle when VR is off.
vk::PhysicalDevice PhysicalDevice(vk::Instance instance);
const std::vector<std::string>& DeviceExtensions();
// The device needs a second queue in the game's graphics family (the runtime's and the VR
// thread's; queue 0 stays the game's). False (and VR off) when that family has only one.
bool WantsQueue(uint32_t family_queue_count);
void DeviceReady(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device,
                 uint32_t family);

// The game's thread, as it submits a flip of a drawn frame: notes the eye that frame was drawn for
// (from the main camera's position stores so far).
void GuestFlip(int64_t flip_arg);
// Where that flip is queued for presenting (in submission order): its eye, 0 left, 1 right, -1
// both (stereo off, or the flip was not noted), and the camera store it was drawn from.
int FlipEye(int64_t flip_arg, uint32_t* store);

// Present thread: for a left-eye frame drawn from the headset (its camera store), the middle part
// of the picture the window shows so that it looks like a normal 16:9 view (monitor_fov degrees
// across), as fractions of the frame's width and height. False: show the whole frame.
bool MonitorView(uint32_t store, float* x, float* y);

// True when a frame of this size is the square eye picture (vr.ini eye_square,
// docs/vr/eye-square.md): the game's 16:9 screen stretched into a square, to be shown at 16:9.
bool SquareFrame(uint32_t width, uint32_t height);

// Draw thread: the texture detail bias (vr.ini mip_bias, debug menu GRAPHICS > Texture
// sharpness, live) added to the scene's surfaces in VR; 0 outside VR.
float MipBias();

// Draw thread: for a draw with this vertex program (the guest's hash), the scale toward the middle
// of the picture that puts the race HUD in view while the headset drives the camera. False (and
// no scale) for other programs and when not head-tracked.
bool HudScale(uint64_t vertex_program, float* x, float* y);
// Draw thread, every draw: its vertex program and colour target. While head-tracked, the programs
// that draw on the HUD programs' target are counted and logged (which ones make up the HUD).
void NoteDraw(uint64_t vertex_program, uint64_t target, uint32_t width, uint32_t height);

// Present thread. src is in TRANSFER_SRC_OPTIMAL and stays so. Records a copy of the frame into
// a free mirror image for that eye (-1 both); false when nothing was recorded (then skip
// MirrorSignal/MirrorSubmitted).
bool RecordMirror(vk::CommandBuffer cmdbuf, vk::Image src, uint32_t width, uint32_t height,
                  int eye, uint32_t store);
void MirrorSignal(vk::Semaphore* semaphore, uint64_t* value);
void MirrorSubmitted();

// Held around everything the VR thread and the runtime do on the VR queue; vkDeviceWaitIdle
// (swapchain recreation) takes it too, since it needs every queue of the device to itself.
std::mutex& QueueMutex();

// Ends the headset session (bounded: at most about 3 s) before the process exits.
void Shutdown();

} // namespace BbVr
