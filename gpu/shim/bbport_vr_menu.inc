// SPDX-License-Identifier: GPL-2.0-or-later
// CTR NF VR: the in-headset debug menu (docs/vr/debug-menu.md). Included by bbport_vr.cpp inside
// its anonymous namespace, after the Controls struct and before ReadControls.
//
// The design of the player's other VR mods (Sims 4 VR debug menu, CTR PS1 VR menu pages): our own
// panel, drawn with GDI into a 1024x768 picture and shown as an OpenXR quad layer (not a game UI
// hook, so a game or OCTR update cannot break it, and nothing of the game's picture is cropped).
// Pages of rows (toggle, slider, action, readout); every change is live and saved to vr.ini a
// second later; a hover tip for every row; rows meant only for testing hide behind "Developer
// rows". Input: left trigger + B opens and closes it (B alone also closes), the right controller is a
// laser (a beam and a dot), the right trigger clicks, the right stick left/right steps the
// pointed-at slider. While it is open the game gets nothing from the VR controllers.
//
// Threads: everything here runs on the VR thread, except that the settings it changes are atomics
// read on the game, present and draw threads (State).

constexpr uint32_t MenuW = 1024, MenuH = 768; // panel pixels
constexpr float MenuWidthM = 0.75f;           // panel metres across (0.5625 m tall)
constexpr float MenuDistanceM = 0.8f;         // ahead of the head when opened
constexpr float MenuDropM = 0.12f;            // below eye height when opened
constexpr uint32_t DotPx = 8;                 // the laser's texture (one colour)
constexpr int64_t NudgeRepeatMs = 160;        // right stick held: one step this often

enum class Kind { Toggle, Slider, Action, Readout };

struct Row {
    const char* label;
    Kind kind;
    const char* key; // vr.ini key (nullptr: not saved)
    float min, max, step;
    const char* fmt; // the value as text (sliders)
    bool dev;        // hidden unless "Developer rows" is on
    bool restart;    // takes effect at the next start of the game
    float (*get)();
    void (*set)(float);
    void (*text)(char* out, size_t size); // readouts
    const char* tip;
};

struct Page {
    const char* name;
    const char* tip; // shown while the tab is pointed at
    std::vector<Row> rows;
};

struct Hit {
    int tab = -1;
    int row = -1; // index into the page's rows
    int part = 0; // 1 minus, 2 plus, 3 bar, 4 the whole row
    bool operator==(const Hit& o) const { return tab == o.tab && row == o.row && part == o.part; }
};

struct Perf {
    bool valid = false;
    double headset_fps = 0, wait_ms = 0, pictures = 0, repeat_pct = 0;
    double pair_avg_ms = 0, pair_max_ms = 0;
    uint64_t pace_waits = 0, pace_timeouts = 0;
};

struct Menu {
    bool ready = false, broken = false, open = false, dirty = true, swallow = false;
    int page = 0;
    Hit hover;
    XrPosef pose{{0, 0, 0, 1}, {0, 0, -MenuDistanceM}}; // the panel, LOCAL space
    // The laser this frame.
    bool aim_valid = false, hit = false;
    XrPosef aim{};
    float hit_x = 0, hit_y = 0; // panel pixels
    float hit_t = 0;            // metres along the ray
    // Input edges.
    bool b_was = false, trigger_was = false, chord_was = false;
    int b_logged = 0; // B presses logged with the left hand's values (first 20)
    int nudge_dir = 0;
    int64_t nudge_next_ms = 0;
    // Vulkan / OpenXR.
    XrSwapchain panel = XR_NULL_HANDLE, dot = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkanKHR> panel_images, dot_images;
    bool panel_shown = false, dot_shown = false; // released at least once
    vk::Buffer staging;
    vk::DeviceMemory staging_memory;
    uint8_t* mapped = nullptr;
    vk::CommandBuffer cmd;
    vk::Fence fence;
    // PERF page: counted per headset frame, turned into numbers once a second.
    Perf perf;
    int64_t perf_since = 0;
    uint64_t frames = 0, repeats = 0, wait_ms_total = 0;
    uint64_t mirrored_last = 0, mirrored_mark = 0, waited_mark = 0, timeouts_mark = 0;
    std::vector<uint32_t> pixels; // the drawn panel, in the swapchain's byte order
#ifdef _WIN32
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    uint32_t* bits = nullptr; // BGRX, top-down
    HFONT font_title = nullptr, font_row = nullptr, font_small = nullptr;
#endif
} menu;

void VR_CAMERA_ABI CameraHook(float* camera, uint32_t store);

// Numpad seat keys and the eye swap (right stick click held) changed a setting: show it.
void MenuChanged() {
    menu.dirty = true;
}

// --- The rows ---------------------------------------------------------------------------------

void FormatPerf(char* out, size_t size, int which) {
    const Perf& p = menu.perf;
    auto& s = S();
    if (!p.valid && which < 5) {
        std::snprintf(out, size, "measuring...");
        return;
    }
    switch (which) {
    case 0:
        std::snprintf(out, size, "%.0f frames/s, waits %.1f ms each", p.headset_fps, p.wait_ms);
        break;
    case 1:
        std::snprintf(out, size, "%.0f eye pictures/s (%.0f pairs)", p.pictures, p.pictures / 2);
        break;
    case 2:
        std::snprintf(out, size, "%.0f%% of headset frames", p.repeat_pct);
        break;
    case 3:
        if (p.pair_avg_ms > 0) {
            std::snprintf(out, size, "avg %.1f ms, worst %.1f ms", p.pair_avg_ms, p.pair_max_ms);
        } else {
            std::snprintf(out, size, "not in a race");
        }
        break;
    case 4:
        if (s.pace.load()) {
            std::snprintf(out, size, "waited %llu, gave up %llu (last second)",
                          (unsigned long long)p.pace_waits, (unsigned long long)p.pace_timeouts);
        } else {
            std::snprintf(out, size, "pacing off");
        }
        break;
    case 5: {
        const char* v = s.view_now.load();
        std::snprintf(out, size, "%s",
                      !s.head_tracking.load() ? "head tracking off: the game's camera, flat"
                      : v                      ? v
                                               : "no camera yet");
        break;
    }
    default:
        std::snprintf(out, size, "%s", VR_BUILD_ID);
        break;
    }
}

float B(bool v) {
    return v ? 1.0f : 0.0f;
}

