// VR capture camera and logic checks (SM3DL_VR builds only).
//
// The 60 fps patch's camera_entry (EUR 0x3a19bc) runs with stage 0 at the top of every dispatch,
// before the logic tick, where it writes the real camera back, and with stage 1 (and 2 for a second
// eye) inside the draw, where it writes the blended camera. The build renames the recompiled
// function to f_003a19bc_orig (tools/vr_wrap.py) and this file takes its name, so every call goes
// through here.
//
// SM3DL_VR_WIDE=dist=<k>,pitch=<deg>,fov=<deg>[,file=<path>]
//   After a render stage, swap in a capture camera: the same target, the game camera's heading,
//   <k> times its distance, <pitch> degrees above the target, and a vertical field of view of
//   <fov> degrees (0 keeps the game's). With file=, the swap is on only while <path> exists. The
//   real camera goes back before the next stage 0, so logic, collision and the stick direction
//   never see the capture camera.
// SM3DL_VR_STATE=<csv>
//   One row per logic tick, written just before the tick runs: Mario's position, the real camera,
//   the course timer, and a hash and count of the xorshift RNG (0x24b12c) calls made outside the
//   draw (the logic tick) and inside it. SM3DL_VR_MARIO=<address> reads Mario's position there.
// SM3DL_VR_SCRIPT=<file>
//   Drives the pad from a script keyed by logic tick instead of host time. Lines are
//   "<tick> <buttons> [<circle x> <circle y>]" (buttons as in SM3DL_CONTROL, or "-"), each
//   holding from that tick on. Tick 0 is the first logic tick, after <file>.go appears, with an
//   active camera that wasn't seen before (entering a course). While it runs, the HID timer stops writing
//   the pad ring and the pad gets exactly one sample just before each logic tick.
//   SM3DL_VR_CAPTURE_AT=<tick>,... starts a VR capture just before each of these script ticks.
// The play area wakes its actors. The actor clipping judge's range tests, 0x33013c (view frustum
//   widened by the actor's radius, with the far distance in s2, -1 for none; r0 the judge, r1 the
//   actor's position) and 0x330134 (the same with the judge's own far distance at judge+0x58),
//   called from the group and single-actor judges at 0x3313c4 and 0x331464, also answer "in range"
//   for an actor within a cylinder around the game camera's target: the play area's outer fade
//   radius in game units plus a margin for the table anchor's lag (xr_wake_units, vr_xr.cpp), and
//   6,000 units up or down. So everything the table draws is awake and moves, and actors past it
//   are clipped as the game does it. It runs in the logic tick, from the real camera, so it changes
//   logic on purpose: enemies wake earlier. SM3DL_VR_WAKE=0 turns it off, =<units> sets the radius.
// SM3DL_VR_CLIP=log|off
//   Probe the range tests: "log" counts their calls and results per logic tick and where they ran,
//   and logs the judge's camera (judge+0x24 position, +0x18 forward, +0x58 far distance) against
//   the real camera every 300 ticks, with how many the play area woke. "off" also answers "in
//   range" to every call, so nothing is clipped (measuring only).
// SM3DL_VR_FROZEN=1|live|check|log|live,log
//   The frozen-draw rule, off by default since the play area wakes what it draws (2026-11-25). On,
//   a clipped actor stays drawn, frozen, by the game for its first frames and then from a cache
//   of one of them (see f_0032fcec below and src/vr_replay_gpu.inc). live keeps the game drawing
//   it every frame instead. check builds the caches but keeps drawing frozen actors live, and
//   measures how far the live draws are from the cached ones. log also logs each actor it keeps
//   drawn, once: its name, class (vtable) and the start of the actor and its draw info.
//   When the clipping judge clips an actor, startClipped (0x2795c0) asks for the actor to leave
//   both the scene (movement and animation, 0x252b04) and the draw (0x250f94). The rule drops only
//   the draw request, so a clipped actor stays on the table in its last pose and doesn't move, and
//   drops endClipped's matching draw reconnect (0x250f7c from 0x2797f4) for the same actor. Logic
//   is untouched.
#include "frontend/frontend.h"
#include "log.h"
#include "memory.h"
#include "recomp.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
extern void (*vr_trace_hook)(const Ctx *ctx, uint32_t addr); // log.cpp (VR builds)
void f_003a19bc_orig(Ctx *ctx);
void f_0024b12c_orig(Ctx *ctx);
void f_0036de88(Ctx *ctx); // LookAt: rebuilds the 3x4 view at cam+4 from pos, at, up
void f_00265b90(Ctx *ctx); // stereo camera setup from the central camera
void f_0033013c_orig(Ctx *ctx);
void f_00330134_orig(Ctx *ctx);
void f_00250f94_orig(Ctx *ctx); // ask for an actor's draw to be disconnected
void f_00250f7c_orig(Ctx *ctx); // ask for it to be connected again
void f_0032fcec_orig(Ctx *ctx); // draw a class's instances (r0 its draw object)
void f_00190f58_orig(Ctx *ctx); // draw one shape (r0) of one model (r1)
void f_00335704_orig(Ctx *ctx); // a single-instance draw object's draw (r0)
}

namespace pica::gpu { // the frozen-actor cache, src/vr_replay_gpu.inc
void vr_cache_walk(const float view[12], const float pau[9]); // pau: the camera's position, target, up
void vr_cache_span(uint32_t lo, uint32_t hi, uint32_t actor, int mode); // 1 keep its draws, 2 or 3 check them
void vr_cache_insert(uint32_t at, uint32_t actor);
int vr_cache_state(uint32_t actor); // 0 none, 1 capturing, 2 cached, 3 or 4 drawn live
void vr_cache_measure_only();
void vr_cache_drop(uint32_t actor, bool woke);
void vr_cache_log(uint32_t tick);
} // namespace pica::gpu

namespace hle {
void vr_hid_pump(); // hid.cpp (VR builds): one pad sample now, from vr_hid_script_input
}

namespace sm3dl_vr {
void xr_hold_game(); // src/vr_xr.cpp: returns once the game may run (the headset isn't in standby)
int xr_game_frames(); // src/vr_xr.cpp: 30 or 60 guest frames drawn a second while the headset is on
float xr_wake_units(); // src/vr_xr.cpp: the play area's wake radius around the camera's target, game units
}

static std::string actor_name(uint32_t actor);

