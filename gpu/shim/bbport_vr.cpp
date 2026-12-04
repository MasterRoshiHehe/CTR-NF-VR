// SPDX-License-Identifier: GPL-2.0-or-later
// CTR NF VR, step 2: OpenXR session and the flat screen (bbport_vr.h, docs/vr/step2-flat-screen.md).
//
// Threads:
//   - present thread: RecordMirror/MirrorSubmitted copy each presented frame into one of three
//     mirror images (queue 0, the game's) and signal our timeline semaphore with its number.
//   - VR thread: polls OpenXR events, runs the headset's frame loop (xrWaitFrame/BeginFrame/
//     EndFrame) and copies the newest mirror into the OpenXR swapchain on queue 1 of the same
//     family, after the timeline wait. The runtime also uses queue 1 (the session's queue).
//   - watchdog: logs any OpenXR call that has not returned after 1.5 s, and when it does return.
// A mirror being read by the VR thread is never written: the present thread picks a slot that is
// neither the one being read nor the newest one, and the VR thread frees its slot only after its
// copy finished on the GPU (fence).
// Vulkan objects are never destroyed (the process ends with _Exit): only OpenXR's are closed, so
// a VR stop while the game runs cannot pull an image from under the present thread.

#include "bbport_vr.h"
#include "bbport_settings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <filesystem>
#include <fstream>
#include <thread>

#include <x86intrin.h> // __rdtsc: the flip's time against the camera store's (stereo stats)

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../../src/runtime_vr_log.h"
#include "../../src/runtime_vr_pad.h"
#include "../../src/runtime_vr_seat.h"
#include "../../src/runtime_vr_hands.h"
#include "../../src/runtime_vr_shape.h"
#include "../../src/runtime_vr_lod.h"
#include "../../src/runtime_vr_stereo.h"

#ifndef VR_BUILD_ID
#define VR_BUILD_ID "unknown"
#endif

namespace BbVr {
namespace {

using Clock = std::chrono::steady_clock;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
        .count();
}

constexpr uint32_t MirrorCount = 6; // two being read and two newest (one per eye) at most
constexpr int64_t StallMs = 1500;           // watchdog: a call this slow is logged
constexpr int64_t ShutdownMs = 3000;        // Shutdown waits at most this long
constexpr int64_t ExitStopMs = 2500;        // after xrRequestExitSession, before forcing
constexpr XrDuration ImageWaitNs = 100'000'000; // xrWaitSwapchainImage, per try (100 ms)
constexpr int ImageWaitTries = 50;          // 5 s in all
constexpr uint64_t FenceWaitNs = 100'000'000;   // the copy's fence, per try (100 ms)
constexpr int FenceWaitTries = 30;          // 3 s in all
constexpr int MaxFrameErrors = 30;          // failed frame calls in a row before VR stops
constexpr int PaceWaitMs = 11;              // pacing: the longest a pair waits for a headset frame

struct Settings {
    bool enabled = false;
    float distance = 2.5f; // metres in front of where the head was at session start
    float width = 3.0f;    // metres; the height follows the frame's 16:9
    bool swap_eyes = false; // the flip shows the store before the newest (also: hold right stick)
    bool head_tracking = true; // the headset drives the game's main camera (step 4a)
    float world_scale = 100.0f; // game units per metre (the game's look like centimetres)
    float hud_width = 60.0f; // degrees the race HUD spans across, centred ahead (16:9 kept)
    float monitor_fov = 90.0f; // degrees across of the head-tracked picture the window shows
    // Pixels tall of each eye's picture (width 16:9). The game frame is made this size in VR
    // (see Presenter::GetRenderFrame), so the 2160p display buffer reaches the eye 1:1.
    uint32_t eye_height = 2160;
    // Pixels on each side of a square eye picture (docs/vr/eye-square.md), 0 = off (16:9). The
    // game is made to draw it in src/runtime_vr_shape.c, after this side has made the headset
    // screen room for it; the same rules there (1440..2880, a multiple of 8).
    uint32_t eye_square = 0;
    // Added to the texture detail level (mip) of the scene's surfaces (the G-buffer passes, as the
    // upscaler's bias): below 0 picks sharper mip levels for far and slanted surfaces, at the
    // cost of some shimmer. 0 = the game's. Live (debug menu GRAPHICS > Texture sharpness).
    float mip_bias = 0.0f;
    // 1: in races the game starts each left+right pair only after the headset's next frame was
    // timed (xrWaitFrame), so it draws one pair per headset frame instead of as many as it can.
    bool pace = true;
    // In VR races the game's shader detail distance (past it, surfaces are drawn with less
    // detail) times this; 1 = the game's own. Numpad 0 switches between it and 1 live.
    float lod_distance_scale = 2.0f;
    // Step 4b: in races the camera sits in the driver's seat (the kart's own position and
    // direction) instead of the chase camera. Game units (about centimetres), along the kart.
    bool seat_camera = true;
    float seat_height = 70.0f;  // above the kart's origin, along the kart's up
    float seat_forward = 0.0f;  // ahead of the kart's origin, along the kart's forward
    float seat_roll = 0.0f;     // percent of the kart's sideways lean the view keeps
    // The eyes at the driver's head: the game's head bolt point of whoever drives, so every
    // character (and custom character) puts the view at its own head height. eye_up and
    // eye_forward move the eye from that point along the kart (numpad 8/2, + and -); eye_smooth
    // is the time (s) the eye takes to follow the head's own movement in the kart (0: at once).
    // Without a head (or seat_eye=0) the seat uses seat_height and seat_forward.
    bool seat_eye = true;
    // 1: while the eye is at the driver's head, the game's own head shrink (the one the TNT crate
    // uses) hides the driver's head, so its nose, teeth and hair are not in front of the eyes.
    // Off by default: the shrink also shrinks the head in the driver's shadow (cloud.24 test);
    // the near plane below cuts away the inside of the full-size head instead.
    bool hide_head = false;
    // The near clip plane (game units, about cm) of the eyes while in the seat. The game's is 32,
    // which cuts away the driver's own arms, shoulders and legs closer than that to the eye, so
    // they look see-through. Small enough to keep them, large enough to cut away the inside of
    // the driver's own (full-size) head around the eyes. 0 keeps the game's.
    float seat_near = 10.0f;
    float eye_up = 0.0f;
    float eye_forward = 0.0f;
    float eye_left = 0.0f; // along the kart's left (+) / right (-)
    float eye_smooth = 0.1f;
    // Step 10a (docs/vr/step10a-hands.md): in the seat, the driver's own arms and hands follow
    // the controllers (hands_arms) and its fingers the buttons (hands_fingers: trigger the index
    // finger, grip the other fingers, the thumb when it touches A/B, X/Y, the stick or the thumb
    // rest). hand_pitch turns the hand up (+) / down at the wrist (degrees); hand_forward and
    // hand_up move it towards the fingertips / the thumb side (game units, about cm).
    bool hands_arms = true;
    bool hands_fingers = true;
    float hand_pitch = 0.0f;
    float hand_forward = 0.0f;
    float hand_up = 0.0f;
    // Per character (eye_offset.<name>=up forward left): the eye offsets of that driver; the ones
    // above are for drivers without a saved line (and when the character is not known).
    std::map<std::string, std::array<float, 3>> eye_offsets;
    // The in-headset debug menu (left stick click): 1 shows the rows meant for testing.
    bool menu_dev = true;
};

struct Api {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr{};
    PFN_xrEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties{};
    PFN_xrCreateInstance CreateInstance{};
    PFN_xrDestroyInstance DestroyInstance{};
    PFN_xrGetInstanceProperties GetInstanceProperties{};
    PFN_xrResultToString ResultToString{};
    PFN_xrGetSystem GetSystem{};
    PFN_xrGetSystemProperties GetSystemProperties{};
    PFN_xrEnumerateEnvironmentBlendModes EnumerateEnvironmentBlendModes{};
    PFN_xrCreateSession CreateSession{};
    PFN_xrDestroySession DestroySession{};
    PFN_xrBeginSession BeginSession{};
    PFN_xrEndSession EndSession{};
    PFN_xrRequestExitSession RequestExitSession{};
    PFN_xrPollEvent PollEvent{};
    PFN_xrCreateReferenceSpace CreateReferenceSpace{};
    PFN_xrDestroySpace DestroySpace{};
    PFN_xrEnumerateSwapchainFormats EnumerateSwapchainFormats{};
    PFN_xrCreateSwapchain CreateSwapchain{};
    PFN_xrDestroySwapchain DestroySwapchain{};
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages{};
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage{};
    PFN_xrWaitSwapchainImage WaitSwapchainImage{};
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage{};
    PFN_xrWaitFrame WaitFrame{};
    PFN_xrBeginFrame BeginFrame{};
    PFN_xrEndFrame EndFrame{};
    PFN_xrLocateViews LocateViews{};
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews{}; // optional (log only)
    PFN_xrGetVulkanInstanceExtensionsKHR GetVulkanInstanceExtensionsKHR{};
    PFN_xrGetVulkanDeviceExtensionsKHR GetVulkanDeviceExtensionsKHR{};
    PFN_xrGetVulkanGraphicsDeviceKHR GetVulkanGraphicsDeviceKHR{};
    PFN_xrGetVulkanGraphicsRequirementsKHR GetVulkanGraphicsRequirementsKHR{};
    // Controllers.
    PFN_xrStringToPath StringToPath{};
    PFN_xrCreateActionSet CreateActionSet{};
    PFN_xrCreateAction CreateAction{};
    PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings{};
    PFN_xrAttachSessionActionSets AttachSessionActionSets{};
    PFN_xrSyncActions SyncActions{};
    PFN_xrGetActionStateBoolean GetActionStateBoolean{};
    PFN_xrGetActionStateFloat GetActionStateFloat{};
    PFN_xrGetActionStateVector2f GetActionStateVector2f{};
    // The debug menu's laser (the right controller's aim pose).
    PFN_xrCreateActionSpace CreateActionSpace{};
    PFN_xrLocateSpace LocateSpace{};
};

struct Mirror {
    vk::Image image;
    vk::DeviceMemory memory;
};

struct Stats {
    uint64_t frames = 0, shown = 0, not_render = 0, slow_copies = 0;
    int64_t wait_max_ms = 0, wait_total_ms = 0, end_max_ms = 0;
};

struct State {
    // Set up on the renderer's init thread, before the VR thread starts.
    Settings settings;
    bool tried = false;
    bool active = false;
    Api api;
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSystemProperties system_props{XR_TYPE_SYSTEM_PROPERTIES};
    XrEnvironmentBlendMode blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    std::vector<std::string> instance_exts, device_exts;
    vk::Instance vk_instance;
    vk::Device device;
    vk::Queue queue;
    XrSession session = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkanKHR> images;
    vk::Format format = vk::Format::eUndefined;        // the headset swapchain's (sRGB)
    vk::Format mirror_format = vk::Format::eUndefined; // its UNORM twin (see CreateMirrors)
    uint32_t width = 0, height = 0; // one eye's half of the swapchain (it is 2 * width wide)
    std::array<Mirror, MirrorCount> mirrors{};
    vk::Semaphore timeline;
    vk::CommandPool pool;
    vk::CommandBuffer cmd;
    vk::Fence fence;

    // Present thread <-> VR thread.
    std::atomic<bool> mirrors_ready{false}; // RecordMirror may run
    std::atomic<bool> stopped{false};       // VR thread ended: no more mirror copies
    std::mutex mirror_mutex;
    std::array<int, 2> latest{-1, -1}; // newest submitted mirror slot of each eye
    std::array<uint64_t, 2> latest_value{};
    std::array<int, 2> reading{-1, -1}; // slots the VR thread copies from
    // Present thread only.
    int writing = -1;
    int writing_eye = -1;
    uint32_t writing_store = 0;
    std::array<int32_t, 4> writing_rect{};
    uint64_t counter = 0;
    std::atomic<uint64_t> mirrored{0};
    std::array<std::atomic<uint64_t>, 3> mirrored_eye{}; // left, right, both (untagged)

    // Stereo: the eye of each flip, noted on the game's thread (GuestFlip) and taken in the same
    // order where the flip is queued (FlipEye).
    std::atomic<bool> swap_eyes{false};
    std::mutex tag_mutex;
    struct Tag {
        int64_t flip_arg;
        int eye;
        uint32_t store; // the camera store the frame was drawn from
    };
    std::deque<Tag> tags;
    uint32_t last_stores = 0;
    uint32_t assigned = 0;    // the newest store a flip has taken
    uint32_t backlog_run = 0; // flips in a row that found two stores not yet taken
    struct TagStats {
        uint64_t flips = 0, stores_0 = 0, stores_1 = 0, stores_more = 0;
        uint64_t fifo_older = 0, resyncs = 0; // flips given the older of two new stores; drops
        uint64_t gap_min = UINT64_MAX, gap_max = 0, gap_sum = 0, gap_count = 0; // TSC ticks
        uint64_t matched = 0, unmatched = 0, unnoted = 0;
    } tag_stats;
    uint64_t tsc_mark = 0; // TSC and time at the last stats line (to turn ticks into us)
    int64_t tsc_mark_ns = 0;

    // Head tracking: the eyes' newest predicted views (VR thread, after xrWaitFrame) and, for each
    // camera store, the view it was drawn with (game thread, CameraHook), looked up by the VR
    // thread for the frame it shows.
    std::mutex head_mutex;
    bool head_valid = false;
    std::array<XrView, 2> head_views{};
    struct PoseRecord {
        uint32_t store = 0; // 0: empty
        int eye = -1;
        XrPosef pose{};
        XrFovf fov{};
    };
    static constexpr uint32_t PoseCount = 128;
    std::mutex pose_mutex;
    std::array<PoseRecord, PoseCount> poses{};
    std::atomic<uint64_t> hooked{0}, hook_no_views{0}, hook_menu{0};
    // Pacing (Settings::pace): the VR thread counts headset frames timed; the game thread waits
    // before a left-eye store until one came that it has not used yet.
    std::mutex pace_mutex;
    std::condition_variable pace_cv;
    uint64_t pace_frames = 0; // under pace_mutex: headset frames timed (xrWaitFrame + views)
    uint64_t pace_used = 0;   // game thread: the count its last pair started from
    std::atomic<uint64_t> pace_pairs{0}, pace_waited{0}, pace_timeouts{0}, pace_wait_us{0},
        pace_wait_max_us{0};
    // The race HUD's scale toward the middle of the picture (HudScale), 1 when not head-tracked.
    std::atomic<float> hud_x{1.0f}, hud_y{1.0f};
    // NoteDraw: the HUD programs' colour target, and per vertex program its draws on that target
    // (since the last log) and whether it was ever seen there.
    std::mutex gui_mutex;
    std::atomic<uint64_t> gui_target{0};
    struct GuiProgram {
        uint64_t draws = 0;
        uint32_t width = 0, height = 0;
    };
    std::map<uint64_t, GuiProgram> gui_programs;
    bool hook_logged = false; // game thread: the first hooked store's numbers logged
    uint32_t copy_logged_w = 0, copy_logged_h = 0; // present thread: last frame size logged
    // Seat camera (step 4b). The offsets change live (numpad 8/2 up/down, + and - forward/back on
    // the VR thread) and are saved to vr.ini a second after the last change.
    std::atomic<float> seat_height{70.0f}, seat_forward{0.0f};
    std::atomic<float> eye_up{0.0f}, eye_forward{0.0f}, eye_left{0.0f};
    // Per-character eye offsets (up, forward, left): "" is the default (eye_up, eye_forward,
    // eye_left in vr.ini). eye_up/forward/left above hold the current character's; on a change of
    // driver (game thread) they go back into the map and the new driver's come out.
    std::mutex eye_mutex;
    std::map<std::string, std::array<float, 3>> eye_offsets;
    std::string eye_character; // under eye_mutex: whose offsets the atomics hold ("" default)
    // Game thread: the head's place in the kart's frame (ahead, left, up) as the eye follows it,
    // and when it was last updated (0: start again from the head itself).
    float head_local[3] = {};
    int64_t head_us = 0;
    bool head_logged = false;
    std::atomic<uint64_t> head_frames{0};
    std::atomic<const char*> head_why{nullptr}; // the last reason the head was not used
    std::atomic<int64_t> ini_changed_ms{0}; // 0: nothing to save (seat keys and the debug menu)
    // The settings the debug menu changes while the game runs (read on the game, present and VR
    // threads; Settings keeps what vr.ini said at start). eye_height applies at the next start.
    std::atomic<bool> head_tracking{true}, pace{true}, seat_camera{true}, seat_eye{true},
        menu_dev{true}, hide_head{false};
    std::atomic<float> lod_scale{2.0f}; // live lod_distance_scale (debug menu)
    std::atomic<float> hud_width{60.0f}, monitor_fov{90.0f}, world_scale{100.0f},
        seat_roll{0.0f}, eye_smooth{0.1f}, seat_near{10.0f}, screen_distance{2.5f}, screen_width{3.0f};
    std::atomic<uint32_t> eye_height_next{2160};
    std::atomic<bool> eye_square_next{false}; // the debug menu's toggle (vr.ini eye_square)
    std::atomic<float> mip_bias{0.0f};         // live (GRAPHICS > Texture sharpness)
    // Step 10a hands (live, HANDS page).
    std::atomic<bool> hands_arms{true}, hands_fingers{true};
    std::atomic<float> hand_pitch{0.0f}, hand_forward{0.0f}, hand_up{0.0f};
    // For the debug menu's PERF page: counts that only go up (the 10 s log lines reset theirs),
    // and the game's time between left-eye camera stores (one left+right pair) in races.
    std::atomic<uint64_t> mirrored_total{0}, pace_timeouts_total{0}, pace_waited_total{0};
    std::atomic<uint64_t> pair_us_sum{0}, pair_count{0}, pair_us_max{0};
    int64_t pair_last_us = 0; // game thread
    std::atomic<const char*> view_now{nullptr}; // the game thread's last camera decision, in words
    std::atomic<bool> menu_dirty{false}; // another thread changed something the menu shows
    std::atomic<uint64_t> seat_frames{0}, seat_game{0};
    std::atomic<const char*> seat_why{nullptr}; // the last reason the seat was not used
    bool seat_logged = false; // game thread: the first seat camera's numbers logged
    bool near_logged = false; // game thread: the first seat camera's near plane logged
    int64_t far_logged_ms = 0; // game thread: the race camera's detail fields last logged
    std::atomic<bool> lod_off{false}; // numpad 0: the game's own shader detail distance in races
    uint32_t lod_count_logged = 0;    // game thread: runtime_vr_lod_count() at the last [far] line
    // Game thread, summed for the 10 s line: how the kart's forward lines up with the game's own
    // camera (cosine of the angle, ground plane), and the game camera's place in the kart's frame.
    double seat_dot_sum = 0.0, seat_cam_sum[3] = {}, head_sum[3] = {};
    uint64_t head_count = 0;
    uint64_t seat_dot_count = 0;
    std::mutex seat_stats_mutex;
    // Under mirror_mutex: each eye's newest frame's camera store, and the part of the mirror it
    // fills (x, y, width, height).
    std::array<uint32_t, 2> latest_store{};
    std::array<std::array<int32_t, 4>, 2> latest_rect{};
    // VR thread.
    uint64_t layers_projection = 0, layers_quad = 0, quad_reasons[3] = {};