const std::vector<Page>& Pages() {
    static const std::vector<Page> pages = {
        {"VIEW",
         "How the game reaches your eyes: head tracking, stereo, the HUD and the flat screen.",
         {
             {"Head tracking", Kind::Toggle, "head_tracking", 0, 1, 1, nullptr, false, false,
              [] { return B(S().head_tracking.load()); },
              [](float v) {
                  auto& s = S();
                  s.head_tracking.store(v > 0.5f);
                  if (s.running) {
                      runtime_vr_stereo_set_hook(v > 0.5f ? CameraHook : nullptr);
                      if (v <= 0.5f) {
                          s.hud_x.store(1.0f);
                          s.hud_y.store(1.0f);
                      }
                  }
              },
              nullptr,
              "The headset turns and moves the game's camera (3D, in races). Off: the game's own "
              "camera on the flat screen."},
             {"Swap eyes", Kind::Toggle, "swap_eyes", 0, 1, 1, nullptr, false, false,
              [] { return B(S().swap_eyes.load()); }, [](float v) { S().swap_eyes.store(v > 0.5f); },
              nullptr,
              "Each eye gets the other eye's pictures. Turn on if near things look far away or "
              "the depth looks inside out. Same as holding the right stick click for 1 second."},
             {"HUD width", Kind::Slider, "hud_width", 20, 120, 5, "%.0f degrees", false, false,
              [] { return S().hud_width.load(); }, [](float v) { S().hud_width.store(v); },
              nullptr,
              "How wide the race HUD (positions, laps, items) spreads across your view. Smaller "
              "brings the corners in."},
             {"One pair per headset frame", Kind::Toggle, "pace", 0, 1, 1, nullptr, false, false,
              [] { return B(S().pace.load()); }, [](float v) { S().pace.store(v > 0.5f); },
              nullptr,
              "Pacing: in races the game draws one left+right pair for each headset frame instead "
              "of as many as it can. Off if races feel slower or stutter."},
             {"Far detail distance", Kind::Slider, "lod_distance_scale", 1, 6, 0.5, "x%.1f", false,
              false, [] { return S().lod_scale.load(); }, [](float v) { S().lod_scale.store(v); },
              nullptr,
              "In races, how far out surfaces keep their full detail, times the game's own "
              "distance. x1 is the game's. Numpad 0 switches it off and on to compare."},
             {"World scale", Kind::Slider, "world_scale", 50, 200, 5, "%.0f units/m", true, false,
              [] { return S().world_scale.load(); }, [](float v) { S().world_scale.store(v); },
              nullptr,
              "Game units per metre of head movement and eye distance. Bigger: the world looks "
              "smaller (you feel bigger)."},
             {"Flat screen distance", Kind::Slider, "screen_distance", 0.5f, 10, 0.25f, "%.2f m",
              false, false, [] { return S().screen_distance.load(); },
              [](float v) { S().screen_distance.store(v); }, nullptr,
              "How far away the flat screen is (start screen, menus, loading)."},
             {"Flat screen width", Kind::Slider, "screen_width", 0.5f, 10, 0.25f, "%.2f m", false,
              false, [] { return S().screen_width.load(); },
              [](float v) { S().screen_width.store(v); }, nullptr,
              "How wide the flat screen is (start screen, menus, loading)."},
             {"Monitor view width", Kind::Slider, "monitor_fov", 40, 150, 5, "%.0f degrees", true,
              false, [] { return S().monitor_fov.load(); },
              [](float v) { S().monitor_fov.store(v); }, nullptr,
              "How much of the left eye's picture the game window on the PC monitor shows."},
             {"Eye picture height", Kind::Slider, "eye_height", 1080, 2160, 180, "%.0f px", true,
              true, [] { return float(S().eye_height_next.load()); },
              [](float v) { S().eye_height_next.store(uint32_t(v)); }, nullptr,
              "Pixels tall of each eye's picture. 2160 matches the game's 4K display buffer 1:1. "
              "Takes effect the next time the game starts."},
         }},
        {"GRAPHICS",
         "How sharp the picture is: render size, edges, the eye picture's shape and textures.",
         {
             // bbport.ini, as the game's own settings menu (Settings > Internal resolution):
             // scripts/patches.py and run.py apply it when the game starts.
             {"Internal resolution", Kind::Slider, nullptr, 2, float(BbSettings::RenderResCount - 1),
              1, nullptr, false, true,
              [] {
                  const int r = BbSettings::Get().render_res.load();
                  return float(r < 0 ? 2 : r);
              },
              [](float v) {
                  BbSettings::Get().SetRenderResolution(int(v));
                  BbSettings::Save();
              },
              [](char* o, size_t n) {
                  const int r = BbSettings::Get().render_res.load();
                  if (r < 0 || r >= BbSettings::RenderResCount) {
                      std::snprintf(o, n, "launcher's choice");
                  } else {
                      std::snprintf(o, n, "%dp", BbSettings::RenderResHeights[r]);
                  }
              },
              "How many pixels the game draws the 3D world at. 2160p gives each eye the full 4K "
              "picture 1:1 (sharpest, the most GPU work). The same setting as the launcher's "
              "Internal resolution. Takes effect the next time the game starts."},
             {"Game MSAA (2x)", Kind::Toggle, nullptr, 0, 1, 1, nullptr, false, true,
              [] { return B(BbSettings::Get().msaa.load()); },
              [](float v) {
                  BbSettings::Get().msaa.store(v > 0.5f);
                  BbSettings::Save();
              },
              nullptr,
              "The game's own 2x anti-aliasing: smoother edges on karts, track borders and "
              "plants. Costs some GPU time. The same setting as the launcher's Game MSAA (2x). "
              "Takes effect the next time the game starts."},
             {"Square eye picture", Kind::Toggle, "eye_square", 0, 1, 1, nullptr, false, true,
              [] { return B(S().eye_square_next.load()); },
              [](float v) { S().eye_square_next.store(v > 0.5f); }, nullptr,
              "Each eye drawn 2880x2880 instead of 3840x2160: the same GPU work, a third more "
              "rows, so sharper up and down (the headset's eye is about as tall as it is wide). "
              "Needs Internal resolution 2160p. Takes effect the next time the game starts."},
             {"Texture sharpness", Kind::Slider, "mip_bias", -2, 0, 0.25f, "%+.2f", false, false,
              [] { return S().mip_bias.load(); }, [](float v) { S().mip_bias.store(v); }, nullptr,
              "Sharper ground, walls and track textures in the distance (more negative = "
              "sharper). Too far and fine patterns shimmer while you drive. 0 is the game's. "
              "Changes at once."},
         }},
        {"SEAT",
         "Where your eyes sit in the kart: the seat camera, the driver's head and the offsets.",
         {
             {"Seat camera", Kind::Toggle, "seat_camera", 0, 1, 1, nullptr, false, false,
              [] { return B(S().seat_camera.load()); },
              [](float v) { S().seat_camera.store(v > 0.5f); }, nullptr,
              "In races you sit in the driver's seat. Off: the game's chase camera (with head "
              "tracking on top)."},
             {"Eyes at the driver's head", Kind::Toggle, "seat_eye", 0, 1, 1, nullptr, false,
              false, [] { return B(S().seat_eye.load()); },
              [](float v) { S().seat_eye.store(v > 0.5f); },
              nullptr,
              "The eyes follow the head of whoever drives, so every character (custom ones too) "
              "gets its own eye height. Off: the fixed seat height below."},
             {"Hide own head", Kind::Toggle, "hide_head", 0, 1, 1, nullptr, false, false,
              [] { return B(S().hide_head.load()); },
              [](float v) { S().hide_head.store(v > 0.5f); }, nullptr,
              "Shrinks your own driver's head (the TNT crate's shrink) so you don't see its nose or "
              "teeth. Also shrinks it in the shadow; the near clip below hides it without that."},
             {"Near clip", Kind::Slider, "seat_near", 1, 40, 1, "%.0f cm", false, false,
              [] { return S().seat_near.load(); }, [](float v) { S().seat_near.store(v); },
              nullptr,
              "In the seat, nothing closer to your eyes than this is drawn: high enough to cut "
              "away your own head from inside, low enough to keep your arms and legs. Game: 32."},
             {"Character", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              nullptr,
              [](char* o, size_t n) {
                  auto& s = S();
                  std::scoped_lock lock{s.eye_mutex};
                  std::snprintf(o, n, "%s", s.eye_character.empty()
                                                ? "not known yet (one setting for all)"
                                                : s.eye_character.c_str());
              },
              "Whose eye offsets the three rows below change. Each character keeps its own; a "
              "character without saved offsets starts from the default ones."},
             {"Eye up / down", Kind::Slider, "eye_up", -200, 200, 1, "%+.0f cm", false, false,
              [] { return S().eye_up.load(); }, [](float v) { S().eye_up.store(v); }, nullptr,
              "Moves the eyes up (+) or down (-) from this character's head, in game units "
              "(about cm). Saved for this character. Also numpad 8 / 2."},
             {"Eye forward / back", Kind::Slider, "eye_forward", -200, 200, 1, "%+.0f cm", false,
              false, [] { return S().eye_forward.load(); },
              [](float v) { S().eye_forward.store(v); }, nullptr,
              "Moves the eyes forward (+) or back (-) from this character's head. Saved for this "
              "character. Also numpad + / -."},
             {"Eye left / right", Kind::Slider, "eye_left", -200, 200, 1, "%+.0f cm", false, false,
              [] { return S().eye_left.load(); }, [](float v) { S().eye_left.store(v); }, nullptr,
              "Moves the eyes left (+) or right (-) from this character's head. Saved for this "
              "character."},
             {"Eye smoothing", Kind::Slider, "eye_smooth", 0, 1, 0.05f, "%.2f s", false, false,
              [] { return S().eye_smooth.load(); }, [](float v) { S().eye_smooth.store(v); },
              nullptr,
              "How gently the eyes follow the driver's head bobbing in the kart. 0: exactly with "
              "the head (can shake)."},
             {"Kart lean kept", Kind::Slider, "seat_roll", 0, 100, 10, "%.0f %%", false, false,
              [] { return S().seat_roll.load(); }, [](float v) { S().seat_roll.store(v); },
              nullptr,
              "How much of the kart's sideways lean the view follows. 0: the horizon stays level "
              "(most comfortable)."},
             {"Reset eye offsets", Kind::Action, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              [](float) {
                  S().eye_up.store(0.0f);
                  S().eye_forward.store(0.0f);
                  S().eye_left.store(0.0f);
              },
              nullptr,
              "This character's three eye offsets back to 0: the eyes exactly at its head."},
             {"Seat height (no head)", Kind::Slider, "seat_height", -500, 500, 2, "%.0f cm", true,
              false, [] { return S().seat_height.load(); },
              [](float v) { S().seat_height.store(v); }, nullptr,
              "Used only when the driver's head is off or not found: eye height above the kart's "
              "origin."},
             {"Seat forward (no head)", Kind::Slider, "seat_forward", -500, 500, 2, "%+.0f cm", true,
              false, [] { return S().seat_forward.load(); },
              [](float v) { S().seat_forward.store(v); }, nullptr,
              "Used only when the driver's head is off or not found: eyes ahead of the kart's "
              "origin."},
         }},
        {"HANDS",
         "Your driver's own arms, hands and fingers following your controllers (in the seat).",
         {
             {"Arms follow controllers", Kind::Toggle, "hands_arms", 0, 1, 1, nullptr, false, false,
              [] { return B(S().hands_arms.load()); },
              [](float v) { S().hands_arms.store(v > 0.5f); }, nullptr,
              "In the seat, your character's own arms reach to where your controllers are and its "
              "hands turn like them; the rest of its animation stays the game's. Off: the game's "
              "arms."},
             {"Fingers follow buttons", Kind::Toggle, "hands_fingers", 0, 1, 1, nullptr, false,
              false, [] { return B(S().hands_fingers.load()); },
              [](float v) { S().hands_fingers.store(v > 0.5f); }, nullptr,
              "Trigger bends the index finger, grip the other fingers, the thumb bends when it "
              "touches A/B (X/Y), the stick or the thumb rest. Off: the game's fingers."},
             {"Hand angle", Kind::Slider, "hand_pitch", -60, 60, 5, "%+.0f degrees", false, false,
              [] { return S().hand_pitch.load(); }, [](float v) { S().hand_pitch.store(v); },
              nullptr,
              "Turns the hands up (+) or down (-) at the wrist against your controllers, if they "
              "look bent compared to your real hands."},
             {"Hand forward / back", Kind::Slider, "hand_forward", -15, 15, 1, "%+.0f cm", false,
              false, [] { return S().hand_forward.load(); },
              [](float v) { S().hand_forward.store(v); }, nullptr,
              "Moves the hands towards the fingertips (+) or the wrist (-), if the fist is not "
              "around your controller."},
             {"Hand up / down", Kind::Slider, "hand_up", -15, 15, 1, "%+.0f cm", false, false,
              [] { return S().hand_up.load(); }, [](float v) { S().hand_up.store(v); }, nullptr,
              "Moves the hands towards the thumb side (+) or the little finger side (-)."},
             {"Hands now", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              nullptr, [](char* o, size_t n) { runtime_vr_hands_status(o, n); },
              "What the hands do at this moment, or why they are the game's."},
         }},
        {"PERF",
         "How smooth it runs, what the camera is doing right now, and the mark button.",
         {
             {"Headset", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr, nullptr,
              [](char* o, size_t n) { FormatPerf(o, n, 0); },
              "Frames the headset showed in the last second, and how long each waited for its "
              "turn (xrWaitFrame)."},
             {"New pictures", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              nullptr, [](char* o, size_t n) { FormatPerf(o, n, 1); },
              "Eye pictures the game finished in the last second (a left+right pair is two)."},
             {"Repeated frames", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              nullptr, [](char* o, size_t n) { FormatPerf(o, n, 2); },
              "Headset frames that had no new picture from the game (it showed the previous one "
              "again). Lower is smoother."},
             {"Game frame (one pair)", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false,
              nullptr, nullptr, [](char* o, size_t n) { FormatPerf(o, n, 3); },
              "Time the game takes for one left+right pair in races, average and worst in the "
              "last second."},
             {"Pacing", Kind::Readout, nullptr, 0, 0, 0, nullptr, true, false, nullptr, nullptr,
              [](char* o, size_t n) { FormatPerf(o, n, 4); },
              "How often the game waited for the headset before a pair, and how often it gave up "
              "waiting (11 ms)."},
             {"Camera now", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              nullptr, [](char* o, size_t n) { FormatPerf(o, n, 5); },
              "What drives the camera at this moment, or why the seat camera is not used."},
             {"Build", Kind::Readout, nullptr, 0, 0, 0, nullptr, false, false, nullptr, nullptr,
              [](char* o, size_t n) { FormatPerf(o, n, 6); }, "The VR build you are running."},
             {"MARK", Kind::Action, nullptr, 0, 0, 0, nullptr, false, false, nullptr,
              [](float) { runtime_vr_mark("debug menu"); }, nullptr,
              "Writes a numbered mark into the log, like the right stick click or F8."},
             {"Developer rows", Kind::Toggle, "menu_dev", 0, 1, 1, nullptr, false, false,
              [] { return B(S().menu_dev.load()); }, [](float v) { S().menu_dev.store(v > 0.5f); },
              nullptr,
              "Shows the rows meant only for testing (world scale, monitor view, eye picture "
              "height, fixed seat, pacing numbers)."},
         }},
    };
    return pages;
}