namespace sm3dl_vr {
namespace {

constexpr uint32_t CONTROL = 0x00432000;
constexpr uint32_t DISPATCH = CONTROL + 0x08, TICKS = CONTROL + 0x40;
constexpr uint32_t STEREO_ARGS = CONTROL + 0xc00, ACTIVE = CONTROL + 0xe00;
constexpr uint32_t LOOKAT_VTABLE = 0x003d9628;

uint32_t rd(uint32_t p) { return p && !(p & 3u) && mem::is_committed(p) ? mem::read32(p) : 0u; }
float rdf(uint32_t p) { return std::bit_cast<float>(rd(p)); }
void wrf(uint32_t p, float v) { mem::write32(p, std::bit_cast<uint32_t>(v)); }

// the camera the patch would pick: *(*(*(*0x3e23c4+0x54)+0x20)) with the LookAtCamera vtable
uint32_t active_camera() {
    uint32_t p = rd(0x003e23c4);
    for (uint32_t off : {0x54u, 0x20u, 0u}) p = p ? rd(p + off) : 0;
    return p && rd(p) == LOOKAT_VTABLE ? p : 0;
}

struct Wide {
    bool on = false;
    float dist = 4, pitch = 45, fov = 0;
    std::filesystem::path file;
} wide;

struct Clip {
    int mode = 0; // 0 none, 1 log, 2 off
    uint32_t judge = 0;
    uint32_t in_logic = 0, out_logic = 0, in_render = 0, out_render = 0, woken = 0;
    bool wake = true;     // the play area's cylinder
    float wake_units = 0; // its radius from SM3DL_VR_WAKE (0: the settings')
    uint64_t woken_total = 0;
} clip;

// the frozen-draw rule: actors whose draw disconnect was dropped, so their endClipped reconnect
// must be dropped too. With the cache on, each one's draw object (its models' drawer, actor+0x18
// then +0x18) is looked up when the game draws it.
struct Frozen {
    bool on = false, log = false, cache = true, check = false;
    std::vector<uint32_t> kept, seen;
    struct Kept {
        uint32_t actor, froze, next_check; // the walks it froze in and gets drawn live again for a check
        bool live_logged = false;
        uint32_t walk = ~0u; // the walk `cached` and `check` were decided for (all its shapes go the same way)
        bool cached = false, check = false;
    };
    // A draw object (actor+0x18, then +0x18) belongs to the actor's class, not the actor: one
    // 0x32fcec call draws every connected instance of the class (32 BlockBrickCoins, 20
    // BlockQuestionCoins, all the coins and Goombas). Each instance is its own model, the first word
    // of its entries in the draw object's lists, and 0x190f58 draws one shape of one model. So the
    // cache works per model: a kept actor's model is looked up once, and its shapes are the ones
    // skipped and kept.
    std::unordered_map<uint32_t, Kept> by_model;
    std::vector<uint32_t> unmapped;                                      // kept actors with no model found yet
    // A kept actor with no model in a class list, whose draw object serves one instance only (capacity
    // 1 at +0x24): its whole 0x32fcec call is its own, so the call is what gets kept and skipped.
    std::unordered_map<uint32_t, Kept> by_draw;
    uint32_t by_draw_seen = 0; // of them, how many the walk has drawn through 0x32fcec
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> woke;    // model: actor, walk it woke in
    uint32_t dropped = 0, reconnects_dropped = 0, other = 0;
    uint32_t walks = 0, cached_skips = 0, live_draws = 0, mapped_walk = ~0u, no_model = 0;
    uint32_t scene_camera = 0, scene = 0;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> kept_info; // actor: its class (vtable), the scene it froze in
} frozen;
constexpr uint32_t CMD_WRITE = 0x003e2e30; // the game's command buffer write pointer
// A cached actor is drawn live once now and then, and its draws checked against the cache: the
// first time 6 walks after it froze (its cache is taken at 2), then every 30 walks (half a second).
// One that went somewhere (a rail it keeps riding, a bird) is drawn live from then on, so it
// doesn't jump when it wakes. Animation in place (a coin turning, a flag waving) stays frozen.
constexpr uint32_t CHECK_FIRST = 6, CHECK_EVERY = 30;

// SM3DL_VR_PROBE=<dir>,<tick>[,<dispatches>]: every guest call (address, r0, r1, lr, thread) and
// every command list and draw the runtime processes, in one sequence, from the dispatch before
// logic tick <tick> for <dispatches> dispatches (4 by default). For finding who draws what.
struct Probe {
    std::string dir;
    uint32_t tick = 0, dispatches = 4, left = 0;
    struct Ev {
        uint32_t kind, addr, r0, r1, lr, thread;
    };
    std::vector<Ev> evs;
    std::mutex lock;
} probe;

struct State {
    std::FILE *csv = nullptr;
    uint32_t rng_logic = 0, rng_other = 0, n_logic = 0, n_other = 0;
} state;

struct Script {
    std::string path;
    std::vector<std::pair<int, frontend::Input>> lines;
    bool armed = false, running = false;
    int start_tick = 0;
    frontend::Input now{};
} script;
std::chrono::steady_clock::time_point script_t0;

// the real camera while the capture camera is in place
uint32_t swapped = 0;
float real[9];
uint32_t proj_addr = 0; // the original projection the stereo setup reads, while widened
float real_proj[16];
uint32_t last_camera = 0, dispatches = 0;
bool wide_file_on = false;
// the last capture camera and the real one it stood in for. The runtime draws a frame's command
// list after the next stage 0, so the capture can't read the camera from memory at draw time.
float last_real[9], last_cap[9], last_cot = 0;
bool have_last = false;
bool rendering = false; // between a render stage and the next stage 0
bool capture_due = false; // SM3DL_VR_CAPTURE_AT: start a capture at the next draw walk

void init() {
    static bool done = false;
    if (done) return;
    done = true;
    if (const char *e = std::getenv("SM3DL_VR_WIDE")) {
        wide.on = true;
        std::stringstream ss(e);
        std::string kv;
        while (std::getline(ss, kv, ',')) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "dist") wide.dist = std::strtof(v.c_str(), nullptr);
            else if (k == "pitch") wide.pitch = std::strtof(v.c_str(), nullptr);
            else if (k == "fov") wide.fov = std::strtof(v.c_str(), nullptr);
            else if (k == "file") wide.file = v;
        }
        LOG("vr: capture camera dist x%.2f pitch %.1f fov %.1f%s%s", wide.dist, wide.pitch, wide.fov,
            wide.file.empty() ? "" : " while ", wide.file.string().c_str());
    }
    if (const char *e = std::getenv("SM3DL_VR_CLIP")) {
        clip.mode = std::strcmp(e, "off") == 0 ? 2 : 1;
        LOG("vr: clipping probe %s", clip.mode == 2 ? "off (nothing clipped; logic changes)" : "log");
    }
    if (const char *e = std::getenv("SM3DL_VR_WAKE")) {
        clip.wake = std::strcmp(e, "0") != 0;
        clip.wake_units = std::strtof(e, nullptr);
        if (clip.wake_units < 100) clip.wake_units = 0;
    }
    LOG("vr: the play area wakes its actors: %s", !clip.wake ? "off (the game's own clipping)"
        : clip.wake_units > 0 ? "on, radius from SM3DL_VR_WAKE" : "on, out to the fade and a margin");
    if (const char *e = std::getenv("SM3DL_VR_FROZEN")) {
        std::string v = e;
        frozen.on = v != "0", frozen.log = v.find("log") != std::string::npos, frozen.cache = v.find("live") == std::string::npos;
        frozen.check = v.find("check") != std::string::npos;
        if (frozen.check) pica::gpu::vr_cache_measure_only();
    }
    LOG("vr: clipped actors %s", !frozen.on ? "are hidden (the game's rule)"
                                 : frozen.cache ? "stay drawn, frozen, from a cache of their first frozen frame"
                                                : "stay drawn, frozen, drawn by the game every frame");
    if (const char *e = std::getenv("SM3DL_VR_PROBE")) {
        std::string v = e;
        auto c1 = v.find(',');
        probe.dir = v.substr(0, c1);
        if (c1 != std::string::npos) {
            probe.tick = uint32_t(std::strtoul(v.c_str() + c1 + 1, nullptr, 0));
            auto c2 = v.find(',', c1 + 1);
            if (c2 != std::string::npos) probe.dispatches = uint32_t(std::strtoul(v.c_str() + c2 + 1, nullptr, 0));
        }
        LOG("vr: probe at tick %u for %u dispatches into %s", probe.tick, probe.dispatches, probe.dir.c_str());
    }
    if (const char *e = std::getenv("SM3DL_VR_STATE")) {
        state.csv = std::fopen(e, "wb");
        if (state.csv)
            std::fputs("tick,scene,dispatch,camera,x,y,z,cpx,cpy,cpz,cax,cay,caz,timer,rng_logic,n_logic,rng_other,n_other,"
                       "script\n", state.csv);
    }
    if (const char *e = std::getenv("SM3DL_VR_SCRIPT")) {
        script.path = e;
        std::ifstream in(e);
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream ls(line);
            int tick;
            std::string buttons;
            int cx = 0, cy = 0;
            if (!(ls >> tick >> buttons)) continue;
            ls >> cx >> cy;
            frontend::Input input;
            static const std::pair<const char *, uint32_t> names[] = {
                {"a", 1u << 0}, {"b", 1u << 1}, {"select", 1u << 2}, {"start", 1u << 3}, {"right", 1u << 4},
                {"left", 1u << 5}, {"up", 1u << 6}, {"down", 1u << 7}, {"r", 1u << 8}, {"l", 1u << 9},
                {"x", 1u << 10}, {"y", 1u << 11}};
            std::stringstream bs(buttons);
            std::string b;
            while (std::getline(bs, b, '+'))
                for (auto &[n, bit] : names)
                    if (b == n) input.buttons |= bit;
            input.circle_x = int16_t(cx), input.circle_y = int16_t(cy);
            script.lines.push_back({tick, input});
        }
        LOG("vr: input script %s, %zu lines", e, script.lines.size());
    }
}