    // VR thread.
    bool running = false;    // between xrBeginSession and xrEndSession
    bool over = false;       // the runtime ended the session (or the instance)
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    int frame_errors = 0;
    Stats stats;

    // Shutdown.
    bool thread_started = false;
    std::atomic<bool> quit{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool done = false;
};

// Never destroyed: the process ends with _Exit and the threads are detached.
State& S() {
    static State* state = new State;
    return *state;
}

std::mutex queue_mutex;

// Watchdog of the OpenXR call in progress on the VR thread (and the init thread before it).
struct Watch {
    std::atomic<const char*> call{nullptr};
    std::atomic<int64_t> since{0};
    std::atomic<bool> reported{false};
    std::atomic<bool> quit{false};
} watch;

struct Guard {
    explicit Guard(const char* name) {
        watch.reported.store(false);
        watch.since.store(NowMs());
        watch.call.store(name);
    }
    ~Guard() {
        const char* name = watch.call.exchange(nullptr);
        if (watch.reported.load() && name) {
            runtime_vr_logt("xr", "stall over: %s returned after %lld ms", name,
                            (long long)(NowMs() - watch.since.load()));
        }
    }
};

void WatchdogLoop() {
    while (!watch.quit.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const char* name = watch.call.load();
        const int64_t since = watch.since.load();
        if (name && !watch.reported.load() && NowMs() - since > StallMs) {
            watch.reported.store(true);
            runtime_vr_logt("xr",
                            "stall: %s has not returned for %lld ms (the headset runtime is "
                            "stuck; the game goes on)",
                            name, (long long)(NowMs() - since));
        }
    }
}

std::string ResultName(XrResult result) {
    auto& s = S();
    char text[XR_MAX_RESULT_STRING_SIZE] = {};
    if (s.api.ResultToString && s.instance != XR_NULL_HANDLE &&
        XR_SUCCEEDED(s.api.ResultToString(s.instance, result, text)) && text[0]) {
        return text;
    }
    return "XrResult " + std::to_string(int(result));
}

const char* StateName(XrSessionState state) {
    switch (state) {
    case XR_SESSION_STATE_IDLE:
        return "idle";
    case XR_SESSION_STATE_READY:
        return "ready";
    case XR_SESSION_STATE_SYNCHRONIZED:
        return "synchronized";
    case XR_SESSION_STATE_VISIBLE:
        return "visible";
    case XR_SESSION_STATE_FOCUSED:
        return "focused";
    case XR_SESSION_STATE_STOPPING:
        return "stopping";
    case XR_SESSION_STATE_LOSS_PENDING:
        return "loss pending";
    case XR_SESSION_STATE_EXITING:
        return "exiting";
    default:
        return "unknown";
    }
}

const char* FormatName(vk::Format format) {
    switch (format) {
    case vk::Format::eR8G8B8A8Srgb:
        return "R8G8B8A8_SRGB";
    case vk::Format::eB8G8R8A8Srgb:
        return "B8G8R8A8_SRGB";
    case vk::Format::eR8G8B8A8Unorm:
        return "R8G8B8A8_UNORM";
    case vk::Format::eB8G8R8A8Unorm:
        return "B8G8R8A8_UNORM";
    default:
        return "other";
    }
}

std::filesystem::path ExeDir() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(exe).parent_path();
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

std::string Trim(std::string text) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
    text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(), text.end());
    return text;
}

// <port>\vr\vr.ini (the folder above bin\): "key=value" lines, "#" or ";" comments.
Settings ReadSettings() {
    Settings settings;
    const auto exe_dir = ExeDir();
    const auto path = exe_dir.parent_path() / "vr" / "vr.ini";
    std::ifstream file(path);
    if (!file) {
        runtime_vr_logt("xr", "VR off: no vr\\vr.ini (enabled=1 turns the headset on)");
        return settings;
    }
    std::string line;
    while (std::getline(file, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return char(std::tolower(c)); });
        if (key == "enabled") {
            settings.enabled = value == "1" || value == "true" || value == "yes";
        } else if (key == "screen_distance") {
            settings.distance = std::clamp(std::strtof(value.c_str(), nullptr), 0.5f, 20.0f);
        } else if (key == "screen_width") {
            settings.width = std::clamp(std::strtof(value.c_str(), nullptr), 0.5f, 20.0f);
        } else if (key == "swap_eyes") {
            settings.swap_eyes = value == "1" || value == "true" || value == "yes";
        } else if (key == "head_tracking") {
            settings.head_tracking = value == "1" || value == "true" || value == "yes";
        } else if (key == "world_scale") {
            settings.world_scale = std::clamp(std::strtof(value.c_str(), nullptr), 1.0f, 10000.0f);
        } else if (key == "monitor_fov") {
            settings.monitor_fov = std::clamp(std::strtof(value.c_str(), nullptr), 30.0f, 170.0f);
        } else if (key == "lod_distance_scale") {
            settings.lod_distance_scale = std::clamp(std::strtof(value.c_str(), nullptr), 1.0f, 20.0f);
        } else if (key == "pace") {
            settings.pace = value == "1" || value == "true" || value == "yes";
        } else if (key == "eye_height") {
            settings.eye_height = uint32_t(std::clamp(std::atoi(value.c_str()), 720, 4320));
        } else if (key == "eye_square") {
            // 1 (the debug menu's toggle) = 2880.
            long side = std::strtol(value.c_str(), nullptr, 10);
            side = side == 1 ? 2880 : side;
            settings.eye_square =
                side >= 1440 && side <= 2880 && side % 8 == 0 ? uint32_t(side) : 0;
        } else if (key == "mip_bias") {
            settings.mip_bias = std::clamp(std::strtof(value.c_str(), nullptr), -2.0f, 0.0f);
        } else if (key == "hud_width") {
            settings.hud_width = std::clamp(std::strtof(value.c_str(), nullptr), 10.0f, 150.0f);
        } else if (key == "seat_camera") {
            settings.seat_camera = value == "1" || value == "true" || value == "yes";
        } else if (key == "seat_height") {
            settings.seat_height = std::clamp(std::strtof(value.c_str(), nullptr), -500.0f, 500.0f);
        } else if (key == "seat_forward") {
            settings.seat_forward = std::clamp(std::strtof(value.c_str(), nullptr), -500.0f, 500.0f);
        } else if (key == "seat_roll") {
            settings.seat_roll = std::clamp(std::strtof(value.c_str(), nullptr), 0.0f, 100.0f);
        } else if (key == "seat_eye") {
            settings.seat_eye = value == "1" || value == "true" || value == "yes";
        } else if (key == "hide_head") {
            settings.hide_head = value == "1" || value == "true" || value == "yes";
        } else if (key == "seat_near") {
            settings.seat_near = std::clamp(std::strtof(value.c_str(), nullptr), 0.0f, 100.0f);
        } else if (key == "eye_up") {
            settings.eye_up = std::clamp(std::strtof(value.c_str(), nullptr), -200.0f, 200.0f);
        } else if (key == "eye_forward") {
            settings.eye_forward = std::clamp(std::strtof(value.c_str(), nullptr), -200.0f, 200.0f);
        } else if (key == "eye_left") {
            settings.eye_left = std::clamp(std::strtof(value.c_str(), nullptr), -200.0f, 200.0f);
        } else if (key.rfind("eye_offset.", 0) == 0 && key.size() > 11) {
            std::array<float, 3> v{};
            const char* at = value.c_str();
            char* end = nullptr;
            for (auto& f : v) {
                f = std::clamp(std::strtof(at, &end), -200.0f, 200.0f);
                at = end;
            }
            settings.eye_offsets[key.substr(11)] = v;
        } else if (key == "eye_smooth") {
            settings.eye_smooth = std::clamp(std::strtof(value.c_str(), nullptr), 0.0f, 2.0f);
        } else if (key == "menu_dev") {
            settings.menu_dev = value == "1" || value == "true" || value == "yes";
        } else if (key == "hands_arms") {
            settings.hands_arms = value == "1" || value == "true" || value == "yes";
        } else if (key == "hands_fingers") {
            settings.hands_fingers = value == "1" || value == "true" || value == "yes";
        } else if (key == "hand_pitch") {
            settings.hand_pitch = std::clamp(std::strtof(value.c_str(), nullptr), -90.0f, 90.0f);
        } else if (key == "hand_forward") {
            settings.hand_forward = std::clamp(std::strtof(value.c_str(), nullptr), -30.0f, 30.0f);
        } else if (key == "hand_up") {
            settings.hand_up = std::clamp(std::strtof(value.c_str(), nullptr), -30.0f, 30.0f);
        }
    }
    runtime_vr_logt("xr",
                    "vr.ini: enabled=%d screen_distance=%.2f m screen_width=%.2f m swap_eyes=%d "
                    "head_tracking=%d world_scale=%.1f game units per metre hud_width=%.0f degrees "
                    "seat_camera=%d seat_height=%.0f seat_forward=%.0f seat_roll=%.0f%% "
                    "seat_eye=%d hide_head=%d eye_up=%.0f eye_forward=%.0f eye_smooth=%.2f s "
                    "monitor_fov=%.0f degrees eye_height=%u pace=%d menu_dev=%d eye_left=%.0f "
                    "per-character eye offsets %zu lod_distance_scale=%.1f seat_near=%.1f "
                    "eye_square=%u mip_bias=%.2f",
                    int(settings.enabled), settings.distance, settings.width,
                    int(settings.swap_eyes), int(settings.head_tracking), settings.world_scale,
                    settings.hud_width, int(settings.seat_camera), settings.seat_height,
                    settings.seat_forward, settings.seat_roll, int(settings.seat_eye), int(settings.hide_head),
                    settings.eye_up, settings.eye_forward, settings.eye_smooth,
                    settings.monitor_fov, unsigned(settings.eye_height), int(settings.pace),
                    int(settings.menu_dev), settings.eye_left, settings.eye_offsets.size(),
                    settings.lod_distance_scale, settings.seat_near, unsigned(settings.eye_square),
                    settings.mip_bias);
    runtime_vr_logt("hands", "vr.ini: hands_arms=%d hands_fingers=%d hand_pitch=%.0f degrees "
                    "hand_forward=%.0f hand_up=%.0f", int(settings.hands_arms),
                    int(settings.hands_fingers), settings.hand_pitch, settings.hand_forward,
                    settings.hand_up);
    if (!settings.enabled) {
        runtime_vr_logt("xr", "VR off: vr\\vr.ini has enabled=0");
    }
    return settings;
}

std::vector<std::string> Split(const std::string& text) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < text.size()) {
        const size_t end = text.find(' ', start);
        const std::string word = text.substr(start, end == std::string::npos ? end : end - start);
        if (!word.empty()) {
            out.push_back(word);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return out;
}

template <typename F>
bool Load(const char* name, F& out) {
    auto& s = S();
    PFN_xrVoidFunction fn = nullptr;
    const XrResult r = s.api.GetInstanceProcAddr(s.instance, name, &fn);
    if (XR_FAILED(r) || !fn) {
        runtime_vr_logt("xr", "VR off: the runtime has no %s (%s)", name, ResultName(r).c_str());
        return false;
    }
    out = reinterpret_cast<F>(fn);
    return true;
}

bool LoadLoader() {
    auto& s = S();
#ifdef _WIN32
    const auto beside = ExeDir() / L"openxr_loader.dll";
    HMODULE module = LoadLibraryW(beside.c_str());
    if (!module) {
        module = LoadLibraryW(L"openxr_loader.dll");
    }
    if (!module) {
        runtime_vr_logt("xr", "VR off: openxr_loader.dll not found beside the exe (error %lu)",
                        (unsigned long)GetLastError());
        return false;
    }
    wchar_t loaded[MAX_PATH] = {};
    GetModuleFileNameW(module, loaded, MAX_PATH);
    runtime_vr_logt("xr", "OpenXR loader: %ls", loaded);
    s.api.GetInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(module, "xrGetInstanceProcAddr"));
#else
    void* module = dlopen("libopenxr_loader.so.1", RTLD_NOW);
    if (!module) {
        runtime_vr_logt("xr", "VR off: libopenxr_loader.so.1 not found");
        return false;
    }
    s.api.GetInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(module, "xrGetInstanceProcAddr"));
#endif
    if (!s.api.GetInstanceProcAddr) {
        runtime_vr_logt("xr", "VR off: the OpenXR loader has no xrGetInstanceProcAddr");
        return false;
    }
    return Load("xrEnumerateInstanceExtensionProperties",
                s.api.EnumerateInstanceExtensionProperties) &&
           Load("xrCreateInstance", s.api.CreateInstance);
}

// Functions only used for the log: missing ones are left null, VR stays on.
bool LoadOptional() {
    auto& s = S();
    PFN_xrVoidFunction fn = nullptr;
    if (XR_SUCCEEDED(s.api.GetInstanceProcAddr(s.instance, "xrEnumerateViewConfigurationViews", &fn)) &&
        fn) {
        s.api.EnumerateViewConfigurationViews =
            reinterpret_cast<PFN_xrEnumerateViewConfigurationViews>(fn);
    }
    return true;
}

bool LoadInstanceFunctions() {
    auto& a = S().api;
    return Load("xrDestroyInstance", a.DestroyInstance) &&
           Load("xrGetInstanceProperties", a.GetInstanceProperties) &&
           Load("xrResultToString", a.ResultToString) && Load("xrGetSystem", a.GetSystem) &&
           Load("xrGetSystemProperties", a.GetSystemProperties) &&
           Load("xrEnumerateEnvironmentBlendModes", a.EnumerateEnvironmentBlendModes) &&
           Load("xrCreateSession", a.CreateSession) && Load("xrDestroySession", a.DestroySession) &&
           Load("xrBeginSession", a.BeginSession) && Load("xrEndSession", a.EndSession) &&
           Load("xrRequestExitSession", a.RequestExitSession) && Load("xrPollEvent", a.PollEvent) &&
           Load("xrCreateReferenceSpace", a.CreateReferenceSpace) &&
           Load("xrDestroySpace", a.DestroySpace) &&
           Load("xrEnumerateSwapchainFormats", a.EnumerateSwapchainFormats) &&
           Load("xrCreateSwapchain", a.CreateSwapchain) &&
           Load("xrDestroySwapchain", a.DestroySwapchain) &&
           Load("xrEnumerateSwapchainImages", a.EnumerateSwapchainImages) &&
           Load("xrAcquireSwapchainImage", a.AcquireSwapchainImage) &&
           Load("xrWaitSwapchainImage", a.WaitSwapchainImage) &&
           Load("xrReleaseSwapchainImage", a.ReleaseSwapchainImage) &&
           Load("xrWaitFrame", a.WaitFrame) && Load("xrBeginFrame", a.BeginFrame) &&
           Load("xrEndFrame", a.EndFrame) && Load("xrLocateViews", a.LocateViews) &&
           Load("xrGetVulkanInstanceExtensionsKHR", a.GetVulkanInstanceExtensionsKHR) &&
           Load("xrGetVulkanDeviceExtensionsKHR", a.GetVulkanDeviceExtensionsKHR) &&
           Load("xrGetVulkanGraphicsDeviceKHR", a.GetVulkanGraphicsDeviceKHR) &&
           Load("xrGetVulkanGraphicsRequirementsKHR", a.GetVulkanGraphicsRequirementsKHR) &&
           Load("xrStringToPath", a.StringToPath) && Load("xrCreateActionSet", a.CreateActionSet) &&
           Load("xrCreateAction", a.CreateAction) &&
           Load("xrSuggestInteractionProfileBindings", a.SuggestInteractionProfileBindings) &&
           Load("xrAttachSessionActionSets", a.AttachSessionActionSets) &&
           Load("xrSyncActions", a.SyncActions) &&
           Load("xrGetActionStateBoolean", a.GetActionStateBoolean) &&
           Load("xrGetActionStateFloat", a.GetActionStateFloat) &&
           Load("xrGetActionStateVector2f", a.GetActionStateVector2f) &&
           Load("xrCreateActionSpace", a.CreateActionSpace) &&
           Load("xrLocateSpace", a.LocateSpace) && LoadOptional();
}

bool Check(XrResult r, const char* what) {
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "VR off: %s failed: %s", what, ResultName(r).c_str());
        return false;
    }
    return true;
}