std::vector<int> VisibleRows(int page) {
    std::vector<int> out;
    const auto& rows = Pages()[size_t(page)].rows;
    const bool dev = S().menu_dev.load();
    for (int i = 0; i < int(rows.size()); ++i) {
        if (dev || !rows[size_t(i)].dev) {
            out.push_back(i);
        }
    }
    return out;
}

void ValueText(const Row& row, char* out, size_t size) {
    switch (row.kind) {
    case Kind::Toggle:
        std::snprintf(out, size, "%s", row.get() > 0.5f ? "ON" : "OFF");
        break;
    case Kind::Slider:
        if (row.text) { // a slider over choices that shows its own words
            row.text(out, size);
        } else {
            std::snprintf(out, size, row.fmt, double(row.get()));
        }
        break;
    case Kind::Readout:
        row.text(out, size);
        break;
    default:
        out[0] = '\0';
        break;
    }
}

// vr.ini with every menu setting at its current value (the other lines and comments kept; keys
// not there yet added at the end). Also saves the numpad's seat changes.
void SaveIni() {
    const auto path = ExeDir().parent_path() / "vr" / "vr.ini";
    std::vector<std::string> lines;
    {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(line);
        }
    }
    // Eye offsets: the current character's go back into the table; eye_up/forward/left are the
    // default's, and each character with its own gets an eye_offset.<name> line.
    auto& s = S();
    std::map<std::string, std::array<float, 3>> eyes;
    {
        std::scoped_lock lock{s.eye_mutex};
        s.eye_offsets[s.eye_character] = {s.eye_up.load(), s.eye_forward.load(), s.eye_left.load()};
        eyes = s.eye_offsets;
    }
    const auto& defaults = eyes[""];
    std::string summary;
    for (const auto& [name, v] : eyes) {
        if (name.empty()) {
            continue;
        }
        char line[128];
        std::snprintf(line, sizeof line, "eye_offset.%s=%.6g %.6g %.6g", name.c_str(),
                      double(v[0]), double(v[1]), double(v[2]));
        bool found = false;
        for (auto& l : lines) {
            std::string key = Trim(l.substr(0, l.find('=')));
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return char(std::tolower(c)); });
            if (l.find('=') != std::string::npos && key == "eye_offset." + name) {
                l = line;
                found = true;
            }
        }
        if (!found) {
            lines.push_back("; debug menu, SEAT > eye offsets of " + name + " (up forward left)");
            lines.push_back(line);
        }
        summary += ' ';
        summary += line;
    }
    for (const auto& page : Pages()) {
        for (const auto& row : page.rows) {
            if (!row.key) {
                continue;
            }
            char value[96];
            const int eye = std::strcmp(row.key, "eye_up") == 0        ? 0
                            : std::strcmp(row.key, "eye_forward") == 0 ? 1
                            : std::strcmp(row.key, "eye_left") == 0    ? 2
                                                                       : -1;
            if (eye >= 0) {
                std::snprintf(value, sizeof value, "%s=%.6g", row.key, double(defaults[size_t(eye)]));
            } else if (row.kind == Kind::Toggle) {
                std::snprintf(value, sizeof value, "%s=%d", row.key, row.get() > 0.5f ? 1 : 0);
            } else {
                std::snprintf(value, sizeof value, "%s=%.6g", row.key, double(row.get()));
            }
            bool found = false;
            for (auto& line : lines) {
                const auto eq = line.find('=');
                if (eq == std::string::npos) {
                    continue;
                }
                std::string key = Trim(line.substr(0, eq));
                std::transform(key.begin(), key.end(), key.begin(),
                               [](unsigned char c) { return char(std::tolower(c)); });
                if (key == row.key) {
                    line = value;
                    found = true;
                }
            }
            if (!found) {
                lines.push_back(std::string("; debug menu, ") + page.name + " > " + row.label);
                lines.push_back(value);
            }
            summary += ' ';
            summary += value;
        }
    }
    std::ofstream out(path, std::ios::trunc);
    for (const auto& line : lines) {
        out << line << "\r\n";
    }
    out.flush();
    runtime_vr_logt("menu", "Saved to vr.ini%s:%s", out ? "" : " (WRITING FAILED)",
                    summary.c_str());
}