bool wide_active() {
    if (!wide.on) return false;
    if (wide.file.empty()) return true;
    if (dispatches % 15 == 0) {
        std::error_code ec;
        wide_file_on = std::filesystem::exists(wide.file, ec);
    }
    return wide_file_on;
}

void call(Ctx *ctx, void (*fn)(Ctx *), uint32_t r0, uint32_t r1, uint32_t r2 = 0) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[14] = 0;
    fn(ctx);
}

// rebuild cam's view and, when the saved stereo arguments belong to it, the eye cameras
void rebuild(Ctx *ctx, uint32_t cam) {
    Ctx saved = *ctx;
    call(ctx, f_0036de88, cam, cam + 4);
    if (rd(STEREO_ARGS + 8) == cam) {
        *ctx = saved;
        ctx->s[0] = rd(STEREO_ARGS + 0x10), ctx->s[1] = rd(STEREO_ARGS + 0x14);
        call(ctx, f_00265b90, rd(STEREO_ARGS), rd(STEREO_ARGS + 4), cam);
    }
    *ctx = saved;
}

void restore(Ctx *ctx) {
    if (!swapped) return;
    if (rd(swapped) == LOOKAT_VTABLE) {
        for (int i = 0; i < 9; i++) wrf(swapped + 0x34 + 4 * uint32_t(i), real[i]);
        if (proj_addr)
            for (int i = 0; i < 16; i++) wrf(proj_addr + 4 * uint32_t(i), real_proj[i]);
        rebuild(ctx, swapped);
    }
    swapped = 0, proj_addr = 0;
}

void dump_camera(uint32_t cam) {
    uint32_t obj = rd(STEREO_ARGS), r1 = rd(STEREO_ARGS + 4);
    LOG("vr: camera %08x stereo args %08x %08x %08x d0 %g %g", cam, obj, r1, rd(STEREO_ARGS + 8),
        rdf(STEREO_ARGS + 0x10), rdf(STEREO_ARGS + 0x14));
    auto row = [](const char *name, uint32_t a, int n) {
        std::string s;
        char buf[32];
        for (int i = 0; i < n; i++) std::snprintf(buf, sizeof buf, " %.6g", rdf(a + 4 * uint32_t(i))), s += buf;
        LOG("vr:  %s @%08x:%s", name, a, s.c_str());
    };
    row("cam+0x04 view", cam + 4, 12);
    row("cam+0x34 pos/at/up", cam + 0x34, 9);
    row("cam+0x58..", cam + 0x58, 24);
    if (r1) row("r1", r1, 32);
    if (obj)
        for (uint32_t off = 0; off < 0x2c0; off += 0x40) {
            char name[16];
            std::snprintf(name, sizeof name, "obj+%03x", off);
            row(name, obj + off, 16);
        }
}

// widen the original projection the stereo setup reads. Its r1 is the camera's projection object
// (cam+0xb0 in courses), which holds a row-major 4x4 at +8 (near 100, far 100000 in 1-1). Checks
// that it is a perspective (row 3 = 0 0 -1 0), then scales the x and y terms by the cotangent ratio.
void widen_projection() {
    if (wide.fov <= 0) return;
    uint32_t p = rd(STEREO_ARGS + 4);
    if (!p) return;
    p += 8;
    float m[16];
    for (int i = 0; i < 16; i++) m[i] = rdf(p + 4 * uint32_t(i));
    if (!(std::fabs(m[14] + 1) < 1e-3f && std::fabs(m[12]) < 1e-6f && std::fabs(m[13]) < 1e-6f && std::fabs(m[15]) < 1e-6f)) {
        static bool said = false;
        if (!said) LOG("vr: stereo r1 %08x isn't a perspective; field of view unchanged", p), said = true;
        return;
    }
    float cot_now = m[5];
    last_cot = cot_now;
    float cot_want = 1.0f / std::tan(wide.fov * 0.5f * 3.14159265f / 180);
    float s = cot_want / cot_now;
    std::memcpy(real_proj, m, sizeof m);
    proj_addr = p;
    for (int i : {0, 1, 2, 4, 5, 6}) wrf(p + 4 * uint32_t(i), m[i] * s);
}

void swap_in(Ctx *ctx) {
    uint32_t cam = rd(ACTIVE);
    if (!cam || cam != active_camera()) return;
    float f[9];
    for (int i = 0; i < 9; i++) f[i] = rdf(cam + 0x34 + 4 * uint32_t(i));
    float dx = f[3] - f[0], dz = f[5] - f[2];
    float h = std::sqrt(dx * dx + dz * dz);
    float d = std::sqrt(dx * dx + dz * dz + (f[4] - f[1]) * (f[4] - f[1]));
    if (h < 1e-3f || d < 1e-3f) return;
    if (swapped != cam) std::memcpy(real, f, sizeof f);
    swapped = cam;
    float D = d * wide.dist, e = wide.pitch * 3.14159265f / 180;
    float pos[3] = {f[3] - dx / h * D * std::cos(e), f[4] + D * std::sin(e), f[5] - dz / h * D * std::cos(e)};
    for (int i = 0; i < 3; i++) wrf(cam + 0x34 + 4 * uint32_t(i), pos[i]);
    wrf(cam + 0x4c, 0), wrf(cam + 0x50, 1), wrf(cam + 0x54, 0);
    if (!proj_addr) widen_projection();
    rebuild(ctx, cam);
    std::memcpy(last_real, real, sizeof real);
    for (int i = 0; i < 9; i++) last_cap[i] = rdf(cam + 0x34 + 4 * uint32_t(i));
    have_last = true;
}