// The OpenXR instance, the headset and what its runtime needs from Vulkan.
bool OpenRuntime() {
    auto& s = S();
    if (!LoadLoader()) {
        return false;
    }

    uint32_t count = 0;
    if (!Check(s.api.EnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
               "xrEnumerateInstanceExtensionProperties")) {
        runtime_vr_logt("xr", "(no OpenXR runtime active: start Virtual Desktop and connect the "
                              "headset before the game)");
        return false;
    }
    std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
    if (!Check(s.api.EnumerateInstanceExtensionProperties(nullptr, count, &count, props.data()),
               "xrEnumerateInstanceExtensionProperties")) {
        return false;
    }
    const bool has_vulkan = std::any_of(props.begin(), props.end(), [](const auto& p) {
        return std::strcmp(p.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0;
    });
    if (!has_vulkan) {
        runtime_vr_logt("xr", "VR off: the OpenXR runtime has no %s",
                        XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
        return false;
    }

    const char* extensions[] = {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
    std::snprintf(create.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE,
                  "CTR NF VR");
    create.applicationInfo.applicationVersion = 1;
    std::snprintf(create.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "OCTR");
    create.applicationInfo.engineVersion = 1;
    create.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    create.enabledExtensionCount = 1;
    create.enabledExtensionNames = extensions;
    XrResult r;
    {
        Guard guard("xrCreateInstance");
        r = s.api.CreateInstance(&create, &s.instance);
    }
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "VR off: xrCreateInstance failed: XrResult %d (no OpenXR runtime "
                              "active? start Virtual Desktop and connect the headset first)",
                        int(r));
        s.instance = XR_NULL_HANDLE;
        return false;
    }
    if (!LoadInstanceFunctions()) {
        return false;
    }

    XrInstanceProperties instance_props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(s.api.GetInstanceProperties(s.instance, &instance_props))) {
        runtime_vr_logt("xr", "OpenXR runtime: %s %u.%u.%u", instance_props.runtimeName,
                        unsigned(XR_VERSION_MAJOR(instance_props.runtimeVersion)),
                        unsigned(XR_VERSION_MINOR(instance_props.runtimeVersion)),
                        unsigned(XR_VERSION_PATCH(instance_props.runtimeVersion)));
    }

    XrSystemGetInfo get{XR_TYPE_SYSTEM_GET_INFO};
    get.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = s.api.GetSystem(s.instance, &get, &s.system);
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "VR off: no headset (%s): connect it in Virtual Desktop before "
                              "starting the game",
                        ResultName(r).c_str());
        return false;
    }
    if (XR_SUCCEEDED(s.api.GetSystemProperties(s.instance, s.system, &s.system_props))) {
        runtime_vr_logt("xr", "Headset: %s (vendor %u), swapchain up to %ux%u",
                        s.system_props.systemName, unsigned(s.system_props.vendorId),
                        unsigned(s.system_props.graphicsProperties.maxSwapchainImageWidth),
                        unsigned(s.system_props.graphicsProperties.maxSwapchainImageHeight));
    }

    // Must come before xrCreateSession (XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING otherwise).
    XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    if (!Check(s.api.GetVulkanGraphicsRequirementsKHR(s.instance, s.system, &requirements),
               "xrGetVulkanGraphicsRequirementsKHR")) {
        return false;
    }
    runtime_vr_logt("xr", "Runtime's Vulkan: %u.%u to %u.%u",
                    unsigned(XR_VERSION_MAJOR(requirements.minApiVersionSupported)),
                    unsigned(XR_VERSION_MINOR(requirements.minApiVersionSupported)),
                    unsigned(XR_VERSION_MAJOR(requirements.maxApiVersionSupported)),
                    unsigned(XR_VERSION_MINOR(requirements.maxApiVersionSupported)));

    count = 0;
    if (!Check(s.api.EnumerateEnvironmentBlendModes(s.instance, s.system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                                    &count, nullptr),
               "xrEnumerateEnvironmentBlendModes") ||
        count == 0) {
        return false;
    }
    std::vector<XrEnvironmentBlendMode> modes(count);
    if (!Check(s.api.EnumerateEnvironmentBlendModes(s.instance, s.system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                    count, &count, modes.data()),
               "xrEnumerateEnvironmentBlendModes")) {
        return false;
    }
    s.blend = std::find(modes.begin(), modes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) != modes.end()
                  ? XR_ENVIRONMENT_BLEND_MODE_OPAQUE
                  : modes[0];

    // Space separated lists, both kept for the renderer (it keeps the char pointers).
    const auto read_list = [&](PFN_xrGetVulkanInstanceExtensionsKHR fn, const char* what,
                               std::vector<std::string>& out) {
        uint32_t size = 0;
        if (!Check(fn(s.instance, s.system, 0, &size, nullptr), what)) {
            return false;
        }
        std::string text(size, '\0');
        if (!Check(fn(s.instance, s.system, size, &size, text.data()), what)) {
            return false;
        }
        text.resize(std::strlen(text.c_str()));
        out = Split(text);
        runtime_vr_logt("xr", "%s: %s", what, text.empty() ? "(none)" : text.c_str());
        return true;
    };
    return read_list(s.api.GetVulkanInstanceExtensionsKHR, "Runtime needs instance extensions",
                     s.instance_exts) &&
           read_list(s.api.GetVulkanDeviceExtensionsKHR, "Runtime needs device extensions",
                     s.device_exts);
}

void DestroyXr() {
    auto& s = S();
    std::scoped_lock lock{queue_mutex};
    if (s.swapchain != XR_NULL_HANDLE) {
        Guard guard("xrDestroySwapchain");
        s.api.DestroySwapchain(s.swapchain);
        s.swapchain = XR_NULL_HANDLE;
    }
    if (s.space != XR_NULL_HANDLE) {
        Guard guard("xrDestroySpace");
        s.api.DestroySpace(s.space);
        s.space = XR_NULL_HANDLE;
    }
    if (s.session != XR_NULL_HANDLE) {
        Guard guard("xrDestroySession");
        s.api.DestroySession(s.session);
        s.session = XR_NULL_HANDLE;
    }
    if (s.instance != XR_NULL_HANDLE && s.api.DestroyInstance) {
        Guard guard("xrDestroyInstance");
        s.api.DestroyInstance(s.instance);
        s.instance = XR_NULL_HANDLE;
    }
}

// --- VR thread --------------------------------------------------------------------------------

// --- Head tracking (step 4a) ----------------------------------------------------------------
// The game's camera (src/runtime_vr_stereo.c): +0x70 its view matrix V, world to camera, row
// vectors (v_camera = v_world * V; rows 0-2 the rotation, row 3 at +0xa0 the translation); the
// camera looks down -z with +x right and +y up, as an OpenXR view space does. +0xb0 its
// projection P, row vectors: P[0] x scale, P[5] y scale, P[8] and P[9] the x and y centre shifts,
// P[11] = -1.
// The headset's LOCAL space (metres) is laid onto the game's camera: its origin where the game's
// camera is, its axes along the camera's. An eye at pose (R, p) there sees the world through
// V' = V * E^-1 with E = [R^T; s*p] (eye to camera, row vectors, s = world_scale), so
// V' rotation = V_rot * R and V' translation = (V_trans - s*p) * R.

struct Mat3 {
    float m[3][3]; // column-vector rotation: v' = m * v
};

Mat3 FromQuat(const XrQuaternionf& q) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    Mat3 r;
    r.m[0][0] = 1 - 2 * (y * y + z * z);
    r.m[0][1] = 2 * (x * y - z * w);
    r.m[0][2] = 2 * (x * z + y * w);
    r.m[1][0] = 2 * (x * y + z * w);
    r.m[1][1] = 1 - 2 * (x * x + z * z);
    r.m[1][2] = 2 * (y * z - x * w);
    r.m[2][0] = 2 * (x * z - y * w);
    r.m[2][1] = 2 * (y * z + x * w);
    r.m[2][2] = 1 - 2 * (x * x + y * y);
    return r;
}

bool Finite(const float* v, int n) {
    for (int i = 0; i < n; ++i) {
        if (!std::isfinite(v[i])) {
            return false;
        }
    }
    return true;
}

// The eye's view and projection into the game's camera (both written only when all is finite).
// Returns false and leaves the camera as the game made it otherwise.
bool ApplyView(float* camera, const XrView& view, float scale) {
    float* V = camera + 0x70 / 4; // 4 rows of 4
    float* P = camera + 0xb0 / 4;
    if (!Finite(V, 16) || !Finite(P, 16)) {
        return false;
    }
    const Mat3 R = FromQuat(view.pose.orientation);
    const float p[3] = {view.pose.position.x * scale, view.pose.position.y * scale,
                        view.pose.position.z * scale};
    float out[16];
    std::memcpy(out, V, sizeof out); // keeps the w column
    // Rows 0-2: V_rot * R (row vector times the column-vector matrix R).
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i * 4 + j] = V[i * 4 + 0] * R.m[0][j] + V[i * 4 + 1] * R.m[1][j] +
                             V[i * 4 + 2] * R.m[2][j];
        }
    }
    const float t[3] = {V[12] - p[0], V[13] - p[1], V[14] - p[2]};
    for (int j = 0; j < 3; ++j) {
        out[12 + j] = t[0] * R.m[0][j] + t[1] * R.m[1][j] + t[2] * R.m[2][j];
    }
    const float l = std::tan(view.fov.angleLeft), r = std::tan(view.fov.angleRight);
    const float u = std::tan(view.fov.angleUp), d = std::tan(view.fov.angleDown);
    if (!(r - l > 0.01f) || !(u - d > 0.01f)) {
        return false;
    }
    const float proj[4] = {2.0f / (r - l), 2.0f / (u - d), (r + l) / (r - l), (u + d) / (u - d)};
    if (!Finite(out, 16) || !Finite(proj, 4)) {
        return false;
    }
    std::memcpy(V, out, sizeof out);
    P[0] = proj[0];
    P[5] = proj[1];
    P[8] = proj[2];
    P[9] = proj[3];
    return true;
}

// The projection's depth rows for a near plane n (the game's builder 0x148f730, D3D depth 0..1,
// row vectors): P[10] = -f/(f-n), P[14] = -n*f/(f-n), P[11] = -1, P[15] = 0. The far plane is read
// back from the matrix (f = P[14] / (1 + P[10])), so only the near plane changes. The camera's
// near field +0x64 is written too: right after the store the camera function reads +0x64 and
// +0x68 (0xaf73bd, rcx = the camera) to make the depth constants that the lighting, shadow and fog
// shaders use to turn depth back into distance; with the old 32 there, every shadow came out
// shrunk (cloud.26). In the seat the eyes use seat_near; otherwise the game's own near plane is
// put back (kept from the last frame the game set it, since +0x64 may stay as written). Only a
// perspective matrix of that form is touched. Returns the far plane (0: not touched).
float NearPlane(float* camera, bool seat, float seat_near) {
    static float game_near = 0.0f, written = 0.0f; // game thread only
    float* P = camera + 0xb0 / 4;
    const float field = camera[0x64 / 4];
    if (!Finite(P, 16) || !std::isfinite(field) || P[11] != -1.0f || P[15] != 0.0f ||
        !(P[10] < -1.0f) || !(field > 0.0f)) {
        return 0.0f;
    }
    if (written == 0.0f || field != written) {
        game_near = field; // the game's own value (not the one written here)
    }
    const float f = P[14] / (1.0f + P[10]);
    const float now = P[14] / P[10];
    const float want = seat && seat_near > 0.0f ? seat_near : game_near;
    if (!std::isfinite(f) || !(f > want * 2.0f) || !(f > game_near)) {
        return 0.0f;
    }
    if (std::fabs(now - want) > want * 1e-3f) {
        P[10] = -f / (f - want);
        P[14] = -want * f / (f - want);
    }
    camera[0x64 / 4] = want;
    written = want == game_near ? 0.0f : want;
    return f;
}

// --- Seat camera (step 4b) --------------------------------------------------------------------
// In races the game's view V is replaced, before the head is applied, by a camera in the driver's
// seat: at the kart's position plus seat_height along the kart's up and seat_forward along its
// forward, looking along the kart's forward (so it pitches with the kart on slopes and bumps),
// level sideways unless seat_roll keeps some of the kart's lean. The head then moves and turns
// that camera as before (V' = V * E^-1). The kart is read as the race camera reads it
// (src/runtime_vr_seat.c); while another camera runs (intro, countdown, finish) the game's
// camera stays.

void Cross(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

float Dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

bool Normalize(float v[3]) {
    const float n = std::sqrt(Dot(v, v));
    if (!(n > 1e-4f)) {
        return false;
    }
    v[0] /= n;
    v[1] /= n;
    v[2] /= n;
    return true;
}

// Game thread: the driver is name (nullptr: not known). On a change, the eye offsets in use go
// back to the old driver's entry and the new driver's come out (the default when it has none).
std::string EyeKey(const char* name) {
    std::string key;
    for (const char* c = name; c && *c && key.size() < 48; ++c) {
        const unsigned char u = static_cast<unsigned char>(*c);
        key += std::isalnum(u) ? char(std::tolower(u)) : '_';
    }
    return key;
}

void EyeCharacter(const char* name) {
    auto& s = S();
    const std::string key = EyeKey(name);
    std::scoped_lock lock{s.eye_mutex};
    if (key == s.eye_character) {
        return;
    }
    s.eye_offsets[s.eye_character] = {s.eye_up.load(), s.eye_forward.load(), s.eye_left.load()};
    const auto it = s.eye_offsets.find(key);
    const auto v = it != s.eye_offsets.end() ? it->second : s.eye_offsets[""];
    s.eye_up.store(v[0]);
    s.eye_forward.store(v[1]);
    s.eye_left.store(v[2]);
    runtime_vr_logt("seat", "Driver now %s: eye offsets up %.0f forward %.0f left %.0f (%s)",
                    key.empty() ? "unknown" : key.c_str(), v[0], v[1], v[2],
                    it != s.eye_offsets.end() ? "saved for this character" : "the default");
    s.eye_character = key;
    s.menu_dirty.store(true);
}

// The seat camera into V (+0x70; the w column kept). False leaves V as the game made it, with
// *why set.
bool ApplySeat(float* camera, const char** why) {
    auto& s = S();
    float at[3], fwd[3], kart_up[3];
    if (!runtime_vr_seat_kart(at, fwd, kart_up, why)) {
        return false;
    }
    float* V = camera + 0x70 / 4;
    if (!Finite(V, 16)) {
        *why = "the game's camera is not finite";
        return false;
    }
    // The game's own camera (for the log): its look direction and place in the kart's frame.
    {
        const float* t = V + 12;
        float cam[3];
        for (int j = 0; j < 3; ++j) {
            cam[j] = -(t[0] * V[j * 4] + t[1] * V[j * 4 + 1] + t[2] * V[j * 4 + 2]);
        }
        float look[3] = {-V[2], -V[6], 0.0f}, flat[3] = {fwd[0], fwd[1], 0.0f};
        const float rel[3] = {cam[0] - at[0], cam[1] - at[1], cam[2] - at[2]};
        float left[3];
        Cross(kart_up, fwd, left);
        if (Normalize(look) && Normalize(flat)) {
            std::scoped_lock lock{s.seat_stats_mutex};
            s.seat_dot_sum += Dot(look, flat);
            s.seat_cam_sum[0] += Dot(rel, fwd);
            s.seat_cam_sum[1] += Dot(rel, left);
            s.seat_cam_sum[2] += Dot(rel, kart_up);
            ++s.seat_dot_count;
        }
    }
    float right[3], up[3];
    const float world_up[3] = {0.0f, 0.0f, 1.0f};
    Cross(fwd, world_up, right); // level: no sideways lean
    if (!Normalize(right)) {
        *why = "the kart points straight up or down";
        return false;
    }
    Cross(right, fwd, up);
    const float k = s.seat_roll.load(std::memory_order_relaxed) / 100.0f;
    if (k > 0.0f) { // some of the kart's lean: its up, square to the forward direction
        float lean[3];
        const float along = Dot(kart_up, fwd);
        for (int i = 0; i < 3; ++i) {
            lean[i] = kart_up[i] - along * fwd[i];
        }
        if (Normalize(lean)) {
            for (int i = 0; i < 3; ++i) {
                up[i] = up[i] * (1.0f - k) + lean[i] * k;
            }
            Normalize(up);
            Cross(fwd, up, right);
            Normalize(right);
            Cross(right, fwd, up);
        }
    }
    if (s.seat_eye.load(std::memory_order_relaxed)) {
        EyeCharacter(runtime_vr_seat_character());
    }
    float h = s.seat_height.load(std::memory_order_relaxed);
    float f = s.seat_forward.load(std::memory_order_relaxed);
    float l = 0.0f; // along the kart's left
    bool at_head = false;
    const bool seat_eye = s.seat_eye.load(std::memory_order_relaxed);
    if (seat_eye) {
        float head[3], left[3];
        const char* no = nullptr;
        Cross(kart_up, fwd, left);
        if (runtime_vr_seat_head(head, &no)) {
            const float rel[3] = {head[0] - at[0], head[1] - at[1], head[2] - at[2]};
            const float local[3] = {Dot(rel, fwd), Dot(rel, left), Dot(rel, kart_up)};
            if (Dot(rel, rel) > 400.0f * 400.0f) {
                no = "the driver's head is more than 4 m from the kart";
            } else {
                // Follow the head's movement in the kart over eye_smooth seconds (time based, so
                // both eyes of a frame get the same eye).
                const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                const double dt = s.head_us ? double(now - s.head_us) * 1e-6 : 0.0;
                const float tau = s.eye_smooth.load(std::memory_order_relaxed);
                const float a = !s.head_us || dt > 0.5 || tau <= 0.0f
                                    ? 1.0f
                                    : float(1.0 - std::exp(-std::max(dt, 0.0) / tau));
                for (int i = 0; i < 3; ++i) {
                    s.head_local[i] += (local[i] - s.head_local[i]) * a;
                }
                s.head_us = now;
                f = s.head_local[0] + s.eye_forward.load(std::memory_order_relaxed);
                l = s.head_local[1] + s.eye_left.load(std::memory_order_relaxed);
                h = s.head_local[2] + s.eye_up.load(std::memory_order_relaxed);
                at_head = true;
                {
                    std::scoped_lock lock{s.seat_stats_mutex};
                    for (int i = 0; i < 3; ++i) {
                        s.head_sum[i] += local[i];
                    }
                    ++s.head_count;
                }
                if (!s.head_logged) {
                    s.head_logged = true;
                    runtime_vr_logt("seat",
                                    "First driver's head: at %.1f %.1f %.1f, from the kart %.1f "
                                    "ahead %.1f left %.1f up; eye_up=%.0f eye_forward=%.0f",
                                    head[0], head[1], head[2], local[0], local[1], local[2],
                                    s.eye_up.load(), s.eye_forward.load());
                }
            }
        }
        if (!at_head) {
            s.head_us = 0;
            s.head_why.store(no, std::memory_order_relaxed);
        }
    }
    float side[3];
    Cross(kart_up, fwd, side);
    const float eye[3] = {at[0] + kart_up[0] * h + fwd[0] * f + side[0] * l,
                          at[1] + kart_up[1] * h + fwd[1] * f + side[1] * l,
                          at[2] + kart_up[2] * h + fwd[2] * f + side[2] * l};
    const float back[3] = {-fwd[0], -fwd[1], -fwd[2]};
    const float* axes[3] = {right, up, back};
    float out[16];
    std::memcpy(out, V, sizeof out);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i * 4 + j] = axes[j][i]; // column j: camera axis j in the world
        }
    }
    for (int j = 0; j < 3; ++j) {
        out[12 + j] = -Dot(eye, axes[j]);
    }
    if (!Finite(out, 16)) {
        *why = "the seat camera is not finite";
        return false;
    }
    std::memcpy(V, out, sizeof out);
    if (at_head) {
        s.head_frames.fetch_add(1, std::memory_order_relaxed);
    }
    // The hands (step 10a): the headset's LOCAL space sits at this eye point with these axes
    // (ApplyView puts the head into it), so the controllers are placed in the same space.
    runtime_vr_hands_set_seat(runtime_vr_seat_driver_model(), eye, right, up, back,
                              s.world_scale.load(std::memory_order_relaxed));
    s.view_now.store(at_head    ? "seat camera, eyes at the driver's head"
                     : seat_eye ? "seat camera, fixed height (driver's head not found)"
                                : "seat camera, fixed height",
                     std::memory_order_relaxed);
    if (!s.seat_logged) {
        s.seat_logged = true;
        runtime_vr_logt("seat",
                        "First seat camera: kart at %.1f %.1f %.1f, forward %.3f %.3f %.3f, up "
                        "%.3f %.3f %.3f; eye at %.1f %.1f %.1f (%.0f up, %.0f forward, %.0f "
                        "left, %s); near plane %.2f",
                        at[0], at[1], at[2], fwd[0], fwd[1], fwd[2], kart_up[0], kart_up[1],
                        kart_up[2], eye[0], eye[1], eye[2], h, f, l,
                        at_head ? "at the driver's head" : "fixed seat", camera[0x64 / 4]);
    }
    return true;
}

