// OpenXR host for the Steam Frame (SM3DL_VR builds). The game's own window and flat rendering
// carry on as before; this adds a headset thread that draws the live table replay
// (src/vr_live_gpu.inc) into the eyes.
//
// - Binding: XR_KHR_vulkan_enable2. SDL_GPU's Vulkan instance and device are made by the runtime
//   (xrCreateVulkanInstanceKHR, xrGetVulkanGraphicsDevice2KHR, xrCreateVulkanDeviceKHR) through a
//   small pinned SDL patch (tools/sdl_xr.py), so the game, its window and the eyes share one device
//   and one queue. The swapchain images are wrapped as SDL textures. SDL's submit lock is held
//   around the OpenXR calls that may use the queue (begin and end frame, acquire and release).
// - Pacing: xrWaitFrame. The title runs at 90 Hz (its per-app SteamVR rate, set before launch) and
//   draws both eyes every display frame. eye_rate = 60 at a 120 Hz display still draws fresh eyes
//   every other frame and resubmits the layer between, for comparison. The eyes are submitted
//   before the images are released, and released before xrEndFrame.
// - Standby (SYNCHRONIZED without shouldRender) and focus loss: no eyes, no input, the game waits
//   at the top of its next dispatch (vr_camera.cpp), and the loop keeps polling.
// - The play area: in the play space (LOCAL, recentred on a View hold), centred table_distance in
//   front of the head with its top table_height below it. The level sits on it at table_scale
//   metres per 1000 game units, centred on the game camera's target (its height on the ground the
//   target has been on, so jumps don't bob the world) and turned so the game camera looks away from
//   you (all smoothed). It's drawn in full out to view_radius from the centre and fades into the
//   game's sky over fade_width past that, and below view_below and above view_above
//   (src/vr_fade.hlsl); nothing past the fade is drawn. The sky stays at infinity around the head.
//
// Settings: <data dir>/vr.ini (key=value; only the keys you change are written), each overridable
// with SM3DL_VR_<KEY>. Diagnostics (one-shot diag.env only): SM3DL_VR_FORCE_RENDER=1 draws in
// standby from a synthetic seated head and keeps the game running (with SM3DL_VR_FORCE_FILE=<path>,
// the eyes only while that file exists, so the standby rendering stays short); SM3DL_VR_DIAG_VIEWS=
// "<seconds>:<yaw>:<x>:<y>:<z>:<name>,..." (seconds from the first table view) moves that synthetic
// head and writes both eyes to
// SM3DL_VR_DUMP_DIR as <name>_eye0.png and <name>_eye1.png. SM3DL_VR_XR=0 turns the headset off.
#include "frontend/frontend.h"
#include "log.h"
#include "vr_live.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <deque>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if SM3DL_VR_XR
#include "sm3dl_sdl_xr.h"
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <csignal>
#ifdef __linux__
#include <pthread.h>
#endif
#include <ctime>
#endif

namespace sm3dl_vr {
int vr_play_state(); // src/vr_camera.cpp: 1 play in a course, 0 a 3D scene that isn't play, -1 unknown

#if !SM3DL_VR_XR
// no OpenXR in this build (the desktop research build): the headset never starts
void xr_before_device() {}
void xr_start(SDL_GPUDevice *) {}
bool xr_input(frontend::Input &) { return false; }
void xr_hold_game() {}
int xr_game_frames() { return 60; }
// the play area's defaults (view_radius 0.7 and fade_width 0.25 at table_scale 0.25) plus the margin
float xr_wake_units() { return (0.7f + 0.25f) / 0.25f * 1000 + 600; }
#else

namespace {

constexpr double kPi = 3.14159265358979323846;

// ---- settings (settings-standard.md key names where they apply) ----
struct Settings {
    float table_distance = 0.7f; // metres from the recentred head to the play area's centre
    float table_height = -0.5f;  // metres from the head to the table top (below it)
    float table_scale = 0.25f;   // metres per 1000 game units (Mario is about 100 units tall)
    float view_radius = 0.7f;    // metres from the centre that the level is drawn in full
    float fade_width = 0.25f;    // metres past view_radius (and view_below and view_above) it fades out over
    float view_below = 0.6f;     // metres below the table top before the level starts to fade
    float view_above = 0.4f;     // metres above the table top before it starts to fade
    int view_fade = 1;           // 1: fade the level out past those; 0: draw it all (diagnostics)
    float table_yaw = 0;         // degrees, on top of the game camera's heading
    int eye_size = 1728;         // pixels, square, clamped to the runtime's limit (next launch)
    int eye_rate = 0;            // 0: fresh eyes every display frame; 60: every other frame at 120 Hz
    int game_frames = 30;        // guest frames drawn a second while the headset is on (30 or 60)
    int motion_interp = 1;       // 1: scene motion blended between game frames at the display rate; 0: steps
    int snap_angle = 30;
    float snap_ease = 0.08f;     // seconds: a table turn starts fast and eases into place (time constant); 0 snaps
    int move_relative = 1;       // 1: the left stick moves Mario relative to where you stand; 0: to the game camera
    int hud_mode = 0;            // 0 floating: the course HUD's groups between you and the play area;
                                 // 1 monitor: the whole top screen on a small monitor on its far side; 2 off
    float hud_range = 0.6f;      // metres from the recentred head to the floating HUD
    float hud_pitch = 12.0f;     // degrees below straight ahead to the HUD's top edge
    float hud_scale = 1.0f;      // 1: 1.1 mrad per 3DS pixel (digits about 1 degree tall, whatever hud_range)
    int cutscenes = 0;           // 0 cinema: 3D scenes that aren't play (cutscenes, the course intro, the
                                 // world map, the title) on the theatre screen; 1 immersive: on the table
    float cinema_distance = 3.0f;    // metres from the head to the theatre screen
    float cinema_width = 3.6f;       // metres, the screen's width (5:3, the top screen's shape)
    float cinema_separation = 0.064f; // metres apart the eyes' pictures are on the screen far away (0: flat)
} cfg;
const char *HUD_MODES[] = {"floating", "monitor", "off"};
const char *CUTSCENE_MODES[] = {"cinema", "immersive"};
std::set<std::string> edited;
std::filesystem::path cfg_path;
std::mutex cfg_lock;
double cfg_dirty_at = 0;

const char *KEYS[] = {"table_distance", "table_height", "table_scale", "view_radius", "fade_width", "view_below", "view_above",
                      "view_fade", "table_yaw", "eye_size", "eye_rate", "game_frames", "motion_interp", "snap_angle", "snap_ease", "move_relative", "hud_mode", "hud_range",
                      "hud_pitch", "hud_scale", "cutscenes", "cinema_distance",
                      "cinema_width", "cinema_separation"};

void set_key(const std::string &k, const std::string &v) {
    float f = std::strtof(v.c_str(), nullptr);
    if (k == "table_distance") cfg.table_distance = std::clamp(f, 0.2f, 3.0f);
    else if (k == "table_height") cfg.table_height = std::clamp(f, -1.5f, 0.5f);
    else if (k == "table_scale") cfg.table_scale = std::clamp(f, 0.02f, 10.0f);
    else if (k == "view_radius") cfg.view_radius = std::clamp(f, 0.1f, 3.0f);
    else if (k == "fade_width") cfg.fade_width = std::clamp(f, 0.02f, 1.0f);
    else if (k == "view_below") cfg.view_below = std::clamp(f, 0.0f, 3.0f);
    else if (k == "view_above") cfg.view_above = std::clamp(f, 0.0f, 3.0f);
    else if (k == "view_fade") cfg.view_fade = int(f) ? 1 : 0;
    else if (k == "table_yaw") cfg.table_yaw = std::fmod(f, 360.0f);
    else if (k == "eye_size") cfg.eye_size = std::clamp(int(f), 256, 4096);
    else if (k == "eye_rate") cfg.eye_rate = int(f) == 60 ? 60 : 0;
    else if (k == "game_frames") cfg.game_frames = int(f) == 60 ? 60 : 30;
    else if (k == "motion_interp") cfg.motion_interp = f != 0;
    else if (k == "snap_angle") cfg.snap_angle = std::clamp(int(f), 5, 90);
    else if (k == "snap_ease") cfg.snap_ease = std::clamp(f, 0.0f, 1.0f);
    else if (k == "move_relative") cfg.move_relative = int(f) ? 1 : 0;
    else if (k == "hud_mode") {
        for (int m = 0; m < 3; m++)
            if (v.find(HUD_MODES[m]) != std::string::npos) cfg.hud_mode = m;
    } else if (k == "hud_range") cfg.hud_range = std::clamp(f, 0.3f, 2.0f);
    else if (k == "hud_pitch") cfg.hud_pitch = std::clamp(f, -30.0f, 60.0f);
    else if (k == "hud_scale") cfg.hud_scale = std::clamp(f, 0.3f, 3.0f);
    else if (k == "cutscenes") {
        for (int m = 0; m < 2; m++)
            if (v.find(CUTSCENE_MODES[m]) != std::string::npos) cfg.cutscenes = m;
    } else if (k == "cinema_distance") cfg.cinema_distance = std::clamp(f, 0.5f, 20.0f);
    else if (k == "cinema_width") cfg.cinema_width = std::clamp(f, 0.3f, 30.0f);
    else if (k == "cinema_separation") cfg.cinema_separation = std::clamp(f, 0.0f, 0.1f);
}
std::string get_key(const std::string &k) {
    char b[32];
    if (k == "table_distance") std::snprintf(b, sizeof b, "%.3f", cfg.table_distance);
    else if (k == "table_height") std::snprintf(b, sizeof b, "%.3f", cfg.table_height);
    else if (k == "table_scale") std::snprintf(b, sizeof b, "%.4f", cfg.table_scale);
    else if (k == "view_radius") std::snprintf(b, sizeof b, "%.3f", cfg.view_radius);
    else if (k == "fade_width") std::snprintf(b, sizeof b, "%.3f", cfg.fade_width);
    else if (k == "view_below") std::snprintf(b, sizeof b, "%.3f", cfg.view_below);
    else if (k == "view_above") std::snprintf(b, sizeof b, "%.3f", cfg.view_above);
    else if (k == "view_fade") std::snprintf(b, sizeof b, "%d", cfg.view_fade);
    else if (k == "table_yaw") std::snprintf(b, sizeof b, "%.1f", cfg.table_yaw);
    else if (k == "eye_size") std::snprintf(b, sizeof b, "%d", cfg.eye_size);
    else if (k == "eye_rate") std::snprintf(b, sizeof b, "%d", cfg.eye_rate);
    else if (k == "game_frames") std::snprintf(b, sizeof b, "%d", cfg.game_frames);
    else if (k == "motion_interp") std::snprintf(b, sizeof b, "%d", cfg.motion_interp);
    else if (k == "snap_angle") std::snprintf(b, sizeof b, "%d", cfg.snap_angle);
    else if (k == "snap_ease") std::snprintf(b, sizeof b, "%.2f", cfg.snap_ease);
    else if (k == "move_relative") std::snprintf(b, sizeof b, "%d", cfg.move_relative);
    else if (k == "hud_mode") std::snprintf(b, sizeof b, "%s", HUD_MODES[cfg.hud_mode]);
    else if (k == "hud_range") std::snprintf(b, sizeof b, "%.3f", cfg.hud_range);
    else if (k == "hud_pitch") std::snprintf(b, sizeof b, "%.1f", cfg.hud_pitch);
    else if (k == "hud_scale") std::snprintf(b, sizeof b, "%.2f", cfg.hud_scale);
    else if (k == "cutscenes") std::snprintf(b, sizeof b, "%s", CUTSCENE_MODES[cfg.cutscenes]);
    else if (k == "cinema_distance") std::snprintf(b, sizeof b, "%.2f", cfg.cinema_distance);
    else if (k == "cinema_width") std::snprintf(b, sizeof b, "%.2f", cfg.cinema_width);
    else if (k == "cinema_separation") std::snprintf(b, sizeof b, "%.3f", cfg.cinema_separation);
    else b[0] = 0;
    return b;
}

// The actors the game keeps awake (vr_camera.cpp): everything within the fade's outer radius of the
// game camera's target, plus a margin for the anchor's lag behind it, in game units
std::atomic<float> wake_units{(0.7f + 0.25f) / 0.25f * 1000 + 600};
void publish_wake() {
    wake_units.store((cfg.view_radius + cfg.fade_width) / cfg.table_scale * 1000 + 600, std::memory_order_relaxed);
}

void load_settings() {
    const char *dir = std::getenv("SM3DL_DATA_DIR");
    cfg_path = std::filesystem::path(dir ? dir : ".") / "vr.ini";
    std::ifstream in(cfg_path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#' || line[0] == ';') continue;
        set_key(line.substr(0, eq), line.substr(eq + 1));
    }
    // environment overrides: used for this run, never written back
    for (const char *k : KEYS) {
        std::string name = "SM3DL_VR_";
        for (const char *c = k; *c; c++) name += char(std::toupper(static_cast<unsigned char>(*c)));
        if (const char *e = std::getenv(name.c_str())) set_key(k, e);
    }
    std::string s;
    for (const char *k : KEYS) s += std::string(" ") + k + "=" + get_key(k);
    LOG("[vr] settings%s (%s)", s.c_str(), cfg_path.string().c_str());
    publish_wake();
}

// writes the keys changed in the headset, keeping every other line as it was (atomic rename)
void save_settings() {
    std::vector<std::string> lines;
    std::set<std::string> done;
    {
        std::ifstream in(cfg_path);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto eq = line.find('=');
            std::string k = eq == std::string::npos ? "" : line.substr(0, eq);
            if (edited.count(k)) line = k + "=" + get_key(k), done.insert(k);
            lines.push_back(line);
        }
    }
    for (const auto &k : edited)
        if (!done.count(k)) lines.push_back(k + "=" + get_key(k));
    auto tmp = cfg_path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        for (auto &l : lines) out << l << '\n';
    }
    std::error_code ec;
    std::filesystem::rename(tmp, cfg_path, ec);
}