void log_tick() {
    uint32_t tick = rd(TICKS) + 1; // the tick about to run
    uint32_t app = rd(0x003e23c4);
    uint32_t actor = app ? rd(app + 0x5c) : 0, pose = actor ? rd(actor + 0x14) : 0;
    static const uint32_t mario = [] {
        const char *e = std::getenv("SM3DL_VR_MARIO");
        return e ? uint32_t(std::strtoul(e, nullptr, 0)) : 0u;
    }();
    if (mario) pose = mario - 4;
    uint32_t timer = app;
    for (uint32_t off : {0x14u, 0x1cu, 0x90u, 0x1b0u, 0x24u}) timer = timer ? rd(timer + off) : 0;
    uint32_t cam = rd(ACTIVE);
    if (state.csv) {
        std::fprintf(state.csv, "%u,%d,%u,%08x,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%08x,%u,%08x,%u,%d\n", tick,
                     script.running ? int(tick) - script.start_tick : -1, rd(DISPATCH), cam,
                     pose ? rdf(pose + 4) : 0.f, pose ? rdf(pose + 8) : 0.f, pose ? rdf(pose + 12) : 0.f,
                     cam ? rdf(cam + 0x34) : 0.f, cam ? rdf(cam + 0x38) : 0.f, cam ? rdf(cam + 0x3c) : 0.f,
                     cam ? rdf(cam + 0x40) : 0.f, cam ? rdf(cam + 0x44) : 0.f, cam ? rdf(cam + 0x48) : 0.f,
                     timer ? rd(timer + 0x18) : 0, state.rng_logic, state.n_logic, state.rng_other, state.n_other,
                     int(script.now.buttons));
        if (tick % 30 == 0) std::fflush(state.csv);
    }
    state.rng_logic = state.rng_other = state.n_logic = state.n_other = 0;
}

// SM3DL_VR_TELEPORT_FILE=<path> (measuring only): when the file appears, Mario is moved 1500 units
// straight up at the next logic tick and the file is removed, so he falls back from there. The eyes'
// motion blend must snap at the move and follow the fall.
void teleport_tick() {
    static const char *file = std::getenv("SM3DL_VR_TELEPORT_FILE");
    if (!file) return;
    static int after = 0;
    if (after > 0 && after-- % 5 == 0) {
        uint32_t app = rd(0x003e23c4), actor = app ? rd(app + 0x5c) : 0, pose = actor ? rd(actor + 0x14) : 0;
        if (pose) LOG("vr: teleport: Mario's height %.1f", double(rdf(pose + 8)));
    }
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    after = 30;
    std::filesystem::remove(file, ec);
    uint32_t app = rd(0x003e23c4);
    uint32_t actor = app ? rd(app + 0x5c) : 0, pose = actor ? rd(actor + 0x14) : 0;
    if (!pose) return;
    // the pose is a copy made each tick: every copy of his position in the actor and the pose moves
    const float x = rdf(pose + 4), y = rdf(pose + 8), z = rdf(pose + 12);
    std::string offs;
    for (uint32_t base : {actor, pose})
        for (uint32_t o = 0; o + 12 <= 0x600; o += 4)
            if (std::fabs(rdf(base + o) - x) < 1 && std::fabs(rdf(base + o + 4) - y) < 1 && std::fabs(rdf(base + o + 8) - z) < 1) {
                wrf(base + o + 4, rdf(base + o + 4) + 1500);
                char b[32];
                std::snprintf(b, sizeof b, " %s+%x", base == actor ? "actor" : "pose", o);
                offs += b;
            }
    LOG("vr: teleport tick %u: Mario at %.1f %.1f %.1f moved up 1500 at%s", rd(TICKS) + 1, double(x), double(y), double(z),
        offs.c_str());
}

void clip_tick() {
    if (!clip.mode) return;
    uint32_t tick = rd(TICKS) + 1;
    if (tick % 300 == 0 && clip.judge) {
        uint32_t j = clip.judge, cam = rd(ACTIVE);
        LOG("vr: clip tick %u judge %08x pos %.1f %.1f %.1f fwd %.3f %.3f %.3f far %.0f | real camera %.1f %.1f %.1f | "
            "last tick: logic %u in %u out, render %u in %u out, %u of the in woken by the play area",
            tick, j, rdf(j + 0x24), rdf(j + 0x28), rdf(j + 0x2c), rdf(j + 0x18), rdf(j + 0x1c), rdf(j + 0x20), rdf(j + 0x58),
            cam ? rdf(cam + 0x34) : 0.f, cam ? rdf(cam + 0x38) : 0.f, cam ? rdf(cam + 0x3c) : 0.f, clip.in_logic,
            clip.out_logic, clip.in_render, clip.out_render, clip.woken);
    }
    if (clip.wake && tick % 300 == 0 && clip.woken_total)
        LOG("vr: play area tick %u: %llu range tests answered in range so far that the game's own test had out (radius %.0f)",
            tick, (unsigned long long)clip.woken_total, double(clip.wake_units > 0 ? clip.wake_units : xr_wake_units()));
    clip.in_logic = clip.out_logic = clip.in_render = clip.out_render = clip.woken = 0;
}

void frozen_tick() {
    uint32_t tick = rd(TICKS) + 1;
    if (frozen.on && tick % 300 == 0)
        LOG("vr: frozen draw tick %u: %zu clipped actors kept drawn; so far %u draw disconnects and %u reconnects dropped, "
            "%u other draw requests for kept actors",
            tick, frozen.kept.size(), frozen.dropped, frozen.reconnects_dropped, frozen.other);
    if (frozen.on && frozen.cache && tick % 300 == 0) {
        LOG("vr: frozen cache tick %u: %u draws skipped for cached actors, %u drawn live, over %u walks; %zu kept, %zu by "
            "model, %zu by their own draw object (%u of them drawn so far), %zu with neither",
            tick, frozen.cached_skips, frozen.live_draws, frozen.walks, frozen.kept.size(), frozen.by_model.size(),
            frozen.by_draw.size(), frozen.by_draw_seen, frozen.unmapped.size());
        if (std::getenv("SM3DL_VR_DIAG_UNMAPPED")) {
            std::string names;
            for (uint32_t a : frozen.unmapped) names += " " + actor_name(a);
            LOG("vr: no model:%s", names.c_str());
        }
        pica::gpu::vr_cache_log(tick);
    }
}