// Game thread, every 10 s in races: the race camera's (CKartCamera) depth of field and distance
// culling fields, named by the game's reflection data (scripts/patches.py reflected_fields): the
// camera base class has _rawFov +0x12c, _depthOfFieldEnabled +0x134 (bool), _focusPlanes +0x140,
// _distanceCullSettings +0x160 (a pointer: _distanceCulling +12 bool, _distanceCullStart +16 and
// _distanceCullFadeRange +36 five floats each, _smallObjectCulling +56, _smallObjectDistance
// +60, _smallObjectSize +64) and _vfxCullRadiusScale +0x190. Read only, to measure what makes
// far terrain less detailed before changing anything.
bool SafeRead(uint64_t address, void* out, size_t size); // below, with the log lines

void LogFar() {
    auto& s = S();
    const int64_t now = NowMs();
    if (now - s.far_logged_ms < 10000) {
        return;
    }
    s.far_logged_ms = now;
    if (runtime_vr_lod_on()) {
        const uint32_t count = runtime_vr_lod_count();
        runtime_vr_logt("far",
                        "Shader detail distance: the game's newest %.1f, set %u times since the "
                        "last line, %s (x%.1f)",
                        runtime_vr_lod_seen(), unsigned(count - s.lod_count_logged),
                        s.lod_off.load() ? "the game's own (numpad 0)" : "scaled",
                        s.lod_off.load() ? 1.0 : double(s.lod_scale.load()));
        s.lod_count_logged = count;
    }
    const uint64_t camera = reinterpret_cast<uint64_t>(runtime_vr_seat_race_camera());
    if (!camera) {
        return;
    }
    uint8_t dof = 0xff;
    float fov = 0.0f, planes[4] = {}, vfx = 0.0f;
    uint64_t cull = 0;
    const bool ok = SafeRead(camera + 0x134, &dof, 1) && SafeRead(camera + 0x12c, &fov, 4) &&
                    SafeRead(camera + 0x140, planes, sizeof planes) &&
                    SafeRead(camera + 0x160, &cull, 8) && SafeRead(camera + 0x190, &vfx, 4);
    if (!ok) {
        runtime_vr_logt("far", "Race camera %#llx: its fields could not be read",
                        (unsigned long long)camera);
        return;
    }
    uint8_t culling = 0xff, small = 0xff;
    float start[5] = {}, fade[5] = {}, small_dist = 0.0f, small_size = 0.0f;
    const bool cull_ok = cull >= 0x10000 && !(cull & 7) && SafeRead(cull + 12, &culling, 1) &&
                         SafeRead(cull + 16, start, sizeof start) &&
                         SafeRead(cull + 36, fade, sizeof fade) && SafeRead(cull + 56, &small, 1) &&
                         SafeRead(cull + 60, &small_dist, 4) && SafeRead(cull + 64, &small_size, 4);
    runtime_vr_logt("far",
                    "Race camera %#llx: raw fov %.3f, depth of field %u, focus planes %.1f %.1f "
                    "%.1f %.1f, vfx cull radius scale %.2f; distance cull settings %#llx: %s "
                    "culling %u, start %.0f %.0f %.0f %.0f %.0f, fade %.0f %.0f %.0f %.0f %.0f, "
                    "small objects %u (distance %.0f, size %.2f)",
                    (unsigned long long)camera, fov, unsigned(dof), planes[0], planes[1],
                    planes[2], planes[3], vfx, (unsigned long long)cull,
                    cull_ok ? "read," : "NOT READ", unsigned(culling), start[0], start[1],
                    start[2], start[3], start[4], fade[0], fade[1], fade[2], fade[3], fade[4],
                    unsigned(small), small_dist, small_size);
}

// Game thread, before a left-eye store: wait (at most PaceWaitMs) for a headset frame timed
// since the last pair started, so the pair is drawn from that frame's views and the game draws
// one pair per headset frame. Never between the eyes of a pair.
void Pace() {
    auto& s = S();
    const auto start = std::chrono::steady_clock::now();
    bool waited = false, timed_out = false;
    {
        std::unique_lock lock{s.pace_mutex};
        if (s.pace_frames == s.pace_used) {
            waited = true;
            timed_out = !s.pace_cv.wait_for(lock, std::chrono::milliseconds(PaceWaitMs),
                                            [&] { return s.pace_frames != s.pace_used; });
        }
        s.pace_used = s.pace_frames;
    }
    s.pace_pairs.fetch_add(1, std::memory_order_relaxed);
    if (waited) {
        const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count());
        s.pace_waited.fetch_add(1, std::memory_order_relaxed);
        s.pace_waited_total.fetch_add(1, std::memory_order_relaxed);
        s.pace_wait_us.fetch_add(us, std::memory_order_relaxed);
        uint64_t max = s.pace_wait_max_us.load(std::memory_order_relaxed);
        while (us > max && !s.pace_wait_max_us.compare_exchange_weak(max, us)) {
        }
        if (timed_out) {
            s.pace_timeouts.fetch_add(1, std::memory_order_relaxed);
            s.pace_timeouts_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The game's main thread, at each main camera store (runtime_vr_stereo.c), while the headset
// session runs: store n is drawn for the left eye when n is even, the right eye when odd, from
// that eye's newest predicted view, which is kept for the frame's layer.
void VR_CAMERA_ABI CameraHook(float* camera, uint32_t store) {
    auto& s = S();
    if (!runtime_vr_in_game()) { // menus: the game's own camera, shown on the flat screen
        s.hook_menu.fetch_add(1, std::memory_order_relaxed);
        s.hud_x.store(1.0f, std::memory_order_relaxed);
        s.hud_y.store(1.0f, std::memory_order_relaxed);
        s.view_now.store("menus: the game's own camera on the flat screen",
                         std::memory_order_relaxed);
        s.pair_last_us = 0;
        runtime_vr_lod_set_scale(1.0f);
        return;
    }
    const int eye = int(store & 1);
    runtime_vr_lod_set_scale(s.lod_off.load(std::memory_order_relaxed) ? 1.0f
                                                                        : s.lod_scale.load(std::memory_order_relaxed));
    if (eye == 0 && s.pace.load(std::memory_order_relaxed)) {
        Pace();
    }
    if (eye == 0) {
        LogFar();
        // The debug menu's game frame time: from one left-eye store to the next (one pair).
        const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        if (s.pair_last_us && now - s.pair_last_us < 1000000) {
            const uint64_t us = uint64_t(now - s.pair_last_us);
            s.pair_us_sum.fetch_add(us, std::memory_order_relaxed);
            s.pair_count.fetch_add(1, std::memory_order_relaxed);
            uint64_t max = s.pair_us_max.load(std::memory_order_relaxed);
            while (us > max && !s.pair_us_max.compare_exchange_weak(max, us)) {
            }
        }
        s.pair_last_us = now;
    }
    XrView view;
    {
        std::scoped_lock lock{s.head_mutex};
        if (!s.head_valid) {
            s.hook_no_views.fetch_add(1, std::memory_order_relaxed);
            s.view_now.store("the headset is not tracking: the game's camera",
                             std::memory_order_relaxed);
            return;
        }
        view = s.head_views[eye];
    }
    // A field of view centred on the eye's own forward direction (the widest side of each half),
    // so that the middle of each eye's picture is straight ahead: the HUD, drawn in picture space,
    // is then in the same direction for both eyes instead of 2 x ~13 degrees apart.
    const float half_x = std::max(-view.fov.angleLeft, view.fov.angleRight);
    const float half_y = std::max(view.fov.angleUp, -view.fov.angleDown);
    view.fov = {-half_x, half_x, half_y, -half_y};
    float before[3] = {camera[0xa0 / 4], camera[0xa4 / 4], camera[0xa8 / 4]};
    bool in_seat = false; // the seat camera made this store's view
    if (s.seat_camera.load(std::memory_order_relaxed)) {
        const char* why = nullptr;
        const bool seat = ApplySeat(camera, &why);
        in_seat = seat;
        if (seat) {
            s.seat_frames.fetch_add(1, std::memory_order_relaxed);
        } else {
            s.seat_game.fetch_add(1, std::memory_order_relaxed);
            s.seat_why.store(why, std::memory_order_relaxed);
            s.view_now.store(why, std::memory_order_relaxed);
            runtime_vr_hands_set_seat(nullptr, nullptr, nullptr, nullptr, nullptr, 0.0f);
        }
        // The driver's own head hidden while the eye sits in it (gives it back otherwise).
        runtime_vr_seat_hide_head(seat && s.seat_eye.load(std::memory_order_relaxed) &&
                                  s.hide_head.load(std::memory_order_relaxed));
    } else {
        runtime_vr_seat_hide_head(0);
        runtime_vr_hands_set_seat(nullptr, nullptr, nullptr, nullptr, nullptr, 0.0f);
        s.view_now.store("the game's race camera (seat camera off)", std::memory_order_relaxed);
    }
    if (!ApplyView(camera, view, s.world_scale.load(std::memory_order_relaxed))) {
        s.hook_no_views.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    {
        const bool seat = in_seat;
        const float near_plane = s.seat_near.load(std::memory_order_relaxed);
        const float far_plane = NearPlane(camera, seat, near_plane);
        if (seat && !s.near_logged) {
            s.near_logged = true;
            runtime_vr_logt("seat",
                            "First seat camera's near plane: %.2f (camera field +0x64 now %.2f, "
                            "the game's 32), far plane %.0f%s",
                            far_plane > 0.0f && near_plane > 0.0f ? near_plane : camera[0x64 / 4],
                            camera[0x64 / 4], far_plane,
                            far_plane > 0.0f ? "" : " (projection not of the expected form: not changed)");
        }
    }
    {
        std::scoped_lock lock{s.pose_mutex};
        auto& rec = s.poses[store % State::PoseCount];
        rec.store = store;
        rec.eye = eye;
        rec.pose = view.pose;
        rec.fov = view.fov;
    }
    s.hooked.fetch_add(1, std::memory_order_relaxed);
    {
        // The HUD (drawn for the whole 16:9 picture) into hud_width degrees ahead, 16:9 kept.
        const float tan_x = std::tan(half_x), tan_y = std::tan(half_y);
        const float want_x = std::tan(s.hud_width.load(std::memory_order_relaxed) * 0.5f / 57.29578f);
        const float want_y = want_x * 9.0f / 16.0f;
        s.hud_x.store(std::clamp(want_x / tan_x, 0.05f, 1.0f), std::memory_order_relaxed);
        s.hud_y.store(std::clamp(want_y / tan_y, 0.05f, 1.0f), std::memory_order_relaxed);
    }
    if (!s.hook_logged) {
        s.hook_logged = true;
        runtime_vr_logt("head",
                        "First head-tracked camera (store %u, %s eye): eye at %.3f %.3f %.3f m, "
                        "fov left %.1f right %.1f up %.1f down %.1f degrees; translation %.1f %.1f "
                        "%.1f -> %.1f %.1f %.1f",
                        unsigned(store), eye ? "right" : "left", view.pose.position.x,
                        view.pose.position.y, view.pose.position.z,
                        view.fov.angleLeft * 57.29578f, view.fov.angleRight * 57.29578f,
                        view.fov.angleUp * 57.29578f, view.fov.angleDown * 57.29578f, before[0],
                        before[1], before[2], camera[0xa0 / 4], camera[0xa4 / 4], camera[0xa8 / 4]);
    }
}

// VR thread, after xrWaitFrame: the eyes' views at the predicted display time, for CameraHook.
void LocateHead(XrTime when) {
    auto& s = S();
    XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = when;
    info.space = s.space;
    XrViewState state{XR_TYPE_VIEW_STATE};
    std::array<XrView, 2> views{};
    for (auto& v : views) {
        v.type = XR_TYPE_VIEW;
    }
    uint32_t count = 0;
    const XrResult r = s.api.LocateViews(s.session, &info, &state, 2, &count, views.data());
    const XrViewStateFlags need =
        XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    const bool ok = XR_SUCCEEDED(r) && count == 2 && (state.viewStateFlags & need) == need;
    std::scoped_lock lock{s.head_mutex};
    if (ok) {
        s.head_views = views;
    }
    s.head_valid = ok; // no view while the headset is not tracking: the game's own camera
}

// The pose a store was drawn with, when it is still in the ring.
bool DrawnPose(uint32_t store, int eye, State::PoseRecord& out) {
    auto& s = S();
    if (store == 0) {
        return false;
    }
    std::scoped_lock lock{s.pose_mutex};
    const auto& rec = s.poses[store % State::PoseCount];
    if (rec.store != store || rec.eye != eye) {
        return false;
    }
    out = rec;
    return true;
}

bool PollEvents() {
    auto& s = S();
    for (;;) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        const XrResult r = s.api.PollEvent(s.instance, &event);
        if (r == XR_EVENT_UNAVAILABLE) {
            break;
        }
        if (XR_FAILED(r)) {
            runtime_vr_logt("xr", "xrPollEvent failed: %s", ResultName(r).c_str());
            break;
        }
        switch (event.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            const auto& e = *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
            s.state = e.state;
            runtime_vr_logt("xr", "Session state: %s", StateName(e.state));
            if (e.state == XR_SESSION_STATE_READY && !s.quit.load()) {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult br;
                {
                    std::scoped_lock lock{queue_mutex};
                    Guard guard("xrBeginSession");
                    br = s.api.BeginSession(s.session, &begin);
                }
                if (XR_SUCCEEDED(br)) {
                    s.running = true;
                    s.frame_errors = 0;
                    if (s.head_tracking.load()) {
                        runtime_vr_stereo_set_hook(CameraHook); // the headset drives the camera
                    }
                    runtime_vr_logt("xr", "Session running: the game shows on a %.1f m screen "
                                          "%.1f m ahead",
                                    s.screen_width.load(), s.screen_distance.load());
                } else {
                    runtime_vr_logt("xr", "xrBeginSession failed: %s", ResultName(br).c_str());
                }
            } else if (e.state == XR_SESSION_STATE_STOPPING) {
                XrResult er;
                {
                    std::scoped_lock lock{queue_mutex};
                    Guard guard("xrEndSession");
                    er = s.api.EndSession(s.session);
                }
                s.running = false;
                runtime_vr_stereo_set_hook(nullptr);
                s.hud_x.store(1.0f);
                s.hud_y.store(1.0f);
                runtime_vr_lod_set_scale(1.0f);
                runtime_vr_logt("xr", "Session ended (%s)", ResultName(er).c_str());
            } else if (e.state == XR_SESSION_STATE_EXITING ||
                       e.state == XR_SESSION_STATE_LOSS_PENDING) {
                s.over = true;
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            runtime_vr_logt("xr", "The OpenXR runtime is going away (instance loss pending)");
            s.over = true;
            break;
        case XR_TYPE_EVENT_DATA_EVENTS_LOST:
            runtime_vr_logt("xr", "OpenXR events lost: %u",
                            unsigned(reinterpret_cast<const XrEventDataEventsLost*>(&event)
                                         ->lostEventCount));
            break;
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
            runtime_vr_logt("xr", "Reference space change pending (recentre)");
            break;
        default:
            runtime_vr_logt("xr", "OpenXR event %d", int(event.type));
            break;
        }
    }
    return !s.over;
}

// Copies each eye's newest mirror into its half of the next swapchain image (left half, right
// half). True when the image holds them.
struct Shown {
    std::array<uint32_t, 2> store{};              // the camera store each eye's frame came from
    std::array<std::array<int32_t, 4>, 2> rect{}; // where it sits in that eye's half
};

bool CopyLatest(Shown& shown) {
    auto& s = S();
    std::array<int, 2> slot;
    uint64_t value;
    {
        std::scoped_lock lock{s.mirror_mutex};
        if (s.latest[0] < 0 && s.latest[1] < 0) {
            return false; // nothing presented yet
        }
        // An eye without a frame yet shows the other's.
        for (int eye = 0; eye < 2; ++eye) {
            const int from = s.latest[eye] >= 0 ? eye : 1 - eye;
            slot[eye] = s.latest[from];
            shown.store[eye] = from == eye ? s.latest_store[from] : 0;
            shown.rect[eye] = s.latest_rect[from];
        }
        value = std::max(s.latest[0] >= 0 ? s.latest_value[0] : 0,
                         s.latest[1] >= 0 ? s.latest_value[1] : 0);
        s.reading = slot;
    }
    const auto free_slot = [&] {
        std::scoped_lock lock{s.mirror_mutex};
        s.reading = {-1, -1};
    };

    uint32_t index = 0;
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrResult r;
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrAcquireSwapchainImage");
        r = s.api.AcquireSwapchainImage(s.swapchain, &acquire, &index);
    }
    if (XR_FAILED(r) || index >= s.images.size()) {
        runtime_vr_logt("xr", "xrAcquireSwapchainImage failed: %s (index %u)", ResultName(r).c_str(),
                        unsigned(index));
        free_slot();
        return false;
    }

    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = ImageWaitNs;
    int tries = 0;
    do {
        Guard guard("xrWaitSwapchainImage");
        r = s.api.WaitSwapchainImage(s.swapchain, &wait);
    } while (r == XR_TIMEOUT_EXPIRED && ++tries < ImageWaitTries && !s.quit.load());
    if (r != XR_SUCCESS) {
        // Acquired but not waited: it can be neither released nor used. Stop VR.
        runtime_vr_logt("xr", "xrWaitSwapchainImage: %s after %d tries; stopping VR",
                        ResultName(r).c_str(), tries + 1);
        s.over = true;
        free_slot();
        return false;
    }

    const vk::Image target{s.images[index].image};
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    bool recorded = s.cmd.reset() == vk::Result::eSuccess &&
                    s.cmd.begin(vk::CommandBufferBeginInfo{
                        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
                    }) == vk::Result::eSuccess;
    if (recorded) {
        const vk::ImageMemoryBarrier to_dst{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        s.cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                              vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, to_dst);
        for (int eye = 0; eye < 2; ++eye) {
            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .srcOffset = {0, 0, 0},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstOffset = {int32_t(s.width) * eye, 0, 0},
                .extent = {s.width, s.height, 1},
            };
            s.cmd.copyImage(s.mirrors[slot[eye]].image, vk::ImageLayout::eTransferSrcOptimal,
                            target, vk::ImageLayout::eTransferDstOptimal, region);
        }
        // OpenXR wants the image back in COLOR_ATTACHMENT_OPTIMAL on release.
        const vk::ImageMemoryBarrier to_color{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead |
                             vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        s.cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                              vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, to_color);
        recorded = s.cmd.end() == vk::Result::eSuccess;
    }

    bool submitted = false;
    if (recorded) {
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::TimelineSemaphoreSubmitInfo timeline_info{
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &value,
        };
        const vk::SubmitInfo submit{
            .pNext = &timeline_info,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &s.timeline,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &s.cmd,
        };
        std::scoped_lock lock{queue_mutex};
        const vk::Result sr = s.queue.submit(submit, s.fence);
        submitted = sr == vk::Result::eSuccess;
        if (!submitted) {
            runtime_vr_logt("xr", "VR copy submit failed: %s; stopping VR",
                            vk::to_string(sr).c_str());
        }
    } else {
        runtime_vr_logt("xr", "VR copy could not be recorded; stopping VR");
    }

    bool copied = false;
    if (submitted) {
        const int64_t start = NowMs();
        vk::Result fr = vk::Result::eTimeout;
        for (int i = 0; i < FenceWaitTries && fr == vk::Result::eTimeout; ++i) {
            fr = s.device.waitForFences(s.fence, VK_TRUE, FenceWaitNs);
        }
        const int64_t took = NowMs() - start;
        if (took > 20) {
            ++s.stats.slow_copies;
        }
        if (fr == vk::Result::eSuccess) {
            copied = s.device.resetFences(s.fence) == vk::Result::eSuccess;
            free_slot();
        } else {
            // The mirror slot and the fence stay in use: no more copies this run.
            runtime_vr_logt("xr", "VR copy did not finish in %lld ms (%s); stopping VR",
                            (long long)took, vk::to_string(fr).c_str());
        }
    } else {
        free_slot();
    }

    // Released in every case: it was waited for, so the runtime takes it back.
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrReleaseSwapchainImage");
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        r = s.api.ReleaseSwapchainImage(s.swapchain, &release);
    }
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "xrReleaseSwapchainImage failed: %s", ResultName(r).c_str());
        copied = false;
    }
    if (!copied) {
        s.over = true;
    }
    return copied;
}