const char *env_or(const char *name, const char *fallback) {
    const char *v = std::getenv(name);
    return v && *v ? v : fallback;
}

double now_s() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
}
double thread_s() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
}

// ---- row-major 4x4 doubles ----
struct M4 {
    double m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};
M4 mul(const M4 &a, const M4 &b) {
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double s = 0;
            for (int k = 0; k < 4; k++) s += a.m[i * 4 + k] * b.m[k * 4 + j];
            r.m[i * 4 + j] = s;
        }
    return r;
}
M4 translate(double x, double y, double z) {
    M4 r;
    r.m[3] = x, r.m[7] = y, r.m[11] = z;
    return r;
}
M4 scale(double x, double y, double z) {
    M4 r;
    r.m[0] = x, r.m[5] = y, r.m[10] = z;
    return r;
}
M4 rot_y(double a) { // x' = c x + s z, z' = -s x + c z
    M4 r;
    double c = std::cos(a), s = std::sin(a);
    r.m[0] = c, r.m[2] = s, r.m[8] = -s, r.m[10] = c;
    return r;
}
M4 rot_x(double a) {
    M4 r;
    double c = std::cos(a), s = std::sin(a);
    r.m[5] = c, r.m[6] = -s, r.m[9] = s, r.m[10] = c;
    return r;
}
M4 from_quat(const XrQuaternionf &q) {
    M4 r;
    double x = q.x, y = q.y, z = q.z, w = q.w;
    r.m[0] = 1 - 2 * (y * y + z * z), r.m[1] = 2 * (x * y - z * w), r.m[2] = 2 * (x * z + y * w);
    r.m[4] = 2 * (x * y + z * w), r.m[5] = 1 - 2 * (x * x + z * z), r.m[6] = 2 * (y * z - x * w);
    r.m[8] = 2 * (x * z - y * w), r.m[9] = 2 * (y * z + x * w), r.m[10] = 1 - 2 * (x * x + y * y);
    return r;
}
// the play space to the eye: the inverse of the eye's pose
M4 view_of(const XrPosef &p) {
    M4 r = from_quat(p.orientation), v;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) v.m[i * 4 + j] = r.m[j * 4 + i];
    for (int i = 0; i < 3; i++)
        v.m[i * 4 + 3] = -(v.m[i * 4] * p.position.x + v.m[i * 4 + 1] * p.position.y + v.m[i * 4 + 2] * p.position.z);
    return v;
}
M4 inverse(const M4 &m) {
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m.m[i * 4 + j] : double(j - 4 == i);
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++)
            if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
        if (std::fabs(a[piv][c]) < 1e-30) return M4{};
        if (piv != c)
            for (int j = 0; j < 8; j++) std::swap(a[c][j], a[piv][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] /= d;
        for (int r = 0; r < 4; r++)
            if (r != c) {
                const double f = a[r][c];
                for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j];
            }
    }
    M4 out;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) out.m[i * 4 + j] = a[i][j + 4];
    return out;
}
M4 rotation_only(M4 v) {
    v.m[3] = v.m[7] = v.m[11] = 0;
    return v;
}
// the eye's projection in the PICA's depth convention, as the replay's world draws expect: clip z
// in [-w, 0], near at 0 and far at -w, then depth = -z/w through the draws' own depth scale
M4 projection(const XrFovf &f, double n, double fa) {
    double l = std::tan(f.angleLeft), r = std::tan(f.angleRight), u = std::tan(f.angleUp), d = std::tan(f.angleDown);
    M4 p;
    std::memset(p.m, 0, sizeof p.m);
    p.m[0] = 2 / (r - l), p.m[2] = (r + l) / (r - l);
    p.m[5] = 2 / (u - d), p.m[6] = (u + d) / (u - d);
    p.m[10] = fa / (fa - n), p.m[11] = fa * n / (fa - n);
    p.m[14] = -1;
    return p;
}
void to_float(const M4 &a, float out[16]) {
    for (int i = 0; i < 16; i++) out[i] = float(a.m[i]);
}
double wrap_pi(double a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

constexpr double NEAR_M = 0.03, FAR_M = 600, SKY_M = 400;

struct Eye {
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<SDL_GPUTexture *> images;
    SDL_GPUTexture *depth = nullptr;
};

struct Pad {
    uint32_t buttons = 0;
    float lx = 0, ly = 0;
    bool reserve = false; // a right bumper or D-pad Up press, for the reserve item tap
};

struct DiagView {
    double at;
    float yaw, pitch, x, y, z;
    std::string name;
    bool done = false;
};

struct Host {
    // runtime
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace play = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false, has_frame_profile = false, has_refresh = false;
    PFN_xrGetVulkanGraphicsRequirements2KHR get_requirements = nullptr;
    PFN_xrCreateVulkanInstanceKHR create_vk_instance = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR get_vk_device = nullptr;
    PFN_xrCreateVulkanDeviceKHR create_vk_device = nullptr;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh = nullptr;
    PFN_xrGetDisplayRefreshRateFB get_refresh = nullptr;
    SDL_GPUDevice *dev = nullptr;
    Eye eyes[2];
    uint32_t w = 0, h = 0;
    XrEnvironmentBlendMode blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    // actions
    XrActionSet set = XR_NULL_HANDLE;
    XrAction move = XR_NULL_HANDLE, look = XR_NULL_HANDLE, a = XR_NULL_HANDLE, b = XR_NULL_HANDLE, x = XR_NULL_HANDLE,
             y = XR_NULL_HANDLE, trig_l = XR_NULL_HANDLE, trig_r = XR_NULL_HANDLE, bump_l = XR_NULL_HANDLE,
             bump_r = XR_NULL_HANDLE, grip_l = XR_NULL_HANDLE, grip_r = XR_NULL_HANDLE, menu = XR_NULL_HANDLE,
             view_btn = XR_NULL_HANDLE, haptic = XR_NULL_HANDLE;
    XrAction dpad[4] = {};
    XrPath hands[2] = {};
    bool actions = false, profile_logged = false;
    // state
    std::thread thread;
    std::atomic<bool> active{false}, quit{false};
    bool force = false, forcing = false;
    // SM3DL_VR_FORCE_HZ (diagnostic): eye passes paced from our own clock in forced standby
    // (with SM3DL_VR_FORCE_HZ_FILE, only while that file exists)
    double force_hz = 0, phantom_next = 0;
    std::string force_hz_file;
    bool hz_on = true;
    // SM3DL_VR_FORCE_RUNTIME_FILE (diagnostic): while it exists each paced pass first waits for the
    // one before it on the GPU while holding SDL's submit lock, as the runtime looks to do at 90 Hz
    std::string runtime_file;
    bool runtime_on = false;
    SDL_GPUFence *phantom_fence = nullptr;
    SDL_GPUTexture *phantom[2] = {};
    std::string force_file;
    std::mutex pad_lock;
    Pad pad;
    bool trig_held[2] = {}, look_armed = true, look_muted = false;
    double view_down_at = -1, select_until = 0;
    bool view_recentred = false;
    double user_yaw = 0; // snap turns as shown, radians (eases toward turn_target)
    std::atomic<double> turn_target{0}; // snap turns asked for on the right stick
    // the game camera's forward on the table, as a turn to the right of straight ahead (radians)
    double cam_turn = 0;
    // how far to turn the left stick so "up" points away from you across the table (radians)
    std::atomic<double> stick_turn{0};
    bool recentre_pending = true;
    double focused_since = -1;
    // the table anchor, smoothed (world units, radians)
    double anchor[3] = {}, heading = 0;
    bool anchored = false;
    std::deque<std::pair<double, double>> ground; // (time, target height): its low envelope is the ground
    uint64_t anchor_serial = 0;
    double last_anchor_t = 0;
    int course_frames = 0, flat_frames = 0;
    bool course = false;
    // the theatre: 3D scenes that aren't play (vr_play_state), on a big screen with the game's view
    bool theatre = false;
    int want = 0, want_frames = 0;     // the view the frames ask for (0 flat, 1 table, 2 theatre) and for how long
    double view_changed = -1;          // the last change of view: black, then a fade in
    SDL_GPUTexture *screen[2] = {}, *screen_depth = nullptr;
    double zero = 0;                   // the theatre's zero-parallax distance, smoothed (game units)
    int last_play = -2;
    // the layer last submitted (repeated on the frames between fresh eyes)
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    bool have_layer = false;
    uint64_t frame_index = 0;
    // diagnostics
    std::vector<DiagView> diag;
    float diag_yaw = 0, diag_pitch = 0, diag_pos[3] = {0, 0, 0};
    bool described = false;
    std::string dump_dir;
    std::string dump_file, theatre_file; // diagnostics: a dump named by the file's text; the theatre while it exists
    std::string dump_name;
    double started = 0, course_since = -1; // the first table view (the diagnostic schedule starts there)
    // [vr-perf]
    double perf_since = 0, last_display = 0;
    uint64_t perf_display = 0, perf_fresh = 0, perf_missed = 0, perf_published0 = 0, perf_top0 = 0;
    double sum_wait = 0, sum_record = 0, sum_submit = 0, sum_frame_cpu = 0, max_record = 0;
    double q_wait = 0, q_hold[4] = {}, q_max = 0, sum_swait = 0;
    // the eyes' last submit: its GPU work is waited for before the runtime's next call that takes
    // SDL's submit lock, so the runtime doesn't wait for it while the game can't submit.
    // SM3DL_VR_EYE_FENCE=0 turns that off; SM3DL_VR_EYE_FENCE_FILE (diagnostic): on while it exists.
    SDL_GPUFence *eye_fence = nullptr;
    bool fence_on = true;
    std::string fence_file;
    double sum_gwait = 0;
    int64_t last_display_time = 0;
    double last_cpu = 0;
} xr;

bool ok(XrResult r, const char *what) {
    if (XR_SUCCEEDED(r)) return true;
    char name[XR_MAX_RESULT_STRING_SIZE] = {};
    if (xr.instance == XR_NULL_HANDLE || XR_FAILED(xrResultToString(xr.instance, r, name)))
        std::snprintf(name, sizeof name, "%d", int(r));
    LOG("[openxr] %s failed: %s", what, name);
    return false;
}

XrPath path(const char *s) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(xr.instance, s, &p);
    return p;
}

// the runtime's calls that use SDL's queue, under SDL's submit lock (the game's submits wait
// meanwhile). [vr-perf] q_wait and q_hold: per eye frame, waiting for the lock and holding it, by call.
enum QueueCall { Q_BEGIN, Q_END, Q_ACQUIRE, Q_RELEASE, Q_CALLS };
template <class F> void with_queue(QueueCall which, F &&f) {
    const double t0 = now_s();
    SM3DL_LockVulkanQueue(xr.dev);
    const double t1 = now_s();
    f();
    const double t2 = now_s();
    SM3DL_UnlockVulkanQueue(xr.dev);
    xr.q_wait += t1 - t0, xr.q_hold[which] += t2 - t1, xr.q_max = std::max(xr.q_max, t2 - t1);
}