// A row's new value (sliders: on the step grid, within the range), live, logged, saved later.
void SetRow(int page, const Row& row, float value, const char* how) {
    auto& s = S();
    if (row.kind == Kind::Slider) {
        value = row.min + std::round((value - row.min) / row.step) * row.step;
        value = std::clamp(value, row.min, row.max);
    }
    char before[64], after[64];
    ValueText(row, before, sizeof before);
    if (row.kind != Kind::Action && std::fabs(value - row.get()) < 1e-4f) {
        return;
    }
    row.set(value);
    menu.dirty = true;
    if (row.kind == Kind::Action) {
        runtime_vr_logt("menu", "%s > %s (%s)", Pages()[size_t(page)].name, row.label, how);
    } else {
        ValueText(row, after, sizeof after);
        runtime_vr_logt("menu", "%s > %s: %s -> %s (%s)%s", Pages()[size_t(page)].name, row.label,
                        before, after, how,
                        row.restart ? "; takes effect at the next start" : "");
    }
    if (row.key || (row.kind == Kind::Action && std::strcmp(row.label, "MARK") != 0)) {
        s.ini_changed_ms.store(NowMs()); // saved a second after the last change
    }
}

// --- Layout (panel pixels) --------------------------------------------------------------------

constexpr int HeaderH = 64, TabY = 72, TabH = 52, TabX = 24, TabGap = 12;
constexpr int RowsY = 136, RowH = 39, RowX = 16, RowW = int(MenuW) - 32;
constexpr int MinusX = 560, PlusX = 948, ButtonW = 60, BarX = 628, BarW = 312;
constexpr int PillX = 860, PillW = 140, ActionX = 640, ActionW = 360;
constexpr int TipY = 652;

int TabWidth() {
    const int n = int(Pages().size());
    return (int(MenuW) - 2 * TabX - (n - 1) * TabGap) / n;
}

Hit HitTest(float x, float y) {
    Hit h;
    if (y >= TabY && y < TabY + TabH) {
        const int w = TabWidth();
        for (int i = 0; i < int(Pages().size()); ++i) {
            const int x0 = TabX + i * (w + TabGap);
            if (x >= x0 && x < x0 + w) {
                h.tab = i;
            }
        }
        return h;
    }
    const auto visible = VisibleRows(menu.page);
    const int slot = int(std::floor((y - RowsY) / RowH));
    if (y < RowsY || slot < 0 || slot >= int(visible.size()) || x < RowX || x >= RowX + RowW) {
        return h;
    }
    h.row = visible[size_t(slot)];
    const Row& row = Pages()[size_t(menu.page)].rows[size_t(h.row)];
    if (row.kind == Kind::Slider) {
        if (x >= MinusX && x < MinusX + ButtonW) {
            h.part = 1;
        } else if (x >= PlusX && x < PlusX + ButtonW) {
            h.part = 2;
        } else if (x >= BarX && x < BarX + BarW) {
            h.part = 3;
        }
    } else if (row.kind == Kind::Toggle || row.kind == Kind::Action) {
        h.part = 4;
    }
    return h;
}

// --- Drawing (GDI into a DIB section) ---------------------------------------------------------

