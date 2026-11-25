// Live per-eye replay for the headset (SM3DL_VR builds; included at the end of vr_replay_gpu.inc,
// inside gpu.cpp's anonymous namespace). src/vr_xr.cpp drives it from its own thread.
//
// The game thread keeps every draw of each top-screen frame as it goes: the DrawRec state, the
// triangles before the CPU back-face cull, a copy of its lighting and fog tables (the pool's
// textures get reused), and the matrix back to world space, W = (P V)^-1, from the draw's P
// (c86..c89) and the draw walk's camera view. A frozen actor's cached draws come in the same way,
// with their own vertex buffer and W = (P_cap V_cap)^-1. At the top-screen transfer the frame's
// draws into the top target become the current table content.
//
// The headset thread takes the newest frame once per eye frame, uploads its vertices once, and
// draws each eye from the predicted head pose with
//   E = P_eye * V_eye * T_table * W            (world draws, stencil shadow volumes, cached actors)
//   E = P_eye * R_eye * R_table * S * W_sky    (the sky: around the head, without translation)
// in the replay vertex stage, with the PICA cull mode done by the GPU. The frame's 2D draws go into
// a HUD texture once per new frame. Replay pipelines are built on a worker thread, uber shader first
// and then the draw's own fragment variant; a draw whose pipeline isn't ready yet is skipped, so the
// eye loop never waits on a build.

namespace vrl {

std::atomic<bool> on{false};

// ---- GPU objects other threads still use: released once nothing holds them ----
std::mutex pin_lock;
std::unordered_map<void *, int> pins;
std::unordered_set<void *> deferred_buffers, deferred_textures;

void pin(void *p) {
    if (!p) return;
    std::lock_guard lk(pin_lock);
    pins[p]++;
}
void unpin(void *p) {
    if (!p) return;
    std::lock_guard lk(pin_lock);
    auto it = pins.find(p);
    if (it == pins.end() || --it->second > 0) return;
    pins.erase(it);
    if (deferred_buffers.erase(p)) SDL_ReleaseGPUBuffer(dev, static_cast<SDL_GPUBuffer *>(p));
    if (deferred_textures.erase(p)) SDL_ReleaseGPUTexture(dev, static_cast<SDL_GPUTexture *>(p));
}

// ---- table copies: a small pool of 256x25 RG32F textures ----
std::mutex lut_lock;
std::vector<SDL_GPUTexture *> lut_free;
SDL_GPUTexture *lut_take() {
    {
        std::lock_guard lk(lut_lock);
        if (!lut_free.empty()) {
            SDL_GPUTexture *t = lut_free.back();
            lut_free.pop_back();
            return t;
        }
    }
    return make_texture(256, 25, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
}
void lut_give(SDL_GPUTexture *t) {
    std::lock_guard lk(lut_lock);
    lut_free.push_back(t);
}

// OVERLAY: a perspective draw over the finished scene with no depth test (the course's 3D HUD
// counters, screen fades). Kept in the frame for the dumps, never drawn on the table.
// BACKDROP: far scenery more than 30,000 units out that isn't the sky dome around the camera
// (the backdrop hills, distant clouds and birds). Left out of the eyes.
// SHADE: a 2D draw with the stencil test on, the second half of the game's stencil shadows. Its
// volumes are world draws with no colour that mark the eye's stencil; these full-screen quads then
// darken the marked pixels (or, with depth func never, only touch the stencil). Drawn in the eye
// in frame order, stretched over the whole eye, never in the HUD atlas (its stencil is always 0).
enum Kind : int { WORLD = 0, SKY = 1, HUD = 2, OTHER = 3, OVERLAY = 4, BACKDROP = 5, SHADE = 6 };

struct LiveDraw {
    PipelineKey key{};
    uint32_t cull = 0;
    int kind = OTHER;
    Surface *color = nullptr;
    bool has_depth = false;
    SDL_GPUTexture *tex[3] = {};
    SDL_GPUSampler *samp[3] = {};
    FragUniforms fu{};
    float depth_map[4] = {};
    uint8_t stencil_ref = 0;
    SDL_FColor blend_const{};
    SDL_GPUTexture *lut = nullptr; // own copy (lut_own) or a cached actor's (pinned)
    bool lut_own = false;
    SDL_GPUBuffer *vbuf = nullptr; // a cached actor's vertices (pinned); null: the frame's own
    uint32_t first = 0, count = 0;
    double w[16] = {};              // clip -> world (WORLD), clip -> camera-centred world (SKY), unused (HUD)
    double proj[16] = {};           // its own P (all zero: none), for the theatre's eye offset in view space
    int batch_index = -1;           // while its batch hasn't gone out
    bool fog = false;
    uint8_t src = 0;                // where its camera came from: 1 its walk, 2 the jump's, 3 the last walk
    float feat[5] = {};             // its first vertices: w min and max, NDC x, y, z centroid (diagnostics)
    float place[6] = {};            // world, from the camera: centroid x y z, mean, least and most distance
    float ndc[4] = {};              // HUD and overlay draws: their x and y extent in the target's NDC
    float bound[4] = {0, 0, 0, -1}; // WORLD draws of the frame's own vertices: a world-space sphere around
                                    // them (x, y, z, radius; radius < 0: none), for the play area's cull
    uint64_t ident = 0;             // what it draws: its vertex and index buffers, shader, state and texture
                                    // (the same model drawn again next frame has the same; instances share it)
};

struct Frame {
    uint64_t serial = 0;
    std::vector<LiveDraw> draws;
    std::vector<GpuVertex> verts;
    float pau[9] = {};    // the walk's camera: position, target, up
    bool have_camera = false;
    float clear[4] = {0, 0, 0, 1};
    uint32_t tw = 0, th = 0;
    int world = 0, sky = 0, hud = 0, cached = 0, skipped = 0, overlay = 0, backdrop = 0, shade = 0;
    uint64_t pub = 0;     // its place among the published frames (1, 2, ...)
    int64_t stamp = 0;    // when it was published (now_ns, the command thread)
    // the headset thread's: the uploaded vertices and the HUD picture
    SDL_GPUBuffer *vbuf = nullptr;
    uint32_t vbuf_bytes = 0;
    bool uploaded = false;
    // the motion blend (the headset thread's): its world draws' vertices in world space, its
    // publish time on a smoothed timeline, and for each draw the same draw in the frame before
    // (prev, -1 none) with the matrix from that frame's captured clip space to this draw's
    std::vector<float> wpos;
    double smooth = 0;
    uint64_t prev_pub = 0;
    std::vector<int> prev;
    std::vector<std::array<float, 16>> prev_m;
    ~Frame();
};

std::mutex vbuf_lock;
std::vector<std::pair<SDL_GPUBuffer *, uint32_t>> vbuf_free;

void give_verts(std::vector<GpuVertex> &v);
Frame::~Frame() {
    if (verts.capacity()) give_verts(verts);
    for (LiveDraw &d : draws) {
        if (d.lut && d.lut_own) lut_give(d.lut);
        else if (d.lut) unpin(d.lut);
        if (d.vbuf) unpin(d.vbuf);
    }
    if (vbuf) {
        std::lock_guard lk(vbuf_lock);
        vbuf_free.push_back({vbuf, vbuf_bytes});
    }
}

// the game side (command threads, one at a time under gsp's lock)
std::unique_ptr<Frame> building;
LiveDraw cur_draw;
bool cur_valid = false;
size_t cur_first = 0;
float walk_pau[9] = {};
bool walk_pau_ok = false;
std::vector<size_t> pending; // draws of `building` waiting for their batch's flush
uint64_t serial = 0;

// shared with the headset thread
std::mutex frame_lock;
std::shared_ptr<Frame> latest;
// every frame published since the headset last looked (the newest few): the motion blend needs
// each pair of neighbours, also when the eyes run slower than the game (standby)
std::deque<std::shared_ptr<Frame>> fresh;
std::atomic<uint64_t> published{0}, top_frames{0};
uint32_t lcd_top = 0, lcd_bottom = 0; // LCD addresses (display_transfer)

void mat4_mul(const double *a, const double *b, double *out) {
    double r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double s = 0;
            for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    std::memcpy(out, r, sizeof r);
}
bool mat4_inv(const double *m, double *out) {
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : double(j - 4 == i);
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++)
            if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
        if (std::fabs(a[piv][c]) < 1e-30) return false;
        if (piv != c)
            for (int j = 0; j < 8; j++) std::swap(a[c][j], a[piv][j]);
        double d = a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] /= d;
        for (int r = 0; r < 4; r++)
            if (r != c) {
                double f = a[r][c];
                for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j];
            }
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) out[i * 4 + j] = a[i][j + 4];
    return true;
}
void apply(const double *m, const float *p, double out[4]) {
    for (int i = 0; i < 4; i++)
        out[i] = m[i * 4] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3] * p[3];
}

size_t last_verts = 0;
std::mutex verts_lock;
std::vector<std::vector<GpuVertex>> verts_pool; // emptied vertex vectors that keep their capacity
void start_frame() {
    building = std::make_unique<Frame>();
    building->serial = ++serial;
    {
        std::lock_guard lk(verts_lock);
        if (!verts_pool.empty()) {
            building->verts.swap(verts_pool.back());
            verts_pool.pop_back();
        }
    }
    building->verts.clear();
    building->verts.reserve(last_verts + last_verts / 8);
    pending.clear();
}
void give_verts(std::vector<GpuVertex> &v) {
    v.clear();
    std::lock_guard lk(verts_lock);
    if (verts_pool.size() < 3) verts_pool.push_back(std::move(v));
    else std::vector<GpuVertex>().swap(v);
}
// SM3DL_VR_LIVE_FILE=<path> (measuring only): keep frames only while the file exists
std::string live_file;
bool live_now = true;
uint64_t live_checked = 0;
// the newest course strip, taken at the lower screen's transfer that published it. With
// game_frames 30 the skipped frame's lower transfer publishes none a moment later (nothing was
// drawn), before the headset gets to read it, so the strip is held here instead.
std::atomic<SDL_GPUTexture *> strip_pub{nullptr};
std::atomic<int64_t> strip_pub_at{0};
// SM3DL_VR_OVERLAY=0: keep the no-depth-test perspective draws on the table (to compare)
int overlay_rule = [] {
    const char *e = std::getenv("SM3DL_VR_OVERLAY");
    return e ? std::atoi(e) : 1;
}();

} // namespace vrl

// ---- hooks from the capture code above (begin_draw, triangles, end_draw, flush, transfers) ----

void vrl_note_key(const PipelineKey &k) {
    vrl::cur_valid = false;
    if (!vrl::on.load(std::memory_order_relaxed) || !vrl::live_now) return;
    if (!vrl::building) vrl::start_frame();
    vrl::LiveDraw &d = vrl::cur_draw;
    d = vrl::LiveDraw{};
    d.key = k;
    d.cull = cur_cull;
    d.kind = vrl::OTHER;
    {
        // which model this is, for the motion blend: where its vertices and indices come from, the
        // shader and the pipeline (its texture comes in at the end of the draw)
        uint64_t h = 1469598103934665603ull;
        auto mix = [&h](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
        for (uint32_t r : {uint32_t(ATTR_BASE), uint32_t(ATTR_LOADER), uint32_t(ATTR_LOADER + 1), uint32_t(ATTR_LOADER + 2),
                           uint32_t(INDEX_BUFFER), uint32_t(VERTEX_COUNT), uint32_t(VERTEX_OFFSET), uint32_t(VS_ENTRY)})
            mix(regs[r]);
        const auto *kb = reinterpret_cast<const unsigned char *>(&k);
        for (size_t i = 0; i < sizeof k; i++) mix(kb[i]);
        d.ident = h;
    }
    float p[16];
    if (vrc::projection_at(vs.f, p)) {
        // the walk this draw came from has its camera
        std::lock_guard lk(vrc::lock);
        vrc::Walk *walk = nullptr;
        const vrc::Span *span = nullptr;
        d.src = 1;
        if (!vrc::find(vr_cmd_word, walk, span)) walk = vrc::walk_of(vrc::jump_gen), d.src = 2;
        if (!walk && !vrc::walks.empty()) walk = &vrc::walks.back(), d.src = 3;
        if (walk) {
            double pv[16], v[16] = {}, pd[16];
            for (int i = 0; i < 16; i++) pd[i] = p[i];
            for (int i = 0; i < 12; i++) v[i] = walk->view[i];
            v[15] = 1;
            vrl::mat4_mul(pd, v, pv);
            if (vrl::mat4_inv(pv, d.w)) d.kind = vrl::WORLD;
            std::memcpy(d.proj, pd, sizeof d.proj);
            std::memcpy(vrl::walk_pau, walk->pau, sizeof vrl::walk_pau);
            vrl::walk_pau_ok = walk->pau_ok;
        }
    }
    vrl::cur_first = vrl::building->verts.size();
    vrl::cur_valid = true;
}

void vrl_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2) {
    if (!vrl::cur_valid) return;
    auto &v = vrl::building->verts;
    v.push_back(vr::raw_vertex(v0));
    v.push_back(vr::raw_vertex(v1));
    v.push_back(vr::raw_vertex(v2));
}