// --- Controllers (VR thread; the pad source runs on the game's threads) ---------------------
// The Quest's Touch controllers as player 1's PS4 controller, laid out like one:
//   A cross, B circle, X square, Y triangle, menu options, triggers L1/R1, grips L2/R2
//   (the player's choice, 2026-11-30),
//   thumbsticks the sticks, left stick click L3; right stick click is the F8 mark, not the game's,
//   and holding it down for SwapHoldMs swaps the eyes (stereo: which frames each eye sees).
// Bound through the core profile /interaction_profiles/oculus/touch_controller (every Quest
// runtime offers it). Any failure leaves the controllers off and VR on.

enum BoolAction { ActA, ActB, ActX, ActY, ActMenu, ActL3, ActR3, BoolCount };
enum FloatAction { ActL2, ActR2, ActL1, ActR1, FloatCount };
enum StickAction { ActLeftStick, ActRightStick, StickCount };

struct Controls {
    bool ready = false;
    XrActionSet set = XR_NULL_HANDLE;
    std::array<XrAction, BoolCount> bools{};
    std::array<XrAction, FloatCount> floats{};
    std::array<XrAction, StickCount> sticks{};
    XrAction aim = XR_NULL_HANDLE;             // the right controller's aim pose (menu laser)
    XrSpace aim_space = XR_NULL_HANDLE;
    // The hands (step 10a): each controller's grip pose, and the thumb and index finger resting
    // on the controller (touch), 0 left, 1 right. Missing (XR_NULL_HANDLE) when the runtime did
    // not take those bindings: then the hands follow what is there.
    std::array<XrAction, 2> grip{}, thumb_touch{}, trigger_touch{};
    std::array<XrSpace, 2> grip_space{};
    bool hands_logged = false;
    bool r3_was = false;
    int64_t r3_since = 0;    // NowMs() when the right stick click went down
    bool r3_swapped = false; // this press already swapped the eyes
    bool logged_live = false;
    // Published for the pad source.
    std::mutex mutex;
    RuntimeVrPad pad{};
    int64_t pad_at = 0; // NowMs() of the last live sample, 0 none
} controls;

constexpr int64_t PadStaleMs = 100; // older than this: nothing merged (VR thread stopped or stuck)
constexpr float StickDeadZone = 0.12f;
constexpr float L1R1Pressed = 0.5f; // the triggers, as buttons
constexpr uint8_t TriggerPressed = 30; // as runtime_pad.c's gamepad threshold
constexpr int64_t SwapHoldMs = 1000;   // right stick click held this long: swap the eyes

int PadSource(RuntimeVrPad* out) {
    std::scoped_lock lock{controls.mutex};
    if (!controls.pad_at || NowMs() - controls.pad_at > PadStaleMs) {
        return 0;
    }
    *out = controls.pad;
    return 1;
}

XrPath Path(const char* text) {
    XrPath path = XR_NULL_PATH;
    S().api.StringToPath(S().instance, text, &path);
    return path;
}

bool CreateControls() {
    auto& s = S();
    auto& c = controls;
    XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::snprintf(set_info.actionSetName, XR_MAX_ACTION_SET_NAME_SIZE, "gameplay");
    std::snprintf(set_info.localizedActionSetName, XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE, "Gameplay");
    if (!Check(s.api.CreateActionSet(s.instance, &set_info, &c.set), "xrCreateActionSet")) {
        return false;
    }
    const auto make = [&](const char* name, XrActionType type, XrAction* out) {
        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        info.actionType = type;
        std::snprintf(info.actionName, XR_MAX_ACTION_NAME_SIZE, "%s", name);
        std::snprintf(info.localizedActionName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE, "%s", name);
        return Check(s.api.CreateAction(c.set, &info, out), "xrCreateAction");
    };
    static const char* bool_names[BoolCount] = {"cross", "circle", "square", "triangle",
                                                "options", "l3", "mark"};
    static const char* float_names[FloatCount] = {"l2", "r2", "l1", "r1"};
    static const char* stick_names[StickCount] = {"left_stick", "right_stick"};
    for (int i = 0; i < BoolCount; ++i) {
        if (!make(bool_names[i], XR_ACTION_TYPE_BOOLEAN_INPUT, &c.bools[i])) return false;
    }
    for (int i = 0; i < FloatCount; ++i) {
        if (!make(float_names[i], XR_ACTION_TYPE_FLOAT_INPUT, &c.floats[i])) return false;
    }
    for (int i = 0; i < StickCount; ++i) {
        if (!make(stick_names[i], XR_ACTION_TYPE_VECTOR2F_INPUT, &c.sticks[i])) return false;
    }
    if (!make("right_aim", XR_ACTION_TYPE_POSE_INPUT, &c.aim)) return false;
    // The hands' actions: failing to make one only leaves that part of the hands out.
    static const char* grip_names[2] = {"left_grip_pose", "right_grip_pose"};
    static const char* thumb_names[2] = {"left_thumb_touch", "right_thumb_touch"};
    static const char* trigger_names[2] = {"left_trigger_touch", "right_trigger_touch"};
    for (int h = 0; h < 2; ++h) {
        if (!make(grip_names[h], XR_ACTION_TYPE_POSE_INPUT, &c.grip[h])) c.grip[h] = XR_NULL_HANDLE;
        if (!make(thumb_names[h], XR_ACTION_TYPE_BOOLEAN_INPUT, &c.thumb_touch[h]))
            c.thumb_touch[h] = XR_NULL_HANDLE;
        if (!make(trigger_names[h], XR_ACTION_TYPE_BOOLEAN_INPUT, &c.trigger_touch[h]))
            c.trigger_touch[h] = XR_NULL_HANDLE;
    }
    const std::array<XrActionSuggestedBinding, 14> bindings{{
        {c.bools[ActA], Path("/user/hand/right/input/a/click")},
        {c.bools[ActB], Path("/user/hand/right/input/b/click")},
        {c.bools[ActX], Path("/user/hand/left/input/x/click")},
        {c.bools[ActY], Path("/user/hand/left/input/y/click")},
        {c.bools[ActMenu], Path("/user/hand/left/input/menu/click")},
        {c.bools[ActL3], Path("/user/hand/left/input/thumbstick/click")},
        {c.bools[ActR3], Path("/user/hand/right/input/thumbstick/click")},
        {c.floats[ActL2], Path("/user/hand/left/input/squeeze/value")},
        {c.floats[ActR2], Path("/user/hand/right/input/squeeze/value")},
        {c.floats[ActL1], Path("/user/hand/left/input/trigger/value")},
        {c.floats[ActR1], Path("/user/hand/right/input/trigger/value")},
        {c.sticks[ActLeftStick], Path("/user/hand/left/input/thumbstick")},
        {c.sticks[ActRightStick], Path("/user/hand/right/input/thumbstick")},
        {c.aim, Path("/user/hand/right/input/aim/pose")},
    }};
    for (const auto& b : bindings) {
        if (b.binding == XR_NULL_PATH) {
            runtime_vr_logt("xr", "Controllers off: a binding path did not convert");
            return false;
        }
    }
    // The hands' bindings go with the others. If the runtime refuses the whole list, it is
    // tried again with only the grip poses, then without anything of the hands, so the hands can
    // never cost the controllers.
    std::vector<XrActionSuggestedBinding> poses, touches;
    {
        static const char* hand_paths[2] = {"/user/hand/left", "/user/hand/right"};
        static const char* thumb_inputs[2][4] = {
            {"/input/x/touch", "/input/y/touch", "/input/thumbstick/touch", "/input/thumbrest/touch"},
            {"/input/a/touch", "/input/b/touch", "/input/thumbstick/touch", "/input/thumbrest/touch"}};
        const auto add = [&](std::vector<XrActionSuggestedBinding>& to, XrAction action,
                             int hand, const char* input) {
            if (action == XR_NULL_HANDLE) return;
            const XrPath path = Path((std::string(hand_paths[hand]) + input).c_str());
            if (path != XR_NULL_PATH) to.push_back({action, path});
        };
        for (int h = 0; h < 2; ++h) {
            add(poses, c.grip[h], h, "/input/grip/pose");
            for (const char* in : thumb_inputs[h]) add(touches, c.thumb_touch[h], h, in);
            add(touches, c.trigger_touch[h], h, "/input/trigger/touch");
        }
    }
    const auto suggest = [&](bool with_poses, bool with_touches) {
        std::vector<XrActionSuggestedBinding> all(bindings.begin(), bindings.end());
        if (with_poses) all.insert(all.end(), poses.begin(), poses.end());
        if (with_touches) all.insert(all.end(), touches.begin(), touches.end());
        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = Path("/interaction_profiles/oculus/touch_controller");
        suggested.countSuggestedBindings = uint32_t(all.size());
        suggested.suggestedBindings = all.data();
        return s.api.SuggestInteractionProfileBindings(s.instance, &suggested);
    };
    XrResult suggested_result = suggest(true, true);
    const char* hands_bound = "grip poses and finger touches";
    if (XR_FAILED(suggested_result)) {
        runtime_vr_logt("hands", "The runtime refused the finger touch bindings (%d): trying "
                        "without them", int(suggested_result));
        suggested_result = suggest(true, false);
        hands_bound = "grip poses only (no finger touches)";
    }
    if (XR_FAILED(suggested_result)) {
        runtime_vr_logt("hands", "The runtime refused the grip pose bindings (%d): no VR hands",
                        int(suggested_result));
        suggested_result = suggest(false, false);
        hands_bound = "nothing (no VR hands)";
    }
    if (!Check(suggested_result, "xrSuggestInteractionProfileBindings")) {
        return false;
    }
    runtime_vr_logt("hands", "Controller bindings for the hands: %s", hands_bound);
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &c.set;
    if (!Check(s.api.AttachSessionActionSets(s.session, &attach), "xrAttachSessionActionSets")) {
        return false;
    }
    XrActionSpaceCreateInfo aim_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    aim_info.action = c.aim;
    aim_info.poseInActionSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    if (XR_FAILED(s.api.CreateActionSpace(s.session, &aim_info, &c.aim_space))) {
        c.aim_space = XR_NULL_HANDLE; // only the debug menu's laser is missing
        runtime_vr_logt("xr", "xrCreateActionSpace (right aim) failed: no debug menu laser");
    }
    for (int h = 0; h < 2; ++h) {
        if (c.grip[h] == XR_NULL_HANDLE) continue;
        XrActionSpaceCreateInfo grip_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        grip_info.action = c.grip[h];
        grip_info.poseInActionSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        if (XR_FAILED(s.api.CreateActionSpace(s.session, &grip_info, &c.grip_space[h]))) {
            c.grip_space[h] = XR_NULL_HANDLE;
            runtime_vr_logt("hands", "xrCreateActionSpace (%s grip) failed: that hand stays the "
                            "game's", h ? "right" : "left");
        }
    }
    c.ready = true;
    runtime_pad_set_vr_source(PadSource);
    runtime_vr_logt("xr", "Controllers: A cross, B circle, X square, Y triangle, menu options, "
                          "triggers L1/R1, grips L2/R2, sticks, left stick click L3, right stick "
                          "click = mark, left trigger + B = debug menu");
    return true;
}