// ---- the SDL hooks: the runtime makes the Vulkan instance and device ----
VkResult hook_instance(void *, PFN_vkGetInstanceProcAddr gipa, const VkInstanceCreateInfo *info, VkInstance *out) {
    XrVulkanInstanceCreateInfoKHR ci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    ci.systemId = xr.system;
    ci.pfnGetInstanceProcAddr = gipa;
    ci.vulkanCreateInfo = info;
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    XrResult r = xr.create_vk_instance(xr.instance, &ci, out, &vr);
    LOG("[openxr] Vulkan instance from the runtime: %s, VkResult %d (API %u.%u)", XR_SUCCEEDED(r) ? "ok" : "failed",
        int(vr), info->pApplicationInfo ? VK_API_VERSION_MAJOR(info->pApplicationInfo->apiVersion) : 0,
        info->pApplicationInfo ? VK_API_VERSION_MINOR(info->pApplicationInfo->apiVersion) : 0);
    return XR_SUCCEEDED(r) ? vr : VK_ERROR_INITIALIZATION_FAILED;
}
VkPhysicalDevice hook_physical(void *, VkInstance instance) {
    XrVulkanGraphicsDeviceGetInfoKHR gi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    gi.systemId = xr.system;
    gi.vulkanInstance = instance;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    ok(xr.get_vk_device(xr.instance, &gi, &pd), "xrGetVulkanGraphicsDevice2KHR");
    return pd;
}
VkResult hook_device(void *, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                     VkDevice *out) {
    XrVulkanDeviceCreateInfoKHR di{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    di.systemId = xr.system;
    di.pfnGetInstanceProcAddr = gipa;
    di.vulkanPhysicalDevice = physical;
    di.vulkanCreateInfo = info;
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    XrResult r = xr.create_vk_device(xr.instance, &di, out, &vr);
    LOG("[openxr] Vulkan device from the runtime: %s, VkResult %d, %u extensions from SDL",
        XR_SUCCEEDED(r) ? "ok" : "failed", int(vr), info->enabledExtensionCount);
    return XR_SUCCEEDED(r) ? vr : VK_ERROR_INITIALIZATION_FAILED;
}

bool create_instance() {
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr))) return false;
    std::vector<XrExtensionProperties> ext(n, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, n, &n, ext.data());
    auto offered = [&](const char *name) {
        for (auto &e : ext)
            if (!std::strcmp(e.extensionName, name)) return true;
        return false;
    };
    if (!offered(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) {
        LOG("[openxr] the runtime has no XR_KHR_vulkan_enable2; staying flat");
        return false;
    }
    std::vector<const char *> on{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    xr.has_frame_profile = offered("XR_VALVE_frame_controller_interaction");
    xr.has_refresh = offered(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (xr.has_frame_profile) on.push_back("XR_VALVE_frame_controller_interaction");
    if (xr.has_refresh) on.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    std::snprintf(ci.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "SM3DL Frame VR");
    std::snprintf(ci.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "sm3dl");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ci.enabledExtensionCount = uint32_t(on.size());
    ci.enabledExtensionNames = on.data();
    if (!ok(xrCreateInstance(&ci, &xr.instance), "xrCreateInstance")) return false;
    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(xr.instance, &props);
    LOG("[openxr] runtime %s %u.%u.%u; %u extensions offered, frame controller %d, refresh %d", props.runtimeName,
        unsigned(XR_VERSION_MAJOR(props.runtimeVersion)), unsigned(XR_VERSION_MINOR(props.runtimeVersion)),
        unsigned(XR_VERSION_PATCH(props.runtimeVersion)), n, int(xr.has_frame_profile), int(xr.has_refresh));
    XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!ok(xrGetSystem(xr.instance, &si, &xr.system), "xrGetSystem")) return false;
    auto fn = [](const char *name, auto &out) {
        xrGetInstanceProcAddr(xr.instance, name, reinterpret_cast<PFN_xrVoidFunction *>(&out));
        return out != nullptr;
    };
    if (!fn("xrGetVulkanGraphicsRequirements2KHR", xr.get_requirements) ||
        !fn("xrCreateVulkanInstanceKHR", xr.create_vk_instance) || !fn("xrGetVulkanGraphicsDevice2KHR", xr.get_vk_device) ||
        !fn("xrCreateVulkanDeviceKHR", xr.create_vk_device))
        return false;
    if (xr.has_refresh) fn("xrEnumerateDisplayRefreshRatesFB", xr.enumerate_refresh), fn("xrGetDisplayRefreshRateFB", xr.get_refresh);
    XrGraphicsRequirementsVulkan2KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    if (!ok(xr.get_requirements(xr.instance, xr.system, &req), "xrGetVulkanGraphicsRequirements2KHR")) return false;
    LOG("[openxr] Vulkan %u.%u to %u.%u", unsigned(XR_VERSION_MAJOR(req.minApiVersionSupported)),
        unsigned(XR_VERSION_MINOR(req.minApiVersionSupported)), unsigned(XR_VERSION_MAJOR(req.maxApiVersionSupported)),
        unsigned(XR_VERSION_MINOR(req.maxApiVersionSupported)));
    return true;
}

bool suggest(const char *profile, const std::vector<std::pair<XrAction, const char *>> &binds) {
    std::vector<XrActionSuggestedBinding> list;
    for (auto &[a, p] : binds) list.push_back({a, path(p)});
    XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    s.interactionProfile = path(profile);
    s.suggestedBindings = list.data();
    s.countSuggestedBindings = uint32_t(list.size());
    XrResult r = xrSuggestInteractionProfileBindings(xr.instance, &s);
    LOG("[openxr] suggest %s (%zu bindings): %s", profile, list.size(), XR_SUCCEEDED(r) ? "ok" : "refused");
    return XR_SUCCEEDED(r);
}

void create_actions() {
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::snprintf(si.actionSetName, sizeof si.actionSetName, "game");
    std::snprintf(si.localizedActionSetName, sizeof si.localizedActionSetName, "Game");
    if (!ok(xrCreateActionSet(xr.instance, &si, &xr.set), "xrCreateActionSet")) return;
    xr.hands[0] = path("/user/hand/left"), xr.hands[1] = path("/user/hand/right");
    auto make = [](XrAction &a, const char *name, const char *loc, XrActionType type, bool both = false) {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
        ci.actionType = type;
        std::snprintf(ci.actionName, sizeof ci.actionName, "%s", name);
        std::snprintf(ci.localizedActionName, sizeof ci.localizedActionName, "%s", loc);
        if (both) ci.countSubactionPaths = 2, ci.subactionPaths = xr.hands;
        return ok(xrCreateAction(xr.set, &ci, &a), name);
    };
    const auto B = XR_ACTION_TYPE_BOOLEAN_INPUT, F = XR_ACTION_TYPE_FLOAT_INPUT, V = XR_ACTION_TYPE_VECTOR2F_INPUT;
    bool good = make(xr.move, "circle_pad", "Circle Pad", V) && make(xr.look, "table_stick", "Turn and Adjust the Table", V) &&
                make(xr.a, "button_b", "B (Jump)", B) && make(xr.b, "button_a", "A (Jump)", B) &&
                make(xr.x, "button_y", "Y (Run and Grab)", B) && make(xr.y, "button_x", "X (Run and Grab)", B) &&
                make(xr.trig_l, "button_l", "L (Crouch)", F) && make(xr.trig_r, "button_r", "R (Crouch)", F) &&
                make(xr.bump_l, "button_zl", "ZL", B) && make(xr.bump_r, "reserve_item", "Reserve Item", B) &&
                make(xr.grip_l, "adjust", "Adjust the Table", F) && make(xr.grip_r, "button_r_grip", "R (Grip)", F) &&
                make(xr.menu, "start", "Start", B) && make(xr.view_btn, "select_recentre", "Select and Recentre", B) &&
                make(xr.dpad[0], "dpad_up", "D-Pad Up and Reserve Item", B) && make(xr.dpad[1], "dpad_down", "D-Pad Down", B) &&
                make(xr.dpad[2], "dpad_left", "D-Pad Left", B) && make(xr.dpad[3], "dpad_right", "D-Pad Right", B) &&
                make(xr.haptic, "haptic", "Haptics", XR_ACTION_TYPE_VIBRATION_OUTPUT, true);
    if (!good) return;
    // the Frame profile: face buttons by position as the flat port maps them (the Frame's bottom
    // button is the 3DS's B, the right one A, the left Y, the top X)
    std::vector<std::pair<XrAction, const char *>> frame = {
        {xr.move, "/user/hand/left/input/thumbstick"},      {xr.look, "/user/hand/right/input/thumbstick"},
        {xr.a, "/user/hand/right/input/a/click"},           {xr.b, "/user/hand/right/input/b/click"},
        {xr.x, "/user/hand/right/input/x/click"},           {xr.y, "/user/hand/right/input/y/click"},
        {xr.trig_l, "/user/hand/left/input/trigger/value"}, {xr.trig_r, "/user/hand/right/input/trigger/value"},
        {xr.grip_l, "/user/hand/left/input/squeeze/value"}, {xr.grip_r, "/user/hand/right/input/squeeze/value"},
        {xr.menu, "/user/hand/right/input/menu/click"},     {xr.view_btn, "/user/hand/left/input/view/click"},
        {xr.haptic, "/user/hand/left/output/haptic"},       {xr.haptic, "/user/hand/right/output/haptic"}};
    auto dpad = frame;
    dpad.insert(dpad.end(), {{xr.dpad[0], "/user/hand/left/input/dpad_up/click"},
                             {xr.dpad[1], "/user/hand/left/input/dpad_down/click"},
                             {xr.dpad[2], "/user/hand/left/input/dpad_left/click"},
                             {xr.dpad[3], "/user/hand/left/input/dpad_right/click"}});
    auto bumpers = dpad;
    bumpers.insert(bumpers.end(), {{xr.bump_l, "/user/hand/left/input/bumper/click"},
                                   {xr.bump_r, "/user/hand/right/input/bumper/click"}});
    // one path the profile doesn't have refuses the whole profile: fall back step by step
    if (xr.has_frame_profile && !suggest("/interaction_profiles/valve/frame_controller_valve", bumpers) &&
        !suggest("/interaction_profiles/valve/frame_controller_valve", dpad))
        suggest("/interaction_profiles/valve/frame_controller_valve", frame);
    suggest("/interaction_profiles/valve/index_controller",
            {{xr.move, "/user/hand/left/input/thumbstick"}, {xr.look, "/user/hand/right/input/thumbstick"},
             {xr.a, "/user/hand/right/input/a/click"}, {xr.b, "/user/hand/right/input/b/click"},
             {xr.x, "/user/hand/left/input/a/click"}, {xr.y, "/user/hand/left/input/b/click"},
             {xr.trig_l, "/user/hand/left/input/trigger/value"}, {xr.trig_r, "/user/hand/right/input/trigger/value"},
             {xr.grip_l, "/user/hand/left/input/squeeze/value"}, {xr.grip_r, "/user/hand/right/input/squeeze/value"},
             {xr.menu, "/user/hand/right/input/thumbstick/click"}, {xr.view_btn, "/user/hand/left/input/thumbstick/click"},
             {xr.haptic, "/user/hand/left/output/haptic"}, {xr.haptic, "/user/hand/right/output/haptic"}});
    suggest("/interaction_profiles/oculus/touch_controller",
            {{xr.move, "/user/hand/left/input/thumbstick"}, {xr.look, "/user/hand/right/input/thumbstick"},
             {xr.a, "/user/hand/right/input/a/click"}, {xr.b, "/user/hand/right/input/b/click"},
             {xr.x, "/user/hand/left/input/x/click"}, {xr.y, "/user/hand/left/input/y/click"},
             {xr.trig_l, "/user/hand/left/input/trigger/value"}, {xr.trig_r, "/user/hand/right/input/trigger/value"},
             {xr.grip_l, "/user/hand/left/input/squeeze/value"}, {xr.grip_r, "/user/hand/right/input/squeeze/value"},
             {xr.menu, "/user/hand/left/input/menu/click"}, {xr.view_btn, "/user/hand/left/input/thumbstick/click"},
             {xr.haptic, "/user/hand/left/output/haptic"}, {xr.haptic, "/user/hand/right/output/haptic"}});
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &xr.set;
    xr.actions = ok(xrAttachSessionActionSets(xr.session, &at), "xrAttachSessionActionSets");
    LOG("[openxr] controller actions %s", xr.actions ? "attached" : "unavailable");
}

void buzz(float amplitude, double seconds, int only_hand = -1) {
    if (!xr.actions) return;
    for (int h = 0; h < 2; h++) {
        if (only_hand >= 0 && h != only_hand) continue;
        XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
        v.amplitude = amplitude;
        v.duration = XrDuration(seconds * 1e9);
        v.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = xr.haptic;
        hi.subactionPath = xr.hands[h];
        xrApplyHapticFeedback(xr.session, &hi, reinterpret_cast<XrHapticBaseHeader *>(&v));
    }
}

bool create_session() {
    VkInstance vi;
    VkPhysicalDevice pd;
    VkDevice vd;
    Uint32 family, index;
    if (!SM3DL_GetVulkanHandles(xr.dev, &vi, &pd, &vd, &family, &index)) {
        LOG("[openxr] the GPU device isn't Vulkan; staying flat");
        return false;
    }
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = vi, binding.physicalDevice = pd, binding.device = vd;
    binding.queueFamilyIndex = family, binding.queueIndex = index;
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &binding;
    ci.systemId = xr.system;
    if (!ok(xrCreateSession(xr.instance, &ci, &xr.session), "xrCreateSession")) return false;
    LOG("[openxr] session on SDL's Vulkan device (queue family %u, queue %u)", family, index);
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (!ok(xrCreateReferenceSpace(xr.session, &rs, &xr.play), "LOCAL space")) return false;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    ok(xrCreateReferenceSpace(xr.session, &rs, &xr.view), "VIEW space");
    uint32_t n = 0;
    xrEnumerateEnvironmentBlendModes(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr);
    std::vector<XrEnvironmentBlendMode> modes(n);
    xrEnumerateEnvironmentBlendModes(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, modes.data());
    std::string m;
    for (auto x : modes) m += " " + std::to_string(int(x));
    xr.blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    LOG("[openxr] blend modes:%s; using opaque (1)", m.c_str());
    if (xr.enumerate_refresh && xr.get_refresh) {
        uint32_t rn = 0;
        xr.enumerate_refresh(xr.session, 0, &rn, nullptr);
        std::vector<float> rates(rn);
        xr.enumerate_refresh(xr.session, rn, &rn, rates.data());
        float cur = 0;
        xr.get_refresh(xr.session, &cur);
        std::string t;
        for (float r : rates) t += " " + std::to_string(int(std::lround(r)));
        // the per-app SteamVR rate is set before launch (frame.sh); never requested here
        LOG("[openxr] refresh offered:%s Hz; current %.1f Hz", t.c_str(), double(cur));
    }
    return true;
}

bool create_swapchains() {
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    xrEnumerateSwapchainFormats(xr.session, n, &n, formats.data());
    std::string list;
    for (auto f : formats) list += " " + std::to_string(f);
    // The game's targets are RGBA8 holding gamma-encoded colour, and so are the eyes: a UNORM
    // swapchain takes them as they are. An sRGB one is used through a UNORM view (mutable format),
    // so nothing gets encoded twice.
    int64_t pick = 0;
    for (auto f : formats)
        if (f == VK_FORMAT_R8G8B8A8_UNORM) pick = f;
    bool mutable_view = false;
    if (!pick)
        for (auto f : formats)
            if (f == VK_FORMAT_R8G8B8A8_SRGB) pick = f, mutable_view = true;
    LOG("[openxr] swapchain formats:%s; using %lld%s", list.c_str(), (long long)pick,
        mutable_view ? " (sRGB, written through a UNORM view)" : "");
    if (!pick) return false;
    uint32_t vn = 0;
    xrEnumerateViewConfigurationViews(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
    std::vector<XrViewConfigurationView> vcv(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn, &vn, vcv.data());
    if (vn < 2) return false;
    xr.w = xr.h = uint32_t(std::min<int>(cfg.eye_size, int(std::min(vcv[0].maxImageRectWidth, vcv[0].maxImageRectHeight))));
    LOG("[openxr] eyes %ux%u (eye_size %d; the runtime recommends %ux%u, at most %ux%u)", xr.w, xr.h, cfg.eye_size,
        vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight, vcv[0].maxImageRectWidth,
        vcv[0].maxImageRectHeight);
    for (int e = 0; e < 2; e++) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT |
                        (mutable_view ? XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT : 0);
        ci.format = pick;
        ci.sampleCount = 1;
        ci.width = xr.w, ci.height = xr.h;
        ci.faceCount = ci.arraySize = ci.mipCount = 1;
        if (!ok(xrCreateSwapchain(xr.session, &ci, &xr.eyes[e].chain), "xrCreateSwapchain")) return false;
        uint32_t in = 0;
        xrEnumerateSwapchainImages(xr.eyes[e].chain, 0, &in, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> imgs(in, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(xr.eyes[e].chain, in, &in, reinterpret_cast<XrSwapchainImageBaseHeader *>(imgs.data()));
        SDL_GPUTextureCreateInfo ti{};
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        ti.width = xr.w, ti.height = xr.h;
        ti.layer_count_or_depth = 1, ti.num_levels = 1;
        ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
        for (auto &img : imgs) {
            SDL_GPUTexture *t = SM3DL_WrapVulkanImage(xr.dev, &ti, img.image);
            if (!t) {
                LOG("[openxr] can't wrap a swapchain image: %s", SDL_GetError());
                return false;
            }
            xr.eyes[e].images.push_back(t);
        }
        xr.eyes[e].depth = pica::gpu::vr_live_make_target(xr.w, xr.h, true);
        LOG("[openxr] eye %d: %u swapchain images", e, in);
    }
    return true;
}

// ---- recentring: the play space follows the head's yaw and position ----
void recentre(XrTime t) {
    XrSpace local = XR_NULL_HANDLE;
    XrReferenceSpaceCreateInfo plain{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    plain.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    plain.poseInReferenceSpace.orientation.w = 1;
    if (XR_FAILED(xrCreateReferenceSpace(xr.session, &plain, &local))) return;
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(xr.view, local, t, &head)) &&
        (head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        M4 r = from_quat(head.pose.orientation);
        double fx = -r.m[2], fz = -r.m[10]; // the head's forward (-z), flattened
        double yaw = std::atan2(-fx, -fz);
        XrReferenceSpaceCreateInfo ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        ci.poseInReferenceSpace.orientation = {0, float(std::sin(yaw / 2)), 0, float(std::cos(yaw / 2))};
        ci.poseInReferenceSpace.position = head.pose.position;
        XrSpace next = XR_NULL_HANDLE;
        if (XR_SUCCEEDED(xrCreateReferenceSpace(xr.session, &ci, &next))) {
            xrDestroySpace(xr.play);
            xr.play = next;
            LOG("[vr] recentred: yaw %.1f deg, head at %.2f %.2f %.2f", yaw * 57.2958, double(head.pose.position.x),
                double(head.pose.position.y), double(head.pose.position.z));
        }
    }
    xrDestroySpace(local);
}

// ---- controllers ----
bool bool_state(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
    return a && XR_SUCCEEDED(xrGetActionStateBoolean(xr.session, &gi, &s)) && s.isActive && s.currentState;
}
float float_state(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
    return a && XR_SUCCEEDED(xrGetActionStateFloat(xr.session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
}
XrVector2f stick_state(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
    return a && XR_SUCCEEDED(xrGetActionStateVector2f(xr.session, &gi, &s)) && s.isActive ? s.currentState : XrVector2f{0, 0};
}

void sync_actions(double dt) {
    if (!xr.actions || xr.state != XR_SESSION_STATE_FOCUSED) {
        std::lock_guard lk(xr.pad_lock);
        xr.pad = {};
        xr.trig_held[0] = xr.trig_held[1] = false;
        xr.view_down_at = -1;
        xr.look_muted = true; // after a focus change the stick has to come back to neutral first
        return;
    }
    XrActiveActionSet as{xr.set, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    if (XR_FAILED(xrSyncActions(xr.session, &si))) return;
    using namespace frontend;
    const double t = now_s();
    uint32_t b = 0;
    if (bool_state(xr.a)) b |= BTN_B;
    if (bool_state(xr.b)) b |= BTN_A;
    if (bool_state(xr.x)) b |= BTN_Y;
    if (bool_state(xr.y)) b |= BTN_X;
    for (int h = 0; h < 2; h++) { // triggers with hysteresis
        float v = float_state(h ? xr.trig_r : xr.trig_l);
        xr.trig_held[h] = xr.trig_held[h] ? v > 0.45f : v > 0.6f;
    }
    if (xr.trig_held[0]) b |= BTN_L;
    if (xr.trig_held[1] || float_state(xr.grip_r) > 0.6f) b |= BTN_R;
    if (bool_state(xr.bump_l)) b |= BTN_ZL;
    // the right bumper uses the reserve item (the 3DS game has no ZR), with a short tick
    static bool bump_was = false;
    const bool bump = bool_state(xr.bump_r);
    if (bool_state(xr.menu)) b |= BTN_START;
    static bool up_was = false;
    const bool up = bool_state(xr.dpad[0]);
    if (up) b |= BTN_UP;
    if (bool_state(xr.dpad[1])) b |= BTN_DOWN;
    if (bool_state(xr.dpad[2])) b |= BTN_LEFT;
    if (bool_state(xr.dpad[3])) b |= BTN_RIGHT;
    // View: a short press is Select, a 1 s hold recentres
    const bool view = bool_state(xr.view_btn);
    if (view && xr.view_down_at < 0) xr.view_down_at = t, xr.view_recentred = false;
    if (view && !xr.view_recentred && t - xr.view_down_at >= 1.0) {
        xr.view_recentred = true, xr.recentre_pending = true;
        buzz(0.6f, 0.08);
    }
    if (!view && xr.view_down_at >= 0) {
        if (!xr.view_recentred && t - xr.view_down_at < 1.0) xr.select_until = t + 0.15;
        xr.view_down_at = -1;
    }
    if (t < xr.select_until) b |= BTN_SELECT;
    XrVector2f lm = stick_state(xr.move);
    // the right stick: snap turns of the table, or with the left grip held, its size and place
    XrVector2f rs = stick_state(xr.look);
    const bool adjust = float_state(xr.grip_l) > 0.5f;
    const double mag = std::hypot(rs.x, rs.y);
    if (xr.look_muted) {
        if (mag < 0.3) xr.look_muted = false;
    } else if (adjust) {
        auto dead = [](double v) { return std::fabs(v) < 0.2 ? 0.0 : (v - std::copysign(0.2, v)) / 0.8; };
        const double sx = dead(rs.x), sy = dead(rs.y);
        std::lock_guard lk(cfg_lock);
        if (sx) cfg.table_scale = float(std::clamp(cfg.table_scale * std::pow(1.5, sx * dt), 0.02, 10.0)), edited.insert("table_scale");
        if (sy) {
            cfg.table_height = float(std::clamp(cfg.table_height + 0.25 * sy * dt, -1.5, 0.5));
            cfg.table_distance = float(std::clamp(cfg.table_distance + 0.25 * sy * dt, 0.2, 3.0));
            edited.insert("table_height"), edited.insert("table_distance");
        }
        if (sx || sy) cfg_dirty_at = t;
        if (sx) publish_wake();
        xr.look_armed = false;
    } else {
        if (xr.look_armed && std::fabs(rs.x) > 0.7f) {
            xr.turn_target.store(xr.turn_target.load() + (rs.x > 0 ? 1 : -1) * cfg.snap_angle * kPi / 180);
            xr.look_armed = false;
        }
        if (std::fabs(rs.x) < 0.3f) xr.look_armed = true;
    }
    if (!adjust && xr.look_armed == false && mag < 0.3) xr.look_armed = true;
    static bool was_adjusting = false;
    if (was_adjusting && !adjust && mag >= 0.3) xr.look_muted = true; // released while deflected
    was_adjusting = adjust;
    std::lock_guard lk(xr.pad_lock);
    xr.pad.buttons = b;
    xr.pad.lx = lm.x, xr.pad.ly = lm.y;
    if ((up && !up_was) || (bump && !bump_was)) xr.pad.reserve = true;
    up_was = up;
    if (bump && !bump_was) buzz(0.35f, 0.025, 1);
    bump_was = bump;
    if (!xr.profile_logged) {
        XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
        if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(xr.session, xr.hands[1], &ps)) && ps.interactionProfile) {
            char text[XR_MAX_PATH_LENGTH] = {};
            uint32_t len = 0;
            xrPathToString(xr.instance, ps.interactionProfile, sizeof text, &len, text);
            LOG("[openxr] active profile: %s", text);
            xr.profile_logged = true;
        }
    }
}

// ---- events and the session's life ----
void poll_events() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(xr.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto &c = reinterpret_cast<XrEventDataSessionStateChanged &>(ev);
            xr.state = c.state;
            LOG("[openxr] session state %d", int(c.state));
            if (c.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                xr.running = ok(xrBeginSession(xr.session, &bi), "xrBeginSession");
            } else if (c.state == XR_SESSION_STATE_STOPPING) {
                ok(xrEndSession(xr.session), "xrEndSession");
                xr.running = false;
            } else if (c.state == XR_SESSION_STATE_EXITING || c.state == XR_SESSION_STATE_LOSS_PENDING) {
                xr.running = false;
                xr.quit = true;
            }
            if (c.state == XR_SESSION_STATE_FOCUSED) xr.focused_since = now_s();
            else xr.focused_since = -1;
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            xr.running = false, xr.quit = true;
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            LOG("[openxr] the system recentred");
            xr.recentre_pending = true;
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            xr.profile_logged = false;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// the synthetic seated head for unattended runs (standby only; never when someone could see it)
void synthetic_views(XrView views[2]) {
    for (int e = 0; e < 2; e++) {
        const double yaw = xr.diag_yaw * kPi / 180, pitch = xr.diag_pitch * kPi / 180;
        const double ex = e ? 0.0345 : -0.0345;
        // yaw about y, then pitch about the turned x axis: q = q_yaw * q_pitch
        const double cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
        views[e].pose.orientation = {float(cy * sp), float(sy * cp), float(-sy * sp), float(cy * cp)};
        views[e].pose.position = {float(xr.diag_pos[0] + ex * std::cos(yaw)), xr.diag_pos[1],
                                  float(xr.diag_pos[2] - ex * std::sin(yaw))};
        views[e].fov = e == 0 ? XrFovf{-1.028f, 0.885f, 0.864f, -1.048f} : XrFovf{-0.885f, 1.028f, 0.864f, -1.048f};
    }
}

// the table: world to play space, from the frame's camera (smoothed)
M4 table_transform(const pica::gpu::VrLiveInfo &info, double t, M4 *rotation) {
    const float *p = info.pau;
    double target[3] = {p[3], p[4], p[5]};
    double fx = p[3] - p[0], fz = p[5] - p[2];
    double want = std::hypot(fx, fz) > 1e-3 ? std::atan2(fx, -fz) : xr.heading;
    double jump = std::sqrt((target[0] - xr.anchor[0]) * (target[0] - xr.anchor[0]) +
                            (target[1] - xr.anchor[1]) * (target[1] - xr.anchor[1]) +
                            (target[2] - xr.anchor[2]) * (target[2] - xr.anchor[2]));
    double dt = std::clamp(t - xr.last_anchor_t, 0.0, 0.1);
    xr.last_anchor_t = t;
    // The height follows the ground, not the target: the lowest the target has been over the last
    // 2 s (a jump is up and down again well inside that), eased in over 1.5 s. Climbing onto a wall
    // or a lift moves the world down slowly once he's stayed up there; a drop moves it at once.
    while (!xr.ground.empty() && xr.ground.front().first < t - 2.0) xr.ground.pop_front();
    xr.ground.push_back({t, target[1]});
    double ground = target[1];
    for (const auto &g : xr.ground) ground = std::min(ground, g.second);
    if (!xr.anchored || jump > 3000) { // a cut, a new course: snap
        std::memcpy(xr.anchor, target, sizeof target);
        xr.heading = want;
        xr.anchored = true;
        xr.ground.clear();
        xr.ground.push_back({t, target[1]});
    } else {
        const double kp = 1 - std::exp(-dt / 0.6), ky = 1 - std::exp(-dt / 1.5), kh = 1 - std::exp(-dt / 1.5);
        xr.anchor[0] += (target[0] - xr.anchor[0]) * kp;
        xr.anchor[1] += (ground - xr.anchor[1]) * ky;
        xr.anchor[2] += (target[2] - xr.anchor[2]) * kp;
        xr.heading += wrap_pi(want - xr.heading) * kh;
    }
    float dist, height, sc, yaw, ease;
    {
        std::lock_guard lk(cfg_lock);
        dist = cfg.table_distance, height = cfg.table_height, sc = cfg.table_scale, yaw = cfg.table_yaw;
        ease = cfg.snap_ease;
    }
    // a table turn: full speed at once, then easing into place (exponential, so a second flick
    // mid-turn just retargets)
    const double turn = xr.turn_target.load();
    xr.user_yaw = ease > 0 ? xr.user_yaw + (turn - xr.user_yaw) * (1 - std::exp(-dt / ease)) : turn;
    if (std::fabs(turn - xr.user_yaw) < 1e-4) xr.user_yaw = turn;
    const double s = sc / 1000.0;
    M4 r = mul(rot_y(xr.user_yaw + yaw * kPi / 180), rot_y(xr.heading));
    // r takes the camera's forward (heading `want`) to the turn want - heading - (snap turns + table_yaw)
    xr.cam_turn = want - xr.heading - (xr.user_yaw + yaw * kPi / 180);
    if (rotation) *rotation = r;
    return mul(translate(0, height, -dist),
               mul(r, mul(scale(s, s, s), translate(-xr.anchor[0], -xr.anchor[1], -xr.anchor[2]))));
}

void save_png(SDL_GPUTransferBuffer *tb, const std::string &file, uint32_t w = 0, uint32_t h = 0) {
    auto *px = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(xr.dev, tb, false));
    if (!px) return;
    if (!w) w = xr.w, h = xr.h;
    // the eyes' alpha holds the fade's kept fraction, which the opaque eye layer never shows
    if (file.find("_hud") == std::string::npos)
        for (size_t i = 3; i < size_t(w) * h * 4; i += 4) px[i] = 255;
    SDL_Surface *s = SDL_CreateSurfaceFrom(int(w), int(h), SDL_PIXELFORMAT_ABGR8888, px, int(w * 4));
    if (s && SDL_SavePNG(s, file.c_str())) LOG("[vr-dump] wrote %s", file.c_str());
    if (s) SDL_DestroySurface(s);
    SDL_UnmapGPUTransferBuffer(xr.dev, tb);
}

// one fresh pair of eyes, for display time `when`; fills xr.views
bool render_eyes(const XrFrameState &fs, XrTime when, bool synthetic, const char *dump, bool phantom = false) {
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    if (synthetic) {
        synthetic_views(views);
    } else {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = when;
        li.space = xr.play;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 2;
        if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
            !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
            return false;
        static bool logged = false;
        if (!logged) {
            logged = true;
            for (int e = 0; e < 2; e++)
                LOG("[openxr] eye %d fov L %.3f R %.3f U %.3f D %.3f, at %.4f %.4f %.4f", e, double(views[e].fov.angleLeft),
                    double(views[e].fov.angleRight), double(views[e].fov.angleUp), double(views[e].fov.angleDown),
                    double(views[e].pose.position.x), double(views[e].pose.position.y), double(views[e].pose.position.z));
        }
    }
    (void)fs;
    const double t0 = now_s();
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(xr.dev);
    if (!cmd) return false;
    pica::gpu::vr_live_lock(true);
    // each frame, so a desktop layout change can't turn the strip off
    pica::gpu::vr_live_hud(cfg.hud_mode == 0, cfg.hud_mode == 0 && xr.course);
    pica::gpu::vr_live_theatre_on(xr.theatre);
    pica::gpu::vr_live_motion(cfg.motion_interp != 0);
    const pica::gpu::VrLiveInfo info = pica::gpu::vr_live_begin(cmd);
    // A 3D frame is one with the table's world draws; anything else (menus, the pause) goes on a
    // flat panel in front of you. A 3D frame is play (the table) or not (the theatre): the game's
    // own state says which (vr_play_state, vr_camera.cpp).
    const bool course_now = info.valid && info.have_camera && info.world >= 20;
    if (info.serial != xr.anchor_serial) {
        xr.anchor_serial = info.serial;
        const int play = vr_play_state();
        bool cinema = !play;
        if (!xr.theatre_file.empty()) {
            std::error_code ec;
            cinema = std::filesystem::exists(xr.theatre_file, ec);
        }
        if (play != xr.last_play) LOG("[vr] game state: %s at frame %llu", play > 0 ? "play" : play == 0 ? "not play" : "unknown",
                                      (unsigned long long)info.serial), xr.last_play = play;
        const int want = !course_now ? 0 : cinema && cfg.cutscenes == 0 ? 2 : 1;
        xr.want_frames = want == xr.want ? xr.want_frames + 1 : 1;
        xr.want = want;
        const int now = xr.theatre ? 2 : xr.course ? 1 : 0;
        // a few game frames of the same answer before the view changes (flat needs more: a menu
        // opening over a course keeps its first frames 3D). The table only goes to the theatre after
        // 3 s: the course timer can reach 0 at the end of a course (the time bonus) a moment before
        // the course itself ends, and play must never flip
        const int need = want == 0 ? 10 : want == 2 && now == 1 ? 90 : 3;
        if (want != now && xr.want_frames >= need) {
            xr.course = want == 1, xr.theatre = want == 2;
            if (xr.course) xr.anchored = false;
            if (xr.course && xr.course_since < 0) xr.course_since = now_s();
            xr.view_changed = now_s();
            LOG("[vr] %s at frame %llu (%d world draws)",
                want == 1 ? "table view (course)" : want == 2 ? "theatre (a 3D scene that isn't play)" : "flat panel (menus and anything else)",
                (unsigned long long)info.serial, info.world);
        }
    }
    M4 rot;
    M4 table = xr.course ? table_transform(info, now_s(), &rot) : M4{};
    float t_dist, t_height, h_range, h_pitch, h_scale;
    int h_mode;
    pica::gpu::VrArea area;
    bool limit = true;
    {
        std::lock_guard lk(cfg_lock);
        t_dist = cfg.table_distance, t_height = cfg.table_height;
        area.radius = cfg.view_radius, area.fade = cfg.fade_width, area.below = cfg.view_below, area.above = cfg.view_above;
        area.fade_on = cfg.view_fade != 0;
        h_mode = cfg.hud_mode, h_range = cfg.hud_range, h_pitch = cfg.hud_pitch, h_scale = cfg.hud_scale;
    }
    // The left stick, relative to where you stand: "up" is from your head toward the play area's
    // centre (walk round the table and it follows), easing to your head's facing when you lean in
    // over the middle. The game reads the stick against its own camera, so turn it by the angle
    // between that direction and the camera's forward as the table shows it.
    if (xr.course && cfg.move_relative) {
        const XrVector3f &a = views[0].pose.position, &b2 = views[1].pose.position;
        const double hx = 0.5 * (a.x + b2.x), hz = 0.5 * (a.z + b2.z);
        const double dx = -hx, dz = -t_dist - hz, d = std::hypot(dx, dz);
        const XrQuaternionf &q = views[0].pose.orientation;
        double fx = -2.0 * (q.x * q.z + q.w * q.y), fz = -(1.0 - 2.0 * (q.x * q.x + q.y * q.y));
        const double fl = std::hypot(fx, fz);
        if (fl > 1e-3) fx /= fl, fz /= fl;
        else fx = 0, fz = -1;
        const double w = std::clamp((d - 0.08) / 0.15, 0.0, 1.0);
        const double vx = w * (d > 1e-6 ? dx / d : 0) + (1 - w) * fx, vz = w * (d > 1e-6 ? dz / d : 0) + (1 - w) * fz;
        const double vantage = std::atan2(vx, -vz); // a turn to the right of straight ahead, like cam_turn
        xr.stick_turn.store(vantage - xr.cam_turn, std::memory_order_relaxed);
    } else {
        xr.stick_turn.store(0, std::memory_order_relaxed);
    }
    // diagnostic views: the whole level, or only the hexagon's cut without the fade
    if (dump && std::strstr(dump, "noedge")) limit = false;
    if (dump && std::strstr(dump, "nofade")) area.fade_on = false;
    if (!area.fade_on && !(dump && std::strstr(dump, "nofade"))) limit = false;
    area.centre[0] = 0, area.centre[1] = t_height, area.centre[2] = float(-t_dist);
    std::memcpy(area.table, table.m, sizeof area.table);
    {
        // nothing past the fade is drawn: six planes, a hexagon whose sides sit just outside its
        // outer radius (planes cut big ground triangles exactly, where a radius per vertex wouldn't),
        // as play-space rows (inside >= 0), then in world space
        const double R = area.radius + area.fade + 0.005, cz = -t_dist;
        for (int r = 0; r < 6; r++) {
            const double a = (r * 60 + 30) * kPi / 180, c = std::cos(a), s = std::sin(a);
            const double row[4] = {-c, 0, -s, R + s * cz};
            for (int col = 0; col < 4; col++) {
                double v = 0;
                for (int k = 0; k < 4; k++) v += row[k] * table.m[k * 4 + col];
                area.planes[r * 4 + col] = v;
            }
        }
    }
    uint32_t idx[2] = {};
    for (int e = 0; e < 2 && !phantom; e++) {
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        with_queue(Q_ACQUIRE, [&] { xrAcquireSwapchainImage(xr.eyes[e].chain, &ai, &idx[e]); });
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        const double sw0 = now_s();
        xrWaitSwapchainImage(xr.eyes[e].chain, &wi);
        xr.sum_swait += now_s() - sw0;
    }
    SDL_GPUTransferBuffer *dumps[2] = {}, *hud_dump = nullptr, *screen_dumps[2] = {};
    struct PartDump {
        std::string name;
        SDL_GPUTransferBuffer *tb;
        SDL_GPUTexture *tex;
    };
    std::vector<PartDump> part_dumps;
    int lw = 0, lh = 0, bw = 0, bh = 0;
    SDL_GPUTexture *top = pica::gpu::vr_live_lcd(true, &lw, &lh);
    SDL_GPUTexture *bottom = xr.course ? nullptr : pica::gpu::vr_live_lcd(false, &bw, &bh);
    // the sky colour wherever the dome doesn't reach: the game's own, from the top of its view
    if (xr.course && top) pica::gpu::vr_live_sky_fill(cmd, top, 0.005f); // about 2 s to follow
    // the theatre's two pictures: the game's view from a pair of eyes, at twice the 3DS's pixels
    constexpr uint32_t SW = 800, SH = 480;
    bool screen_ok = false;
    float c_dist, c_width, c_sep;
    {
        std::lock_guard lk(cfg_lock);
        c_dist = cfg.cinema_distance, c_width = cfg.cinema_width, c_sep = cfg.cinema_separation;
    }
    if (xr.theatre) {
        if (!xr.screen[0]) {
            for (auto &t : xr.screen) t = pica::gpu::vr_live_make_target(SW, SH, false);
            xr.screen_depth = pica::gpu::vr_live_make_target(SW, SH, true);
        }
        // the pictures meet (zero parallax) halfway from the game camera to what it looks at, so
        // nearly everything sits behind the screen; eased over half a second through the cuts
        const float *p = info.pau;
        const double d = std::sqrt((p[3] - p[0]) * (p[3] - p[0]) + (p[4] - p[1]) * (p[4] - p[1]) + (p[5] - p[2]) * (p[5] - p[2]));
        const double want_zero = std::clamp(0.5 * d, 20.0, 20000.0);
        static double zero_t = 0;
        const double t = now_s(), k = 1 - std::exp(-std::clamp(t - zero_t, 0.0, 0.1) / 0.5);
        zero_t = t;
        xr.zero = xr.zero > 0 ? xr.zero + (want_zero - xr.zero) * k : want_zero;
        const double sep = c_sep / std::max(0.1f, c_width); // the eyes' separation on the screen, in NDC halves
        screen_ok = xr.screen[0] && xr.screen_depth;
        for (int e = 0; e < 2 && screen_ok; e++)
            // the pair's sides are swapped against the replay's NDC x, as measured: with -1 for the
            // left eye, far scenery came out 14 px further left in the right eye's picture (r1)
            screen_ok = pica::gpu::vr_live_theatre(cmd, xr.screen[e], xr.screen_depth, SW, SH, e ? -1 : 1, sep, xr.zero,
                                                   info.clear);
    }
    bool overlay_pass = false;
    auto draw_eye = [&](const XrView &view, SDL_GPUTexture *target, int e) {
        const M4 p = projection(view.fov, NEAR_M, FAR_M);
        const M4 v = view_of(view.pose);
        const M4 pv = mul(p, v);
        M4 world = mul(pv, table);
        M4 sky = mul(p, mul(rotation_only(v), mul(rot, scale(SKY_M / 83300.0, SKY_M / 83300.0, SKY_M / 83300.0))));
        pica::gpu::VrPanel panels[12];
        int np = 0;
        pica::gpu::VrArea eye_area = area;
        to_float(inverse(pv), eye_area.unproject);
        if (xr.theatre) {
            // the theatre: one picture per eye on a screen straight ahead at eye height, 5:3
            if (screen_ok) {
                const double sw = c_width, sh = sw * double(SH) / double(SW);
                to_float(mul(pv, mul(translate(0, 0, -c_dist), scale(sw, sh, 1))), panels[np].mvp);
                panels[np].tex = xr.screen[e], panels[np].min_alpha = 1, np++;
            }
        } else if (xr.course && h_mode == 0 && info.hud_tex && info.hud_w) {
            // the floating HUD: the game's own HUD sprites in a few groups hanging between you and
            // the play area, hud_range from the recentred head with their top edges hud_pitch below
            // straight ahead, each group turned to face the seated head. They're drawn over
            // everything (after the fade, no depth test), so the level never covers them, and
            // they're nearer than anything they cover. Crops are in 3DS pixels: the top screen's corner counters where their
            // draws are this frame and, from the lower screen's course strip (laid out by
            // course_hud_gpu.inc), the Star Medals with the reserve item, and the lives.
            struct Crop {
                double x, y, w, h;
                bool strip;
            };
            const Crop coins{info.hud_left[0], info.hud_left[1], info.hud_left[2], info.hud_left[3], false};
            const Crop timer{info.hud_right[0], info.hud_right[1], info.hud_right[2], info.hud_right[3], false};
            const Crop medals{0, 0, 134, 40, true}, lives{140, 0, 78, 40, true};
            const double R = h_range, s = 0.0011 * R * h_scale; // metres per 3DS pixel
            const double side = 15.5 * kPi / 180, top_down = h_pitch * kPi / 180; // the outer edges, the top edge
            // leaning in close fades it out, so it never fills your view
            const XrVector3f &eye = view.pose.position;
            // one group: its quads stacked downward from its top edge; `at` is its centre's turn
            // to the right of straight ahead
            auto group = [&](double at, std::initializer_list<Crop> crops, double align) {
                double gh = 0, gw = 0;
                auto shown = [&](const Crop &c) { return c.w > 0 && (!c.strip || info.hud_strip); };
                for (const Crop &c : crops)
                    if (shown(c)) gh += c.h * s, gw = std::max(gw, c.w * s);
                if (gh <= 0) return;
                const double down = top_down + gh / 2 / R, flat = R * std::cos(down);
                const double cx = flat * std::sin(at), cy = -R * std::sin(down), z = -flat * std::cos(at);
                const double face = std::atan2(cx, -z), lean = std::atan2(-cy, std::hypot(cx, z));
                const M4 frame = mul(translate(cx, cy, z), mul(rot_y(-face), rot_x(-lean)));
                const double gap = std::sqrt((eye.x - cx) * (eye.x - cx) + (eye.y - cy) * (eye.y - cy) +
                                              (eye.z - z) * (eye.z - z));
                const float fade = float(std::clamp((0.3 * R / 0.6 - gap) / (0.12 * R / 0.6), 0.0, 1.0));
                if (fade >= 1) return;
                double y = gh / 2;
                for (const Crop &c : crops) {
                    if (!shown(c)) continue;
                    const double w = c.w * s, h = c.h * s, x = align * (gw - w) / 2;
                    to_float(mul(pv, mul(frame, mul(translate(x, y - h / 2, 0), scale(w, h, 1)))), panels[np].mvp);
                    const double oy = c.strip ? pica::gpu::HUD_TOP_H : 0, k = pica::gpu::HUD_SCALE;
                    panels[np].uv[0] = float(c.x * k / info.hud_w), panels[np].uv[1] = float((c.y + oy) * k / info.hud_h);
                    panels[np].uv[2] = float(c.w * k / info.hud_w), panels[np].uv[3] = float(c.h * k / info.hud_h);
                    panels[np].tex = info.hud_tex, panels[np].min_alpha = 0, panels[np].premultiplied = true;
                    panels[np].mip = true, panels[np].front = true, panels[np].fade = fade;
                    np++;
                    y -= h;
                }
            };
            group(-side + std::max(coins.w, lives.w) * s / 2 / R, {coins, lives}, -1);
            group(0, {medals}, 0);
            group(side - timer.w * s / 2 / R, {timer}, 1);
        } else if (xr.course && h_mode == 1 && top && lw) {
            // the monitor: the whole top screen on a small screen standing on the far edge's rim,
            // leaning back to face the seated head
            const double pw = 0.24, ph = pw * lh / lw, lean = 0.46;
            double cx = 0, cz = -t_dist - area.radius * 0.8, cy = t_height + 0.005 + ph / 2 * std::cos(lean);
            double face = std::atan2(cx, -cz); // toward the head (the play space's origin)
            M4 model = mul(translate(cx, cy, cz - ph / 2 * std::sin(lean)),
                           mul(rot_y(-face), mul(rot_x(-lean), scale(pw, ph, 1))));
            to_float(mul(pv, model), panels[np].mvp);
            panels[np].tex = top;
            panels[np].min_alpha = 1;
            panels[np].premultiplied = true;
            np++;
        } else if (!xr.course && top) {
            // the top screen at 1.8 m, about 43 degrees wide, the lower screen under it
            const double tw = 1.4, th = tw * double(lh) / double(lw);
            to_float(mul(pv, mul(translate(0, 0.32, -1.8), scale(tw, th, 1))), panels[np].mvp);
            panels[np].tex = top, panels[np].min_alpha = 1, np++;
            if (bottom && bw) {
                const double bwm = tw * 320.0 / 400.0, bhm = bwm * double(bh) / double(bw);
                to_float(mul(pv, mul(translate(0, 0.32 - th / 2 - 0.03 - bhm / 2, -1.8), scale(bwm, bhm, 1))),
                         panels[np].mvp);
                panels[np].tex = bottom, panels[np].min_alpha = 1, np++;
            }
        }
        static const float flat_clear[4] = {0.05f, 0.05f, 0.06f, 1};
        pica::gpu::vr_live_eye(cmd, target, xr.eyes[e].depth, xr.w, xr.h, xr.course ? world.m : nullptr, sky.m,
                               xr.course ? info.clear : flat_clear, panels, np,
                               xr.course && limit ? &eye_area : nullptr, overlay_pass);
        // a change of view: black for 0.25 s, then a 0.35 s fade in (settings-standard section 4)
        if (xr.view_changed > 0) {
            const double since = now_s() - xr.view_changed;
            const float black = since < 0.25 ? 1.0f : float(std::max(0.0, 1 - (since - 0.25) / 0.35));
            if (black > 0) pica::gpu::vr_live_tint(cmd, target, xr.w, xr.h, black);
        }
    };
    for (int e = 0; e < 2; e++) {
        draw_eye(views[e], phantom ? xr.phantom[e] : xr.eyes[e].images[idx[e]], e);
        if (phantom) continue;
        auto &pv_out = xr.views[e];
        pv_out = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv_out.pose = views[e].pose;
        pv_out.fov = views[e].fov;
        pv_out.subImage.swapchain = xr.eyes[e].chain;
        pv_out.subImage.imageRect = {{0, 0}, {int32_t(xr.w), int32_t(xr.h)}};
    }
    if (dump) {
        // the dumps: both eyes again from the synthetic head into textures of their own, so the
        // headset never shows a synthetic view (diagnostic frames only)
        XrView dv[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        synthetic_views(dv);
        for (int e = 0; e < 2; e++) {
            static SDL_GPUTexture *off[2] = {};
            if (!off[e]) off[e] = pica::gpu::vr_live_make_target(xr.w, xr.h, false);
            draw_eye(dv[e], off[e], e);
            SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, xr.w * xr.h * 4, 0};
            dumps[e] = SDL_CreateGPUTransferBuffer(xr.dev, &tbi);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureRegion src{};
            src.texture = off[e], src.w = xr.w, src.h = xr.h, src.d = 1;
            SDL_GPUTextureTransferInfo dst{dumps[e], 0, xr.w, xr.h};
            SDL_DownloadFromGPUTexture(cp, &src, &dst);
            SDL_EndGPUCopyPass(cp);
        }
        for (int e = 0; e < 2 && xr.theatre && screen_ok; e++) {
            // the theatre's pictures as they are, before the screen
            SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, SW * SH * 4, 0};
            screen_dumps[e] = SDL_CreateGPUTransferBuffer(xr.dev, &tbi);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureRegion src{};
            src.texture = xr.screen[e], src.w = SW, src.h = SH, src.d = 1;
            SDL_GPUTextureTransferInfo dst{screen_dumps[e], 0, SW, SH};
            SDL_DownloadFromGPUTexture(cp, &src, &dst);
            SDL_EndGPUCopyPass(cp);
        }
        if (info.hud_tex && info.hud_w) {
            // the HUD atlas as it is (premultiplied, transparent around the sprites)
            SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, info.hud_w * info.hud_h * 4, 0};
            hud_dump = SDL_CreateGPUTransferBuffer(xr.dev, &tbi);
            SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureRegion src{};
            src.texture = info.hud_tex, src.w = info.hud_w, src.h = info.hud_h, src.d = 1;
            SDL_GPUTextureTransferInfo dst{hud_dump, 0, info.hud_w, info.hud_h};
            SDL_DownloadFromGPUTexture(cp, &src, &dst);
            SDL_EndGPUCopyPass(cp);
        }
        if (!xr.described) {
            // left-eye pictures of parts of the frame (what each rule took), first dump only
            struct Part {
                std::string name;
                int mask, draw;
                bool translucent, overlay;
            };
            std::vector<Part> parts = {{"overlay", -1, -1, false, true}, {"sky", 1 << 1, -1, false, false},
                                       {"backdrop", 1 << 5, -1, false, false}, {"translucent", 1, -1, true, false},
                                       {"cached", 1, -2, false, false}, {"live", 1, -3, false, false}};
            for (int i : pica::gpu::vr_live_translucent())
                if (parts.size() < 24) parts.push_back({"draw" + std::to_string(i), 1, i, false, false});
            for (auto &pt : parts) {
                SDL_GPUTexture *t = pica::gpu::vr_live_make_target(xr.w, xr.h, false);
                overlay_pass = pt.overlay;
                pica::gpu::vr_live_debug(pt.mask, pt.draw, pt.translucent);
                draw_eye(dv[0], t, 0);
                pica::gpu::vr_live_debug(-1, -1, false);
                overlay_pass = false;
                SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, xr.w * xr.h * 4, 0};
                SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(xr.dev, &tbi);
                SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
                SDL_GPUTextureRegion src{};
                src.texture = t, src.w = xr.w, src.h = xr.h, src.d = 1;
                SDL_GPUTextureTransferInfo dst{tb, 0, xr.w, xr.h};
                SDL_DownloadFromGPUTexture(cp, &src, &dst);
                SDL_EndGPUCopyPass(cp);
                part_dumps.push_back({pt.name, tb, t});
            }
        }
    }
    const double t1 = now_s();
    // everything that writes the images is on the queue before they go back
    SDL_GPUFence *fence = dump ? SDL_SubmitGPUCommandBufferAndAcquireFence(cmd) : nullptr;
    if (!dump && phantom && xr.runtime_on && !xr.phantom_fence) xr.phantom_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    else if (!dump && xr.fence_on && !phantom && !xr.eye_fence) xr.eye_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    else if (!dump) SDL_SubmitGPUCommandBuffer(cmd);
    pica::gpu::vr_live_end();
    pica::gpu::vr_live_lock(false);
    for (int e = 0; e < 2 && !phantom; e++) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        with_queue(Q_RELEASE, [&] { xrReleaseSwapchainImage(xr.eyes[e].chain, &ri); });
    }
    const double t2 = now_s();
    xr.sum_record += t1 - t0, xr.sum_submit += t2 - t1, xr.max_record = std::max(xr.max_record, t1 - t0);
    if (fence) {
        // diagnostics only: wait for this frame and save both eyes
        SDL_WaitForGPUFences(xr.dev, true, &fence, 1);
        SDL_ReleaseGPUFence(xr.dev, fence);
        for (int e = 0; e < 2; e++) {
            save_png(dumps[e], xr.dump_dir + "/" + dump + "_eye" + std::to_string(e) + ".png");
            SDL_ReleaseGPUTransferBuffer(xr.dev, dumps[e]);
        }
        if (hud_dump) {
            save_png(hud_dump, xr.dump_dir + "/" + dump + "_hud.png", info.hud_w, info.hud_h);
            SDL_ReleaseGPUTransferBuffer(xr.dev, hud_dump);
        }
        for (int e = 0; e < 2; e++)
            if (screen_dumps[e]) {
                save_png(screen_dumps[e], xr.dump_dir + "/" + dump + "_screen" + std::to_string(e) + ".png", SW, SH);
                SDL_ReleaseGPUTransferBuffer(xr.dev, screen_dumps[e]);
            }
        if (xr.theatre)
            LOG("[vr-dump] %s: theatre, frame %llu, zero parallax %.0f units (camera to target %.0f), %d world %d sky %d backdrop "
                "%d overlay %d hud draws", dump, (unsigned long long)info.serial, xr.zero,
                std::sqrt(double((info.pau[3] - info.pau[0]) * (info.pau[3] - info.pau[0]) + (info.pau[4] - info.pau[1]) * (info.pau[4] - info.pau[1]) +
                                 (info.pau[5] - info.pau[2]) * (info.pau[5] - info.pau[2]))),
                info.world, info.sky, info.backdrop, info.overlay, info.hud);
        for (auto &pd : part_dumps) {
            save_png(pd.tb, xr.dump_dir + "/" + dump + "_" + pd.name + ".png");
            SDL_ReleaseGPUTransferBuffer(xr.dev, pd.tb);
            SDL_ReleaseGPUTexture(xr.dev, pd.tex);
        }
        LOG("[vr-dump] %s: course %d, frame %llu, %d world (%d cached), %d sky, %d hud draws, anchor %.0f %.0f %.0f "
            "(target height %.0f) "
            "heading %.1f deg, head yaw %.1f pitch %.1f at %.3f %.3f %.3f; %d overlay and %d backdrop draws left out; "
            "motion blend %.2f",
            dump, int(xr.course), (unsigned long long)info.serial, info.world, info.cached, info.sky, info.hud,
            xr.anchor[0], xr.anchor[1], xr.anchor[2], double(info.pau[4]), xr.heading * 57.2958, double(xr.diag_yaw), double(xr.diag_pitch),
            double(xr.diag_pos[0]),
            double(xr.diag_pos[1]), double(xr.diag_pos[2]), info.overlay, info.backdrop, double(info.motion));
        LOG("[vr-dump] %s: hud strip %d, coins crop %.0f %.0f %.0fx%.0f, timer crop %.0f %.0f %.0fx%.0f", dump,
            int(info.hud_strip), double(info.hud_left[0]), double(info.hud_left[1]), double(info.hud_left[2]),
            double(info.hud_left[3]), double(info.hud_right[0]), double(info.hud_right[1]), double(info.hud_right[2]),
            double(info.hud_right[3]));
        // SM3DL_VR_DESCRIBE=<dump name> (diagnostics): the draw list again at that dump
        static const char *describe_at = std::getenv("SM3DL_VR_DESCRIBE");
        if (!xr.described) xr.described = true, pica::gpu::vr_live_describe();
        else if (describe_at && !std::strcmp(describe_at, dump)) pica::gpu::vr_live_describe();
    }
    return true;
}