void vrl_end_draw(bool pushed) {
    if (!vrl::cur_valid) return;
    vrl::cur_valid = false;
    vrl::Frame &f = *vrl::building;
    vrl::LiveDraw &d = vrl::cur_draw;
    d.first = uint32_t(vrl::cur_first);
    d.count = uint32_t(f.verts.size() - vrl::cur_first);
    if (!d.count) return;
    const DrawRec &r = cur;
    d.color = r.color;
    d.has_depth = r.depth != nullptr;
    for (int u = 0; u < 3; u++) d.tex[u] = r.tex[u], d.samp[u] = r.samp[u];
    d.ident = (d.ident ^ uint64_t(reinterpret_cast<uintptr_t>(r.tex[0]))) * 1099511628211ull;
    d.fu = r.fu;
    std::memcpy(d.depth_map, r.depth_map, sizeof d.depth_map);
    d.stencil_ref = r.stencil_ref;
    d.blend_const = r.blend_const;
    // 2D: its vertices at w == 1 (the HUD, text), whatever P the uniforms hold (the course's
    // HUD draws keep it in c86..c89); a draw that isn't 2D and has no usable P is left out
    bool flat = true;
    for (uint32_t i = 0; i < std::min<uint32_t>(d.count, 6) && flat; i++)
        flat = std::fabs(f.verts[d.first + i].pos[3] - 1.0f) < 1e-4f;
    if (flat) d.kind = d.has_depth && d.key.has_depth && d.key.stencil ? vrl::SHADE : vrl::HUD;
    // the lower screen is a view of the same 400-row target, so its draws come along with the
    // top's: they're neither the table nor the top screen's HUD (the course strip has its parts)
    if (r.color && std::fabs(r.viewport.h - float(frontend::BOTTOM_WIDTH * r.color->scale)) < 0.5f) {
        f.verts.resize(d.first);
        return;
    }
    {
        float wmin = 1e30f, wmax = -1e30f, cx = 0, cy = 0, cz = 0;
        const uint32_t n = std::min<uint32_t>(d.count, 16);
        for (uint32_t i = 0; i < n; i++) {
            const float *q = f.verts[d.first + i].pos;
            wmin = std::min(wmin, q[3]), wmax = std::max(wmax, q[3]);
            if (q[3] != 0) cx += q[0] / q[3], cy += q[1] / q[3], cz += q[2] / q[3];
        }
        d.feat[0] = wmin, d.feat[1] = wmax, d.feat[2] = cx / n, d.feat[3] = cy / n, d.feat[4] = cz / n;
    }
    // drawn over the finished scene without a depth test: the course's 3D HUD (its counters
    // carry a perspective P but aren't world geometry) and screen fades, not part of the table
    if (d.kind == vrl::WORLD && vrl::overlay_rule && !(d.key.has_depth && d.key.depth_test && d.key.depth_func != 1))
        d.kind = vrl::OVERLAY;
    if (d.kind == vrl::HUD || d.kind == vrl::OVERLAY || d.kind == vrl::SHADE) {
        // where it sits on the screen, for the floating HUD's crops (and the shadow quads' stretch)
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        for (uint32_t i = 0; i < d.count; i++) {
            const float *q = f.verts[d.first + i].pos;
            if (q[3] <= 0) continue;
            for (int k = 0; k < 2; k++) lo[k] = std::min(lo[k], q[k] / q[3]), hi[k] = std::max(hi[k], q[k] / q[3]);
        }
        d.ndc[0] = lo[0], d.ndc[1] = lo[1], d.ndc[2] = hi[0], d.ndc[3] = hi[1];
    }
    if (d.kind == vrl::WORLD && vrl::walk_pau_ok) {
        // where it is from the camera, over up to 16 of its vertices (this runs on the command
        // thread for every draw, so it stays small)
        const float *cam = vrl::walk_pau;
        double sx = 0, sy = 0, sz = 0, sum = 0, lo = 1e30, hi = 0;
        const uint32_t n = std::min<uint32_t>(d.count, 16), step = std::max<uint32_t>(1, d.count / n);
        uint32_t used = 0;
        for (uint32_t i = 0; i < d.count && used < n; i += step, used++) {
            double q[4];
            vrl::apply(d.w, f.verts[d.first + i].pos, q);
            if (q[3] == 0) continue;
            const double x = q[0] / q[3] - cam[0], y = q[1] / q[3] - cam[1], z = q[2] / q[3] - cam[2];
            const double r = std::sqrt(x * x + y * y + z * z);
            sx += x, sy += y, sz += z, sum += r, lo = std::min(lo, r), hi = std::max(hi, r);
        }
        if (used) {
            sx /= used, sy /= used, sz /= used, sum /= used;
            const double c[6] = {sx, sy, sz, sum, lo, hi};
            for (int k = 0; k < 6; k++) d.place[k] = float(c[k]);
        }
        // far out: nowhere near the table. The sky dome (a sphere around the camera, so its
        // centroid sits near the camera) is drawn around the head at infinity; the rest (the
        // backdrop hills, distant clouds and birds, all off to one side) would hang over the table
        // as giant shapes there, so it's left out. The fill covers anything the dome doesn't.
        if (used && lo > 30000) {
            const double off = std::sqrt(sx * sx + sy * sy + sz * sz);
            d.kind = off < 0.5 * sum ? vrl::SKY : vrl::BACKDROP;
            double t[16] = {1, 0, 0, -cam[0], 0, 1, 0, -cam[1], 0, 0, 1, -cam[2], 0, 0, 0, 1};
            vrl::mat4_mul(t, d.w, d.w);
        }
    }
    // fog in an eye reads the game's own depth (vr_replay.hlsl): set the W-buffer flag, which in
    // a shader that doesn't write depth only picks where fog takes its depth from
    if ((d.fu.flags[0] & 2) && !d.key.wdepth && d.kind != vrl::SHADE) {
        d.fog = true;
        d.fu.flags[0] |= 32;
        if (d.key.spec) d.key.spec = pica_spec_variant(d.fu);
    }
    d.batch_index = pushed ? int(batch.size()) - 1 : -1;
    f.draws.push_back(d);
    vrl::pending.push_back(f.draws.size() - 1);
    if (!pushed) {
        // nothing of it survived the CPU cull in the game's view: its tables are the current ones
        f.draws.back().batch_index = -2;
    }
}

// flush, after the uploads and before the batch's draws: each pending draw's tables, copied
void vrl_before_draws(SDL_GPUCommandBuffer *cmd) {
    if (!vrl::building || vrl::pending.empty()) return;
    std::vector<std::pair<SDL_GPUTexture *, SDL_GPUTexture *>> copies;
    for (size_t i : vrl::pending) {
        vrl::LiveDraw &d = vrl::building->draws[i];
        SDL_GPUTexture *source = lut_tex;
        if (d.batch_index >= 0 && size_t(d.batch_index) < batch.size() && batch[size_t(d.batch_index)].lut)
            source = batch[size_t(d.batch_index)].lut;
        SDL_GPUTexture *copy = nullptr;
        for (const auto &[from, to] : copies)
            if (from == source) copy = to;
        if (!copy) {
            copy = vrl::lut_take();
            SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureLocation from{}, to{};
            from.texture = source, to.texture = copy;
            SDL_CopyGPUTextureToTexture(pass, &from, &to, 256, 25, 1, false);
            SDL_EndGPUCopyPass(pass);
            copies.push_back({source, copy});
            d.lut_own = true; // the first draw that copies it owns it
        }
        d.lut = copy;
    }
    // copies shared by several draws: one owner each, the rest point at it (released with the frame)
    vrl::pending.clear();
}

// a cached frozen actor's draw going into the batch (vr_cache_emit)
void vrl_cached(const DrawRec &r, const vrc::CDraw &c, Surface *color) {
    if (!vrl::on.load(std::memory_order_relaxed) || !vrl::live_now) return;
    if (!vrl::building) vrl::start_frame();
    vrl::LiveDraw d;
    d.key = c.key;
    d.cull = c.cull;
    d.kind = vrl::WORLD;
    d.color = color;
    d.has_depth = r.depth != nullptr;
    for (int u = 0; u < 3; u++) d.tex[u] = r.tex[u], d.samp[u] = r.samp[u];
    d.fu = r.fu;
    std::memcpy(d.depth_map, r.depth_map, sizeof d.depth_map);
    d.stencil_ref = r.stencil_ref;
    d.blend_const = r.blend_const;
    d.lut = c.lut;
    d.vbuf = c.vbuf;
    d.ident = uint64_t(reinterpret_cast<uintptr_t>(c.vbuf));
    d.first = 0, d.count = uint32_t(c.raw.size());
    for (int i = 0; i < 16; i++) d.w[i] = c.unproject[i];
    if ((d.fu.flags[0] & 2) && !d.key.wdepth) {
        d.fog = true;
        d.fu.flags[0] |= 32;
        if (d.key.spec) d.key.spec = pica_spec_variant(d.fu);
    }
    vrl::pin(d.lut), vrl::pin(d.vbuf);
    vrl::building->draws.push_back(d);
    vrl::building->cached++;
}

// the cache drops a buffer or table copy: later if a frame still draws it
void vrl_release_buffer(SDL_GPUBuffer *b) {
    if (!b) return;
    std::lock_guard lk(vrl::pin_lock);
    if (vrl::pins.count(b)) vrl::deferred_buffers.insert(b);
    else SDL_ReleaseGPUBuffer(dev, b);
}
void vrl_release_texture(SDL_GPUTexture *t) {
    if (!t) return;
    std::lock_guard lk(vrl::pin_lock);
    if (vrl::pins.count(t)) vrl::deferred_textures.insert(t);
    else SDL_ReleaseGPUTexture(dev, t);
}

void vrl_fill(Surface *s, uint32_t value, uint32_t control) {
    if (!vrl::on.load(std::memory_order_relaxed) || s->depth || s->height != 400) return;
    if (!vrl::building) vrl::start_frame();
    uint8_t bytes[4];
    std::memcpy(bytes, &value, 4);
    uint32_t width = (control >> 8) & 3;
    Rgba c = width == 2 && s->format == FB_RGBA8 ? fb_decode(FB_RGBA8, bytes) : fb_decode(s->format, bytes);
    vrl::building->clear[0] = c.r / 255.0f, vrl::building->clear[1] = c.g / 255.0f;
    vrl::building->clear[2] = c.b / 255.0f, vrl::building->clear[3] = 1;
}