void script_tick() {
    if (script.path.empty()) return;
    uint32_t tick = rd(TICKS) + 1;
    uint32_t cam = rd(ACTIVE);
    if (!script.armed && !script.running && dispatches % 15 == 0) {
        std::error_code ec;
        if (std::filesystem::exists(script.path + ".go", ec)) {
            script.armed = true;
            LOG("vr: input script armed at tick %u", tick);
        }
    }
    // start on the first camera that wasn't active before the script was armed (the course's;
    // the map camera can come and go around the arm)
    static std::vector<uint32_t> before;
    bool known = std::find(before.begin(), before.end(), cam) != before.end();
    if (cam && !known && !script.armed && !script.running) before.push_back(cam), known = true;
    if (script.armed && cam && !known) {
        script.armed = false, script.running = true, script.start_tick = int(tick);
        script_t0 = std::chrono::steady_clock::now();
        LOG("vr: input script starts at tick %u (camera %08x)", tick, cam);
    }
    if (!script.running) return;
    int t = int(tick) - script.start_tick;
    frontend::Input in{};
    for (auto &[at, input] : script.lines)
        if (at <= t) in = input;
    script.now = in;
    // SM3DL_VR_CAPTURE_AT=<tick>,...: start a capture (SM3DL_VR_CAPTURE) at these course ticks, so
    // captures from different runs show the same frame
    static const std::vector<int> capture_at = [] {
        std::vector<int> v;
        if (const char *e = std::getenv("SM3DL_VR_CAPTURE_AT"))
            for (std::stringstream ss(e); ss.good();) {
                std::string x;
                std::getline(ss, x, ',');
                if (!x.empty()) v.push_back(std::atoi(x.c_str()));
            }
        return v;
    }();
    if (std::find(capture_at.begin(), capture_at.end(), t) != capture_at.end()) capture_due = true; // at the draw
    if (!script.lines.empty() && t == script.lines.back().first + 1) {
        std::ofstream(script.path + ".done").put('\n');
        // the course's wall time over the same ticks in every run: the fair speed comparison
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - script_t0).count();
        LOG("vr: input script done at tick %u, %.2f s after it started (%.1f logic ticks a second)", tick, secs,
            secs > 0 ? (tick - uint32_t(script.start_tick)) / secs : 0.0);
    }
    if (const char *dump = std::getenv("SM3DL_VR_DUMP"); dump && (t == 230 || t == 320 || t == 334)) {
        // the guest heap, for finding state by how it changes (uncommitted pages left zero)
        auto path = std::filesystem::path(dump) / ("heap_" + std::to_string(t) + ".bin");
        if (std::FILE *f = std::fopen(path.string().c_str(), "wb")) {
            static std::vector<uint8_t> zero(0x1000);
            for (uint32_t a = 0x14000000; a < 0x18000000; a += 0x1000)
                std::fwrite(mem::is_committed(a) ? mem::ptr(a) : zero.data(), 1, 0x1000, f);
            std::fclose(f);
        }
    }
    hle::vr_hid_pump();
}

} // namespace

// Whether a 3D scene is play (the table) or not (the theatre): whether the course timer is running,
// the word at +0x18 of *0x3e23c4, +0x14, +0x1c, +0x90, +0x1b0, +0x24 (the chain log_tick reads the
// course timer through). The chain resolves on every scene, but the word is 0 on the title, the world
// map and the menus, and 11000 counting down from the first frame of 1-1, running, jumping and the
// pause included (2026-11-25, runs r1 and r4). Set at the top of each dispatch.
std::atomic<int> play_state{0};
int vr_play_state() { return play_state.load(std::memory_order_relaxed); }

bool hid_scripted() { return script.running; }
frontend::Input hid_script_input() { return script.now; }

} // namespace sm3dl_vr

using namespace sm3dl_vr;

static std::string actor_name(uint32_t actor);
static void frozen_scene(uint32_t cam);

namespace sm3dl_vr {
bool probe_on = false;
namespace {
thread_local uint32_t probe_thread = 0;
uint32_t probe_threads = 0;
void probe_call(const Ctx *ctx, uint32_t addr) {
    std::lock_guard lk(probe.lock);
    if (!probe_thread) probe_thread = ++probe_threads;
    probe.evs.push_back({0, addr, ctx->r[0], ctx->r[1], ctx->r[14], probe_thread});
}
void probe_start() {
    probe_on = true;
    probe.left = probe.dispatches;
    probe.evs.reserve(1 << 24);
    std::error_code ec;
    std::filesystem::create_directories(probe.dir, ec);
    if (std::FILE *f = std::fopen((std::filesystem::path(probe.dir) / "kept.txt").string().c_str(), "w")) {
        for (uint32_t a : frozen.kept) {
            uint32_t info = rd(a + 0x18);
            std::fprintf(f, "%08x %08x %08x %08x %s\n", a, rd(a), info, info ? rd(info + 0x18) : 0, actor_name(a).c_str());
        }
        std::fclose(f);
    }
    vr_trace_hook = probe_call;
    LOG("vr: probe started at tick %u", rd(TICKS));
}
void probe_stop() {
    vr_trace_hook = nullptr;
    probe_on = false;
    std::lock_guard lk(probe.lock);
    if (std::FILE *f = std::fopen((std::filesystem::path(probe.dir) / "events.bin").string().c_str(), "wb")) {
        std::fwrite(probe.evs.data(), sizeof(Probe::Ev), probe.evs.size(), f);
        std::fclose(f);
    }
    LOG("vr: probe wrote %zu events", probe.evs.size());
    probe.evs.clear();
    probe.evs.shrink_to_fit();
    probe.dir.clear();
}
// SM3DL_VR_TRIGGER_DIR=<dir> (diagnostics): files dropped there start things at the next logic
// tick. heap_<name>: the guest's globals and heaps, committed pages only, as (address, 4 KiB)
// records, into SM3DL_VR_DUMP_DIR/heap_<name>.bin. calls_<name>: the call probe (as
// SM3DL_VR_PROBE) for 4 dispatches into SM3DL_VR_DUMP_DIR/calls_<name>/. For finding game state by
// how it differs between scenes.
void trigger_tick() {
    static const char *dir = std::getenv("SM3DL_VR_TRIGGER_DIR");
    static const char *out = std::getenv("SM3DL_VR_DUMP_DIR");
    if (!dir || !out || dispatches % 8) return;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string file = entry.path().filename().string();
        std::filesystem::remove(entry.path(), ec);
        if (file.rfind("heap_", 0) == 0) {
            const auto path = std::filesystem::path(out) / (file + ".bin");
            if (std::FILE *f = std::fopen(path.string().c_str(), "wb")) {
                size_t pages = 0;
                for (auto [lo, hi] : {std::pair<uint32_t, uint32_t>{0x00100000, 0x00500000}, {0x08000000, 0x10000000},
                                      {0x14000000, 0x1c000000}})
                    for (uint32_t a = lo; a < hi; a += 0x1000)
                        if (mem::is_committed(a)) std::fwrite(&a, 4, 1, f), std::fwrite(mem::ptr(a), 1, 0x1000, f), pages++;
                std::fclose(f);
                LOG("vr: heap dump %s at tick %u, %zu pages", file.c_str(), rd(TICKS), pages);
            }
        } else if (file.rfind("calls_", 0) == 0 && !probe_on) {
            probe.dir = (std::filesystem::path(out) / file).string();
            probe.dispatches = 4;
            probe_start();
        }
        return; // one a tick
    }
}
} // namespace
void probe_gpu(uint32_t kind, uint32_t a, uint32_t b) {
    std::lock_guard lk(probe.lock);
    probe.evs.push_back({1 + kind, a, b, 0, 0, 0});
}
} // namespace sm3dl_vr