void perf_line(double t, const XrFrameState &fs) {
    const double span = t - xr.perf_since;
    if (span < 10) return;
    const uint64_t pub = 0;
    (void)pub;
    const double n = xr.perf_fresh ? double(xr.perf_fresh) : 1;
    char line[512];
    std::snprintf(line, sizeof line,
                  "[vr-perf] fps=%.1f eyes=%.1f missed=%llu cpu=%.2fms wait=%.2f record=%.2f (max %.2f) submit=%.2f "
                  "period=%.2fms eye=%ux%u eye_rate=%d state=%d%s course=%d",
                  xr.perf_display / span, xr.perf_fresh / span, (unsigned long long)xr.perf_missed,
                  xr.sum_frame_cpu / double(std::max<uint64_t>(1, xr.perf_display)) * 1e3,
                  xr.sum_wait / double(std::max<uint64_t>(1, xr.perf_display)) * 1e3, xr.sum_record / n * 1e3,
                  xr.max_record * 1e3, xr.sum_submit / n * 1e3, double(fs.predictedDisplayPeriod) * 1e-6, xr.w, xr.h,
                  cfg.eye_rate, int(xr.state), fs.shouldRender ? "" : (xr.force ? " standby forced" : " standby"),
                  int(xr.course));
    const double nd = double(std::max<uint64_t>(1, xr.perf_display)) / 1e3;
    LOG("%s q_wait=%.2f q_hold=%.2f/%.2f/%.2f/%.2f (max %.2f) swait=%.2f gwait=%.2f %s", line, xr.q_wait / nd,
        xr.q_hold[Q_BEGIN] / nd, xr.q_hold[Q_END] / nd, xr.q_hold[Q_ACQUIRE] / nd, xr.q_hold[Q_RELEASE] / nd, xr.q_max * 1e3,
        xr.sum_swait / nd, xr.sum_gwait / nd, pica::gpu::vr_live_stats().c_str());
    xr.q_wait = xr.q_max = xr.sum_swait = xr.sum_gwait = 0;
    for (double &q : xr.q_hold) q = 0;
    xr.perf_since = t;
    xr.perf_display = xr.perf_fresh = xr.perf_missed = 0;
    xr.sum_wait = xr.sum_record = xr.sum_submit = xr.sum_frame_cpu = xr.max_record = 0;
}