// The hands (step 10a), once per headset frame from ReadControls: each controller's grip pose
// in LOCAL space (the space the head views are in) and how far its fingers are curled.
void ReadHands(XrTime when, const float values[FloatCount], const RuntimeVrPad& pad,
               const XrVector2f stick[StickCount]) {
    auto& s = S();
    auto& c = controls;
    const auto touched = [&](XrAction action) {
        if (action == XR_NULL_HANDLE) return false;
        XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = action;
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(s.api.GetActionStateBoolean(s.session, &get, &st)) && st.isActive &&
               st.currentState;
    };
    RuntimeVrHand hands[2]{};
    for (int h = 0; h < 2; ++h) {
        RuntimeVrHand& out = hands[h];
        if (c.grip_space[h] != XR_NULL_HANDLE) {
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            const XrSpaceLocationFlags need =
                XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            if (XR_SUCCEEDED(s.api.LocateSpace(c.grip_space[h], s.space, when, &loc)) &&
                (loc.locationFlags & need) == need) {
                const Mat3 r = FromQuat(loc.pose.orientation);
                out.valid = 1;
                out.pos[0] = loc.pose.position.x;
                out.pos[1] = loc.pose.position.y;
                out.pos[2] = loc.pose.position.z;
                for (int i = 0; i < 3; ++i) {
                    for (int j = 0; j < 3; ++j) {
                        out.rot[i * 3 + j] = r.m[i][j];
                    }
                }
                if (!Finite(out.pos, 3) || !Finite(out.rot, 9)) {
                    out.valid = 0;
                }
            }
        }
        // Index finger: the trigger; resting on it (touch) bends it a little.
        const float trigger = h ? values[ActR1] : values[ActL1];
        out.index = std::max(trigger, touched(c.trigger_touch[h]) ? 0.25f : 0.0f);
        // The other fingers: the grip.
        out.fingers = h ? values[ActR2] : values[ActL2];
        // Thumb: pressing or touching A/B (X/Y), the stick or the thumb rest, or the stick moved.
        const uint32_t face = h ? (VR_PAD_CROSS | VR_PAD_CIRCLE) : (VR_PAD_SQUARE | VR_PAD_TRIANGLE);
        const XrVector2f& st = stick[h ? ActRightStick : ActLeftStick];
        const bool thumb = (pad.buttons & face) || touched(c.thumb_touch[h]) || st.x != 0.0f ||
                           st.y != 0.0f || (h == 0 && (pad.buttons & VR_PAD_L3));
        out.thumb = thumb ? 1.0f : 0.0f;
    }
    runtime_vr_hands_set_input(hands);
    RuntimeVrHandsSettings hs{};
    hs.arms = s.hands_arms.load(std::memory_order_relaxed);
    hs.fingers = s.hands_fingers.load(std::memory_order_relaxed);
    hs.pitch = s.hand_pitch.load(std::memory_order_relaxed);
    hs.forward = s.hand_forward.load(std::memory_order_relaxed);
    hs.up = s.hand_up.load(std::memory_order_relaxed);
    runtime_vr_hands_set_settings(&hs);
    if (!c.hands_logged && (hands[0].valid || hands[1].valid)) {
        c.hands_logged = true;
        runtime_vr_logt("hands", "Controllers' grip poses tracked (left %s, right %s): first left "
                        "at %.2f %.2f %.2f m, right at %.2f %.2f %.2f m",
                        hands[0].valid ? "yes" : "no", hands[1].valid ? "yes" : "no",
                        hands[0].pos[0], hands[0].pos[1], hands[0].pos[2], hands[1].pos[0],
                        hands[1].pos[1], hands[1].pos[2]);
    }
}

uint8_t StickByte(float v) {
    return uint8_t(std::clamp(128.0f + v * 127.0f, 0.0f, 255.0f) + 0.5f);
}

#include "bbport_vr_menu.inc"

// Once per headset frame, after xrWaitFrame. Not focused (headset menu open, headset off): the
// runtime reports the actions inactive, and nothing is merged. The debug menu takes the
// controllers while it is open (MenuInput).
void ReadControls(XrTime when) {
    auto& s = S();
    auto& c = controls;
    if (!c.ready) {
        return;
    }
    const XrActiveActionSet active{c.set, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    const XrResult r = s.api.SyncActions(s.session, &sync);
    if (XR_FAILED(r) || r == XR_SESSION_NOT_FOCUSED) {
        std::scoped_lock lock{c.mutex};
        c.pad_at = 0;
        c.r3_was = false;
        c.r3_swapped = true; // a press that started unfocused does not swap
        return;
    }
    RuntimeVrPad pad{};
    bool any_active = false;
    bool r3 = false;
    // Right stick click is the mark's, not the game's R3. Left trigger + B opens the debug menu.
    static const uint32_t bool_bits[BoolCount] = {VR_PAD_CROSS, VR_PAD_CIRCLE, VR_PAD_SQUARE,
                                                  VR_PAD_TRIANGLE, VR_PAD_OPTIONS, VR_PAD_L3, 0};
    bool b = false;
    for (int i = 0; i < BoolCount; ++i) {
        XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = c.bools[i];
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
        if (XR_SUCCEEDED(s.api.GetActionStateBoolean(s.session, &get, &st)) && st.isActive) {
            any_active = true;
            if (st.currentState) {
                if (i == ActB) {
                    b = true;
                    pad.buttons |= bool_bits[i];
                } else if (i == ActR3) {
                    r3 = true;
                } else {
                    pad.buttons |= bool_bits[i];
                }
            }
        }
    }
    float values[FloatCount] = {};
    for (int i = 0; i < FloatCount; ++i) {
        XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = c.floats[i];
        XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
        if (XR_SUCCEEDED(s.api.GetActionStateFloat(s.session, &get, &st)) && st.isActive) {
            any_active = true;
            values[i] = std::clamp(st.currentState, 0.0f, 1.0f);
        }
    }
    pad.l2 = uint8_t(values[ActL2] * 255.0f + 0.5f);
    pad.r2 = uint8_t(values[ActR2] * 255.0f + 0.5f);
    if (pad.l2 > TriggerPressed) pad.buttons |= VR_PAD_L2;
    if (pad.r2 > TriggerPressed) pad.buttons |= VR_PAD_R2;
    if (values[ActL1] >= L1R1Pressed) pad.buttons |= VR_PAD_L1;
    if (values[ActR1] >= L1R1Pressed) pad.buttons |= VR_PAD_R1;
    XrVector2f stick[StickCount] = {};
    for (int i = 0; i < StickCount; ++i) {
        XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = c.sticks[i];
        XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
        if (XR_SUCCEEDED(s.api.GetActionStateVector2f(s.session, &get, &st)) && st.isActive) {
            any_active = true;
            stick[i] = st.currentState;
            if (std::sqrt(stick[i].x * stick[i].x + stick[i].y * stick[i].y) < StickDeadZone) {
                stick[i] = {0.0f, 0.0f};
            }
        }
    }
    // OpenXR: +y is up; a PS4 stick: 0 is up.
    pad.left_x = StickByte(stick[ActLeftStick].x);
    pad.left_y = StickByte(-stick[ActLeftStick].y);
    pad.right_x = StickByte(stick[ActRightStick].x);
    pad.right_y = StickByte(-stick[ActRightStick].y);

    if (r3 && !c.r3_was) {
        runtime_vr_mark("right stick click");
        c.r3_since = NowMs();
        c.r3_swapped = false;
    }
    if (r3 && !c.r3_swapped && NowMs() - c.r3_since >= SwapHoldMs) {
        c.r3_swapped = true;
        const bool swapped = !s.swap_eyes.load();
        s.swap_eyes.store(swapped);
        s.ini_changed_ms.store(NowMs()); // saved like a debug menu change
        MenuChanged();
        runtime_vr_logt("stereo", "Eyes swapped by holding the right stick click: swap_eyes=%d",
                        int(swapped));
    }
    c.r3_was = r3;
    ReadHands(when, values, pad, stick);
    if (any_active && !c.logged_live) {
        c.logged_live = true;
        runtime_vr_logt("xr", "Controllers live");
    }
    const bool held = pad.buttons != 0 || pad.left_x != 128 || pad.left_y != 128 ||
                      pad.right_x != 128 || pad.right_y != 128;
    const bool menu_owns =
        MenuInput(b, std::max(values[ActL1], values[ActL2]), values[ActR1], stick[ActRightStick].x,
                  held, when);
    std::scoped_lock lock{c.mutex};
    c.pad = pad;
    c.pad_at = any_active && !menu_owns ? NowMs() : 0;
}

void Frame() {
    auto& s = S();
    XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frame{XR_TYPE_FRAME_STATE};
    runtime_vr_activity(VR_ACT_XR_WAIT);
    const int64_t wait_start = NowMs();
    XrResult r;
    {
        Guard guard("xrWaitFrame");
        r = s.api.WaitFrame(s.session, &wait_info, &frame);
    }
    const int64_t waited = NowMs() - wait_start;
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "xrWaitFrame failed: %s", ResultName(r).c_str());
        if (++s.frame_errors >= MaxFrameErrors) {
            runtime_vr_logt("xr", "%d frame errors in a row; stopping VR", s.frame_errors);
            s.over = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return;
    }
    s.stats.wait_max_ms = std::max(s.stats.wait_max_ms, waited);
    s.stats.wait_total_ms += waited;
    LocateHead(frame.predictedDisplayTime);
    {
        std::scoped_lock lock{s.pace_mutex};
        ++s.pace_frames;
    }
    s.pace_cv.notify_all();
    runtime_vr_activity(VR_ACT_INPUT);
    ReadControls(frame.predictedDisplayTime);

    XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrBeginFrame");
        r = s.api.BeginFrame(s.session, &begin_info);
    }
    if (XR_FAILED(r)) {
        // No xrEndFrame without a begun frame.
        runtime_vr_logt("xr", "xrBeginFrame failed: %s", ResultName(r).c_str());
        if (++s.frame_errors >= MaxFrameErrors) {
            runtime_vr_logt("xr", "%d frame errors in a row; stopping VR", s.frame_errors);
            s.over = true;
        }
        return;
    }

    bool show = false;
    Shown shown;
    if (frame.shouldRender && !s.quit.load()) {
        show = CopyLatest(shown);
    } else if (!frame.shouldRender) {
        ++s.stats.not_render;
    }

    // Head tracking: each eye's frame as a true view, with the pose and field of view it was
    // drawn with (the runtime corrects for the head having moved since). When either eye's frame
    // has no such pose (menus before the session ran, the headset not tracking, a frame shown to
    // both eyes), the flat screen as before.
    std::array<XrCompositionLayerProjectionView, 2> views{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    bool true_views = show;
    for (int eye = 0; eye < 2 && true_views; ++eye) {
        State::PoseRecord rec;
        if (shown.store[eye] == 0) {
            ++s.quad_reasons[shown.store[1 - eye] == 0 ? 2 : 1];
            true_views = false;
        } else if (!DrawnPose(shown.store[eye], eye, rec)) {
            ++s.quad_reasons[0];
            true_views = false;
        } else {
            auto& v = views[eye];
            v.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            v.next = nullptr;
            v.pose = rec.pose;
            v.fov = rec.fov;
            v.subImage.swapchain = s.swapchain;
            v.subImage.imageRect.offset = {int32_t(s.width) * eye + shown.rect[eye][0],
                                           shown.rect[eye][1]};
            v.subImage.imageRect.extent = {shown.rect[eye][2], shown.rect[eye][3]};
            v.subImage.imageArrayIndex = 0;
        }
    }
    if (true_views) {
        projection.layerFlags = 0;
        projection.space = s.space;
        projection.viewCount = 2;
        projection.views = views.data();
        ++s.layers_projection;
    } else if (show) {
        ++s.layers_quad;
    }

    // The same screen for each eye, each showing its own half of the swapchain image.
    std::array<XrCompositionLayerQuad, 2> quads{};
    for (int eye = 0; eye < 2; ++eye) {
        auto& quad = quads[eye];
        quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
        quad.next = nullptr;
        quad.layerFlags = 0;
        quad.space = s.space;
        quad.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        quad.subImage.swapchain = s.swapchain;
        // The part of the eye's half that holds the frame (the whole half if none is known yet),
        // shown at its own shape; the square frame (eye_square) is the game's 16:9 screen
        // stretched into a square, so it is shown at 16:9 again.
        const auto& rect = shown.rect[eye];
        float aspect = float(s.height) / float(s.width);
        if (rect[2] > 0 && rect[3] > 0) {
            quad.subImage.imageRect.offset = {int32_t(s.width) * eye + rect[0], rect[1]};
            quad.subImage.imageRect.extent = {rect[2], rect[3]};
            aspect = SquareFrame(uint32_t(rect[2]), uint32_t(rect[3]))
                         ? 9.0f / 16.0f
                         : float(rect[3]) / float(rect[2]);
        } else {
            quad.subImage.imageRect.offset = {int32_t(s.width) * eye, 0};
            quad.subImage.imageRect.extent = {int32_t(s.width), int32_t(s.height)};
        }
        quad.subImage.imageArrayIndex = 0;
        quad.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        const float screen_width = s.screen_width.load(std::memory_order_relaxed);
        quad.pose.position = {0.0f, 0.0f, -s.screen_distance.load(std::memory_order_relaxed)};
        quad.size = {screen_width, screen_width * aspect};
    }
    // The game's picture (a projection layer, or the flat screen's two quads), then the debug
    // menu on top while it is open.
    std::array<const XrCompositionLayerBaseHeader*, 5> layers{};
    uint32_t layer_count = 0;
    if (show && true_views) {
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    } else if (show) {
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[0]);
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[1]);
    }
    std::array<XrCompositionLayerQuad, 3> menu_quads{};
    const int menu_count = frame.shouldRender && !s.quit.load() ? MenuLayers(menu_quads) : 0;
    for (int i = 0; i < menu_count; ++i) {
        layers[layer_count++] =
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menu_quads[size_t(i)]);
    }

    XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
    end_info.displayTime = frame.predictedDisplayTime;
    end_info.environmentBlendMode = s.blend;
    end_info.layerCount = layer_count;
    end_info.layers = layer_count ? layers.data() : nullptr;
    runtime_vr_activity(VR_ACT_XR_END);
    const int64_t end_start = NowMs();
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrEndFrame");
        r = s.api.EndFrame(s.session, &end_info);
    }
    s.stats.end_max_ms = std::max(s.stats.end_max_ms, NowMs() - end_start);
    if (XR_FAILED(r)) {
        runtime_vr_logt("xr", "xrEndFrame failed: %s", ResultName(r).c_str());
        if (++s.frame_errors >= MaxFrameErrors) {
            runtime_vr_logt("xr", "%d frame errors in a row; stopping VR", s.frame_errors);
            s.over = true;
        }
        return;
    }
    s.frame_errors = 0;
    MenuNoteFrame(waited);
    ++s.stats.frames;
    if (show) {
        ++s.stats.shown;
    }
}

// Reads guest memory that may have been freed since (the camera of a closed level): false
// instead of a crash.
bool SafeRead(uint64_t address, void* out, size_t size) {
#ifdef _WIN32
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size,
                             &got) &&
           got == size;
#else
    (void)address;
    (void)out;
    (void)size;
    return false;
#endif
}

// Every 10 s with the other stats: how the frames were tagged, and where the camera is.
void LogStereo() {
    auto& s = S();
    if (!runtime_vr_stereo_on()) {
        return;
    }
    State::TagStats st;
    uint64_t tsc_then;
    int64_t ns_then;
    {
        std::scoped_lock lock{s.tag_mutex};
        st = s.tag_stats;
        s.tag_stats = {};
        tsc_then = s.tsc_mark;
        ns_then = s.tsc_mark_ns;
        s.tsc_mark = __rdtsc();
        s.tsc_mark_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            Clock::now().time_since_epoch())
                            .count();
    }
    double ticks_per_us = 0.0;
    if (tsc_then && s.tsc_mark > tsc_then && s.tsc_mark_ns > ns_then) {
        ticks_per_us = double(s.tsc_mark - tsc_then) * 1000.0 / double(s.tsc_mark_ns - ns_then);
    }
    const auto us = [&](uint64_t ticks) { return ticks_per_us > 0 ? double(ticks) / ticks_per_us : -1.0; };
    runtime_vr_logt(
        "stereo",
        "Flips %llu: camera stores since the previous flip 0:%llu 1:%llu 2+:%llu; newest store "
        "before the flip min %.0f us avg %.0f us max %.0f us; flips queued with their eye %llu, "
        "out of order %llu, not noted %llu; given the older of two new stores %llu, caught up %llu; "
        "mirrored left %llu right %llu both %llu; swap_eyes=%d",
        (unsigned long long)st.flips, (unsigned long long)st.stores_0,
        (unsigned long long)st.stores_1, (unsigned long long)st.stores_more,
        st.gap_count ? us(st.gap_min) : -1.0,
        st.gap_count ? us(st.gap_sum / st.gap_count) : -1.0, st.gap_count ? us(st.gap_max) : -1.0,
        (unsigned long long)st.matched, (unsigned long long)st.unmatched,
        (unsigned long long)st.unnoted, (unsigned long long)st.fifo_older,
        (unsigned long long)st.resyncs, (unsigned long long)s.mirrored_eye[0].exchange(0),
        (unsigned long long)s.mirrored_eye[1].exchange(0),
        (unsigned long long)s.mirrored_eye[2].exchange(0), int(s.swap_eyes.load()));
    // The camera's view matrix (+0x70, world to camera, row vectors): its columns are the
    // camera's right, up and back axes in the world; the camera sits at -(t . row j) with t the
    // translation row (+0xa0, which includes this frame's eye offset).
    float m[16];
    const uint64_t camera = runtime_vr_stereo_camera();
    if (camera && SafeRead(camera + 0x70, m, sizeof m)) {
        const float* t = m + 12;
        float at[3];
        for (int j = 0; j < 3; ++j) {
            at[j] = -(t[0] * m[j * 4] + t[1] * m[j * 4 + 1] + t[2] * m[j * 4 + 2]);
        }
        runtime_vr_logt("stereo",
                        "Main camera %#llx at %.1f %.1f %.1f (world, z up): right %.3f %.3f %.3f, "
                        "up %.3f %.3f %.3f, looking %.3f %.3f %.3f",
                        (unsigned long long)camera, at[0], at[1], at[2], m[0], m[4], m[8], m[1],
                        m[5], m[9], -m[2], -m[6], -m[10]);
    }
    runtime_vr_logt("head",
                    "Camera stores drawn from the headset %llu, left to the game (no head pose) "
                    "%llu, (menus, flat screen) %llu; headset frames shown as true views %llu, as the flat screen %llu (no "
                    "head pose for its frame %llu, eyes from the same frame %llu, untagged %llu)",
                    (unsigned long long)s.hooked.exchange(0),
                    (unsigned long long)s.hook_no_views.exchange(0),
                    (unsigned long long)s.hook_menu.exchange(0),
                    (unsigned long long)s.layers_projection, (unsigned long long)s.layers_quad,
                    (unsigned long long)s.quad_reasons[0], (unsigned long long)s.quad_reasons[1],
                    (unsigned long long)s.quad_reasons[2]);
    if (s.pace.load()) {
        const uint64_t pairs = s.pace_pairs.exchange(0), waited = s.pace_waited.exchange(0);
        const uint64_t us = s.pace_wait_us.exchange(0);
        runtime_vr_logt("pace",
                        "Pairs started %llu, waited for the headset %llu (avg %.2f ms, max %.2f "
                        "ms), gave up after %d ms %llu",
                        (unsigned long long)pairs, (unsigned long long)waited,
                        waited ? double(us) / double(waited) / 1000.0 : 0.0,
                        double(s.pace_wait_max_us.exchange(0)) / 1000.0, PaceWaitMs,
                        (unsigned long long)s.pace_timeouts.exchange(0));
    }
    {
        std::scoped_lock lock{s.gui_mutex};
        std::string list;
        for (auto& [program, g] : s.gui_programs) {
            if (g.draws) {
                char item[64];
                std::snprintf(item, sizeof item, " %#llx:%llu", (unsigned long long)program,
                              (unsigned long long)g.draws);
                list += item;
                g.draws = 0;
            }
        }
        if (!list.empty()) {
            runtime_vr_logt("hud", "Draws on the HUD's target by vertex program:%s", list.c_str());
        }
    }
    s.layers_projection = s.layers_quad = 0;
    s.quad_reasons[0] = s.quad_reasons[1] = s.quad_reasons[2] = 0;
}