extern "C" void f_003a19bc(Ctx *RECOMP_RESTRICT ctx) {
    init();
    uint32_t stage = ctx->r[0];
    rendering = stage != 0;
    if (stage == 0) {
        // the top of a dispatch, before the logic tick: the game waits here while the headset
        // is in standby or unfocused, so nothing moves while nobody can see it
        xr_hold_game();
        dispatches++;
        restore(ctx);
        if (probe_on && --probe.left == 0) probe_stop();
        if (!probe_on && !probe.dir.empty() && script.running && rd(TICKS) + 1 - uint32_t(script.start_tick) == probe.tick &&
            !(rd(DISPATCH) & 1))
            probe_start();
    }
    f_003a19bc_orig(ctx);
    if (stage == 0) {
        if (!(rd(DISPATCH) & 1)) { // the logic tick runs next
            script_tick();
            trigger_tick();
            log_tick();
            teleport_tick();
            clip_tick();
            if (frozen.on) frozen_tick();
        }
        {
            uint32_t timer = rd(0x003e23c4);
            for (uint32_t off : {0x14u, 0x1cu, 0x90u, 0x1b0u, 0x24u}) timer = timer ? rd(timer + off) : 0;
            const uint32_t left = timer ? rd(timer + 0x18) : 0;
            const bool play = left != 0 && left < 10000000;
            if (play != (play_state.load(std::memory_order_relaxed) == 1))
                LOG("vr: game state %s at tick %u", play ? "course (play)" : "not a course", rd(TICKS));
            play_state.store(play ? 1 : 0, std::memory_order_relaxed);
        }
        uint32_t cam = rd(ACTIVE);
        if (cam != last_camera && cam) LOG("vr: active camera %08x at tick %u", cam, rd(TICKS));
        if (cam && frozen.on) frozen_scene(cam);
        if (cam) last_camera = cam;
        return;
    }
    static uint32_t dumped = 0;
    if (wide.on && rd(ACTIVE) && dumped != rd(ACTIVE) && rd(STEREO_ARGS + 8) == rd(ACTIVE)) {
        dumped = rd(ACTIVE);
        dump_camera(dumped);
    }
    if (wide_active()) swap_in(ctx);
    if (stage == 1 && capture_due) {
        // the trigger goes in as the draw starts, so the capture holds this frame's whole pass
        capture_due = false;
        if (const char *dir = std::getenv("SM3DL_VR_CAPTURE")) std::ofstream(std::filesystem::path(dir) / "trigger").put('\n');
    }
    if (stage == 1) {
        // the draw walk follows, with this camera: the replay takes each draw's way back to world
        // space from it, with or without the frozen cache
        uint32_t cam = rd(ACTIVE);
        float view[12] = {}, pau[9] = {};
        bool ok = cam && rd(cam) == LOOKAT_VTABLE;
        if (ok) {
            for (int i = 0; i < 12; i++) view[i] = rdf(cam + 4 + 4 * uint32_t(i));
            for (int i = 0; i < 9; i++) pau[i] = rdf(cam + 0x34 + 4 * uint32_t(i));
        }
        frozen.walks++;
        pica::gpu::vr_cache_walk(view, ok ? pau : nullptr);
    }
}

extern "C" void f_0024b12c(Ctx *RECOMP_RESTRICT ctx) {
    f_0024b12c_orig(ctx);
    uint32_t v = ctx->r[0];
    if (!rendering) state.rng_logic = (state.rng_logic * 0x01000193u) ^ v, state.n_logic++;
    else state.rng_other = (state.rng_other * 0x01000193u) ^ v, state.n_other++;
}

// the clipping judge's range tests: r0 the judge, r1 the actor's position, s0/s1 its radius pair,
// s2 the far distance (0x33013c) or the judge's own (0x330134); r0 = 1 when the actor is in range
static bool in_play_area(uint32_t pos) {
    const uint32_t cam = rd(ACTIVE);
    if (!cam || rd(cam) != LOOKAT_VTABLE || !pos || (pos & 3) || !mem::is_committed(pos) || !mem::is_committed(pos + 8)) return false;
    const float x = rdf(pos), y = rdf(pos + 4), z = rdf(pos + 8);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    const float r = clip.wake_units > 0 ? clip.wake_units : xr_wake_units();
    const float dx = x - rdf(cam + 0x40), dy = y - rdf(cam + 0x44), dz = z - rdf(cam + 0x48);
    return dx * dx + dz * dz < r * r && std::fabs(dy) < 6000;
}
static void clip_probe(Ctx *ctx, void (*orig)(Ctx *)) {
    init();
    if (!clip.mode && !clip.wake) {
        orig(ctx);
        return;
    }
    clip.judge = ctx->r[0];
    const uint32_t pos = ctx->r[1];
    orig(ctx);
    bool in = ctx->r[0] != 0;
    if (!in && clip.wake && !rendering && in_play_area(pos)) {
        ctx->r[0] = 1, in = true;
        clip.woken++, clip.woken_total++;
    }
    (rendering ? (in ? clip.in_render : clip.out_render) : (in ? clip.in_logic : clip.out_logic))++;
    if (clip.mode == 2) ctx->r[0] = 1;
}
extern "C" void f_0033013c(Ctx *RECOMP_RESTRICT ctx) { clip_probe(ctx, f_0033013c_orig); }
extern "C" void f_00330134(Ctx *RECOMP_RESTRICT ctx) { clip_probe(ctx, f_00330134_orig); }