void shutdown_xr() {
    for (auto &e : xr.eyes)
        if (e.chain) xrDestroySwapchain(e.chain), e.chain = XR_NULL_HANDLE;
    if (xr.set) xrDestroyActionSet(xr.set), xr.set = XR_NULL_HANDLE;
    if (xr.play) xrDestroySpace(xr.play), xr.play = XR_NULL_HANDLE;
    if (xr.view) xrDestroySpace(xr.view), xr.view = XR_NULL_HANDLE;
    if (xr.session) xrDestroySession(xr.session), xr.session = XR_NULL_HANDLE;
    if (xr.instance) xrDestroyInstance(xr.instance), xr.instance = XR_NULL_HANDLE;
    LOG("[openxr] shut down");
}

void loop() {
#ifdef __linux__
    pthread_setname_np(pthread_self(), "xr-eyes"); // for /proc and perf
#endif
    xr.started = xr.perf_since = now_s();
    bool requested_exit = false;
    double quit_at = 0;
    while (true) {
        poll_events();
        if (xr.quit && !requested_exit) {
            requested_exit = true, quit_at = now_s();
            if (xr.running) xrRequestExitSession(xr.session);
        }
        if (requested_exit && (!xr.running || now_s() - quit_at > 2)) break;
        if (!xr.running) {
            SDL_Delay(10);
            continue;
        }
        const double t_start = now_s(), cpu0 = thread_s();
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        if (!ok(xrWaitFrame(xr.session, nullptr, &fs), "xrWaitFrame")) {
            SDL_Delay(5);
            continue;
        }
        const double t_waited = now_s();
        if (xr.eye_fence) {
            const double g0 = now_s();
            SDL_WaitForGPUFences(xr.dev, true, &xr.eye_fence, 1);
            SDL_ReleaseGPUFence(xr.dev, xr.eye_fence);
            xr.eye_fence = nullptr;
            xr.sum_gwait += now_s() - g0;
        }
        bool begun = false;
        with_queue(Q_BEGIN, [&] { begun = ok(xrBeginFrame(xr.session, nullptr), "xrBeginFrame"); });
        if (!begun) continue;
        if (xr.last_display_time && fs.predictedDisplayPeriod > 0) {
            double steps = double(fs.predictedDisplayTime - xr.last_display_time) / double(fs.predictedDisplayPeriod);
            xr.perf_missed += uint64_t(std::max(0L, std::lround(steps) - 1));
        }
        xr.last_display_time = fs.predictedDisplayTime;
        const double t = now_s();
        sync_actions(std::clamp(t - xr.last_cpu, 0.0, 0.1));
        xr.last_cpu = t;
        // recentre: once the headset is really in view (0.4 s of focus), and on a View hold
        if (xr.recentre_pending && fs.shouldRender && xr.focused_since > 0 && t - xr.focused_since > 0.4) {
            xr.recentre_pending = false;
            recentre(fs.predictedDisplayTime);
        }
        if (cfg_dirty_at > 0 && t - cfg_dirty_at > 1.0) {
            std::lock_guard lk(cfg_lock);
            cfg_dirty_at = 0;
            save_settings();
        }
        static double files_checked = 0;
        if (xr.force && t - files_checked > 0.3) {
            files_checked = t;
            std::error_code ec;
            const bool was = xr.forcing;
            xr.forcing = xr.force_file.empty() || std::filesystem::exists(xr.force_file, ec);
            if (was != xr.forcing) LOG("[vr] forced render %s", xr.forcing ? "on" : "off");
            if (!xr.fence_file.empty()) {
                const bool on = std::filesystem::exists(xr.fence_file, ec);
                if (on != xr.fence_on) LOG("[vr] eye fence wait %s", on ? "on" : "off");
                xr.fence_on = on;
            }
            if (xr.force_hz > 0 && !xr.force_hz_file.empty()) {
                const bool hz = std::filesystem::exists(xr.force_hz_file, ec);
                if (hz != xr.hz_on) LOG("[vr] forced eyes at %.0f Hz %s", xr.force_hz, hz ? "on" : "off");
                xr.hz_on = hz;
            }
            if (!xr.runtime_file.empty()) {
                const bool on = std::filesystem::exists(xr.runtime_file, ec);
                if (on != xr.runtime_on) LOG("[vr] paced passes wait like the runtime %s", on ? "on" : "off");
                xr.runtime_on = on;
            }
        }
        const bool synthetic = !fs.shouldRender && xr.forcing;
        const bool render = fs.shouldRender || xr.forcing;
        // the synthetic head's schedule (diagnostic runs, standby only)
        const char *dump = nullptr;
        if (render && !xr.dump_file.empty() && xr.perf_display % 9 == 0) {
            // SM3DL_VR_DUMP_FILE: a dump now, "<name> [<yaw> <pitch> <x> <y> <z>]" (the synthetic head)
            std::ifstream in(xr.dump_file);
            std::string line;
            if (in && std::getline(in, line) && !line.empty()) {
                std::error_code ec;
                std::filesystem::remove(xr.dump_file, ec);
                std::istringstream ls(line);
                std::string name;
                float v[5] = {0, 0, 0, 0, 0};
                ls >> name >> v[0] >> v[1] >> v[2] >> v[3] >> v[4];
                xr.diag_yaw = v[0], xr.diag_pitch = v[1], xr.diag_pos[0] = v[2], xr.diag_pos[1] = v[3], xr.diag_pos[2] = v[4];
                xr.dump_name = name.substr(0, 60);
                if (!xr.dump_name.empty()) dump = xr.dump_name.c_str();
            }
        }
        if (render && !dump)
            for (auto &d : xr.diag)
                if (!d.done && xr.course_since > 0 && t - xr.course_since >= d.at) {
                    xr.diag_yaw = d.yaw, xr.diag_pitch = d.pitch, xr.diag_pos[0] = d.x, xr.diag_pos[1] = d.y,
                    xr.diag_pos[2] = d.z;
                    if (t - xr.course_since >= d.at + 0.5 && !xr.dump_dir.empty()) d.done = true, dump = d.name.c_str();
                    break;
                }
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        bool submit = false;
        if (render) {
            xr.frame_index++;
            const int every = cfg.eye_rate == 60 && fs.predictedDisplayPeriod < 10'000'000 ? 2 : 1;
            const bool fresh = !xr.have_layer || every == 1 || xr.frame_index % uint64_t(every) == 0 || dump;
            if (fresh) {
                // shown for `every` frames: draw for the middle of them
                XrTime when = fs.predictedDisplayTime + (every - 1) * fs.predictedDisplayPeriod / 2;
                if (render_eyes(fs, when, synthetic, dump)) xr.have_layer = true, xr.perf_fresh++;
            }
            if (xr.have_layer) {
                layer.space = xr.play;
                layer.viewCount = 2;
                layer.views = xr.views;
                submit = true;
            }
        } else {
            xr.have_layer = false;
        }
        const XrCompositionLayerBaseHeader *layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer)};
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = xr.blend;
        ei.layerCount = submit ? 1 : 0;
        ei.layers = submit ? layers : nullptr;
        with_queue(Q_END, [&] { ok(xrEndFrame(xr.session, &ei), "xrEndFrame"); });
        // SM3DL_VR_FORCE_HZ (diagnostic): in forced standby xrWaitFrame blocks about 100 ms a call,
        // so after each real frame come 2 s of eye passes paced from our own clock at that rate, the
        // same recording and submits into textures of their own. The eye thread's CPU and GPU load
        // is then the worn one's (less the compositor) but for the 0.1 s gap every 2 s. A pass that
        // starts a whole frame late counts as missed.
        if (synthetic && xr.force_hz > 0 && xr.hz_on && xr.have_layer && !dump) {
            const double step = 1.0 / xr.force_hz;
            const long extra = std::lround(2.0 / step);
            xr.phantom_next = now_s() - step;
            for (long k = 0; k < extra; k++) {
                if (!xr.phantom[0])
                    for (auto &p : xr.phantom) p = pica::gpu::vr_live_make_target(xr.w, xr.h, false);
                xr.phantom_next += step;
                const double late = now_s() - xr.phantom_next;
                if (late > step) xr.perf_missed++, xr.phantom_next = now_s();
                else if (late < 0) {
                    const double s0 = now_s();
                    std::this_thread::sleep_for(std::chrono::duration<double>(-late));
                    xr.sum_wait += now_s() - s0;
                }
                if (xr.phantom_fence) {
                    if (xr.fence_on) {
                        const double g0 = now_s();
                        SDL_WaitForGPUFences(xr.dev, true, &xr.phantom_fence, 1);
                        xr.sum_gwait += now_s() - g0;
                    }
                    with_queue(Q_BEGIN, [&] { SDL_WaitForGPUFences(xr.dev, true, &xr.phantom_fence, 1); });
                    SDL_ReleaseGPUFence(xr.dev, xr.phantom_fence);
                    xr.phantom_fence = nullptr;
                }
                if (render_eyes(fs, fs.predictedDisplayTime, true, nullptr, true)) xr.perf_fresh++;
                xr.perf_display++;
            }
        }
        xr.perf_display++;
        xr.sum_wait += t_waited - t_start;
        xr.sum_frame_cpu += thread_s() - cpu0;
        perf_line(now_s(), fs);
    }
    shutdown_xr();
    LOG("[vr] exiting");
    std::fflush(stdout), std::fflush(stderr);
    std::_Exit(0);
}