// Every 10 s: how much of the race was drawn from the seat, and what the kart and the game's camera
// looked like against each other (proof that the seat looks the way the kart drives).
void LogSeat() {
    auto& s = S();
    if (!s.seat_camera.load()) {
        return;
    }
    const uint64_t seat = s.seat_frames.exchange(0), game = s.seat_game.exchange(0);
    const char* why = s.seat_why.exchange(nullptr);
    double dot = 0.0, cam[3] = {}, head[3] = {};
    uint64_t n = 0, heads = 0;
    const uint64_t head_frames = s.head_frames.exchange(0);
    const char* head_why = s.head_why.exchange(nullptr);
    {
        std::scoped_lock lock{s.seat_stats_mutex};
        heads = s.head_count;
        for (int i = 0; i < 3; ++i) {
            head[i] = heads ? s.head_sum[i] / double(heads) : 0.0;
            s.head_sum[i] = 0.0;
        }
        s.head_count = 0;
        n = s.seat_dot_count;
        if (n) {
            dot = s.seat_dot_sum / double(n);
            for (int i = 0; i < 3; ++i) {
                cam[i] = s.seat_cam_sum[i] / double(n);
            }
        }
        s.seat_dot_sum = 0.0;
        s.seat_cam_sum[0] = s.seat_cam_sum[1] = s.seat_cam_sum[2] = 0.0;
        s.seat_dot_count = 0;
    }
    if (!seat && !game) {
        return;
    }
    runtime_vr_logt("seat",
                    "Camera stores from the seat %llu, the game's camera %llu (last reason: %s); "
                    "kart forward against the game camera's look (cosine, avg) %.3f; game camera "
                    "from the kart avg %.0f ahead %.0f left %.0f up; seat_height=%.0f "
                    "seat_forward=%.0f",
                    (unsigned long long)seat, (unsigned long long)game, why ? why : "none",
                    n ? dot : 0.0, cam[0], cam[1], cam[2], s.seat_height.load(),
                    s.seat_forward.load());
    if (s.seat_eye.load() && seat) {
        runtime_vr_logt("seat",
                        "Eye at the driver's head in %llu of the seat's stores (last reason not: "
                        "%s); head from the kart avg %.1f ahead %.1f left %.1f up; eye_up=%.0f "
                        "eye_forward=%.0f",
                        (unsigned long long)head_frames, head_why ? head_why : "none", head[0],
                        head[1], head[2], s.eye_up.load(), s.eye_forward.load());
    }
}

// VR thread, each loop: numpad 8 / 2 move the seat up / down, numpad + / - forward / back, 2 game
// units a press; saved a second after the last press.
// VR thread: numpad 0 switches the race's shader detail distance between lod_distance_scale and
// the game's own, to compare in the headset.
#ifdef _WIN32
// Keys count only while the game's own window is in front, so typing in another program never
// changes VR settings.
bool GameInFront() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
#endif

void LodKey() {
#ifdef _WIN32
    auto& s = S();
    static bool was = false;
    const bool down = GameInFront() && (GetAsyncKeyState(VK_NUMPAD0) & 0x8000) != 0;
    if (down && !was) {
        const bool off = !s.lod_off.load();
        s.lod_off.store(off);
        runtime_vr_logt("far", "Shader detail distance: %s (numpad 0)",
                        off ? "the game's own" : "scaled by lod_distance_scale");
    }
    was = down;
#endif
}

void SeatKeys() {
    auto& s = S();
#ifdef _WIN32
    static bool was[4] = {};
    static const int keys[4] = {VK_NUMPAD8, VK_NUMPAD2, VK_ADD, VK_SUBTRACT};
    const bool front = GameInFront();
    for (int i = 0; i < 4; ++i) {
        const bool down = front && (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        if (down && !was[i] && s.seat_camera.load()) {
            const float step = (i == 0 || i == 2) ? 2.0f : -2.0f;
            const bool eye = s.seat_eye.load();
            auto& value = i < 2 ? (eye ? s.eye_up : s.seat_height)
                                : (eye ? s.eye_forward : s.seat_forward);
            const float limit = eye ? 200.0f : 500.0f;
            const float now = std::clamp(value.load() + step, -limit, limit);
            value.store(now);
            s.ini_changed_ms.store(NowMs());
            MenuChanged();
            runtime_vr_logt("seat", "%s %.0f (numpad %s)",
                            i < 2 ? (eye ? "Eye up" : "Seat height")
                                  : (eye ? "Eye forward" : "Seat forward"),
                            now, i == 0 ? "8" : i == 1 ? "2" : i == 2 ? "+" : "-");
        }
        was[i] = down;
    }
#endif
    // Numpad, debug menu and eye swap changes: saved a second after the last one.
    const int64_t changed = s.ini_changed_ms.load();
    if (changed && NowMs() - changed >= 1000) {
        s.ini_changed_ms.store(0);
        SaveIni();
    }
}

void LogStats(int64_t seconds) {
    auto& s = S();
    const auto& st = s.stats;
    runtime_vr_logt("xr",
                    "Last %llds: %llu headset frames, %llu with the screen, %llu not shown by the "
                    "runtime; xrWaitFrame avg %.1f ms max %lld ms; xrEndFrame max %lld ms; %llu "
                    "slow copies; %llu game frames mirrored",
                    (long long)seconds, (unsigned long long)st.frames,
                    (unsigned long long)st.shown, (unsigned long long)st.not_render,
                    st.frames ? double(st.wait_total_ms) / double(st.frames) : 0.0,
                    (long long)st.wait_max_ms, (long long)st.end_max_ms,
                    (unsigned long long)st.slow_copies,
                    (unsigned long long)s.mirrored.exchange(0));
    s.stats = {};
    LogStereo();
    LogSeat();
}

void Run() {
    auto& s = S();
    runtime_vr_logt("xr", "VR thread up");
    int64_t stats_since = NowMs();
    int64_t quit_since = 0;
    bool exit_requested = false;
    while (true) {
        if (!PollEvents()) {
            if (!s.quit.load()) {
                runtime_vr_logt("xr", "The headset session ended (state %s); VR is off until "
                                      "the next launch",
                                StateName(s.state));
            }
            break;
        }
        if (s.quit.load()) {
            if (!exit_requested) {
                exit_requested = true;
                quit_since = NowMs();
                if (s.running) {
                    std::scoped_lock lock{queue_mutex};
                    Guard guard("xrRequestExitSession");
                    const XrResult r = s.api.RequestExitSession(s.session);
                    runtime_vr_logt("xr", "Game closing: asked the runtime to stop (%s)",
                                    ResultName(r).c_str());
                }
            }
            if (!s.running) {
                break;
            }
            if (NowMs() - quit_since > ExitStopMs) {
                runtime_vr_logt("xr", "The session did not stop within %lld ms; closing it",
                                (long long)ExitStopMs);
                break;
            }
        }
        if (!s.running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        } else {
            Frame();
        }
        if (s.over) {
            runtime_vr_logt("xr", "VR stopped (see above); the game goes on without it");
            break;
        }
        SeatKeys();
        LodKey();
        const int64_t now = NowMs();
        if (now - stats_since >= 10000) {
            LogStats((now - stats_since) / 1000);
            stats_since = now;
        }
    }
    if (s.ini_changed_ms.exchange(0)) {
        SaveIni(); // a change made in the last second
    }
    s.stopped.store(true);
    runtime_vr_stereo_set_hook(nullptr); // the game's own camera again
    s.hud_x.store(1.0f);
    s.hud_y.store(1.0f);
    runtime_vr_lod_set_scale(1.0f);
    runtime_pad_set_vr_source(nullptr);
    {
        std::scoped_lock lock{controls.mutex};
        controls.pad_at = 0;
    }
    DestroyXr();
    runtime_vr_logt("xr", "OpenXR closed");
    {
        std::scoped_lock lock{s.done_mutex};
        s.done = true;
    }
    s.done_cv.notify_all();
}

// --- Device setup (renderer init thread) -------------------------------------------------------

bool CreateMirrors(vk::PhysicalDevice physical) {
    auto& s = S();
    // The game's frame is the window swapchain's UNORM format holding sRGB-encoded values
    // (Swapchain::SetSurfaceProperties takes only R8G8B8A8/B8G8R8A8_UNORM). A blit into an sRGB
    // image would encode them a second time (cloud.4: washed out in the headset). So the mirror
    // is UNORM in the headset swapchain's channel order: the blit only reorders channels, and
    // the copy into the sRGB swapchain image (same size class) moves the bytes unchanged.
    s.mirror_format = s.format == vk::Format::eB8G8R8A8Srgb ? vk::Format::eB8G8R8A8Unorm
                                                           : vk::Format::eR8G8B8A8Unorm;
    const auto features = physical.getFormatProperties(s.mirror_format).optimalTilingFeatures;
    const auto needed = vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eTransferSrc |
                        vk::FormatFeatureFlagBits::eTransferDst;
    if ((features & needed) != needed) {
        runtime_vr_logt("xr", "VR off: %s cannot be blitted into on this GPU", FormatName(s.mirror_format));
        return false;
    }
    const auto memory = physical.getMemoryProperties();
    for (auto& mirror : s.mirrors) {
        const vk::ImageCreateInfo info{
            .imageType = vk::ImageType::e2D,
            .format = s.mirror_format,
            .extent = {s.width, s.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        auto [ir, image] = s.device.createImage(info);
        if (ir != vk::Result::eSuccess) {
            runtime_vr_logt("xr", "VR off: mirror image: %s", vk::to_string(ir).c_str());
            return false;
        }
        mirror.image = image;
        const auto req = s.device.getImageMemoryRequirements(image);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) &&
                (memory.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                type = i;
                break;
            }
        }
        if (type == UINT32_MAX) {
            runtime_vr_logt("xr", "VR off: no device memory for the mirror images");
            return false;
        }
        auto [mr, mem] = s.device.allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = req.size,
            .memoryTypeIndex = type,
        });
        if (mr != vk::Result::eSuccess) {
            runtime_vr_logt("xr", "VR off: mirror memory: %s", vk::to_string(mr).c_str());
            return false;
        }
        mirror.memory = mem;
        if (s.device.bindImageMemory(image, mem, 0) != vk::Result::eSuccess) {
            runtime_vr_logt("xr", "VR off: binding the mirror memory failed");
            return false;
        }
    }

    const vk::SemaphoreTypeCreateInfo timeline_type{
        .semaphoreType = vk::SemaphoreType::eTimeline,
        .initialValue = 0,
    };
    auto [sr, semaphore] = s.device.createSemaphore(vk::SemaphoreCreateInfo{.pNext = &timeline_type});
    if (sr != vk::Result::eSuccess) {
        runtime_vr_logt("xr", "VR off: timeline semaphore: %s", vk::to_string(sr).c_str());
        return false;
    }
    s.timeline = semaphore;
    runtime_vr_logt("xr", "Mirror images: %s (the frame's bytes, copied unchanged into %s)",
                    FormatName(s.mirror_format), FormatName(s.format));
    return true;
}

bool CreateCommands(uint32_t family) {
    auto& s = S();
    auto [pr, pool] = s.device.createCommandPool(vk::CommandPoolCreateInfo{
        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
        .queueFamilyIndex = family,
    });
    if (pr != vk::Result::eSuccess) {
        runtime_vr_logt("xr", "VR off: command pool: %s", vk::to_string(pr).c_str());
        return false;
    }
    s.pool = pool;
    auto [cr, cmds] = s.device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = 1,
    });
    if (cr != vk::Result::eSuccess || cmds.empty()) {
        runtime_vr_logt("xr", "VR off: command buffer: %s", vk::to_string(cr).c_str());
        return false;
    }
    s.cmd = cmds[0];
    auto [fr, fence] = s.device.createFence(vk::FenceCreateInfo{});
    if (fr != vk::Result::eSuccess) {
        runtime_vr_logt("xr", "VR off: fence: %s", vk::to_string(fr).c_str());
        return false;
    }
    s.fence = fence;
    return true;
}

bool CreateSession(vk::Instance instance, vk::PhysicalDevice physical, uint32_t family) {
    auto& s = S();
    XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    binding.instance = static_cast<VkInstance>(instance);
    binding.physicalDevice = static_cast<VkPhysicalDevice>(physical);
    binding.device = static_cast<VkDevice>(s.device);
    binding.queueFamilyIndex = family;
    binding.queueIndex = 1;
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    create.systemId = s.system;
    XrResult r;
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrCreateSession");
        r = s.api.CreateSession(s.instance, &create, &s.session);
    }
    if (!Check(r, "xrCreateSession")) {
        s.session = XR_NULL_HANDLE;
        return false;
    }

    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space.poseInReferenceSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    space.poseInReferenceSpace.position = {0.0f, 0.0f, 0.0f};
    if (!Check(s.api.CreateReferenceSpace(s.session, &space, &s.space), "xrCreateReferenceSpace")) {
        s.space = XR_NULL_HANDLE;
        return false;
    }

    uint32_t count = 0;
    if (!Check(s.api.EnumerateSwapchainFormats(s.session, 0, &count, nullptr),
               "xrEnumerateSwapchainFormats")) {
        return false;
    }
    std::vector<int64_t> formats(count);
    if (!Check(s.api.EnumerateSwapchainFormats(s.session, count, &count, formats.data()),
               "xrEnumerateSwapchainFormats")) {
        return false;
    }
    // The runtime lists its favourites first; the game's frame is sRGB, so is the screen.
    for (const int64_t f : formats) {
        if (f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB) {
            s.format = vk::Format(f);
            break;
        }
    }
    if (s.format == vk::Format::eUndefined) {
        std::string list;
        for (const int64_t f : formats) {
            list += std::to_string(f) + " ";
        }
        runtime_vr_logt("xr", "VR off: the runtime offers no sRGB 8-bit swapchain (formats: %s)",
                        list.c_str());
        return false;
    }

    // One swapchain, the left eye's screen in its left half and the right eye's in its right half.
    const auto& gfx = s.system_props.graphicsProperties;
    s.width = s.settings.eye_height * 16 / 9;
    if (gfx.maxSwapchainImageWidth) {
        s.width = std::min<uint32_t>(s.width, gfx.maxSwapchainImageWidth / 2);
    }
    s.height = s.width * 9 / 16;
    // A square eye picture (eye_square): room for it as well as for a 16:9 one, since the game is
    // only made to draw it later (src/runtime_vr_shape.c, after the game's patches) and may not
    // be (it needs Internal resolution 2160). Either frame is then copied 1:1 into the middle of
    // the eye's half, and the headset is told which part of it holds the picture.
    if (const uint32_t side = s.settings.eye_square) {
        s.width = std::max(s.width, side);
        s.height = std::max(s.height, side);
        if (gfx.maxSwapchainImageWidth) {
            s.width = std::min<uint32_t>(s.width, gfx.maxSwapchainImageWidth / 2);
        }
    }
    // For the record: the size the runtime would render each eye at (we show a 16:9 picture).
    if (s.api.EnumerateViewConfigurationViews) {
        uint32_t views = 0;
        XrViewConfigurationView view[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW},
                                        {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        const XrResult vr = s.api.EnumerateViewConfigurationViews(
            s.instance, s.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &views, view);
        if (XR_SUCCEEDED(vr) && views >= 1) {
            runtime_vr_logt("xr", "Runtime's recommended eye size: %ux%u (max %ux%u), %u views",
                            unsigned(view[0].recommendedImageRectWidth),
                            unsigned(view[0].recommendedImageRectHeight),
                            unsigned(view[0].maxImageRectWidth),
                            unsigned(view[0].maxImageRectHeight), unsigned(views));
        } else {
            runtime_vr_logt("xr", "xrEnumerateViewConfigurationViews: %s", ResultName(vr).c_str());
        }
    }
    if (gfx.maxSwapchainImageHeight && s.height > gfx.maxSwapchainImageHeight) {
        s.height = gfx.maxSwapchainImageHeight;
        s.width = s.height * 16 / 9;
    }

    XrSwapchainCreateInfo swapchain{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    swapchain.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    swapchain.format = int64_t(s.format);
    swapchain.sampleCount = 1;
    swapchain.width = s.width * 2;
    swapchain.height = s.height;
    swapchain.faceCount = 1;
    swapchain.arraySize = 1;
    swapchain.mipCount = 1;
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrCreateSwapchain");
        r = s.api.CreateSwapchain(s.session, &swapchain, &s.swapchain);
    }
    if (!Check(r, "xrCreateSwapchain")) {
        s.swapchain = XR_NULL_HANDLE;
        return false;
    }
    count = 0;
    if (!Check(s.api.EnumerateSwapchainImages(s.swapchain, 0, &count, nullptr),
               "xrEnumerateSwapchainImages") ||
        count == 0) {
        return false;
    }
    s.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (!Check(s.api.EnumerateSwapchainImages(
                   s.swapchain, count, &count,
                   reinterpret_cast<XrSwapchainImageBaseHeader*>(s.images.data())),
               "xrEnumerateSwapchainImages")) {
        return false;
    }
    runtime_vr_logt("xr", "Screen swapchain: %ux%u %s (two %ux%u eyes side by side), %u images",
                    unsigned(s.width * 2), unsigned(s.height), FormatName(s.format),
                    unsigned(s.width), unsigned(s.height), unsigned(count));
    return true;
}

} // namespace