// The draw requests: r0 is the actor. startClipped's disconnect returns to 0x27968c and
// endClipped's reconnect to 0x2798c0 (the same addresses in every inlined copy).
static uint32_t draw_object(uint32_t actor) {
    uint32_t info = rd(actor + 0x18);
    return info ? rd(info + 0x18) : 0;
}
static bool frozen_forget(uint32_t actor, bool woke = false);
static bool frozen_stale(uint32_t actor);
// every model of a class's draw object: the first word of each entry in its lists
static void group_models(uint32_t d, std::vector<uint32_t> &out) {
    out.clear();
    for (uint32_t i = 0, n = rd(d + 0x28); d && i < n && i < 64; i++) {
        uint32_t list = rd(rd(d + 0x2c) + 4 * i);
        for (uint32_t j = 0, m = rd(list + 0xc); list && j < m && j < 256; j++)
            if (uint32_t model = rd(rd(rd(list + 0x10) + 4 * j))) out.push_back(model);
    }
}
// a kept actor's own model among its class's: the actor+0x14 block points at it (at +0x58 to
// +0x6c in 1-1's classes), 0 if it isn't drawn yet
static uint32_t actor_model(uint32_t actor) {
    static std::vector<uint32_t> models;
    group_models(draw_object(actor), models);
    if (models.empty()) return 0;
    uint32_t block = rd(actor + 0x14);
    for (uint32_t off = 0; block && off < 0x100; off += 4)
        if (uint32_t w = rd(block + off); w && std::find(models.begin(), models.end(), w) != models.end()) return w;
    return 0;
}
// the actor's draw object when it can only ever draw that one actor: room for one instance
// (+0x24), at most one model in its lists, and allocated with the actor's own draw info (+0x30)
static uint32_t solo_draw(uint32_t actor) {
    uint32_t info = rd(actor + 0x18), d = info ? rd(info + 0x18) : 0;
    if (!d || d != info + 0x30 || rd(d + 0x24) != 1) return 0;
    static std::vector<uint32_t> models;
    group_models(d, models);
    return models.size() <= 1 ? d : 0;
}
static void map_kept() {
    for (size_t i = 0; i < frozen.unmapped.size();) {
        uint32_t a = frozen.unmapped[i];
        if (frozen_stale(a)) {
            frozen_forget(a); // erases it from unmapped
            continue;
        }
        uint32_t model = actor_model(a);
        if (!model) {
            if (uint32_t d = solo_draw(a); d && !frozen.by_draw.count(d)) {
                frozen.by_draw[d] = {a, frozen.walks, frozen.walks + CHECK_FIRST};
                frozen.unmapped.erase(frozen.unmapped.begin() + ptrdiff_t(i));
                continue;
            }
            i++;
            continue;
        }
        frozen.by_model[model] = {a, frozen.walks, frozen.walks + CHECK_FIRST};
        frozen.unmapped.erase(frozen.unmapped.begin() + ptrdiff_t(i));
    }
}
static bool frozen_forget(uint32_t actor, bool woke) {
    auto it = std::find(frozen.kept.begin(), frozen.kept.end(), actor);
    if (it == frozen.kept.end()) return false;
    frozen.kept.erase(it);
    std::erase(frozen.unmapped, actor);
    frozen.kept_info.erase(actor);
    for (auto m = frozen.by_model.begin(); m != frozen.by_model.end();)
        if (m->second.actor == actor) {
            if (woke && frozen.cache) frozen.woke[m->first] = {actor, frozen.walks};
            m = frozen.by_model.erase(m);
        } else ++m;
    for (auto m = frozen.by_draw.begin(); m != frozen.by_draw.end();)
        if (m->second.actor == actor) {
            if (woke && frozen.cache) frozen.woke[m->first] = {actor, frozen.walks};
            m = frozen.by_draw.erase(m);
        } else ++m;
    // it draws live from now on; when it woke, its next live draws get checked against the cache
    if (frozen.cache && woke && pica::gpu::vr_cache_state(actor) == 2)
        LOG("vr: cached actor %08x '%s' woke at course tick %d", actor, actor_name(actor).c_str(),
            script.running ? int(rd(TICKS)) - script.start_tick : -1);
    if (frozen.cache) pica::gpu::vr_cache_drop(actor, woke);
    return true;
}
// A new scene (the active camera changed). The kept list outlives the actors in it: a scene's
// actors go without a draw request, and a new actor can take the address of an old one. Kept
// actors from two scenes back are forgotten (a course's actors freeze while it loads, still under
// the last scene's camera), and so is one whose address now holds another class.
static void frozen_scene(uint32_t cam) {
    if (cam == frozen.scene_camera) return;
    frozen.scene_camera = cam, frozen.scene++;
    for (uint32_t a : std::vector<uint32_t>(frozen.kept))
        if (auto i = frozen.kept_info.find(a); i == frozen.kept_info.end() || i->second.second + 1 < frozen.scene)
            frozen_forget(a);
    frozen.woke.clear();
}
static bool frozen_stale(uint32_t actor) {
    auto i = frozen.kept_info.find(actor);
    return i == frozen.kept_info.end() || rd(actor) != i->second.first;
}
// the actor's name from its placement (actor+0x10), "" if there's none
std::string actor_name(uint32_t actor) {
    std::string name;
    for (uint32_t i = 0, n = rd(actor + 0x10); n && i < 64 && mem::is_committed(n + i); i++) {
        char c = char(*mem::ptr(n + i));
        if (!c) break;
        name += c;
    }
    return name;
}
extern "C" void f_00250f94(Ctx *RECOMP_RESTRICT ctx) {
    init();
    uint32_t actor = ctx->r[0];
    if (frozen.on && ctx->r[14] == 0x0027968cu) {
        if (std::find(frozen.kept.begin(), frozen.kept.end(), actor) == frozen.kept.end()) frozen.kept.push_back(actor);
        // a fresh freeze, maybe of a new actor at the address of one from an earlier scene: start
        // its cache over, under its own draw object
        std::erase_if(frozen.by_model, [&](const auto &kv) { return kv.second.actor == actor; });
        std::erase_if(frozen.by_draw, [&](const auto &kv) { return kv.second.actor == actor; });
        if (frozen.cache) pica::gpu::vr_cache_drop(actor, false);
        if (std::find(frozen.unmapped.begin(), frozen.unmapped.end(), actor) == frozen.unmapped.end())
            frozen.unmapped.push_back(actor);
        frozen.kept_info[actor] = {rd(actor), frozen.scene};
        if (frozen.log && std::find(frozen.seen.begin(), frozen.seen.end(), actor) == frozen.seen.end()) {
            frozen.seen.push_back(actor);
            auto words = [](uint32_t a, int n) {
                std::string s;
                char buf[16];
                for (int i = 0; i < n; i++) std::snprintf(buf, sizeof buf, " %08x", rd(a + 4 * uint32_t(i))), s += buf;
                return s;
            };
            uint32_t info = rd(actor + 0x18), draw = info ? rd(info + 0x18) : 0;
            LOG("vr: frozen actor %08x '%s' tick %u vt %08x |%s | info%s | draw%s", actor, actor_name(actor).c_str(),
                rd(TICKS), rd(actor), words(actor, 40).c_str(), info ? words(info, 12).c_str() : "", draw ? words(draw, 16).c_str() : "");
        }
        frozen.dropped++;
        return;
    }
    if (frozen_forget(actor)) frozen.other++;
    f_00250f94_orig(ctx);
}
extern "C" void f_00250f7c(Ctx *RECOMP_RESTRICT ctx) {
    init();
    uint32_t actor = ctx->r[0];
    bool kept = frozen_forget(actor, ctx->r[14] == 0x002798c0u);
    if (kept && ctx->r[14] == 0x002798c0u) {
        frozen.reconnects_dropped++;
        return;
    }
    if (kept) frozen.other++;
    f_00250f7c_orig(ctx);
}