void on_term(int) { xr.quit = true; }

} // namespace

void xr_before_device() {
    static bool done = false;
    if (done) return;
    done = true;
    if (std::strcmp(env_or("SM3DL_VR_XR", "1"), "0") == 0) return;
    load_settings();
    if (!create_instance()) {
        if (xr.instance) xrDestroyInstance(xr.instance), xr.instance = XR_NULL_HANDLE;
        LOG("[openxr] no headset; the game runs flat");
        return;
    }
    static const SM3DL_VulkanXRHooks hooks{nullptr, hook_instance, hook_physical, hook_device};
    SM3DL_SetVulkanXRHooks(&hooks);
}

void xr_start(SDL_GPUDevice *device) {
    SM3DL_SetVulkanXRHooks(nullptr);
    if (!xr.instance || xr.thread.joinable()) return;
    xr.dev = device;
    xr.force = std::atoi(env_or("SM3DL_VR_FORCE_RENDER", "0")) != 0;
    xr.force_hz = std::atof(env_or("SM3DL_VR_FORCE_HZ", "0"));
    xr.force_hz_file = env_or("SM3DL_VR_FORCE_HZ_FILE", "");
    xr.fence_on = std::atoi(env_or("SM3DL_VR_EYE_FENCE", "1")) != 0;
    xr.fence_file = env_or("SM3DL_VR_EYE_FENCE_FILE", "");
    xr.runtime_file = env_or("SM3DL_VR_FORCE_RUNTIME_FILE", "");
    xr.dump_dir = env_or("SM3DL_VR_DUMP_DIR", "");
    xr.force_file = env_or("SM3DL_VR_FORCE_FILE", "");
    xr.dump_file = env_or("SM3DL_VR_DUMP_FILE", "");
    xr.theatre_file = env_or("SM3DL_VR_THEATRE_FILE", "");
    if (const char *e = std::getenv("SM3DL_VR_DIAG_VIEWS")) {
        std::string list = e;
        std::replace(list.begin(), list.end(), ',', ';'); // either separates the views
        std::stringstream ss(list);
        std::string item;
        while (std::getline(ss, item, ';')) {
            DiagView d{};
            char name[64] = {};
            // <seconds>:<yaw>:<pitch>:<x>:<y>:<z>:<name>, or without the pitch (level)
            if (std::sscanf(item.c_str(), "%lf:%f:%f:%f:%f:%f:%63s", &d.at, &d.yaw, &d.pitch, &d.x, &d.y, &d.z, name) == 7 ||
                (d.pitch = 0, std::sscanf(item.c_str(), "%lf:%f:%f:%f:%f:%63s", &d.at, &d.yaw, &d.x, &d.y, &d.z, name) == 6))
                d.name = name, xr.diag.push_back(d);
        }
    }
    if (!create_session() || !create_swapchains()) {
        LOG("[openxr] the headset didn't start; the game runs flat");
        shutdown_xr();
        return;
    }
    create_actions();
    pica::gpu::vr_live_enable(true);
    xr.active = true;
    if (xr.force) LOG("[vr] forced render (diagnostic run): eyes in standby from a synthetic seated head, the game keeps running");
    std::signal(SIGTERM, on_term);
    xr.thread = std::thread(loop);
    xr.thread.detach();
}