bool Active() {
    return S().active;
}

bool Owns(vk::Instance instance) {
    auto& s = S();
    return s.active && instance && instance == s.vk_instance;
}

void Disable(const char* why) {
    auto& s = S();
    if (!s.active) {
        return;
    }
    runtime_vr_logt("xr", "VR off: %s", why);
    // The extension lists stay: the renderer may hold pointers into them.
    s.active = false;
    if (!s.thread_started) {
        DestroyXr();
    }
}

const std::vector<std::string>& InstanceExtensions() {
    auto& s = S();
    if (s.tried) {
        return s.instance_exts;
    }
    s.tried = true;
    runtime_vr_logt("xr", "CTR NF VR step 3 proof 1 (stereo screen), build %s", VR_BUILD_ID);
    s.settings = ReadSettings();
    s.swap_eyes.store(s.settings.swap_eyes);
    s.seat_height.store(s.settings.seat_height);
    s.seat_forward.store(s.settings.seat_forward);
    s.eye_up.store(s.settings.eye_up);
    s.eye_forward.store(s.settings.eye_forward);
    s.eye_left.store(s.settings.eye_left);
    s.eye_offsets = s.settings.eye_offsets;
    s.eye_offsets[""] = {s.settings.eye_up, s.settings.eye_forward, s.settings.eye_left};
    s.head_tracking.store(s.settings.head_tracking);
    s.pace.store(s.settings.pace);
    s.lod_scale.store(s.settings.lod_distance_scale);
    s.seat_camera.store(s.settings.seat_camera);
    s.seat_eye.store(s.settings.seat_eye);
    s.hide_head.store(s.settings.hide_head);
    s.seat_near.store(s.settings.seat_near);
    s.menu_dev.store(s.settings.menu_dev);
    s.hud_width.store(s.settings.hud_width);
    s.monitor_fov.store(s.settings.monitor_fov);
    s.world_scale.store(s.settings.world_scale);
    s.seat_roll.store(s.settings.seat_roll);
    s.eye_smooth.store(s.settings.eye_smooth);
    s.screen_distance.store(s.settings.distance);
    s.screen_width.store(s.settings.width);
    s.eye_height_next.store(s.settings.eye_height);
    s.eye_square_next.store(s.settings.eye_square != 0);
    s.mip_bias.store(s.settings.mip_bias);
    s.hands_arms.store(s.settings.hands_arms);
    s.hands_fingers.store(s.settings.hands_fingers);
    s.hand_pitch.store(s.settings.hand_pitch);
    s.hand_forward.store(s.settings.hand_forward);
    s.hand_up.store(s.settings.hand_up);
    if (!s.settings.enabled) {
        return s.instance_exts;
    }
    if (!OpenRuntime()) {
        s.instance_exts.clear();
        s.device_exts.clear();
        DestroyXr();
        return s.instance_exts;
    }
    s.active = true;
    return s.instance_exts;
}

void InstanceCreated(vk::Instance instance) {
    auto& s = S();
    if (s.active && !s.vk_instance) {
        s.vk_instance = instance;
    }
}

vk::PhysicalDevice PhysicalDevice(vk::Instance instance) {
    auto& s = S();
    if (!Owns(instance)) {
        return {};
    }
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    const XrResult r = s.api.GetVulkanGraphicsDeviceKHR(s.instance, s.system,
                                                        static_cast<VkInstance>(instance), &physical);
    if (XR_FAILED(r) || physical == VK_NULL_HANDLE) {
        runtime_vr_logt("xr", "xrGetVulkanGraphicsDeviceKHR failed: %s", ResultName(r).c_str());
        Disable("the runtime did not name a GPU");
        return {};
    }
    const vk::PhysicalDevice device{physical};
    runtime_vr_logt("xr", "Runtime renders on: %s", device.getProperties().deviceName.data());
    return device;
}

const std::vector<std::string>& DeviceExtensions() {
    return S().device_exts;
}

bool WantsQueue(uint32_t family_queue_count) {
    if (!Active()) {
        return false;
    }
    if (family_queue_count < 2) {
        Disable("the GPU's graphics queue family has a single queue (VR needs a second one)");
        return false;
    }
    return true;
}

void DeviceReady(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device,
                 uint32_t family) {
    auto& s = S();
    if (!Owns(instance)) {
        return;
    }
    s.device = device;
    s.queue = device.getQueue(family, 1);
    if (!CreateSession(instance, physical, family) || !CreateMirrors(physical) ||
        !CreateCommands(family)) {
        // Vulkan objects made so far are left alone (a few MB, never used).
        Disable("setting up the headset screen failed (see above)");
        return;
    }
    // The action set is attached once, before the VR thread's first xrSyncActions. A failure
    // leaves only the controllers off.
    if (!CreateControls()) {
        runtime_vr_logt("xr", "Controllers off (see above); the headset screen still works");
    }
    CreateMenu(physical); // failures leave only the debug menu off
    s.thread_started = true;
    std::thread(WatchdogLoop).detach();
    std::thread(Run).detach();
    s.mirrors_ready.store(true, std::memory_order_release);
    runtime_vr_logt("xr", "VR ready: queue family %u, queue 1; waiting for the headset session",
                    unsigned(family));
}

void GuestFlip(int64_t flip_arg) {
    auto& s = S();
    if (!s.active || !runtime_vr_stereo_on()) {
        return;
    }
    const uint64_t now = __rdtsc();
    const uint32_t stores = runtime_vr_stereo_stores();
    const uint64_t store_tsc = runtime_vr_stereo_store_tsc();
    // Store n is drawn for the left eye when n is even, the right eye when odd (CameraHook).
    // Each flip takes the next store no flip has taken yet (first in, first out): the next
    // frame's store can land before this frame's flip (two stores, then a flip with none), and
    // taking the newest store then gave this frame the other eye (the jump in one eye and the
    // pause screen's flicker). With no new store the flip repeats the last one. A backlog of
    // more than one store that lasts (a store with no frame behind it) is dropped so the flips
    // follow the newest store again. swap_eyes still shifts by one store.
    std::scoped_lock lock{s.tag_mutex};
    auto& st = s.tag_stats;
    ++st.flips;
    const uint32_t since = stores - s.last_stores;
    s.last_stores = stores;
    uint32_t backlog = stores - s.assigned;
    if (backlog > 2) {
        s.assigned = stores - 1; // fell behind (or the counter went back): one left, the newest
        backlog = 1;
        ++st.resyncs;
    } else if (backlog == 2) {
        if (++s.backlog_run >= 16) {
            ++s.assigned; // a backlog of two for 16 flips in a row: a store had no frame
            backlog = 1;
            s.backlog_run = 0;
            ++st.resyncs;
        }
    } else {
        s.backlog_run = 0;
    }
    if (backlog > 0) {
        ++s.assigned;
        if (backlog == 2) {
            ++st.fifo_older;
        }
    }
    const uint32_t picked = s.assigned;
    const uint32_t drawn = picked - (s.swap_eyes.load() ? 1u : 0u);
    const int eye = drawn == 0 || picked == 0 || stores == 0 ? -1 : int(drawn & 1);
    if (since == 0) {
        ++st.stores_0;
    } else if (since == 1) {
        ++st.stores_1;
    } else {
        ++st.stores_more;
    }
    if (store_tsc && now > store_tsc) {
        const uint64_t gap = now - store_tsc;
        st.gap_min = std::min(st.gap_min, gap);
        st.gap_max = std::max(st.gap_max, gap);
        st.gap_sum += gap;
        ++st.gap_count;
    }
    if (!s.tsc_mark) {
        s.tsc_mark = now;
        s.tsc_mark_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            Clock::now().time_since_epoch())
                            .count();
    }
    if (s.tags.size() >= 64) {
        s.tags.pop_front(); // never taken (no presenter behind it): keep the newest
    }
    s.tags.push_back({flip_arg, eye, eye < 0 ? 0u : drawn});
}

int FlipEye(int64_t flip_arg, uint32_t* store) {
    *store = 0;
    auto& s = S();
    if (!s.active || !runtime_vr_stereo_on()) {
        return -1;
    }
    std::scoped_lock lock{s.tag_mutex};
    while (!s.tags.empty()) {
        const State::Tag tag = s.tags.front();
        s.tags.pop_front();
        if (tag.flip_arg == flip_arg) {
            ++s.tag_stats.matched;
            *store = tag.store;
            return tag.eye;
        }
        ++s.tag_stats.unmatched;
    }
    ++s.tag_stats.unnoted;
    return -1;
}

bool MonitorView(uint32_t store, float* x, float* y) {
    // The pose ring has the field of view the frame was drawn with (left eye only: the window
    // shows the left eye's frames).
    State::PoseRecord rec;
    if (!DrawnPose(store, 0, rec)) {
        return false;
    }
    const float tan_x = std::tan(rec.fov.angleRight), tan_y = std::tan(rec.fov.angleUp);
    const float want_x = std::tan(S().monitor_fov.load(std::memory_order_relaxed) * 0.5f / 57.29578f);
    const float want_y = want_x * 9.0f / 16.0f;
    if (!(tan_x > 0.01f) || !(tan_y > 0.01f) || !std::isfinite(want_x)) {
        return false;
    }
    *x = std::clamp(want_x / tan_x, 0.05f, 1.0f);
    *y = std::clamp(want_y / tan_y, 0.05f, 1.0f);
    return true;
}

float MipBias() {
    auto& s = S();
    return s.active ? s.mip_bias.load(std::memory_order_relaxed) : 0.0f;
}

bool SquareFrame(uint32_t width, uint32_t height) {
    const uint32_t side = runtime_vr_shape_side();
    return side != 0 && width == side && height == side;
}

bool HudScale(uint64_t vertex_program, float* x, float* y) {
    // The game's two HUD vertex programs (the ones the 21:9 and 32:9 layouts centre, by tcosi),
    // and 0xa09aa3a9, which draws on the same target only at the race's start and finish (the
    // cloud.14 log: 3176 draws in the first seconds, 4292 while the results overlay showed, none
    // in between). Unscaled, it left a second copy of that overlay where the scaled HUD was not.
    if (vertex_program != 0xd4aaf527ull && vertex_program != 0x08948e32ull &&
        vertex_program != 0xa09aa3a9ull) {
        return false;
    }
    auto& s = S();
    *x = s.hud_x.load(std::memory_order_relaxed);
    *y = s.hud_y.load(std::memory_order_relaxed);
    return *x != 1.0f || *y != 1.0f;
}

void NoteDraw(uint64_t vertex_program, uint64_t target, uint32_t width, uint32_t height) {
    auto& s = S();
    if (s.hud_x.load(std::memory_order_relaxed) == 1.0f &&
        s.hud_y.load(std::memory_order_relaxed) == 1.0f) {
        return; // not head-tracked
    }
    const bool hud = vertex_program == 0xd4aaf527ull || vertex_program == 0x08948e32ull;
    if (hud) {
        s.gui_target.store(target, std::memory_order_relaxed);
    }
    if (!target || target != s.gui_target.load(std::memory_order_relaxed)) {
        return; // most draws: another target, no lock
    }
    std::scoped_lock lock{s.gui_mutex};
    const auto [it, added] = s.gui_programs.try_emplace(vertex_program);
    ++it->second.draws;
    it->second.width = width;
    it->second.height = height;
    if (added) {
        runtime_vr_logt("hud", "New vertex program on the HUD's target: %#llx (%ux%u)%s",
                        (unsigned long long)vertex_program, width, height,
                        hud ? ", one of the two HUD programs (scaled)" : "");
    }
}

bool RecordMirror(vk::CommandBuffer cmdbuf, vk::Image src, uint32_t width, uint32_t height,
                  int eye, uint32_t store) {
    auto& s = S();
    if (!s.mirrors_ready.load(std::memory_order_acquire) || s.stopped.load() || !src ||
        width == 0 || height == 0) {
        return false;
    }
    if (eye != 0 && eye != 1) {
        eye = -1;
    }
    int slot = -1;
    {
        std::scoped_lock lock{s.mirror_mutex};
        for (int i = 0; i < int(MirrorCount); ++i) {
            if (i != s.reading[0] && i != s.reading[1] && i != s.latest[0] && i != s.latest[1]) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        return false; // cannot happen with six slots
    }
    runtime_vr_activity(VR_ACT_FRAME);
    s.writing = slot;
    s.writing_eye = eye;
    s.writing_store = eye < 0 ? 0 : store;
    const vk::Image mirror = s.mirrors[slot].image;
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    const vk::ImageMemoryBarrier to_dst{
        .srcAccessMask = vk::AccessFlagBits::eNone,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = mirror,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           {}, {}, {}, to_dst);
    const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
    cmdbuf.clearColorImage(mirror, vk::ImageLayout::eTransferDstOptimal, black, range);
    const vk::ImageMemoryBarrier cleared{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = mirror,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           {}, {}, {}, cleared);
    // The whole frame, letterboxed into the screen's 16:9.
    int32_t dst_w = int32_t(s.width), dst_h = int32_t(s.height);
    if (uint64_t(width) * s.height > uint64_t(s.width) * height) {
        dst_h = int32_t(uint64_t(s.width) * height / width);
    } else {
        dst_w = int32_t(uint64_t(s.height) * width / height);
    }
    dst_w = std::max(dst_w, 1);
    dst_h = std::max(dst_h, 1);
    const int32_t x0 = (int32_t(s.width) - dst_w) / 2;
    const int32_t y0 = (int32_t(s.height) - dst_h) / 2;
    s.writing_rect = {x0, y0, dst_w, dst_h};
    // Same size: a pixel-for-pixel copy (the blit only reorders channels), nothing resampled.
    const bool exact = dst_w == int32_t(width) && dst_h == int32_t(height);
    if (width != s.copy_logged_w || height != s.copy_logged_h) {
        s.copy_logged_w = width;
        s.copy_logged_h = height;
        runtime_vr_logt("xr", "Eye copy: game frame %ux%u into the %ux%u eye picture as %dx%d (%s)",
                        unsigned(width), unsigned(height), unsigned(s.width), unsigned(s.height),
                        int(dst_w), int(dst_h), exact ? "1:1, not resampled" : "resampled");
    }
    const vk::ImageBlit blit{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                 vk::Offset3D{int32_t(width), int32_t(height), 1}},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstOffsets = std::array{vk::Offset3D{x0, y0, 0},
                                 vk::Offset3D{x0 + dst_w, y0 + dst_h, 1}},
    };
    cmdbuf.blitImage(src, vk::ImageLayout::eTransferSrcOptimal, mirror,
                     vk::ImageLayout::eTransferDstOptimal, blit,
                     exact ? vk::Filter::eNearest : vk::Filter::eLinear);
    // Read on queue 1 after the timeline wait (the signal makes the writes available there).
    const vk::ImageMemoryBarrier to_src{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eTransferSrcOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = mirror,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           {}, {}, {}, to_src);
    ++s.counter;
    return true;
}

void MirrorSignal(vk::Semaphore* semaphore, uint64_t* value) {
    auto& s = S();
    *semaphore = s.timeline;
    *value = s.counter;
}

void MirrorSubmitted() {
    auto& s = S();
    {
        std::scoped_lock lock{s.mirror_mutex};
        for (int eye = 0; eye < 2; ++eye) {
            if (s.writing_eye < 0 || s.writing_eye == eye) {
                s.latest[eye] = s.writing;
                s.latest_value[eye] = s.counter;
                s.latest_store[eye] = s.writing_store;
                s.latest_rect[eye] = s.writing_rect;
            }
        }
    }
    s.mirrored_eye[s.writing_eye < 0 ? 2 : s.writing_eye].fetch_add(1, std::memory_order_relaxed);
    s.writing = -1;
    s.writing_eye = -1;
    s.mirrored.fetch_add(1, std::memory_order_relaxed);
    s.mirrored_total.fetch_add(1, std::memory_order_relaxed);
}

std::mutex& QueueMutex() {
    return queue_mutex;
}

void Shutdown() {
    auto& s = S();
    if (!s.thread_started) {
        return;
    }
    runtime_vr_logt("xr", "Game closing: ending the headset session");
    s.quit.store(true);
    std::unique_lock lock{s.done_mutex};
    const bool done = s.done_cv.wait_for(lock, std::chrono::milliseconds(ShutdownMs),
                                         [&] { return s.done; });
    if (!done) {
        const char* call = watch.call.load();
        runtime_vr_logt("xr", "VR thread still busy after %lld ms (in %s); exiting anyway",
                        (long long)ShutdownMs, call ? call : "no OpenXR call");
    } else {
        runtime_vr_logt("xr", "VR shut down cleanly");
    }
    watch.quit.store(true);
}

} // namespace BbVr