// A class's instances are drawn by 0x32fcec(draw object), called from the draw walk, and each
// shape of each instance by 0x190f58(shape, model) inside it. Their commands go into the frame's
// command buffer between the write pointer (0x3e2e30) before and after the call, and those spans
// are how the replay knows which draws are whose: a kept actor's shapes get spans of their own,
// and the rest of the class's call spans with actor 0. A frozen actor is drawn normally for its
// first frames (the cache takes its draws from one of them, two walks in, once the 60 fps patch's
// blend has settled), and once the cache has it, its shapes are skipped: nothing is written or
// shaded for it, and the replay puts the cached triangles in where its first shape would have
// gone. The other instances of the class are drawn by the game as always.
namespace {
uint32_t group_lo = 0, gap_lo = 0;
bool in_group = false;
} // namespace
// a kept actor's first draw this walk: cached (skipped, its cache inserted at `lo`), checked or live
static void frozen_decide(Frozen::Kept &k, uint32_t lo) {
    if (k.walk == frozen.walks) return;
    k.walk = frozen.walks;
    const uint32_t actor = k.actor;
    int state = pica::gpu::vr_cache_state(actor);
    k.check = frozen.check && (state == 2 || state == 4);
    k.cached = state == 2 && !frozen.check;
    static const bool no_check = std::getenv("SM3DL_VR_DIAG_NOCHECK") != nullptr; // measuring only
    if (k.cached && frozen.walks >= k.next_check && !no_check)
        k.next_check = frozen.walks + CHECK_EVERY, k.cached = false, k.check = true;
    if (k.cached) pica::gpu::vr_cache_insert(lo, actor);
    else frozen.live_draws++;
    if (state == 4 && !frozen.check && !k.live_logged) {
        k.live_logged = true;
        LOG("vr: frozen actor %08x '%s' moves while frozen: the game draws it live", actor, actor_name(actor).c_str());
    }
}
// A single-instance draw object's draw (0x32fcec for class drawers, 0x335704 for the other kind):
// when it belongs to a kept actor, the whole call is the actor's. True when it was handled here.
static bool solo_call(Ctx *ctx, void (*orig)(Ctx *)) {
    const uint32_t d = ctx->r[0], lo = rd(CMD_WRITE);
    if (auto it = frozen.by_draw.find(d); it != frozen.by_draw.end()) {
        Frozen::Kept &k = it->second;
        if (k.walk == ~0u) frozen.by_draw_seen++;
        frozen_decide(k, lo);
        if (k.cached) {
            frozen.cached_skips++;
            return true;
        }
        orig(ctx);
        pica::gpu::vr_cache_span(lo, rd(CMD_WRITE), k.actor, k.check ? 3 : frozen.walks >= k.froze + 2 ? 1 : 0);
        return true;
    }
    if (auto w = frozen.woke.find(d); w != frozen.woke.end()) {
        // its actor woke: the first live draws get checked against the cache
        const uint32_t actor = w->second.first;
        const bool due = frozen.walks <= w->second.second + 1;
        if (!due) frozen.woke.erase(w);
        orig(ctx);
        pica::gpu::vr_cache_span(lo, rd(CMD_WRITE), due ? actor : 0, due ? 2 : 0);
        return true;
    }
    return false;
}
extern "C" void f_00335704(Ctx *RECOMP_RESTRICT ctx) {
    if (!frozen.on || !frozen.cache || frozen.by_draw.empty() && frozen.woke.empty() || !solo_call(ctx, f_00335704_orig))
        f_00335704_orig(ctx);
}
extern "C" void f_0032fcec(Ctx *RECOMP_RESTRICT ctx) {
    if (!frozen.on || !frozen.cache) {
        f_0032fcec_orig(ctx);
        return;
    }
    if (frozen.mapped_walk != frozen.walks) {
        // actors clipped as they were placed get their model later: look again, once a walk
        frozen.mapped_walk = frozen.walks;
        if (!frozen.unmapped.empty()) map_kept();
    }
    group_lo = gap_lo = rd(CMD_WRITE);
    if (solo_call(ctx, f_0032fcec_orig)) return;
    in_group = !frozen.by_model.empty() || !frozen.woke.empty();
    const bool had = in_group;
    f_0032fcec_orig(ctx);
    in_group = false;
    uint32_t hi = rd(CMD_WRITE);
    if (!had) {
        if (hi != group_lo) pica::gpu::vr_cache_span(group_lo, hi, 0, 0);
    } else if (hi > gap_lo) pica::gpu::vr_cache_span(gap_lo, hi, 0, 0);
}
extern "C" void f_00190f58(Ctx *RECOMP_RESTRICT ctx) {
    if (!in_group) {
        f_00190f58_orig(ctx);
        return;
    }
    const uint32_t model = ctx->r[1], lo = rd(CMD_WRITE);
    uint32_t actor = 0;
    int mode = 0;
    auto it = frozen.by_model.find(model);
    if (it != frozen.by_model.end()) {
        Frozen::Kept &k = it->second;
        actor = k.actor;
        frozen_decide(k, lo); // its first shape this walk decides for all of them
        if (k.cached) {
            frozen.cached_skips++;
            return;
        }
        mode = k.check ? 3 : frozen.walks >= k.froze + 2 ? 1 : 0;
    } else if (auto w = frozen.woke.find(model); w != frozen.woke.end()) {
        // the walk after it woke: its live draws get checked against the cache it had
        if (frozen.walks > w->second.second + 1) frozen.woke.erase(w);
        else actor = w->second.first, mode = 2;
    }
    f_00190f58_orig(ctx);
    if (!actor) return;
    uint32_t hi = rd(CMD_WRITE);
    if (lo > gap_lo) pica::gpu::vr_cache_span(gap_lo, lo, 0, 0);
    pica::gpu::vr_cache_span(lo, hi, actor, mode);
    gap_lo = hi;
}

namespace sm3dl_vr {
// the real camera's pos/at/up while the capture camera is in place (for the capture record)
bool real_camera(float out[9], float cap[9]) {
    if (!have_last || !wide_file_on && !wide.file.empty() || !wide.on) return false;
    std::memcpy(out, last_real, sizeof last_real);
    std::memcpy(cap, last_cap, sizeof last_cap);
    return true;
}
float capture_fov() { return wide.fov; }
// the game's own projection scale (cot of half its vertical field of view) at the last swap
float game_cot() { return last_cot; }
} // namespace sm3dl_vr

namespace sm3dl_vr {
// Game frames in VR. The 60 fps patch runs the logic tick on every other dispatch and draws a top
// frame every dispatch, the one in between from blended matrices. In VR the eyes redraw the newest
// frame at the headset's rate anyway, and drawing 60 a second left the command thread no time: in
// 1-1 the game fell to about 40 dispatches and 20 logic updates a second. With game_frames 30 every
// other top frame is drawn: the GX work up to the next top display transfer alternates between
// drawn and skipped. A skipped frame's command lists are acknowledged without drawing and its
// memory fills (target clears) are left out, so its top transfer copies the last drawn frame again.
// The guest gets its interrupts as before, and logic doesn't read what the GPU draws in a course.
// Counting frames on the GX stream rather than reading the dispatch and logic counters keeps each
// frame whole: the command threads run behind the game thread, so a counter read there can land
// in the next dispatch.
namespace {
std::mutex frames_lock;
bool skipping = false;
uint64_t frames_drawn = 0, frames_skipped = 0;
auto frames_since = std::chrono::steady_clock::now();
} // namespace

// pica::run_command_list and the GSP's memory fill (tools/vr_runtime.py): leave this one out?
bool skip_list() {
    if (xr_game_frames() != 30) return false;
    std::lock_guard lk(frames_lock);
    return skipping;
}

// the GSP's display transfer, after it ran: a top frame ends here
void frame_transfer(uint32_t out_height) {
    if (out_height != 400) return;
    std::lock_guard lk(frames_lock);
    if (xr_game_frames() != 30) {
        skipping = false;
        return;
    }
    (skipping ? frames_skipped : frames_drawn)++;
    skipping = !skipping;
    const auto now = std::chrono::steady_clock::now();
    if (now - frames_since > std::chrono::seconds(10)) {
        LOG("vr: game frames 30: %llu top frames drawn, %llu skipped in 10 s", (unsigned long long)frames_drawn,
            (unsigned long long)frames_skipped);
        frames_drawn = frames_skipped = 0, frames_since = now;
    }
}
} // namespace sm3dl_vr