#ifdef _WIN32
constexpr COLORREF ColBack = RGB(27, 31, 39), ColHeader = RGB(16, 19, 25), ColText = RGB(236, 240, 245),
                   ColDim = RGB(150, 160, 175), ColHover = RGB(44, 52, 68), ColTab = RGB(40, 46, 58),
                   ColTabOn = RGB(47, 111, 222), ColButton = RGB(58, 65, 82),
                   ColButtonHover = RGB(82, 94, 120), ColOn = RGB(47, 175, 105),
                   ColOff = RGB(88, 95, 110), ColBar = RGB(47, 111, 222), ColTip = RGB(18, 22, 30),
                   ColAccent = RGB(255, 196, 64);

bool MenuGdi() {
    auto& m = menu;
    if (m.dc) {
        return true;
    }
    m.dc = CreateCompatibleDC(nullptr);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = LONG(MenuW);
    info.bmiHeader.biHeight = -LONG(MenuH); // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    m.bitmap = m.dc ? CreateDIBSection(m.dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!m.dc || !m.bitmap || !bits) {
        runtime_vr_logt("menu", "Debug menu off: GDI drawing surface failed (error %lu)",
                        (unsigned long)GetLastError());
        return false;
    }
    m.bits = static_cast<uint32_t*>(bits);
    SelectObject(m.dc, m.bitmap);
    const auto font = [](int height, int weight) {
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    m.font_title = font(34, FW_SEMIBOLD);
    m.font_row = font(28, FW_NORMAL);
    m.font_small = font(23, FW_NORMAL);
    SetBkMode(m.dc, TRANSPARENT);
    return true;
}

void Fill(int x, int y, int w, int h, COLORREF c) {
    SetDCBrushColor(menu.dc, c);
    const RECT r{x, y, x + w, y + h};
    FillRect(menu.dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void Text(int x, int y, int w, int h, const char* text, COLORREF c, HFONT font, UINT format) {
    SelectObject(menu.dc, font);
    SetTextColor(menu.dc, c);
    RECT r{x, y, x + w, y + h};
    DrawTextA(menu.dc, text, -1, &r, format | DT_NOPREFIX);
}

constexpr UINT Left = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS;
constexpr UINT Centre = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS;
constexpr UINT Right = DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS;

bool DrawMenu() {
    auto& m = menu;
    if (!MenuGdi()) {
        return false;
    }
    const auto& pages = Pages();
    const Page& page = pages[size_t(m.page)];
    Fill(0, 0, MenuW, MenuH, ColBack);
    Fill(0, 0, MenuW, HeaderH, ColHeader);
    Text(24, 0, 600, HeaderH, "CTR NF VR  debug menu", ColText, m.font_title, Left);
    Text(560, 0, int(MenuW) - 584, HeaderH, VR_BUILD_ID, ColDim, m.font_small, Right);

    const int tab_w = TabWidth();
    for (int i = 0; i < int(pages.size()); ++i) {
        const int x0 = TabX + i * (tab_w + TabGap);
        const bool on = i == m.page, hover = m.hover.tab == i;
        Fill(x0, TabY, tab_w, TabH, on ? ColTabOn : hover ? ColButtonHover : ColTab);
        Text(x0, TabY, tab_w, TabH, pages[size_t(i)].name, ColText, m.font_row, Centre);
    }

    const auto visible = VisibleRows(m.page);
    for (int slot = 0; slot < int(visible.size()); ++slot) {
        const int index = visible[size_t(slot)];
        const Row& row = page.rows[size_t(index)];
        const int y = RowsY + slot * RowH;
        const bool hover = m.hover.row == index;
        if (hover) {
            Fill(RowX, y, RowW, RowH - 4, ColHover);
        }
        const COLORREF label_col = row.dev ? ColDim : ColText;
        int label_w = (row.kind == Kind::Readout ? 330 : MinusX - 40);
        char label[96];
        std::snprintf(label, sizeof label, "%s%s", row.label, row.restart ? " (next start)" : "");
        if (row.kind == Kind::Action) {
            label_w = ActionX - 40;
        }
        Text(RowX + 12, y, label_w, RowH - 4, label, label_col, m.font_row, Left);
        char value[128];
        ValueText(row, value, sizeof value);
        switch (row.kind) {
        case Kind::Toggle: {
            const bool on = row.get() > 0.5f;
            Fill(PillX, y + 6, PillW, RowH - 16, on ? ColOn : ColOff);
            Text(PillX, y + 6, PillW, RowH - 16, value, ColText, m.font_row, Centre);
            break;
        }
        case Kind::Slider: {
            const bool minus = hover && m.hover.part == 1, plus = hover && m.hover.part == 2;
            Fill(MinusX, y + 4, ButtonW, RowH - 12, minus ? ColButtonHover : ColButton);
            Text(MinusX, y + 2, ButtonW, RowH - 12, "-", ColText, m.font_title, Centre);
            Fill(PlusX, y + 4, ButtonW, RowH - 12, plus ? ColButtonHover : ColButton);
            Text(PlusX, y + 2, ButtonW, RowH - 12, "+", ColText, m.font_title, Centre);
            const float f = std::clamp((row.get() - row.min) / (row.max - row.min), 0.0f, 1.0f);
            Fill(BarX + 8, y + RowH - 12, BarW - 16, 4, ColButton);
            Fill(BarX + 8, y + RowH - 12, int(float(BarW - 16) * f), 4, ColBar);
            Text(BarX, y, BarW, RowH - 12, value, hover && m.hover.part == 3 ? ColAccent : ColText,
                 m.font_row, Centre);
            break;
        }
        case Kind::Action:
            Fill(ActionX, y + 4, ActionW, RowH - 12, hover ? ColButtonHover : ColButton);
            Text(ActionX, y + 4, ActionW, RowH - 12, row.label, ColText, m.font_row, Centre);
            break;
        case Kind::Readout:
            Text(RowX + 350, y, RowW - 362, RowH - 4, value, ColText, m.font_row, Left);
            break;
        }
    }

    Fill(0, TipY, MenuW, int(MenuH) - TipY, ColTip);
    const char* tip =
        "Point the right controller at a row. Trigger: choose. Right stick left/right: smaller / "
        "bigger. B: close. Changes are saved by themselves.";
    if (m.hover.tab >= 0) {
        tip = pages[size_t(m.hover.tab)].tip;
    } else if (m.hover.row >= 0) {
        tip = page.rows[size_t(m.hover.row)].tip;
    }
    SelectObject(m.dc, m.font_small);
    SetTextColor(m.dc, ColDim);
    RECT r{24, TipY + 12, LONG(MenuW) - 24, LONG(MenuH) - 8};
    DrawTextA(m.dc, tip, -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
    GdiFlush();

    // BGRX -> the swapchain's byte order, opaque.
    const bool rgba = S().format == vk::Format::eR8G8B8A8Srgb;
    m.pixels.resize(size_t(MenuW) * MenuH);
    for (size_t i = 0; i < m.pixels.size(); ++i) {
        const uint32_t p = m.bits[i];
        m.pixels[i] = rgba ? (0xff000000u | ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff))
                           : (0xff000000u | p);
    }
    return true;
}
#else
bool DrawMenu() {
    return false; // Windows only (GDI)
}
#endif

// --- Upload into the OpenXR swapchains (queue 1, as CopyLatest) ------------------------------

bool Upload(XrSwapchain swapchain, const std::vector<XrSwapchainImageVulkanKHR>& images,
            uint32_t width, uint32_t height, const uint32_t* pixels, const char* what) {
    auto& s = S();
    auto& m = menu;
    std::memcpy(m.mapped, pixels, size_t(width) * height * 4);
    uint32_t index = 0;
    XrResult r;
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrAcquireSwapchainImage (menu)");
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        r = s.api.AcquireSwapchainImage(swapchain, &acquire, &index);
    }
    if (XR_FAILED(r) || index >= images.size()) {
        runtime_vr_logt("menu", "Debug menu off: acquiring the %s image failed: %s", what,
                        ResultName(r).c_str());
        return false;
    }
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = ImageWaitNs;
    int tries = 0;
    do {
        Guard guard("xrWaitSwapchainImage (menu)");
        r = s.api.WaitSwapchainImage(swapchain, &wait);
    } while (r == XR_TIMEOUT_EXPIRED && ++tries < ImageWaitTries && !s.quit.load());
    if (r != XR_SUCCESS) {
        // Acquired but not waited: the swapchain cannot be used again.
        runtime_vr_logt("menu", "Debug menu off: waiting for the %s image: %s", what,
                        ResultName(r).c_str());
        return false;
    }
    const vk::Image target{images[index].image};
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    bool ok = m.cmd.reset() == vk::Result::eSuccess &&
              m.cmd.begin(vk::CommandBufferBeginInfo{
                  .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}) == vk::Result::eSuccess;
    if (ok) {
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
        m.cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                              vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, to_dst);
        const vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        m.cmd.copyBufferToImage(m.staging, target, vk::ImageLayout::eTransferDstOptimal, region);
        const vk::ImageMemoryBarrier to_color{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        m.cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                              vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, to_color);
        ok = m.cmd.end() == vk::Result::eSuccess;
    }
    if (ok) {
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &m.cmd};
        std::scoped_lock lock{queue_mutex};
        ok = s.queue.submit(submit, m.fence) == vk::Result::eSuccess;
    }
    bool done = false;
    if (ok) {
        vk::Result fr = vk::Result::eTimeout;
        for (int i = 0; i < FenceWaitTries && fr == vk::Result::eTimeout; ++i) {
            fr = s.device.waitForFences(m.fence, VK_TRUE, FenceWaitNs);
        }
        done = fr == vk::Result::eSuccess && s.device.resetFences(m.fence) == vk::Result::eSuccess;
        if (fr != vk::Result::eSuccess) {
            // The fence may still be in use: no more menu uploads this run.
            runtime_vr_logt("menu", "Debug menu off: the %s upload did not finish (%s)", what,
                            vk::to_string(fr).c_str());
        }
    } else {
        runtime_vr_logt("menu", "Debug menu off: the %s upload could not be recorded or submitted",
                        what);
    }
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrReleaseSwapchainImage (menu)");
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        r = s.api.ReleaseSwapchainImage(swapchain, &release);
    }
    if (XR_FAILED(r)) {
        runtime_vr_logt("menu", "Debug menu off: releasing the %s image: %s", what,
                        ResultName(r).c_str());
        return false;
    }
    return done;
}