// display_transfer, after its flush: a finished top-screen frame becomes the table content
void vrl_transfer(Surface *src, bool top, bool right_eye) {
    if (!vrl::on.load(std::memory_order_relaxed) || !top || right_eye || !src) return;
    if (!vrl::live_file.empty() && vrl::top_frames++ % 30 == 0) {
        std::error_code ec;
        const bool was = vrl::live_now;
        vrl::live_now = std::filesystem::exists(vrl::live_file, ec);
        if (was != vrl::live_now) LOG("vr: live frames %s", vrl::live_now ? "kept" : "not kept (measuring)");
    }
    if (!vrl::building) return;
    if (vrl::building->draws.empty()) {
        // a dispatch whose command lists weren't drawn (game_frames 30, vr_camera.cpp): its top
        // transfer copies the last frame again, and the eyes keep the frame they have
        vrl::building.reset();
        return;
    }
    if (vrl::live_file.empty()) vrl::top_frames++;
    vrl::last_verts = vrl::building->verts.size();
    std::unique_ptr<vrl::Frame> f = std::move(vrl::building);
    vrl::start_frame();
    // only the draws into this target; the rest (the lower screen, render-to-texture) are done
    std::vector<vrl::LiveDraw> keep;
    keep.reserve(f->draws.size());
    std::vector<SDL_GPUTexture *> owned; // table copies made for this frame (several draws can share one)
    for (vrl::LiveDraw &d : f->draws) {
        if (d.lut && d.lut_own) owned.push_back(d.lut);
        if (d.color == src && d.kind != vrl::OTHER) {
            keep.push_back(d);
            keep.back().lut_own = false;
        } else {
            f->skipped++;
            if (d.vbuf) vrl::unpin(d.lut), vrl::unpin(d.vbuf); // a cached actor's, pinned
        }
        d.lut = nullptr, d.vbuf = nullptr, d.lut_own = false;
    }
    // each copy a kept draw reads gets one owner there; the others go back to the pool
    for (SDL_GPUTexture *t : owned) {
        bool used = false;
        for (vrl::LiveDraw &d : keep)
            if (d.lut == t && !d.vbuf && !used) d.lut_own = true, used = true;
        if (!used) vrl::lut_give(t);
    }
    f->draws.swap(keep);
    for (const vrl::LiveDraw &d : f->draws) {
        if (d.kind == vrl::WORLD) f->world++;
        else if (d.kind == vrl::SKY) f->sky++;
        else if (d.kind == vrl::HUD) f->hud++;
        else if (d.kind == vrl::OVERLAY) f->overlay++;
        else if (d.kind == vrl::BACKDROP) f->backdrop++;
        else if (d.kind == vrl::SHADE) f->shade++;
    }
    f->tw = src->tw, f->th = src->th;
    std::memcpy(f->pau, vrl::walk_pau, sizeof f->pau);
    f->have_camera = vrl::walk_pau_ok;
    f->pub = vrl::published.load() + 1;
    f->stamp = now_ns();
    std::shared_ptr<vrl::Frame> shared(f.release());
    {
        std::lock_guard lk(vrl::frame_lock);
        // the eyes keep up at 90 Hz and take one at a time; with the motion log (measuring, standby at
        // about 10 Hz) they take every frame, so the log has them all
        static const size_t keep = std::getenv("SM3DL_VR_MOTION_LOG") ? 12 : 3;
        vrl::fresh.push_back(shared);
        while (vrl::fresh.size() > keep) vrl::fresh.pop_front();
        vrl::latest = std::move(shared);
    }
    vrl::published++;
}

void vrl_lcd(uint32_t out, bool land_top, bool land_bottom) {
    if (land_top) vrl::lcd_top = out;
    if (land_bottom) vrl::lcd_bottom = out;
    if (land_bottom && vrl::on.load(std::memory_order_relaxed))
        if (SDL_GPUTexture *strip = course_hud_frame()) {
            vrl::strip_pub.store(strip, std::memory_order_release);
            vrl::strip_pub_at.store(now_ns(), std::memory_order_release);
        }
}

