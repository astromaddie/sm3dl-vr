// The live table replay (src/vr_live_gpu.inc, inside gpu.cpp) as the OpenXR host (src/vr_xr.cpp)
// sees it. Everything here runs on the headset thread unless it says otherwise.
#pragma once
#define SM3DL_VR_LIVE 1 // course_hud_gpu.inc keys the reserve slot for the headset's HUD

#include <SDL3/SDL_gpu.h>
#include <cstdint>
#include <string>
#include <vector>

namespace pica::gpu {

struct VrLiveInfo {
    bool valid = false;           // a frame was there to draw
    uint64_t serial = 0, published = 0, top_frames = 0;
    int world = 0, sky = 0, hud = 0, cached = 0, overlay = 0, backdrop = 0; // its draws by kind (cached: frozen actors)
    bool have_camera = false;
    float pau[9] = {};            // the game camera's position, target and up for that frame
    float clear[4] = {};          // the top screen's clear colour
    // the HUD atlas (vr_live_hud(true)): the top screen's 2D and overlay draws, upright, at
    // HUD_SCALE pixels per 3DS pixel in its first 240 rows, and the lower screen's course strip
    // (Star Medals, reserve item, lives, level) in the 40 rows under them; transparent elsewhere,
    // premultiplied, with mipmaps
    SDL_GPUTexture *hud_tex = nullptr;
    uint32_t hud_w = 0, hud_h = 0;
    bool hud_strip = false; // the course strip is in it
    // where the top screen's corner counters are in it (coins left, timer right): x, y, w, h in
    // 3DS pixels of the upright top screen, w 0 when the counter isn't drawn
    float hud_left[4] = {}, hud_right[4] = {};
    float motion = 0; // the motion blend: how much of the frame before it shows (0 none)
};

inline constexpr int HUD_SCALE = 3;
inline constexpr int HUD_TOP_W = 400, HUD_TOP_H = 240, HUD_STRIP_W = 294, HUD_STRIP_H = 40; // 3DS pixels

struct VrPanel {
    SDL_GPUTexture *tex = nullptr;
    float mvp[16] = {};    // row-major: the unit quad (x, y in [-0.5, 0.5], z 0) to eye clip space
    float uv[4] = {0, 0, 1, 1};
    float min_alpha = 1;   // at least this opaque (a dark backing behind a HUD)
    bool premultiplied = true;
    bool solid = false;    // a flat colour instead of a texture
    bool mip = false;      // sample with mipmaps (the HUD atlas)
    bool front = false;    // over everything: after the play area's fade, with no depth test (the floating HUD)
    float fade = 0;        // 0 shown, 1 gone
    float color[4] = {};
};

// any thread: start (or stop) keeping each top-screen frame for the eyes
void vr_live_enable(bool enable);
// a colour (RGBA8, also sampled) or depth target on the game's device
SDL_GPUTexture *vr_live_make_target(uint32_t w, uint32_t h, bool depth);
// held from vr_live_begin to the submit: the game doesn't drop textures meanwhile
void vr_live_lock(bool lock);
// the floating HUD: keep the lower screen's course strip (strip), and build the HUD atlas from
// the next frames on (atlas: in a course; a menu's many 2D draws would only cost pipelines)
void vr_live_hud(bool strip, bool atlas);
// once per eye frame: takes the newest frame, uploads it if new, builds the HUD atlas
VrLiveInfo vr_live_begin(SDL_GPUCommandBuffer *cmd);
// one eye. world and sky are row-major 4x4 doubles: world space to eye clip (null: no table), and
// camera-centred directions to eye clip
// The play area's limits (null: none). Course eyes start with the sky fill (vr_live_sky_fill).
// overlay_only draws just the left-out overlay draws (diagnostic dumps).
struct VrArea {
    double planes[24] = {};  // six world-space planes, inside >= 0: a hexagon just outside the fade's outer radius
    double table[16] = {};   // world to the play space (row-major)
    float unproject[16] = {}; // this eye's clip (PICA depth) to the play space, for the fade pass
    float centre[3] = {};    // the play area's centre in the play space (y: the table top)
    float radius = 0, fade = 0.2f, below = 0, above = 0; // metres: full draw out to radius, gone by radius + fade
    bool fade_on = true;     // false: only cut at the hexagon (diagnostics)
};
void vr_live_eye(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, SDL_GPUTexture *depth, uint32_t w, uint32_t h,
                 const double *world, const double *sky, const float clear[4], const VrPanel *panels, int npanels,
                 const VrArea *area = nullptr, bool overlay_only = false);
// diagnostics: logs each draw of the newest frame
void vr_live_describe();
// once per eye frame in a course: ease the sky fill toward the top screen's top row
void vr_live_sky_fill(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *top, float weight);
// diagnostics: limit the next eyes to these kinds (-1 all), this draw (-1 all), or translucent draws
void vr_live_debug(int kind_mask, int draw, bool translucent);
std::vector<int> vr_live_translucent();
void vr_live_end();
// the theatre: set before vr_live_begin while it shows (the game's 2D draws then get eye pipelines)
void vr_live_theatre_on(bool on);
// the motion blend between game frames (motion_interp): set before vr_live_begin
void vr_live_motion(bool on);
// one eye's picture of the newest frame for the theatre screen (upright, w x h): the game's own
// view from an eye `eye` (-1 left, +1 right, 0 centre) of a pair whose pictures meet at `zero` game
// units in front of the game camera and are 2 sep (NDC) apart far away. False: no frame yet.
bool vr_live_theatre(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, SDL_GPUTexture *depth, uint32_t w, uint32_t h,
                     int eye, double sep, double zero, const float clear[4]);
// a flat black at alpha a over a whole target (the fades between views)
void vr_live_tint(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, uint32_t w, uint32_t h, float a);
// the newest top or lower screen image, upright; null before the first
SDL_GPUTexture *vr_live_lcd(bool top, int *w, int *h);
// counters since the last call, for the [vr-perf] line
std::string vr_live_stats();

} // namespace pica::gpu