bool xr_input(frontend::Input &in) {
    if (!xr.active) return false;
    std::lock_guard lk(xr.pad_lock);
    in.buttons |= xr.pad.buttons;
    if (std::hypot(xr.pad.lx, xr.pad.ly) > 0.2f) {
        // turn the stick to the right by stick_turn: up becomes the direction you face across the table
        const double tr = xr.stick_turn.load(std::memory_order_relaxed), c = std::cos(tr), s = std::sin(tr);
        const double x = c * xr.pad.lx + s * xr.pad.ly, y = -s * xr.pad.lx + c * xr.pad.ly;
        const double m = std::max({std::fabs(x), std::fabs(y), 1.0}); // keep it inside the square the game expects
        in.circle_x = int16_t(std::clamp(x / m, -1.0, 1.0) * 156);
        in.circle_y = int16_t(std::clamp(y / m, -1.0, 1.0) * 156);
    }
    const bool reserve = xr.pad.reserve;
    xr.pad.reserve = false;
    return reserve;
}

int xr_game_frames() { return xr.active ? cfg.game_frames : 60; }
float xr_wake_units() { return wake_units.load(std::memory_order_relaxed); }

void xr_hold_game() {
    if (!xr.active || xr.force) return;
    // standby, the system menu or not started yet: the game waits here (and so does its logic)
    static bool held = false;
    while (xr.active && !xr.quit && xr.state != XR_SESSION_STATE_FOCUSED) {
        if (!held) held = true, LOG("[vr] the game waits while the headset isn't in use (state %d)", int(xr.state));
        SDL_Delay(5);
    }
    if (held) held = false, LOG("[vr] the game runs again");
}

#endif

} // namespace sm3dl_vr