// ---- the headset side (src/vr_xr.cpp's thread) ----
namespace vrl {

SDL_GPUShader *vs_eye = nullptr, *vs_panel = nullptr, *fs_panel = nullptr;
SDL_GPUGraphicsPipeline *panel_pipe = nullptr, *fill_pipe = nullptr, *back_pipe = nullptr;
SDL_GPUGraphicsPipeline *front_pipe = nullptr; // the panels over everything: no depth target
SDL_GPUTexture *fill_tex = nullptr; // 1x1: the sky colour behind everything (the eyes' first draw)
bool fill_ready = false;
// diagnostics: draw only these kinds, or only this draw, or only blended draws without depth writes
int dbg_mask = -1, dbg_draw = -1;
bool dbg_translucent = false;
int winding = 0;

std::mutex pl_lock;
std::condition_variable pl_wake;
std::deque<std::pair<std::string, std::pair<PipelineKey, uint32_t>>> pl_jobs;
std::unordered_set<std::string> pl_queued;
std::unordered_map<std::string, SDL_GPUGraphicsPipeline *> pl_ready;
std::atomic<uint64_t> pl_built{0};
double pl_build_ms = 0;

std::string pl_key(const PipelineKey &k, uint32_t cull) {
    std::string s(reinterpret_cast<const char *>(&k), sizeof k);
    s += char(cull);
    return s;
}

SDL_GPUGraphicsPipeline *build_eye_pipeline(const PipelineKey &k, uint32_t cull) {
    // slot 1: the same vertex's position in the frame before (the motion blend)
    SDL_GPUVertexBufferDescription vb[2] = {};
    for (uint32_t i = 0; i < 2; i++) vb[i].slot = i, vb[i].pitch = sizeof(GpuVertex), vb[i].input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attrs[7];
    for (uint32_t i = 0; i < 6; i++) attrs[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16};
    attrs[6] = {6, 1, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 0};
    SDL_GPUColorTargetDescription color{};
    color.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    auto &b = color.blend_state;
    b.enable_blend = k.blend;
    b.color_blend_op = blend_op(k.blend_cfg), b.alpha_blend_op = blend_op(k.blend_cfg >> 8);
    b.src_color_blendfactor = blend_factor(k.blend_cfg >> 16), b.dst_color_blendfactor = blend_factor(k.blend_cfg >> 20);
    b.src_alpha_blendfactor = blend_factor(k.blend_cfg >> 24), b.dst_alpha_blendfactor = blend_factor(k.blend_cfg >> 28);
    b.enable_color_write_mask = true;
    b.color_write_mask = k.color_mask;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vs_eye, info.fragment_shader = pica_fragment(k);
    info.vertex_input_state.vertex_buffer_descriptions = vb;
    info.vertex_input_state.num_vertex_buffers = 2;
    info.vertex_input_state.vertex_attributes = attrs;
    info.vertex_input_state.num_vertex_attributes = 7;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    if (cull == 1 || cull == 2) {
        bool keep_cw = (cull == 1) != (winding != 0);
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_BACK;
        info.rasterizer_state.front_face = keep_cw ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    } else {
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    }
    info.rasterizer_state.enable_depth_clip = false;
    auto &ds = info.depth_stencil_state;
    // every eye pass has a depth target: a draw without one in the game just doesn't test or write
    ds.enable_depth_test = true;
    ds.compare_op = k.has_depth && k.depth_test ? compare_op(k.depth_func) : SDL_GPU_COMPAREOP_ALWAYS;
    ds.enable_depth_write = k.has_depth && k.depth_write;
    ds.enable_stencil_test = k.has_depth && k.stencil;
    SDL_GPUStencilOpState so{stencil_op(k.stencil_fail), stencil_op(k.stencil_zpass), stencil_op(k.stencil_zfail),
                             compare_op(k.stencil_func)};
    ds.front_stencil_state = ds.back_stencil_state = so;
    ds.compare_mask = k.stencil_read, ds.write_mask = k.stencil_write;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = true;
    info.target_info.depth_stencil_format = depth_format;
    return SDL_CreateGPUGraphicsPipeline(dev, &info);
}

void pl_worker() {
    for (;;) {
        std::pair<std::string, std::pair<PipelineKey, uint32_t>> job;
        {
            std::unique_lock lk(pl_lock);
            pl_wake.wait(lk, [] { return !pl_jobs.empty(); });
            job = pl_jobs.front();
            pl_jobs.pop_front();
        }
        const int64_t t0 = now_ns();
        SDL_GPUGraphicsPipeline *p = build_eye_pipeline(job.second.first, job.second.second);
        const double ms = (now_ns() - t0) / 1e6;
        if (!p) LOG("vr: eye pipeline: %s", SDL_GetError());
        std::lock_guard lk(pl_lock);
        pl_ready[job.first] = p;
        pl_built++, pl_build_ms += ms;
    }
}

// the pipeline for a draw now: its own variant, else the uber shader's, else none yet (queued)
SDL_GPUGraphicsPipeline *eye_pipeline(const PipelineKey &k, uint32_t cull) {
    PipelineKey base = k;
    base.spec = 0;
    const std::string want = pl_key(k, cull), fallback = pl_key(base, cull);
    std::lock_guard lk(pl_lock);
    auto it = pl_ready.find(want);
    if (it != pl_ready.end() && it->second) return it->second;
    auto queue = [&](const std::string &key, const PipelineKey &pk) {
        if (pl_queued.insert(key).second) pl_jobs.push_back({key, {pk, cull}}), pl_wake.notify_one();
    };
    queue(fallback, base); // the uber shader's first: it comes up sooner
    if (k.spec) queue(want, k);
    auto f = pl_ready.find(fallback);
    return f != pl_ready.end() ? f->second : nullptr;
}

std::shared_ptr<Frame> eye_frame;     // the frame this eye frame draws
// the motion blend: the frame before eye_frame, and how much of it each matched draw shows (0 none)
std::shared_ptr<Frame> eye_prev;
float eye_blend = 0;
double eye_t = 1; // where between the two the shown time is (1: the newer)
double eye_at = 0; // the shown time (ns, the smoothed timeline)
std::atomic<bool> motion_on{true};
std::deque<std::shared_ptr<Frame>> hist; // the newest few frames, oldest first
std::vector<SDL_GPUGraphicsPipeline *> eye_pipes, hud_pipes;
// the blended world draws that don't write depth (the grass rims along every ledge, the tree's
// foliage), again with no colour and a depth write, for the fade: where one hangs over the sky,
// the depth under it is the sky's, so the fade would leave it unfaded (a bright line along a faded
// ledge). Null for every other draw.
std::vector<SDL_GPUGraphicsPipeline *> rim_pipes;
// the play area's fade (vr_fade.hlsl): needs the eyes' depth sampled, and a quarter-size picture
// of each eye's sky to fade into
SDL_GPUShader *vs_fade = nullptr, *fs_fade = nullptr;
SDL_GPUGraphicsPipeline *fade_pipe = nullptr;
SDL_GPUTexture *sky_tex = nullptr, *sky_depth = nullptr;
uint32_t sky_w = 0, sky_h = 0;
bool depth_sampled = false;
// the HUD atlas (vr_live.h): built once per new frame while the floating HUD is on
std::atomic<bool> hud_on{false};
SDL_GPUTexture *hud_tex = nullptr, *hud_depth = nullptr;
uint32_t hud_w = 0, hud_h = 0;
uint64_t hud_serial = 0;
bool hud_has_strip = false;
float hud_left[4] = {}, hud_right[4] = {}; // the corner counters' crops (x, y, w, h; w 0: none)
SDL_GPUSampler *hud_sampler = nullptr; // trilinear: the panels are seen smaller than their texels
// the theatre (vr_live_theatre): the game's own view per eye, so its 2D draws get eye pipelines too
std::atomic<bool> theatre_on{false};
SDL_GPUGraphicsPipeline *tint_pipe = nullptr; // a flat premultiplied colour over a whole target (fades)
struct Theatre {
    double sx = 0;        // the picture's shift for this eye, in NDC x (upright)
    double move[4] = {};  // the points' offset in the game's view space for this eye
};
int hud_rot = 1; // quarter turns from the rotated top target to an upright HUD
const double hud_rot_m[4][16] = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                                 {0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                                 {-1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                                 {0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
struct EyeStats {
    uint64_t drawn = 0, waiting = 0, frames = 0, new_frames = 0, upload_bytes = 0, culled = 0, faded = 0, rims = 0;
    // the motion blend: world draws matched to the frame before, left unmatched, matched but moved
    // too far (snapped); eye frames that wanted a newer frame than there was (late) or an older
    // one (early); the matching's time; the shown scene's age and the newest frame's (ms, summed)
    uint64_t matched = 0, unmatched = 0, snapped = 0, late = 0, early = 0, blended = 0, timed = 0;
    double match_ms = 0, age_ms = 0, newest_age_ms = 0, ingest_ms = 0, margin_ms = 0;
} stats;

// ---- the motion blend ----
// SM3DL_VR_MOTION_LOG=<csv> (measuring): one row per eye frame and one per new frame, with the draw
// nearest the camera's target (Mario) as the eyes show it: the mean of its vertices in world space
FILE *motion_csv = [] {
    const char *e = std::getenv("SM3DL_VR_MOTION_LOG");
    FILE *f = e ? std::fopen(e, "w") : nullptr;
    if (f) std::fprintf(f, "kind,now_ns,pub,prev_pub,newest_pub,stamp_ns,smooth_ns,blend,ident,count,x,y,z,bx,by,bz,ax,ay,az,tx,ty,tz,at_ns,margin_ms,match\n");
    return f;
}();
// The game draws 30 (or 60) frames a second and the eyes 90. Each eye frame shows the scene at
// one display time a little over a game frame behind now, between the two frames around it: every
// world draw of the newer frame that has the same draw in the frame before (the same model, the
// same number of vertices, the nearest of its instances) blends its vertices between the two in
// world space. Anything new, gone or changed shows the newer frame as it is. A draw that moved
// further than a game frame's worth (a respawn, a pipe, a cut) snaps instead of smearing.
constexpr double MOTION_JUMP = 400;   // game units: the most a vertex may move between two frames
constexpr double MOTION_BEND = 200;   // and the most it may move apart from the draw as a whole
// How far past one game frame the shown time stays behind now (ns): a frame comes in a few ms
// after its place on the smoothed timeline, by as much as the command thread's load moves it. The
// margin follows the latest arrivals seen (each eye frame, how long the newest frame has been due),
// falls back 1 ms a second, and stays between 2 and 12 ms. Too small and the eyes run out of frame
// to blend into and stall, which steps like no blend at all.
double motion_margin = 6e6, motion_due_peak = 5e6;
int64_t motion_due_at = 0;
double motion_period = 0;             // the smoothed time between game frames, ns

// the newer frame's draws against the older's: f.prev and f.prev_m
void motion_match(Frame &f, const Frame &a) {
    const int64_t t0 = now_ns();
    f.prev.assign(f.draws.size(), -1);
    f.prev_m.assign(f.draws.size(), {});
    f.prev_pub = a.pub;
    auto usable = [](const LiveDraw &d, const Frame &fr) {
        return d.kind == WORLD && !d.vbuf && d.count && d.bound[3] >= 0 && size_t(d.first + d.count) * 3 <= fr.wpos.size();
    };
    std::unordered_multimap<uint64_t, int> by_ident;
    for (size_t j = 0; j < a.draws.size(); j++)
        if (usable(a.draws[j], a)) by_ident.emplace(a.draws[j].ident, int(j));
    // Instances of one model (the coins, the Goombas) pair up closest first over all of them, so
    // one that leaves or arrives can't pull a neighbour onto its place for a frame
    struct Pair {
        double dd;
        int i, j;
    };
    std::vector<Pair> pairs;
    for (size_t i = 0; i < f.draws.size(); i++) {
        const LiveDraw &d = f.draws[i];
        if (!usable(d, f)) continue;
        auto range = by_ident.equal_range(d.ident);
        for (auto it = range.first; it != range.second; ++it) {
            const LiveDraw &c = a.draws[size_t(it->second)];
            if (c.count != d.count) continue;
            const double dx = c.bound[0] - d.bound[0], dy = c.bound[1] - d.bound[1], dz = c.bound[2] - d.bound[2];
            pairs.push_back({dx * dx + dy * dy + dz * dz, int(i), it->second});
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair &x, const Pair &y) { return x.dd < y.dd; });
    std::vector<int> best_of(f.draws.size(), -1);
    std::vector<char> used(a.draws.size(), 0);
    for (const Pair &pr : pairs)
        if (best_of[size_t(pr.i)] < 0 && !used[size_t(pr.j)]) best_of[size_t(pr.i)] = pr.j, used[size_t(pr.j)] = 1;
    const double scale = motion_period > 0 ? std::clamp(double(f.stamp - a.stamp) / motion_period, 0.5, 2.0) : 1.0;
    const double jump = MOTION_JUMP * scale, bend = MOTION_BEND * scale;
    for (size_t i = 0; i < f.draws.size(); i++) {
        const LiveDraw &d = f.draws[i];
        if (!usable(d, f)) continue;
        const int best = best_of[i];
        if (best < 0) {
            stats.unmatched++;
            continue;
        }
        const LiveDraw &c = a.draws[size_t(best)];
        // every vertex: how far it moved, and how far apart from the draw's own move
        const float *p = f.wpos.data() + size_t(d.first) * 3, *q = a.wpos.data() + size_t(c.first) * 3;
        double mx = 0, my = 0, mz = 0;
        for (uint32_t k = 0; k < d.count; k++)
            mx += p[k * 3] - q[k * 3], my += p[k * 3 + 1] - q[k * 3 + 1], mz += p[k * 3 + 2] - q[k * 3 + 2];
        mx /= d.count, my /= d.count, mz /= d.count;
        double far = 0, apart = 0;
        for (uint32_t k = 0; k < d.count; k++) {
            const double x = p[k * 3] - q[k * 3], y = p[k * 3 + 1] - q[k * 3 + 1], z = p[k * 3 + 2] - q[k * 3 + 2];
            far = std::max(far, x * x + y * y + z * z);
            apart = std::max(apart, (x - mx) * (x - mx) + (y - my) * (y - my) + (z - mz) * (z - mz));
        }
        // a NaN fails these too
        if (!(far <= jump * jump) || !(apart <= bend * bend)) {
            stats.snapped++;
            continue;
        }
        double inv[16], m[16];
        if (!mat4_inv(d.w, inv)) continue;
        mat4_mul(inv, c.w, m);
        f.prev[i] = best;
        for (int k = 0; k < 16; k++) f.prev_m[i][size_t(k)] = float(m[k]);
        stats.matched++;
    }
    stats.match_ms += (now_ns() - t0) / 1e6;
}

// the motion log's rows: one for each eye frame, one for each new frame
void motion_log(const Frame &f, const VrLiveInfo &info);
void motion_log_frame(const Frame &f, const Frame *a);

// a new frame on the smoothed timeline: publish times jitter with the command thread's load, the
// game's frames much less, so the eyes pace by a steady clock that follows the publish times slowly
void motion_place(Frame &f, const Frame *a) {
    if (!a || f.pub != a->pub + 1 || f.stamp - a->stamp > 200000000 || f.stamp <= a->stamp) {
        f.smooth = double(f.stamp);
        return;
    }
    const double gap = double(f.stamp - a->stamp);
    if (motion_period <= 0 || gap > 1.6 * motion_period || gap < 0.4 * motion_period) motion_period = gap;
    const double pred = a->smooth + motion_period, e = double(f.stamp) - pred;
    if (std::fabs(e) > 0.5 * motion_period) {
        f.smooth = double(f.stamp); // a hitch: the clock starts again here
        return;
    }
    f.smooth = pred + 0.1 * e;
    motion_period = std::clamp(motion_period + 0.02 * e, 4e6, 70e6);
}

void init_headset() {
    static bool done = false;
    if (done) return;
    done = true;
    if (const char *e = std::getenv("SM3DL_VR_WINDING")) winding = std::atoi(e);
    if (const char *e = std::getenv("SM3DL_VR_HUD_ROT")) hud_rot = std::atoi(e) & 3;
    vs_eye = make_shader(sm3dl_vr_replay, sizeof sm3dl_vr_replay, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    vs_panel = make_shader(sm3dl_vr_panel_vs, sizeof sm3dl_vr_panel_vs, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    fs_panel = make_shader(sm3dl_vr_panel_ps, sizeof sm3dl_vr_panel_ps, SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    SDL_GPUColorTargetDescription color{};
    color.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    auto &b = color.blend_state;
    b.enable_blend = true;
    b.color_blend_op = b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE, b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE, b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vs_panel, info.fragment_shader = fs_panel;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.depth_stencil_state.enable_depth_test = true;
    info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = true;
    info.target_info.depth_stencil_format = depth_format;
    panel_pipe = SDL_CreateGPUGraphicsPipeline(dev, &info);
    if (!panel_pipe) LOG("vr: panel pipeline: %s", SDL_GetError());
    {
        SDL_GPUGraphicsPipelineCreateInfo fi = info;
        fi.depth_stencil_state.enable_depth_test = fi.depth_stencil_state.enable_depth_write = false;
        fi.target_info.has_depth_stencil_target = false;
        front_pipe = SDL_CreateGPUGraphicsPipeline(dev, &fi);
        if (!front_pipe) LOG("vr: front panel pipeline: %s", SDL_GetError());
    }
    // the sky fill behind everything: no depth test or write, no blend
    info.depth_stencil_state.enable_depth_test = false;
    info.depth_stencil_state.enable_depth_write = false;
    color.blend_state.enable_blend = false;
    back_pipe = SDL_CreateGPUGraphicsPipeline(dev, &info);
    // a fade to black over a whole eye: premultiplied blend, no depth
    color.blend_state.enable_blend = true;
    info.target_info.has_depth_stencil_target = false;
    tint_pipe = SDL_CreateGPUGraphicsPipeline(dev, &info);
    info.target_info.has_depth_stencil_target = true;
    color.blend_state.enable_blend = false;
    // the fill's own update: premultiplied blend into the 1x1 target, no depth. Half floats, so a
    // small step each frame isn't rounded away as it would be in 8 bits.
    color.blend_state.enable_blend = true;
    color.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    info.target_info.has_depth_stencil_target = false;
    fill_pipe = SDL_CreateGPUGraphicsPipeline(dev, &info);
    fill_tex = make_texture(1, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!back_pipe || !fill_pipe || !fill_tex) LOG("vr: sky fill: %s", SDL_GetError());
    // the play area's fade: a fullscreen triangle blending the sky picture in, no depth target
    depth_sampled = SDL_GPUTextureSupportsFormat(dev, depth_format, SDL_GPU_TEXTURETYPE_2D,
                                                 SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    vs_fade = make_shader(sm3dl_vr_fade_vs, sizeof sm3dl_vr_fade_vs, SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    fs_fade = make_shader(sm3dl_vr_fade_ps, sizeof sm3dl_vr_fade_ps, SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
    {
        SDL_GPUColorTargetDescription fc{};
        fc.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        auto &fb = fc.blend_state; // sky * f + level * (1 - f); alpha stays
        fb.enable_blend = true;
        fb.color_blend_op = fb.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        fb.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA, fb.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        fb.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO, fb.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        SDL_GPUGraphicsPipelineCreateInfo fi{};
        fi.vertex_shader = vs_fade, fi.fragment_shader = fs_fade;
        fi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        fi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        fi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        fi.target_info.color_target_descriptions = &fc;
        fi.target_info.num_color_targets = 1;
        if (vs_fade && fs_fade && depth_sampled) fade_pipe = SDL_CreateGPUGraphicsPipeline(dev, &fi);
    }
    LOG("vr: play area fade %s", fade_pipe ? "on (depth sampled)" : depth_sampled ? SDL_GetError() : "off: the depth format can't be sampled");
    SDL_GPUSamplerCreateInfo si{};
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_LINEAR;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.min_lod = 0, si.max_lod = 16;
    hud_sampler = SDL_CreateGPUSampler(dev, &si);
    std::thread(pl_worker).detach();
}

// set: 0 the eye's own pipelines, 1 the HUD atlas pass (the 2D and overlay draws in the game's own
// clip space), 2 the rims' depth (rim_pipes). area: the play area's planes and its cull.
// wholly inside the full draw, with a margin: the fade can't reach any of it
bool inside(const LiveDraw &d, const VrArea &a) {
    if (d.bound[3] < 0) return false;
    const double *t = a.table;
    double c[3];
    for (int k = 0; k < 3; k++) c[k] = t[k * 4] * d.bound[0] + t[k * 4 + 1] * d.bound[1] + t[k * 4 + 2] * d.bound[2] + t[k * 4 + 3];
    const double s = std::sqrt(t[0] * t[0] + t[4] * t[4] + t[8] * t[8]);
    const double r = d.bound[3] * s, m = 0.05;
    if (std::hypot(c[0] - a.centre[0], c[2] - a.centre[2]) + r > a.radius - m) return false;
    const double y = c[1] - a.centre[1];
    return y - r > -a.below + m && y + r < a.above - m;
}
bool outside(const LiveDraw &d, const VrArea &a) {
    if (d.bound[3] < 0) return false;
    const double *t = a.table;
    double c[3];
    for (int k = 0; k < 3; k++) c[k] = t[k * 4] * d.bound[0] + t[k * 4 + 1] * d.bound[1] + t[k * 4 + 2] * d.bound[2] + t[k * 4 + 3];
    const double s = std::sqrt(t[0] * t[0] + t[4] * t[4] + t[8] * t[8]); // the table's scale
    const double r = d.bound[3] * s, out = a.radius + a.fade;
    if (std::hypot(c[0] - a.centre[0], c[2] - a.centre[2]) - r > out * 1.16) return true; // past the hexagon's corners
    const double y = c[1] - a.centre[1];
    return a.fade_on && (y + r < -(a.below + a.fade) || y - r > a.above + a.fade);
}
void draw_list(SDL_GPURenderPass *pass, SDL_GPUCommandBuffer *cmd, const Frame &f, int kind_mask, const double *world,
               const double *sky, uint32_t w, uint32_t h, const VrArea *area = nullptr, int set = 0,
               const Theatre *theatre = nullptr) {
    const bool hud = set == 1, rims = set == 2;
    SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
    SDL_Rect sc{0, 0, int(w), int(h)};
    SDL_SetGPUViewport(pass, &vp);
    SDL_SetGPUScissor(pass, &sc);
    SDL_GPUGraphicsPipeline *bound = nullptr;
    SDL_GPUBuffer *bound_vb = nullptr, *bound_pb = nullptr;
    uint32_t bound_off = 0, bound_poff = 0;
    // the motion blend: only the eye's own and rims' passes of the frame the eyes draw
    const Frame *pf = set != 1 && !theatre && eye_prev && eye_blend > 0 && &f == eye_frame.get() &&
                              f.prev.size() == f.draws.size() && f.prev_pub == eye_prev->pub
                          ? eye_prev.get()
                          : nullptr;
    for (size_t i = 0; i < f.draws.size(); i++) {
        const LiveDraw &d = f.draws[i];
        if (!((kind_mask >> d.kind) & 1)) continue;
        if (dbg_draw >= 0 && int(i) != dbg_draw) continue;
        if (dbg_translucent && !(d.key.blend && !d.key.depth_write)) continue;
        if ((dbg_draw == -2 && !d.vbuf) || (dbg_draw == -3 && d.vbuf)) continue; // only cached, only live
        if (rims && (!rim_pipes[i] || (area && inside(d, *area)))) continue;
        if (area && d.kind == WORLD && outside(d, *area)) {
            if (!rims) stats.culled++;
            continue;
        }
        SDL_GPUGraphicsPipeline *p = set == 1 ? hud_pipes[i] : rims ? rim_pipes[i] : eye_pipes[i];
        if (!p) {
            stats.waiting++;
            continue;
        }
        SDL_GPUBuffer *vb = d.vbuf ? d.vbuf : f.vbuf;
        if (!vb) continue;
        if (p != bound) SDL_BindGPUGraphicsPipeline(pass, p), bound = p;
        // a matched draw reads both frames from its own first vertex (the offsets in the
        // bindings); every other draw gets its own buffer twice and no blend
        const LiveDraw *pd = pf && f.prev[i] >= 0 ? &pf->draws[size_t(f.prev[i])] : nullptr;
        SDL_GPUBuffer *pb = pd ? (pd->vbuf ? pd->vbuf : pf->vbuf) : vb;
        if (!pb) pd = nullptr, pb = vb;
        const uint32_t off = pd ? d.first * uint32_t(sizeof(GpuVertex)) : 0;
        const uint32_t poff = pd ? pd->first * uint32_t(sizeof(GpuVertex)) : 0;
        if (vb != bound_vb || pb != bound_pb || off != bound_off || poff != bound_poff) {
            SDL_GPUBufferBinding b[2] = {{vb, off}, {pb, poff}};
            SDL_BindGPUVertexBuffers(pass, 0, b, 2);
            bound_vb = vb, bound_pb = pb, bound_off = off, bound_poff = poff;
        }
        SDL_SetGPUStencilReference(pass, d.stencil_ref);
        SDL_SetGPUBlendConstants(pass, d.blend_const);
        SDL_GPUTextureSamplerBinding tex[4] = {{d.tex[0], d.samp[0]}, {d.tex[1], d.samp[1]}, {d.tex[2], d.samp[2]},
                                               {d.lut ? d.lut : lut_tex, nearest_clamp}};
        for (auto &t : tex)
            if (!t.texture) t.texture = dummy_tex;
        for (auto &t : tex)
            if (!t.sampler) t.sampler = nearest_clamp;
        SDL_BindGPUFragmentSamplers(pass, 0, tex, 4);
        struct {
            float depth[4];
            float eye[16];
            float opts[4];
            float box[16];
            float floor_plane[4];
            float ceiling_plane[4];
            float prev_m[16];
        } u{};
        std::memcpy(u.depth, d.depth_map, sizeof u.depth);
        if (pd) {
            std::memcpy(u.prev_m, f.prev_m[i].data(), sizeof u.prev_m);
            u.opts[1] = eye_blend;
        }
        // a shadow volume (stencil, no colour) isn't cut by the play area's planes: a cut leaves it
        // open and marks the wrong pixels. Whole draws past the area are still culled above.
        const bool volume = d.kind == WORLD && d.key.stencil && !d.key.color_mask;
        if (area && (d.kind == WORLD || d.kind == OVERLAY) && !volume) {
            // the play area's six planes (world-space rows) back to the captured clip space
            const double *edges = area->planes;
            double r[16], fl[16] = {}, fo[16];
            mat4_mul(edges, d.w, r);
            for (int k = 0; k < 8; k++) fl[k] = edges[16 + k];
            mat4_mul(fl, d.w, fo);
            for (int k = 0; k < 16; k++) u.box[k] = float(r[k]);
            for (int k = 0; k < 4; k++) u.floor_plane[k] = float(fo[k]), u.ceiling_plane[k] = float(fo[4 + k]);
        }
        double e[16];
        if (theatre) {
            // the game's own view, upright, from this eye: E = S R P T P^-1, with T the eye's
            // offset in the draw's view space and S the picture's shift. The 2D draws, the shadow
            // quads and the overlay (counters, fades) stay on the screen plane (R alone).
            const double *r = hud_rot_m[hud_rot];
            const bool scene = d.kind == WORLD || d.kind == SKY || d.kind == BACKDROP;
            double pinv[16];
            if (scene && std::fabs(d.proj[12]) + std::fabs(d.proj[13]) + std::fabs(d.proj[14]) + std::fabs(d.proj[15]) > 0 &&
                mat4_inv(d.proj, pinv)) {
                double t[16] = {1, 0, 0, theatre->move[0], 0, 1, 0, theatre->move[1], 0, 0, 1, theatre->move[2], 0, 0, 0, 1};
                double pt[16], ptp[16];
                mat4_mul(d.proj, t, pt);
                mat4_mul(pt, pinv, ptp);
                mat4_mul(r, ptp, e);
                for (int k = 0; k < 4; k++) e[k] += theatre->sx * e[12 + k];
            } else {
                std::memcpy(e, r, sizeof e);
            }
        } else if (d.kind == HUD || hud) {
            // the rotated top target to an upright picture: quarter turns in clip space
            std::memcpy(e, hud_rot_m[hud_rot], sizeof e);
        } else if (d.kind == SHADE) {
            // the game's screen quad stretched over the whole eye (it only darkens where the
            // volumes marked the stencil, so where it sat on the 3DS screen doesn't matter)
            std::memset(e, 0, sizeof e);
            e[10] = e[15] = 1;
            for (int k = 0; k < 2; k++) {
                const double lo = d.ndc[k], hi = d.ndc[k + 2];
                if (hi - lo > 1e-3) e[k * 5] = 2 / (hi - lo), e[k * 4 + 3] = -(hi + lo) / (hi - lo);
                else e[k * 5] = 1;
            }
        } else {
            mat4_mul(d.kind == SKY || d.kind == BACKDROP ? sky : world, d.w, e);
        }
        for (int k = 0; k < 16; k++) u.eye[k] = float(e[k]);
        u.opts[0] = d.fog ? 1.0f : 0.0f;
        SDL_PushGPUVertexUniformData(cmd, 0, &u, sizeof u);
        SDL_PushGPUFragmentUniformData(cmd, 0, &d.fu, sizeof d.fu);
        SDL_DrawGPUPrimitives(pass, d.count, 1, pd ? 0 : d.first, 0);
        if (rims) stats.rims++;
        else stats.drawn++;
    }
}

} // namespace vrl

// ---- what src/vr_xr.cpp calls (src/vr_live.h) ----

void vr_live_lock(bool lock) {
    if (lock) vr_live_textures.lock();
    else vr_live_textures.unlock();
}

void vr_live_enable(bool enable) {
    if (const char *e = std::getenv("SM3DL_VR_LIVE_FILE")) vrl::live_file = e;
    vrl::init_headset();
    vrl::on = enable;
    LOG("vr: live table replay %s", enable ? "on" : "off");
}

SDL_GPUTexture *vr_live_make_target(uint32_t w, uint32_t h, bool depth) {
    vrl::init_headset();
    return depth ? make_texture(w, h, depth_format,
                                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | (vrl::depth_sampled ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0))
                 : make_texture(w, h, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
}

// once per eye frame, on the headset thread: take the newest frame, upload what's new
VrLiveInfo vr_live_begin(SDL_GPUCommandBuffer *cmd) {
    VrLiveInfo info;
    std::deque<std::shared_ptr<vrl::Frame>> incoming;
    {
        std::lock_guard lk(vrl::frame_lock);
        vrl::eye_frame = vrl::latest;
        incoming.swap(vrl::fresh);
    }
    info.published = vrl::published.load();
    info.top_frames = vrl::top_frames.load();
    vrl::stats.frames++;
    if (!vrl::eye_frame) {
        vrl::hist.clear(), vrl::eye_prev.reset();
        return info;
    }
    vrl::Frame &nf = *vrl::eye_frame;
    if (incoming.empty() || incoming.back() != vrl::eye_frame) incoming.push_back(vrl::eye_frame);
    // each new frame in order: its bounds, its world-space vertices, its upload, its match
    for (const std::shared_ptr<vrl::Frame> &sp : incoming) {
        vrl::Frame &f = *sp;
        if (f.uploaded) continue;
        f.uploaded = true;
        const int64_t ingest_t0 = now_ns();
        f.wpos.assign(f.verts.size() * 3, 0.0f);
        vrl::stats.new_frames++;
        // each world draw's world-space bounds, for the play area's cull (every vertex goes back
        // through W exactly, whatever its clip w: the raw vertices are P MV v)
        for (vrl::LiveDraw &d : f.draws) {
            if (d.kind != vrl::WORLD || d.vbuf || !d.count || d.first + d.count > f.verts.size()) continue;
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            float m[16];
            for (int k = 0; k < 16; k++) m[k] = float(d.w[k]);
            bool ok = true;
            for (uint32_t i = d.first; i < d.first + d.count; i++) {
                const float *q = f.verts[i].pos;
                const float hw = m[12] * q[0] + m[13] * q[1] + m[14] * q[2] + m[15] * q[3];
                if (!(std::fabs(hw) > 1e-6f)) {
                    ok = false;
                    break;
                }
                const float iw = 1.0f / hw;
                for (int k = 0; k < 3; k++) {
                    const float v = (m[k * 4] * q[0] + m[k * 4 + 1] * q[1] + m[k * 4 + 2] * q[2] + m[k * 4 + 3] * q[3]) * iw;
                    lo[k] = std::min(lo[k], v), hi[k] = std::max(hi[k], v);
                    f.wpos[size_t(i) * 3 + size_t(k)] = v;
                }
            }
            if (!ok) continue;
            for (int k = 0; k < 3; k++) d.bound[k] = (lo[k] + hi[k]) / 2;
            d.bound[3] = 0.5f * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                                          (hi[2] - lo[2]) * (hi[2] - lo[2]));
        }
        const uint32_t bytes = uint32_t(f.verts.size() * sizeof(GpuVertex));
        if (bytes) {
            {
                std::lock_guard lk(vrl::vbuf_lock);
                for (size_t i = 0; i < vrl::vbuf_free.size(); i++)
                    if (vrl::vbuf_free[i].second >= bytes) {
                        f.vbuf = vrl::vbuf_free[i].first, f.vbuf_bytes = vrl::vbuf_free[i].second;
                        vrl::vbuf_free.erase(vrl::vbuf_free.begin() + long(i));
                        break;
                    }
                // keep the pool small: drop the ones too small to be useful
                while (vrl::vbuf_free.size() > 3) {
                    SDL_ReleaseGPUBuffer(dev, vrl::vbuf_free.front().first);
                    vrl::vbuf_free.erase(vrl::vbuf_free.begin());
                }
            }
            if (!f.vbuf) {
                f.vbuf_bytes = bytes + bytes / 4;
                SDL_GPUBufferCreateInfo bi{SDL_GPU_BUFFERUSAGE_VERTEX, f.vbuf_bytes, 0};
                f.vbuf = SDL_CreateGPUBuffer(dev, &bi);
            }
            // one upload buffer, kept and cycled (a fresh 9 MB one each frame cost an allocation)
            static SDL_GPUTransferBuffer *tb = nullptr;
            static uint32_t tb_bytes = 0;
            if (!tb || tb_bytes < bytes) {
                if (tb) SDL_ReleaseGPUTransferBuffer(dev, tb);
                tb_bytes = bytes + bytes / 4;
                SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, tb_bytes, 0};
                tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
            }
            if (f.vbuf && tb) {
                std::memcpy(SDL_MapGPUTransferBuffer(dev, tb, true), f.verts.data(), bytes);
                SDL_UnmapGPUTransferBuffer(dev, tb);
                SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
                SDL_GPUTransferBufferLocation from{tb, 0};
                SDL_GPUBufferRegion to{f.vbuf, 0, bytes};
                SDL_UploadToGPUBuffer(copy, &from, &to, false);
                SDL_EndGPUCopyPass(copy);
                vrl::stats.upload_bytes += bytes;
            }
            vrl::give_verts(f.verts);
        }
        // the motion blend: onto the timeline, and matched against the frame before
        const vrl::Frame *a = vrl::hist.empty() ? nullptr : vrl::hist.back().get();
        if (a == &f) a = nullptr;
        vrl::motion_place(f, a);
        if (a && a->pub + 1 == f.pub && a->uploaded) vrl::motion_match(f, *a);
        if (vrl::hist.empty() || vrl::hist.back() != sp) vrl::hist.push_back(sp);
        while (vrl::hist.size() > 3) vrl::hist.pop_front();
        vrl::stats.ingest_ms += (now_ns() - ingest_t0) / 1e6;
        vrl::motion_log_frame(f, a);
    }
    // which two frames this eye frame shows, and where between them: the display time a game
    // frame and a margin behind now. Both eyes draw the same.
    {
        const int64_t now = now_ns();
        vrl::eye_prev.reset();
        vrl::eye_blend = 0;
        vrl::stats.newest_age_ms += (now - nf.stamp) / 1e6;
        const auto &h = vrl::hist;
        if (vrl::motion_on.load(std::memory_order_relaxed) && h.size() >= 2 && h.back() == vrl::eye_frame &&
            vrl::motion_period > 0) {
            // the margin: how long the newest frame's successor has been due, at its latest lately
            const double due = double(now) - h.back()->smooth - vrl::motion_period;
            const double dt = vrl::motion_due_at ? double(now - vrl::motion_due_at) : 0.0;
            vrl::motion_due_at = now;
            vrl::motion_due_peak = std::max(0.0, vrl::motion_due_peak - 1e-3 * std::clamp(dt, 0.0, 1e9));
            if (due < 0.75 * vrl::motion_period) vrl::motion_due_peak = std::max(vrl::motion_due_peak, due);
            vrl::motion_margin = std::clamp(vrl::motion_due_peak + 1e6, 2e6, 12e6);
            vrl::stats.margin_ms += vrl::motion_margin / 1e6, vrl::stats.timed++;
            const double at = double(now) - vrl::motion_period - vrl::motion_margin;
            vrl::eye_at = at;
            size_t b = h.size() - 1;
            while (b > 1 && h[b - 1]->smooth >= at) b--;
            const vrl::Frame &A = *h[b - 1], &B = *h[b];
            double t = B.smooth > A.smooth ? (at - A.smooth) / (B.smooth - A.smooth) : 1.0;
            if (t > 1) vrl::stats.late++;
            if (t < 0) vrl::stats.early++;
            t = std::clamp(t, 0.0, 1.0);
            vrl::eye_frame = h[b];
            vrl::eye_t = t;
            if (B.prev_pub == A.pub && A.pub + 1 == B.pub && t < 1) {
                vrl::eye_prev = h[b - 1];
                vrl::eye_blend = float(1 - t);
                vrl::stats.blended++;
            }
            vrl::stats.age_ms += (double(now) - (double(A.stamp) + t * double(B.stamp - A.stamp))) / 1e6;
        } else {
            vrl::eye_t = 1;
            vrl::eye_at = nf.smooth;
            vrl::stats.age_ms += (now - nf.stamp) / 1e6;
        }
    }
    vrl::Frame &f = *vrl::eye_frame;
    // pipelines, once per eye frame (both eyes use the same)
    const bool hud_on = vrl::hud_on.load(std::memory_order_relaxed);
    const bool theatre_on = vrl::theatre_on.load(std::memory_order_relaxed);
    vrl::eye_pipes.assign(f.draws.size(), nullptr);
    vrl::hud_pipes.assign(f.draws.size(), nullptr);
    vrl::rim_pipes.assign(f.draws.size(), nullptr);
    for (size_t i = 0; i < f.draws.size(); i++) {
        const vrl::LiveDraw &d = f.draws[i];
        // overlay: the dumps' picture. The shadow quads are stretched, so they don't cull
        if (d.kind != vrl::HUD || theatre_on)
            vrl::eye_pipes[i] = vrl::eye_pipeline(d.key, d.kind == vrl::SHADE || d.kind == vrl::HUD ? 0 : d.cull);
        if (vrl::fade_pipe && d.kind == vrl::WORLD && d.key.blend && !d.key.depth_write && d.key.has_depth &&
            d.key.depth_test && !d.key.stencil) {
            // the same draw with its own depth test, writing depth and no colour
            PipelineKey k = d.key;
            k.color_mask = 0, k.depth_write = 1;
            vrl::rim_pipes[i] = vrl::eye_pipeline(k, d.cull);
        }
        if (hud_on && (d.kind == vrl::HUD || d.kind == vrl::OVERLAY)) {
            // into the transparent atlas: alpha accumulates as source-over (src factor one), so
            // the atlas comes out premultiplied, as course_hud_gpu.inc's own strip does
            PipelineKey k = d.key;
            if (k.blend) k.blend_cfg = (k.blend_cfg & 0xf0ffffffu) | (1u << 24);
            vrl::hud_pipes[i] = vrl::eye_pipeline(k, d.cull);
        }
    }
    // the HUD atlas: the top screen's 2D and overlay draws re-rendered at HUD_SCALE (the course's
    // counters are overlay draws, perspective sprites without a depth test; its 2D draws are fades),
    // and the lower screen's course strip under them
    if (hud_on && f.tw && f.th && vrl::hud_serial != f.serial) {
        vrl::hud_serial = f.serial;
        constexpr uint32_t w = HUD_TOP_W * HUD_SCALE, top_h = HUD_TOP_H * HUD_SCALE;
        constexpr uint32_t h = top_h + HUD_STRIP_H * HUD_SCALE;
        if (!vrl::hud_tex) {
            SDL_GPUTextureCreateInfo ti{};
            ti.type = SDL_GPU_TEXTURETYPE_2D, ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            ti.width = w, ti.height = h, ti.layer_count_or_depth = 1, ti.num_levels = 6;
            vrl::hud_tex = SDL_CreateGPUTexture(dev, &ti);
            vrl::hud_depth = vr_live_make_target(w, h, true);
            vrl::hud_w = w, vrl::hud_h = h;
            if (!vrl::hud_tex) LOG("vr: hud atlas: %s", SDL_GetError());
        }
        // the strip publishes only on lower-screen frames that drew it: hold the last for a moment
        SDL_GPUTexture *strip = vrl::strip_pub.load(std::memory_order_acquire);
        if (now_ns() - vrl::strip_pub_at.load(std::memory_order_acquire) > 300000000) strip = nullptr;
        // the corner counters' crops, from where their draws are (upright, in 3DS pixels): a
        // counter hides and shows, and its digits take more or less room. The counters are
        // overlay draws (the 2D ones are fades and edge strips); small ones near the top only,
        // so something in mid-screen doesn't stretch a group.
        float rects[2][4] = {{1e30f, 1e30f, -1e30f, -1e30f}, {1e30f, 1e30f, -1e30f, -1e30f}};
        for (const vrl::LiveDraw &d : f.draws) {
            if (d.kind != vrl::OVERLAY) continue;
            float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
            for (int c = 0; c < 4; c++) {
                // the atlas pass's quarter turn (draw_list), then NDC to upright 3DS pixels
                const double *m = vrl::hud_rot_m[vrl::hud_rot];
                const double x = d.ndc[c & 1 ? 2 : 0], y = d.ndc[c & 2 ? 3 : 1];
                const double ux = m[0] * x + m[1] * y, uy = m[4] * x + m[5] * y;
                const float px = float((ux + 1) / 2 * HUD_TOP_W), py = float((1 - uy) / 2 * HUD_TOP_H);
                lo[0] = std::min(lo[0], px), lo[1] = std::min(lo[1], py);
                hi[0] = std::max(hi[0], px), hi[1] = std::max(hi[1], py);
            }
            if (hi[0] - lo[0] > HUD_TOP_W / 2 || hi[1] - lo[1] > HUD_TOP_H / 2 || (lo[1] + hi[1]) / 2 > 60) continue;
            float *r = rects[(lo[0] + hi[0]) / 2 < HUD_TOP_W / 2 ? 0 : 1];
            r[0] = std::min(r[0], lo[0]), r[1] = std::min(r[1], lo[1]);
            r[2] = std::max(r[2], hi[0]), r[3] = std::max(r[3], hi[1]);
        }
        for (int s = 0; s < 2; s++) {
            float *out = s ? vrl::hud_right : vrl::hud_left;
            const float *r = rects[s];
            if (r[2] <= r[0]) {
                out[2] = out[3] = 0;
                continue;
            }
            // a pixel's margin for the filtering, inside the screen
            const float x0 = std::max(0.0f, std::floor(r[0]) - 1), y0 = std::max(0.0f, std::floor(r[1]) - 1);
            const float x1 = std::min(float(HUD_TOP_W), std::ceil(r[2]) + 1);
            const float y1 = std::min(float(HUD_TOP_H), std::ceil(r[3]) + 1);
            out[0] = x0, out[1] = y0, out[2] = x1 - x0, out[3] = y1 - y0;
        }
        if (vrl::hud_tex) {
            SDL_GPUColorTargetInfo ct{};
            ct.texture = vrl::hud_tex, ct.clear_color = {0, 0, 0, 0};
            ct.load_op = SDL_GPU_LOADOP_CLEAR, ct.store_op = SDL_GPU_STOREOP_STORE;
            SDL_GPUDepthStencilTargetInfo dt{};
            dt.texture = vrl::hud_depth, dt.clear_depth = 1, dt.clear_stencil = 0;
            dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
            dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, &dt);
            vrl::draw_list(pass, cmd, f, (1 << vrl::HUD) | (1 << vrl::OVERLAY), nullptr, nullptr, w, top_h, nullptr, 1);
            if (strip && vrl::panel_pipe) {
                // the strip texture is in the PICA's rotated orientation (160 x 1176): its rows run
                // along the strip and its columns up it, so the unit quad takes a quarter turn
                SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
                SDL_SetGPUViewport(pass, &vp);
                SDL_Rect sc{0, 0, int(w), int(h)}; // draw_list left it at the top screen's rows
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, vrl::panel_pipe);
                const float sw = 2.0f * HUD_STRIP_W * HUD_SCALE / w, sh = 2.0f * HUD_STRIP_H * HUD_SCALE / h;
                const float cx = -1 + sw / 2, cy = -1 + sh / 2;
                struct {
                    float mvp[16];
                    float uv[4];
                } vu = {{0, -sw, 0, cx, sh, 0, 0, cy, 0, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1}};
                float fu[8] = {0, 1, 0, 0, 0, 0, 0, 0};
                SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
                SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
                SDL_GPUTextureSamplerBinding b{strip, linear_clamp};
                SDL_BindGPUFragmentSamplers(pass, 0, &b, 1);
                SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
            }
            SDL_EndGPURenderPass(pass);
            SDL_GenerateMipmapsForGPUTexture(cmd, vrl::hud_tex);
            vrl::hud_has_strip = strip != nullptr;
        }
    }
    info.valid = true;
    info.serial = f.serial;
    info.world = f.world, info.sky = f.sky, info.hud = f.hud, info.cached = f.cached, info.overlay = f.overlay;
    info.backdrop = f.backdrop;
    info.have_camera = f.have_camera;
    std::memcpy(info.pau, f.pau, sizeof info.pau);
    if (vrl::eye_prev && vrl::eye_prev->have_camera) {
        // the camera between the two as well (the table's anchor and heading), unless it cut
        const float *a = vrl::eye_prev->pau, *b = f.pau;
        const double jt = std::sqrt(double((b[3] - a[3]) * (b[3] - a[3]) + (b[4] - a[4]) * (b[4] - a[4]) + (b[5] - a[5]) * (b[5] - a[5])));
        const double jp = std::sqrt(double((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2])));
        if (jt < vrl::MOTION_JUMP && jp < 4 * vrl::MOTION_JUMP)
            for (int k = 0; k < 9; k++) info.pau[k] = b[k] + (a[k] - b[k]) * vrl::eye_blend;
    }
    info.motion = vrl::eye_prev ? vrl::eye_blend : 0;
    vrl::motion_log(f, info);
    std::memcpy(info.clear, f.clear, sizeof info.clear);
    info.hud_tex = hud_on ? vrl::hud_tex : nullptr;
    info.hud_w = vrl::hud_w, info.hud_h = vrl::hud_h;
    info.hud_strip = vrl::hud_has_strip;
    std::memcpy(info.hud_left, vrl::hud_left, sizeof info.hud_left);
    std::memcpy(info.hud_right, vrl::hud_right, sizeof info.hud_right);
    return info;
}

void vr_live_hud(bool strip, bool atlas) {
    vrl::hud_on = atlas;
    // the course strip (course_hud_gpu.inc) is built while this is set; no centred pause menu,
    // the pause stays on the flat panels in the headset
    if (strip) enable_course_hud(true, false);
}

// one eye: the table (world and sky through E) when `world` is set, then the panels
void vr_live_eye(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, SDL_GPUTexture *depth, uint32_t w, uint32_t h,
                 const double *world, const double *sky, const float clear[4], const VrPanel *panels, int npanels,
                 const VrArea *area, bool overlay_only) {
    // the fade needs the eye's depth afterwards, and a picture of what's behind the level to fade
    // into: the sky fill and the dome. A course with no dome (1-2's stone halls) fades into the
    // fill alone, the game's own colour above its view, which is what the eye shows around it.
    const bool fade = area && area->fade_on && world && vrl::fade_pipe && vrl::eye_frame && !overlay_only &&
                      (vrl::dbg_mask < 0 || (vrl::dbg_mask & 1));
    SDL_GPUColorTargetInfo ct{};
    ct.texture = color, ct.clear_color = {clear[0], clear[1], clear[2], 1};
    ct.load_op = SDL_GPU_LOADOP_CLEAR, ct.store_op = SDL_GPU_STOREOP_STORE;
    ct.cycle = false;
    SDL_GPUDepthStencilTargetInfo dt{};
    dt.texture = depth, dt.clear_depth = 1, dt.clear_stencil = 0;
    dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
    dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    if (fade) {
        dt.store_op = SDL_GPU_STOREOP_STORE;
        // the sky to fade into: the fill and the sky draws alone, at a quarter of the eye's size
        // (it's soft anyway), with the same pipelines as the eye's
        const uint32_t sw = std::max(1u, w / 4), sh = std::max(1u, h / 4);
        if (vrl::sky_w != sw || vrl::sky_h != sh) {
            if (vrl::sky_tex) SDL_ReleaseGPUTexture(dev, vrl::sky_tex), SDL_ReleaseGPUTexture(dev, vrl::sky_depth);
            vrl::sky_tex = make_texture(sw, sh, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            vrl::sky_depth = make_texture(sw, sh, depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
            vrl::sky_w = sw, vrl::sky_h = sh;
        }
        SDL_GPUColorTargetInfo st{};
        st.texture = vrl::sky_tex, st.clear_color = ct.clear_color;
        st.load_op = SDL_GPU_LOADOP_CLEAR, st.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPUDepthStencilTargetInfo sd = dt;
        sd.texture = vrl::sky_depth, sd.store_op = sd.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        SDL_GPURenderPass *sp = SDL_BeginGPURenderPass(cmd, &st, 1, &sd);
        if (vrl::back_pipe && vrl::fill_ready) {
            SDL_GPUViewport svp{0, 0, float(sw), float(sh), 0, 1};
            SDL_SetGPUViewport(sp, &svp);
            SDL_BindGPUGraphicsPipeline(sp, vrl::back_pipe);
            struct {
                float mvp[16];
                float uv[4];
            } vu = {{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1}};
            float fu[8] = {1, 1, 0, 0, 0, 0, 0, 0};
            SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
            SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
            SDL_GPUTextureSamplerBinding b{vrl::fill_tex, linear_clamp};
            SDL_BindGPUFragmentSamplers(sp, 0, &b, 1);
            SDL_DrawGPUPrimitives(sp, 6, 1, 0, 0);
        }
        vrl::draw_list(sp, cmd, *vrl::eye_frame, 1 << vrl::SKY, world, sky, sw, sh);
        SDL_EndGPURenderPass(sp);
    }
    dt.cycle = true;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, &dt);
    if (world && vrl::back_pipe && vrl::fill_ready) {
        // the sky colour first, wherever the dome doesn't reach
        SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
        SDL_SetGPUViewport(pass, &vp);
        SDL_BindGPUGraphicsPipeline(pass, vrl::back_pipe);
        struct {
            float mvp[16];
            float uv[4];
        } vu = {{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1}};
        float fu[8] = {1, 1, 0, 0, 0, 0, 0, 0};
        SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
        SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
        SDL_GPUTextureSamplerBinding b{vrl::fill_tex, linear_clamp};
        SDL_BindGPUFragmentSamplers(pass, 0, &b, 1);
        SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
    }
    if (world && vrl::eye_frame) {
        // the shadow quads in frame order, right after their volumes
        int mask = overlay_only ? 1 << vrl::OVERLAY : (1 << vrl::WORLD) | (1 << vrl::SKY) | (1 << vrl::SHADE);
        if (vrl::dbg_mask >= 0) mask = vrl::dbg_mask;
        vrl::draw_list(pass, cmd, *vrl::eye_frame, mask, world, sky, w, h, area);
    }
    // the panels, those in the level's depth now and those over everything (front) at the end
    int nfront = 0;
    auto draw_panels = [&](SDL_GPURenderPass *rp, SDL_GPUGraphicsPipeline *pipe, bool front) {
        SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
        SDL_SetGPUViewport(rp, &vp);
        SDL_BindGPUGraphicsPipeline(rp, pipe);
        for (int i = 0; i < npanels; i++) {
            const VrPanel &p = panels[i];
            if ((!p.tex && !p.solid) || (p.front && vrl::front_pipe) != front) continue;
            struct {
                float mvp[16];
                float uv[4];
            } vu;
            std::memcpy(vu.mvp, p.mvp, sizeof vu.mvp);
            std::memcpy(vu.uv, p.uv, sizeof vu.uv);
            float fu[8] = {p.min_alpha, p.premultiplied ? 1.0f : 0.0f, p.solid ? 1.0f : 0.0f, p.fade,
                           p.color[0], p.color[1], p.color[2], p.color[3]};
            SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
            SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
            SDL_GPUTextureSamplerBinding b{p.tex ? p.tex : dummy_tex,
                                           p.mip && vrl::hud_sampler ? vrl::hud_sampler : linear_clamp};
            SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
            SDL_DrawGPUPrimitives(rp, 6, 1, 0, 0);
        }
    };
    for (int i = 0; i < npanels; i++) nfront += panels[i].front && vrl::front_pipe;
    if (vrl::panel_pipe && npanels > nfront) draw_panels(pass, vrl::panel_pipe, false);
    // the rims' depth for the fade, last, so nothing in the eye tests against it. Their clear parts
    // write depth too: over the sky that fades sky into sky, and inside the full draw it's skipped
    if (fade) vrl::draw_list(pass, cmd, *vrl::eye_frame, 1 << vrl::WORLD, world, sky, w, h, area, 2);
    SDL_EndGPURenderPass(pass);
    SDL_GPUColorTargetInfo ft{};
    ft.texture = color, ft.load_op = SDL_GPU_LOADOP_LOAD, ft.store_op = SDL_GPU_STOREOP_STORE;
    if (!fade) {
        if (nfront) {
            pass = SDL_BeginGPURenderPass(cmd, &ft, 1, nullptr);
            draw_panels(pass, vrl::front_pipe, true);
            SDL_EndGPURenderPass(pass);
        }
        return;
    }
    // the play area's fade: the sky picture blended over the level by how far out each pixel is,
    // from the depth, then the front panels (the floating HUD) over it in the same pass
    pass = SDL_BeginGPURenderPass(cmd, &ft, 1, nullptr);
    SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, vrl::fade_pipe);
    struct {
        float unproject[16];
        float centre[4];
        float radial[4];
        float vertical[4];
    } fu{};
    std::memcpy(fu.unproject, area->unproject, sizeof fu.unproject);
    fu.centre[0] = area->centre[0], fu.centre[1] = area->centre[1], fu.centre[2] = area->centre[2];
    const float iw = 1.0f / std::max(area->fade, 0.01f);
    fu.radial[0] = area->radius, fu.radial[1] = iw, fu.radial[2] = 1.0f / float(w), fu.radial[3] = 1.0f / float(h);
    fu.vertical[0] = area->below, fu.vertical[1] = area->above, fu.vertical[2] = iw, fu.vertical[3] = iw;
    SDL_PushGPUFragmentUniformData(cmd, 0, &fu, sizeof fu);
    SDL_GPUTextureSamplerBinding b[2] = {{depth, nearest_clamp}, {vrl::sky_tex, linear_clamp}};
    SDL_BindGPUFragmentSamplers(pass, 0, b, 2);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    if (nfront) draw_panels(pass, vrl::front_pipe, true);
    SDL_EndGPURenderPass(pass);
    vrl::stats.faded++;
}

void vr_live_end() { vrl::eye_frame.reset(), vrl::eye_prev.reset(); }

// SM3DL_VR_MOTION_FILE=<path> (measuring only): the blend is on only while the file exists
void vr_live_motion(bool on) {
    static const char *file = std::getenv("SM3DL_VR_MOTION_FILE");
    static int n = 0;
    static bool there = true;
    if (file && n++ % 45 == 0) {
        std::error_code ec;
        there = std::filesystem::exists(file, ec);
    }
    const bool want = on && (!file || there);
    if (want != vrl::motion_on.load(std::memory_order_relaxed)) LOG("vr: motion blend %s", want ? "on" : "off");
    vrl::motion_on = want;
}

void vr_live_theatre_on(bool on) { vrl::theatre_on = on; }

// The theatre: the newest frame as the game drew it (upright, every kind in frame order), from
// one eye of a camera pair centred on the game's. Its eyes sit apart in the game's view so that a
// point `zero` units in front of the game camera lands at the same place in both pictures, and
// each picture is shifted by `sep` (NDC) so that far away the pictures are 2 sep apart, which on
// the screen is the wearer's eye separation: the scene sits behind the screen out to infinity.
bool vr_live_theatre(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, SDL_GPUTexture *depth, uint32_t w, uint32_t h,
                     int eye, double sep, double zero, const float clear[4]) {
    if (!vrl::eye_frame) return false;
    const vrl::Frame &f = *vrl::eye_frame;
    vrl::Theatre th;
    // the game's view axes, from a world draw's P: which view axis moves the upright picture
    // sideways, and which way is in front of the camera
    const double *r = vrl::hud_rot_m[vrl::hud_rot];
    const vrl::LiveDraw *ref = nullptr;
    for (const vrl::LiveDraw &d : f.draws)
        if (d.kind == vrl::WORLD && std::fabs(d.proj[12]) + std::fabs(d.proj[13]) + std::fabs(d.proj[14]) + std::fabs(d.proj[15]) > 0) {
            ref = &d;
            break;
        }
    if (ref && eye && sep > 0 && zero > 0) {
        double rp[16];
        vrl::mat4_mul(r, ref->proj, rp);
        auto col = [&](int c, double out[4]) {
            for (int k = 0; k < 4; k++) out[k] = rp[k * 4 + c];
        };
        double ax[4], ay[4], az[4], o[4];
        col(0, ax), col(1, ay), col(2, az), col(3, o);
        const double fwd = az[3] > 0 ? 1 : -1; // w grows in front of the camera
        double u0[4];
        for (int k = 0; k < 4; k++) u0[k] = az[k] * fwd * zero + o[k];
        // the axis that moves the picture sideways the most, and by how much in NDC per unit
        const bool use_x = std::fabs(ax[0]) >= std::fabs(ay[0]);
        const double *a = use_x ? ax : ay;
        const double per_unit = u0[3] > 1e-6 ? a[0] / u0[3] : 0;
        if (std::fabs(per_unit) > 1e-9) {
            // the pair's half separation, so that at `zero` the offset undoes the shift
            const double half = sep / std::fabs(per_unit);
            const double dir = (per_unit > 0 ? 1 : -1) * (eye < 0 ? 1 : -1); // the left eye's points go right
            th.move[use_x ? 0 : 1] = dir * half;
            th.sx = eye < 0 ? -sep : sep;
        }
    }
    SDL_GPUColorTargetInfo ct{};
    ct.texture = color, ct.clear_color = {clear[0], clear[1], clear[2], 1};
    ct.load_op = SDL_GPU_LOADOP_CLEAR, ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPUDepthStencilTargetInfo dt{};
    dt.texture = depth, dt.clear_depth = 1, dt.clear_stencil = 0;
    dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
    dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    dt.cycle = true;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, &dt);
    int mask = (1 << vrl::WORLD) | (1 << vrl::SKY) | (1 << vrl::BACKDROP) | (1 << vrl::SHADE) | (1 << vrl::OVERLAY) |
               (1 << vrl::HUD);
    if (vrl::dbg_mask >= 0) mask = vrl::dbg_mask;
    vrl::draw_list(pass, cmd, f, mask, nullptr, nullptr, w, h, nullptr, 0, &th);
    SDL_EndGPURenderPass(pass);
    return true;
}

// a flat colour over a whole target, premultiplied (a = 1: black over everything)
void vr_live_tint(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *color, uint32_t w, uint32_t h, float a) {
    if (!vrl::tint_pipe || a <= 0) return;
    SDL_GPUColorTargetInfo ct{};
    ct.texture = color, ct.load_op = SDL_GPU_LOADOP_LOAD, ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
    SDL_GPUViewport vp{0, 0, float(w), float(h), 0, 1};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, vrl::tint_pipe);
    struct {
        float mvp[16];
        float uv[4];
    } vu = {{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1}};
    float fu[8] = {0, 1, 1, 0, 0, 0, 0, std::min(a, 1.0f)};
    SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
    SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
    SDL_GPUTextureSamplerBinding b{dummy_tex, linear_clamp};
    SDL_BindGPUFragmentSamplers(pass, 0, &b, 1);
    SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

// the sky fill: the average of the top screen's top row (what the game shows above its view),
// eased in at `weight` (1 snaps)
void vr_live_sky_fill(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *top, float weight) {
    if (!vrl::fill_pipe || !vrl::fill_tex || !top) return;
    SDL_GPUColorTargetInfo ct{};
    ct.texture = vrl::fill_tex;
    ct.load_op = vrl::fill_ready ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
    ct.clear_color = {0, 0, 0, 0};
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
    SDL_GPUViewport vp{0, 0, 1, 1, 0, 1};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, vrl::fill_pipe);
    struct {
        float mvp[16];
        float uv[4];
    } vu = {{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1}};
    // the row 3% down, across the middle 60% (clear of the corner counters)
    float fu[8] = {0, 0, 2, vrl::fill_ready ? weight : 1.0f, 0.2f, 0.8f, 0.03f, 0};
    SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
    SDL_PushGPUFragmentUniformData(cmd, 0, fu, sizeof fu);
    SDL_GPUTextureSamplerBinding b{top, linear_clamp};
    SDL_BindGPUFragmentSamplers(pass, 0, &b, 1);
    SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    vrl::fill_ready = true;
}

void vr_live_debug(int kind_mask, int draw, bool translucent) {
    vrl::dbg_mask = kind_mask, vrl::dbg_draw = draw, vrl::dbg_translucent = translucent;
}

// diagnostics: indices of the blended world draws without depth writes in the newest frame
std::vector<int> vr_live_translucent() {
    std::vector<int> out;
    std::shared_ptr<vrl::Frame> f;
    {
        std::lock_guard lk(vrl::frame_lock);
        f = vrl::latest;
    }
    if (f)
        for (size_t i = 0; i < f->draws.size(); i++)
            if (f->draws[i].kind == vrl::WORLD && f->draws[i].key.blend && !f->draws[i].key.depth_write)
                out.push_back(int(i));
    return out;
}

// diagnostics: one line per draw of the newest frame
void vr_live_describe() {
    std::shared_ptr<vrl::Frame> f;
    {
        std::lock_guard lk(vrl::frame_lock);
        f = vrl::latest;
    }
    if (!f) return;
    static const char *names[] = {"world", "sky", "hud", "other", "overlay", "backdrop", "shade"};
    for (size_t i = 0; i < f->draws.size(); i++) {
        const vrl::LiveDraw &d = f->draws[i];
        LOG("[vr-draw] %zu %s n=%u cached=%d src=%d depth=%d test=%d func=%d write=%d blend=%d mask=%x w=%.3g..%.3g "
            "ndc=%.2f %.2f %.3f at %.0f %.0f %.0f dist %.0f (%.0f..%.0f) stencil=%d sfunc=%d ops=%d/%d/%d rw=%x/%x ref=%d "
            "box=%.2f %.2f..%.2f %.2f",
            i, names[d.kind], d.count, int(d.vbuf != nullptr), int(d.src), int(d.key.has_depth), int(d.key.depth_test),
            int(d.key.depth_func), int(d.key.depth_write), int(d.key.blend), unsigned(d.key.color_mask), double(d.feat[0]),
            double(d.feat[1]), double(d.feat[2]), double(d.feat[3]), double(d.feat[4]), double(d.place[0]),
            double(d.place[1]), double(d.place[2]), double(d.place[3]), double(d.place[4]), double(d.place[5]),
            int(d.key.stencil), int(d.key.stencil_func), int(d.key.stencil_fail), int(d.key.stencil_zfail),
            int(d.key.stencil_zpass), unsigned(d.key.stencil_read), unsigned(d.key.stencil_write), int(d.stencil_ref),
            double(d.ndc[0]), double(d.ndc[1]), double(d.ndc[2]), double(d.ndc[3]));
    }
}

// the latest top and lower screen images, upright (menus and anything that isn't a course)
SDL_GPUTexture *vr_live_lcd(bool top, int *w, int *h) {
    uint32_t a = top ? vrl::lcd_top : vrl::lcd_bottom;
    return a ? lcd_frame(a, w, h) : nullptr;
}

std::string vr_live_stats() {
    char s[640];
    const auto &st = vrl::stats;
    const double frames = double(std::max<uint64_t>(1, st.frames)), news = double(std::max<uint64_t>(1, st.new_frames));
    std::snprintf(s, sizeof s,
                  "eye_draws=%llu culled=%llu faded=%llu rims=%llu waiting=%llu new_frames=%llu upload=%.1fMB pipelines=%llu (%.0f ms each) "
                  "motion=%s blended=%llu matched=%llu unmatched=%llu snapped=%llu late=%llu early=%llu match=%.2fms "
                  "age=%.1fms newest_age=%.1fms period=%.2fms margin=%.1fms ingest=%.2fms",
                  (unsigned long long)st.drawn, (unsigned long long)st.culled,
                  (unsigned long long)st.faded, (unsigned long long)st.rims,
                  (unsigned long long)st.waiting,
                  (unsigned long long)st.new_frames, st.upload_bytes / 1e6,
                  (unsigned long long)vrl::pl_built.load(), vrl::pl_built ? vrl::pl_build_ms / double(vrl::pl_built) : 0.0,
                  vrl::motion_on ? "on" : "off", (unsigned long long)st.blended, (unsigned long long)st.matched,
                  (unsigned long long)st.unmatched, (unsigned long long)st.snapped, (unsigned long long)st.late,
                  (unsigned long long)st.early, st.match_ms / news, st.age_ms / frames, st.newest_age_ms / frames,
                  vrl::motion_period / 1e6, st.margin_ms / double(std::max<uint64_t>(1, st.timed)), st.ingest_ms / news);
    vrl::stats = {};
    return s;
}

namespace vrl {
// SM3DL_VR_MOTION_LOG: the draw nearest the camera's target, Mario-sized
void motion_mean(const Frame &fr, const LiveDraw &d, double out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (size_t(d.first + d.count) * 3 > fr.wpos.size() || !d.count) return;
    for (uint32_t k = 0; k < d.count; k++)
        for (int c = 0; c < 3; c++) out[c] += fr.wpos[size_t(d.first + k) * 3 + size_t(c)];
    for (int c = 0; c < 3; c++) out[c] /= d.count;
}

int motion_pick(const Frame &fr) {
    int best = -1;
    double bd = 1e300;
    for (size_t i = 0; i < fr.draws.size(); i++) {
        const LiveDraw &d = fr.draws[i];
        if (d.kind != WORLD || d.vbuf || d.bound[3] < 0 || d.bound[3] > 150 || d.count < 300 || !d.key.color_mask) continue;
        const double dx = d.bound[0] - fr.pau[3], dy = d.bound[1] - fr.pau[4], dz = d.bound[2] - fr.pau[5];
        const double dd = dx * dx + dy * dy + dz * dz;
        if (dd < bd) bd = dd, best = int(i);
    }
    return best;
}

// every new frame as it comes in (the eyes may take several at once in standby), with the same
// draw in the frame before as the blend matched it (a, the same as b when unmatched)
void motion_log_frame(const Frame &f, const Frame *a) {
    if (!motion_csv) return;
    const int i = motion_pick(f);
    double b[3] = {}, p[3] = {};
    if (i >= 0) motion_mean(f, f.draws[size_t(i)], b);
    std::memcpy(p, b, sizeof p);
    if (i >= 0 && a && f.prev.size() == f.draws.size() && f.prev[size_t(i)] >= 0 && f.prev_pub == a->pub)
        motion_mean(*a, a->draws[size_t(f.prev[size_t(i)])], p);
    std::fprintf(motion_csv, "frame,%lld,%llu,%llu,%llu,%lld,%.0f,0,%016llx,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,0,0,%d\n",
                 (long long)now_ns(), (unsigned long long)f.pub, (unsigned long long)f.prev_pub, (unsigned long long)f.pub,
                 (long long)f.stamp, f.smooth, (unsigned long long)(i >= 0 ? f.draws[size_t(i)].ident : 0),
                 i >= 0 ? f.draws[size_t(i)].count : 0, b[0], b[1], b[2], b[0], b[1], b[2], p[0], p[1], p[2], double(f.pau[3]), double(f.pau[4]),
                 double(f.pau[5]), i >= 0 && f.prev.size() == f.draws.size() ? f.prev[size_t(i)] : -2);
}

// each eye frame: what it shows of that draw, and the shown time
void motion_log(const Frame &f, const VrLiveInfo &info) {
    if (!motion_csv) return;
    const int64_t now = now_ns();
    const Frame *newest = hist.empty() ? &f : hist.back().get();
    const int i = motion_pick(f);
    double b[3] = {}, a[3] = {}, shown[3] = {};
    uint64_t ident = 0;
    uint32_t count = 0;
    if (i >= 0) {
        const LiveDraw &d = f.draws[size_t(i)];
        ident = d.ident, count = d.count;
        motion_mean(f, d, b);
        std::memcpy(a, b, sizeof a);
        if (eye_prev && f.prev.size() == f.draws.size() && f.prev[size_t(i)] >= 0)
            motion_mean(*eye_prev, eye_prev->draws[size_t(f.prev[size_t(i)])], a);
        const double s = eye_prev ? eye_blend : 0;
        for (int c = 0; c < 3; c++) shown[c] = b[c] + (a[c] - b[c]) * s;
    }
    std::fprintf(motion_csv,
                 "eye,%lld,%llu,%llu,%llu,%lld,%.0f,%.4f,%016llx,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.0f,%.3f,%d\n",
                 (long long)now, (unsigned long long)f.pub, (unsigned long long)(eye_prev ? eye_prev->pub : 0),
                 (unsigned long long)newest->pub, (long long)f.stamp, f.smooth, double(info.motion), (unsigned long long)ident, count,
                 shown[0], shown[1], shown[2], b[0], b[1], b[2], a[0], a[1], a[2], double(info.pau[3]), double(info.pau[4]),
                 double(info.pau[5]), eye_at, motion_margin / 1e6, i >= 0 && f.prev.size() == f.draws.size() ? f.prev[size_t(i)] : -2);
    static int n = 0;
    if (++n % 90 == 0) std::fflush(motion_csv);
}
} // namespace vrl