// --- Set up (renderer init thread, from DeviceReady, after CreateControls) --------------------

bool CreateMenuSwapchain(uint32_t width, uint32_t height, XrSwapchain& out,
                         std::vector<XrSwapchainImageVulkanKHR>& images) {
    auto& s = S();
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                      XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = int64_t(s.format);
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    XrResult r;
    {
        std::scoped_lock lock{queue_mutex};
        Guard guard("xrCreateSwapchain (menu)");
        r = s.api.CreateSwapchain(s.session, &info, &out);
    }
    if (XR_FAILED(r)) {
        runtime_vr_logt("menu", "Debug menu off: xrCreateSwapchain %ux%u: %s", width, height,
                        ResultName(r).c_str());
        out = XR_NULL_HANDLE;
        return false;
    }
    uint32_t count = 0;
    if (XR_FAILED(s.api.EnumerateSwapchainImages(out, 0, &count, nullptr)) || count == 0) {
        runtime_vr_logt("menu", "Debug menu off: the swapchain has no images");
        return false;
    }
    images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (XR_FAILED(s.api.EnumerateSwapchainImages(
            out, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
        runtime_vr_logt("menu", "Debug menu off: xrEnumerateSwapchainImages failed");
        return false;
    }
    return true;
}

void CreateMenu(vk::PhysicalDevice physical) {
    auto& s = S();
    auto& m = menu;
#ifndef _WIN32
    (void)physical;
    runtime_vr_logt("menu", "Debug menu off: Windows only");
    return;
#else
    if (!controls.ready || controls.aim_space == XR_NULL_HANDLE) {
        runtime_vr_logt("menu", "Debug menu off: no controllers or no laser pose");
        return;
    }
    if (!CreateMenuSwapchain(MenuW, MenuH, m.panel, m.panel_images) ||
        !CreateMenuSwapchain(DotPx, DotPx, m.dot, m.dot_images)) {
        return;
    }
    const vk::DeviceSize size = vk::DeviceSize(MenuW) * MenuH * 4;
    auto [br, buffer] = s.device.createBuffer(vk::BufferCreateInfo{
        .size = size,
        .usage = vk::BufferUsageFlagBits::eTransferSrc,
        .sharingMode = vk::SharingMode::eExclusive,
    });
    if (br != vk::Result::eSuccess) {
        runtime_vr_logt("menu", "Debug menu off: staging buffer: %s", vk::to_string(br).c_str());
        return;
    }
    m.staging = buffer;
    const auto req = s.device.getBufferMemoryRequirements(buffer);
    const auto memory = physical.getMemoryProperties();
    const auto want =
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    }
    if (type == UINT32_MAX) {
        runtime_vr_logt("menu", "Debug menu off: no host-visible memory for the staging buffer");
        return;
    }
    auto [mr, mem] = s.device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    });
    if (mr != vk::Result::eSuccess || s.device.bindBufferMemory(buffer, mem, 0) != vk::Result::eSuccess) {
        runtime_vr_logt("menu", "Debug menu off: staging memory");
        return;
    }
    m.staging_memory = mem;
    auto [pr, mapped] = s.device.mapMemory(mem, 0, size);
    if (pr != vk::Result::eSuccess || !mapped) {
        runtime_vr_logt("menu", "Debug menu off: mapping the staging memory failed");
        return;
    }
    m.mapped = static_cast<uint8_t*>(mapped);
    auto [cr, cmds] = s.device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = s.pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = 1,
    });
    auto [fr, fence] = s.device.createFence(vk::FenceCreateInfo{});
    if (cr != vk::Result::eSuccess || cmds.empty() || fr != vk::Result::eSuccess) {
        runtime_vr_logt("menu", "Debug menu off: command buffer or fence");
        return;
    }
    m.cmd = cmds[0];
    m.fence = fence;
    m.ready = true;
    runtime_vr_logt("menu", "Debug menu ready: left trigger + B opens and closes it (B closes), "
                            "right controller points, right trigger chooses, right stick steps; "
                            "developer rows %s",
                    s.menu_dev.load() ? "shown" : "hidden");
#endif
}

// --- VR thread --------------------------------------------------------------------------------

XrVector3f Rotate(const XrQuaternionf& q, XrVector3f v) {
    // t = 2 (q x v); v' = v + w t + q x t
    const float tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z),
                tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

XrVector3f Add(XrVector3f a, XrVector3f b, float k = 1.0f) {
    return {a.x + b.x * k, a.y + b.y * k, a.z + b.z * k};
}

float Dot3(XrVector3f a, XrVector3f b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

XrVector3f Cross3(XrVector3f a, XrVector3f b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

bool Norm3(XrVector3f& v) {
    const float n = std::sqrt(Dot3(v, v));
    if (!(n > 1e-5f)) {
        return false;
    }
    v = {v.x / n, v.y / n, v.z / n};
    return true;
}

// The rotation with these axes as its columns (right-handed).
XrQuaternionf FromAxes(XrVector3f x, XrVector3f y, XrVector3f z) {
    const float m00 = x.x, m01 = y.x, m02 = z.x, m10 = x.y, m11 = y.y, m12 = z.y, m20 = x.z,
                m21 = y.z, m22 = z.z;
    XrQuaternionf q;
    const float trace = m00 + m11 + m22;
    if (trace > 0) {
        const float k = 0.5f / std::sqrt(trace + 1.0f);
        q = {(m21 - m12) * k, (m02 - m20) * k, (m10 - m01) * k, 0.25f / k};
    } else if (m00 > m11 && m00 > m22) {
        const float k = 2.0f * std::sqrt(1.0f + m00 - m11 - m22);
        q = {0.25f * k, (m01 + m10) / k, (m02 + m20) / k, (m21 - m12) / k};
    } else if (m11 > m22) {
        const float k = 2.0f * std::sqrt(1.0f + m11 - m00 - m22);
        q = {(m01 + m10) / k, 0.25f * k, (m12 + m21) / k, (m02 - m20) / k};
    } else {
        const float k = 2.0f * std::sqrt(1.0f + m22 - m00 - m11);
        q = {(m02 + m20) / k, (m12 + m21) / k, 0.25f * k, (m10 - m01) / k};
    }
    return q;
}

// Where the head is (LOCAL space), from the newest located views.
bool HeadPose(XrPosef& head) {
    auto& s = S();
    std::scoped_lock lock{s.head_mutex};
    if (!s.head_valid) {
        return false;
    }
    head.orientation = s.head_views[0].pose.orientation;
    head.position = Add(s.head_views[0].pose.position, s.head_views[1].pose.position);
    head.position = {head.position.x * 0.5f, head.position.y * 0.5f, head.position.z * 0.5f};
    return true;
}

// The panel MenuDistanceM ahead of where the head looks (level), a little below the eyes, facing
// the head. It stays there (does not follow the head) until it is closed.
void PlaceMenu() {
    auto& m = menu;
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    HeadPose(head);
    XrVector3f f = Rotate(head.orientation, {0, 0, -1});
    f.y = 0;
    if (!Norm3(f)) {
        f = {0, 0, -1};
    }
    const float yaw = std::atan2(-f.x, -f.z); // the panel's +z (its front) toward the head
    m.pose.orientation = {0, std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
    m.pose.position = Add(Add(head.position, f, MenuDistanceM), {0, -MenuDropM, 0});
}

void OpenMenu() {
    auto& m = menu;
    m.open = true;
    m.dirty = true;
    m.hover = {};
    PlaceMenu();
    runtime_vr_logt("menu", "Debug menu opened (page %s)", Pages()[size_t(m.page)].name);
}

void CloseMenu(const char* how) {
    auto& m = menu;
    m.open = false;
    m.swallow = true; // the game gets the controllers back once everything is let go
    m.aim_valid = m.hit = false;
    runtime_vr_logt("menu", "Debug menu closed (%s)", how);
}

void Click(const Hit& h) {
    auto& m = menu;
    if (h.tab >= 0) {
        if (h.tab != m.page) {
            m.page = h.tab;
            m.hover = {};
            m.dirty = true;
        }
        return;
    }
    if (h.row < 0) {
        return;
    }
    const Row& row = Pages()[size_t(m.page)].rows[size_t(h.row)];
    switch (row.kind) {
    case Kind::Toggle:
        SetRow(m.page, row, row.get() > 0.5f ? 0.0f : 1.0f, "trigger");
        if (row.key && std::strcmp(row.key, "menu_dev") == 0) {
            m.hover = {};
        }
        break;
    case Kind::Slider:
        if (h.part == 1) {
            SetRow(m.page, row, row.get() - row.step, "trigger on -");
        } else if (h.part == 2) {
            SetRow(m.page, row, row.get() + row.step, "trigger on +");
        } else if (h.part == 3) {
            const float f = std::clamp((m.hit_x - float(BarX + 8)) / float(BarW - 16), 0.0f, 1.0f);
            SetRow(m.page, row, row.min + f * (row.max - row.min), "trigger on the bar");
        }
        break;
    case Kind::Action:
        if (h.part == 4) {
            SetRow(m.page, row, 1.0f, "trigger");
        }
        break;
    case Kind::Readout:
        break;
    }
}

// Once per headset frame, from ReadControls. True while the menu has the controllers (open, or
// just closed with something still held): the game then gets nothing from them.
bool MenuInput(bool b, float left_trigger, float trigger, float stick_x, bool any_held,
               XrTime when) {
    auto& s = S();
    auto& m = menu;
    if (!m.ready || m.broken) {
        return false;
    }
    const bool b_edge = b && !m.b_was;
    m.b_was = b;
    // Left trigger (or grip) held together with B, in either order: the moment both are down.
    const bool chord = b && left_trigger >= 0.5f;
    const bool chord_edge = chord && !m.chord_was;
    m.chord_was = chord;
    if (b_edge && m.b_logged < 20) {
        ++m.b_logged;
        runtime_vr_logt("menu", "B pressed: left trigger/grip %.2f (%s)", left_trigger,
                        chord ? "opens/closes the menu" : "not held: no menu");
    }
    const bool pulled = m.trigger_was ? trigger > 0.35f : trigger >= 0.6f;
    const bool trigger_edge = pulled && !m.trigger_was;
    m.trigger_was = pulled;
    // Left trigger (or grip) + B: open or close. B alone closes.
    bool just_opened = false;
    if (chord_edge) {
        just_opened = !m.open;
        if (m.open) {
            CloseMenu("left trigger + B");
        } else {
            OpenMenu();
        }
    } else if (b_edge && m.open) {
        CloseMenu("B");
    }
    if (!m.open) {
        if (m.swallow && !any_held && !b && trigger < 0.1f && left_trigger < 0.1f) {
            m.swallow = false;
        }
        return m.swallow;
    }

    // The laser: the right controller's aim pose against the panel's plane.
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need =
        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    m.aim_valid = XR_SUCCEEDED(s.api.LocateSpace(controls.aim_space, s.space, when, &loc)) &&
                  (loc.locationFlags & need) == need;
    m.hit = false;
    Hit hover;
    if (m.aim_valid) {
        m.aim = loc.pose;
        const XrVector3f dir = Rotate(loc.pose.orientation, {0, 0, -1});
        const XrVector3f n = Rotate(m.pose.orientation, {0, 0, 1});
        const XrVector3f right = Rotate(m.pose.orientation, {1, 0, 0});
        const XrVector3f up = Rotate(m.pose.orientation, {0, 1, 0});
        const float facing = Dot3(dir, n);
        if (facing < -1e-3f) {
            const XrVector3f to = Add(m.pose.position, loc.pose.position, -1.0f);
            const float t = Dot3(to, n) / facing;
            const XrVector3f at = Add(loc.pose.position, dir, t);
            const XrVector3f d = Add(at, m.pose.position, -1.0f);
            const float height = MenuWidthM * float(MenuH) / float(MenuW);
            const float u = Dot3(d, right) / MenuWidthM + 0.5f;
            const float v = 0.5f - Dot3(d, up) / height;
            if (t > 0 && u >= 0 && u <= 1 && v >= 0 && v <= 1) {
                m.hit = true;
                m.hit_t = t;
                m.hit_x = u * float(MenuW);
                m.hit_y = v * float(MenuH);
                hover = HitTest(m.hit_x, m.hit_y);
            }
        }
    }
    if (!(hover == m.hover)) {
        // The bar's value text lights up while pointed at: only the part matters for the drawing.
        m.hover = hover;
        m.dirty = true;
    }
    if (trigger_edge && m.hit && !just_opened) {
        Click(m.hover);
    }

    // Right stick left/right: one step at once, then every NudgeRepeatMs while held.
    const int dir = stick_x > 0.6f ? 1 : stick_x < -0.6f ? -1 : 0;
    const int64_t now = NowMs();
    if (dir == 0) {
        m.nudge_dir = 0;
    } else if (m.hover.row >= 0 && (dir != m.nudge_dir || now >= m.nudge_next_ms)) {
        const bool first = dir != m.nudge_dir;
        const Row& row = Pages()[size_t(m.page)].rows[size_t(m.hover.row)];
        if (row.kind == Kind::Slider) {
            SetRow(m.page, row, row.get() + float(dir) * row.step, "right stick");
        } else if (row.kind == Kind::Toggle && first) {
            SetRow(m.page, row, dir > 0 ? 1.0f : 0.0f, "right stick");
        }
        m.nudge_dir = dir;
        m.nudge_next_ms = now + (first ? 350 : NudgeRepeatMs); // a short wait before repeating
    }
    return true;
}

// Every headset frame (Frame): the PERF page's numbers, once a second.
void MenuNoteFrame(int64_t waited_ms) {
    auto& s = S();
    auto& m = menu;
    ++m.frames;
    m.wait_ms_total += uint64_t(std::max<int64_t>(waited_ms, 0));
    const uint64_t mirrored = s.mirrored_total.load(std::memory_order_relaxed);
    if (mirrored == m.mirrored_last) {
        ++m.repeats;
    }
    m.mirrored_last = mirrored;
    const int64_t now = NowMs();
    if (!m.perf_since) {
        m.perf_since = now;
        m.mirrored_mark = mirrored;
        m.waited_mark = s.pace_waited_total.load();
        m.timeouts_mark = s.pace_timeouts_total.load();
        m.frames = m.repeats = m.wait_ms_total = 0;
        s.pair_us_sum.exchange(0);
        s.pair_count.exchange(0);
        s.pair_us_max.exchange(0);
        return;
    }
    const int64_t span = now - m.perf_since;
    if (span < 1000) {
        return;
    }
    const double sec = double(span) / 1000.0;
    Perf& p = m.perf;
    p.valid = true;
    p.headset_fps = double(m.frames) / sec;
    p.wait_ms = m.frames ? double(m.wait_ms_total) / double(m.frames) : 0.0;
    p.pictures = double(mirrored - m.mirrored_mark) / sec;
    p.repeat_pct = m.frames ? 100.0 * double(m.repeats) / double(m.frames) : 0.0;
    const uint64_t pairs = s.pair_count.exchange(0), us = s.pair_us_sum.exchange(0);
    const uint64_t max = s.pair_us_max.exchange(0);
    p.pair_avg_ms = pairs ? double(us) / double(pairs) / 1000.0 : 0.0;
    p.pair_max_ms = double(max) / 1000.0;
    const uint64_t waited = s.pace_waited_total.load(), timeouts = s.pace_timeouts_total.load();
    p.pace_waits = waited - m.waited_mark;
    p.pace_timeouts = timeouts - m.timeouts_mark;
    m.waited_mark = waited;
    m.timeouts_mark = timeouts;
    m.mirrored_mark = mirrored;
    m.frames = m.repeats = m.wait_ms_total = 0;
    m.perf_since = now;
    if (m.open && (std::strcmp(Pages()[size_t(m.page)].name, "PERF") == 0 ||
                   std::strcmp(Pages()[size_t(m.page)].name, "HANDS") == 0)) {
        m.dirty = true; // readouts once a second
    }
}

XrCompositionLayerQuad MenuQuad(XrSwapchain swapchain, uint32_t w, uint32_t h, XrPosef pose,
                                XrExtent2Df size) {
    XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
    q.layerFlags = 0;
    q.space = S().space;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = swapchain;
    q.subImage.imageRect = {{0, 0}, {int32_t(w), int32_t(h)}};
    q.subImage.imageArrayIndex = 0;
    q.pose = pose;
    q.size = size;
    return q;
}

// Before xrEndFrame: the panel, the laser beam and its dot, drawn and uploaded when something on
// the panel changed. Returns how many of out[] to add on top of the game's layers.
int MenuLayers(std::array<XrCompositionLayerQuad, 3>& out) {
    auto& m = menu;
    if (S().menu_dirty.exchange(false)) {
        m.dirty = true; // e.g. another driver's eye offsets
    }
    if (!m.ready || m.broken || !m.open) {
        return 0;
    }
    if (!m.dot_shown) {
        std::vector<uint32_t> dot(size_t(DotPx) * DotPx);
        // Light cyan (64, 208, 255), in the swapchain's byte order, opaque.
        const bool rgba = S().format == vk::Format::eR8G8B8A8Srgb;
        std::fill(dot.begin(), dot.end(), rgba ? 0xffffd040u : 0xff40d0ffu);
        if (!Upload(m.dot, m.dot_images, DotPx, DotPx, dot.data(), "laser")) {
            m.broken = true;
            return 0;
        }
        m.dot_shown = true;
    }
    if (m.dirty || !m.panel_shown) {
        m.dirty = false;
        if (!DrawMenu() || !Upload(m.panel, m.panel_images, MenuW, MenuH, m.pixels.data(), "panel")) {
            m.broken = true;
            return 0;
        }
        m.panel_shown = true;
    }
    int n = 0;
    out[size_t(n++)] = MenuQuad(m.panel, MenuW, MenuH, m.pose,
                                {MenuWidthM, MenuWidthM * float(MenuH) / float(MenuW)});
    if (m.aim_valid) {
        // The beam: a 3 mm strip from the controller along the ray (to the panel, or 1.5 m),
        // turned about the ray to face the head.
        const XrVector3f dir = Rotate(m.aim.orientation, {0, 0, -1});
        const float length = m.hit ? m.hit_t : 1.5f;
        const XrVector3f mid = Add(m.aim.position, dir, length * 0.5f);
        XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
        HeadPose(head);
        XrVector3f z = Add(head.position, mid, -1.0f);
        z = Add(z, dir, -Dot3(z, dir));
        if (Norm3(z) && length > 0.02f) {
            XrVector3f x = Cross3(dir, z);
            if (Norm3(x)) {
                const XrPosef beam{FromAxes(x, dir, z), mid};
                out[size_t(n++)] = MenuQuad(m.dot, DotPx, DotPx, beam, {0.003f, length});
            }
        }
        if (m.hit) {
            const XrVector3f front = Rotate(m.pose.orientation, {0, 0, 1});
            const XrPosef dot{m.pose.orientation,
                              Add(Add(m.aim.position, dir, m.hit_t), front, 0.003f)};
            out[size_t(n++)] = MenuQuad(m.dot, DotPx, DotPx, dot, {0.012f, 0.012f});
        }
    }
    return n;
}
