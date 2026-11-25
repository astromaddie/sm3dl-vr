// VR capture and replay (SM3DL_VR builds only; included into gpu.cpp's anonymous namespace).
//
// SM3DL_VR_CAPTURE=<dir> turns it on. Creating <dir>/trigger starts a capture at the next
// top-screen transfer. The capture keeps every draw, fill and LCD transfer from there until the
// next left top transfer plus the right-eye transfer after it (when the game draws one):
// the batched DrawRec, its pipeline key, the full vertex uniform file, the first vertex's
// shader inputs and output, every triangle before the CPU back-face cull ("raw") and the
// vertices as uploaded ("final"). It writes <dir>/capture.jsonl and <dir>/capture.bin, saves the
// game's own images (ref_<n>.png at each transfer), then waits for <dir>/jobs.txt and replays
// each job offscreen against copies of the targets, writing <job>.png. <dir>/replayed marks the end.
//
// Job format (one job per block):
//   job <name>
//   target <surface id>        the surface to save
//   until <event index>        replay events [0, until)
//   winding <0|1>              how PICA cull modes map to the GPU's front face (see vr_pipeline)
//   mat <id> <16 floats>       row-major 4x4 applied to raw clip positions in the vertex stage
//   draw <draw index> <f|r|x> <mat id>   f: as the game drew it, r: raw + matrix + GPU cull, x: skip
//   end

// the live headset replay (vr_live_gpu.inc, at the end of this file)
namespace vrc {
struct CDraw;
}
void vrl_note_key(const PipelineKey &k);
void vrl_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2);
void vrl_end_draw(bool pushed);
void vrl_before_draws(SDL_GPUCommandBuffer *cmd);
void vrl_cached(const DrawRec &r, const vrc::CDraw &c, Surface *color);
void vrl_release_buffer(SDL_GPUBuffer *b);
void vrl_release_texture(SDL_GPUTexture *t);
void vrl_fill(Surface *s, uint32_t value, uint32_t control);
void vrl_transfer(Surface *src, bool top, bool right_eye);

namespace vr {

struct Draw {
    DrawRec rec;
    PipelineKey key;
    uint32_t cull = 0, vs_entry = 0;
    bool refit = false;
    float refit_m[4] = {1, 0, 1, 0};
    float ky = 1;
    float f[96][4];
    bool has_in = false;
    float in0[16][4] = {}, out0[4] = {};
    std::vector<GpuVertex> raw, fin;
    int pass = 0, batch_index = -1;
    bool pending = false;
    SDL_GPUTexture *lut = nullptr; // the lighting and fog tables this draw's batch used
    bool cached = false; // a frozen actor's draw from the cache: raw only, moved to this camera
};

struct Event {
    int kind; // 0 draw, 1 fill, 2 transfer
    int draw = -1;
    Surface *surface = nullptr;
    SDL_FColor color{};
    float depth = 1;
    uint8_t stencil = 0;
    bool top = false, right_eye = false;
    int ref = -1; // transfers: index of the game's image
};

struct Camera {
    bool ok = false;
    uint32_t vtable = 0;
    float view[12] = {}, pos_at_up[9] = {};
    // the last capture camera (cap) and the real camera it replaced (src/vr_camera.cpp), if any.
    // The draws of a frame run after the real camera is back, so the analysis picks between
    // pos_at_up and cap by the draws' projection.
    bool wide = false;
    float real[9] = {}, cap[9] = {}, fov = 0, game_cot = 0;
};

std::filesystem::path dir;
bool enabled = false;
bool capturing = false;
int lefts = 0;
int pass = 0;
std::vector<Draw> draws;
std::vector<Event> events;
std::vector<Camera> cameras; // per pass
std::vector<Surface *> surface_ids;
std::unordered_map<Surface *, SDL_GPUTexture *> snapshots;
std::vector<SDL_GPUTexture *> refs;
std::vector<SDL_GPUTexture *> luts;
std::vector<Surface *> ref_surfaces;
Draw building;
bool building_valid = false;

void init() {
    static bool done = false;
    if (done) return;
    done = true;
    if (const char *e = std::getenv("SM3DL_VR_CAPTURE")) {
        dir = e;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        enabled = true;
        LOG("vr: capture armed by %s", (dir / "trigger").string().c_str());
    }
}

int surface_id(Surface *s) {
    if (!s) return -1;
    for (size_t i = 0; i < surface_ids.size(); i++)
        if (surface_ids[i] == s) return int(i);
    surface_ids.push_back(s);
    return int(surface_ids.size() - 1);
}

GpuVertex raw_vertex(const Vertex &x) {
    const float *a = x.a;
    GpuVertex g;
    for (int c = 0; c < 4; c++) g.pos[c] = a[POS + c], g.color[c] = a[COLOR + c], g.quat[c] = a[QUAT + c];
    g.tc01[0] = a[TEX0], g.tc01[1] = a[TEX0 + 1], g.tc01[2] = a[TEX1], g.tc01[3] = a[TEX1 + 1];
    g.tc2w[0] = a[TEX2], g.tc2w[1] = a[TEX2 + 1], g.tc2w[2] = a[TEX0_W], g.tc2w[3] = 0;
    g.view[0] = a[VIEW], g.view[1] = a[VIEW + 1], g.view[2] = a[VIEW + 2], g.view[3] = 0;
    return g;
}

Camera read_camera() {
    Camera c;
    auto rd = [](uint32_t p) { return p && !(p & 3u) && mem::is_committed(p) ? mem::read32(p) : 0u; };
    // the 60 fps patch keeps the active LookAt camera at 0x432e00 (its control block + 0xe00)
    uint32_t p = rd(0x00432e00);
    if (!p) return c;
    c.vtable = rd(p);
    for (int i = 0; i < 12; i++) c.view[i] = std::bit_cast<float>(rd(p + 4 + 4 * uint32_t(i)));
    for (int i = 0; i < 9; i++) c.pos_at_up[i] = std::bit_cast<float>(rd(p + 0x34 + 4 * uint32_t(i)));
    c.wide = sm3dl_vr::real_camera(c.real, c.cap);
    c.fov = sm3dl_vr::capture_fov();
    c.game_cot = sm3dl_vr::game_cot();
    c.ok = true;
    return c;
}

SDL_GPUTexture *copy_of(SDL_GPUCommandBuffer *cmd, Surface *s) {
    SDL_GPUTexture *t = s->depth ? make_texture(s->tw, s->th, depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)
                                 : make_texture(s->tw, s->th, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                                SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureLocation from{}, to{};
    from.texture = s->tex, to.texture = t;
    SDL_CopyGPUTextureToTexture(copy, &from, &to, s->tw, s->th, 1, false);
    SDL_EndGPUCopyPass(copy);
    return t;
}

std::vector<uint8_t> read_texture(SDL_GPUTexture *t, uint32_t w, uint32_t h) {
    SDL_GPUCommandBuffer *cmd = acquire_commands();
    SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 4, 0};
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion src{};
    src.texture = t, src.w = w, src.h = h, src.d = 1;
    SDL_GPUTextureTransferInfo dst{tb, 0, w, h};
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    SDL_WaitForGPUFences(dev, true, &fence, 1);
    SDL_ReleaseGPUFence(dev, fence);
    std::vector<uint8_t> out(size_t(w) * h * 4);
    const auto *p = static_cast<const uint8_t *>(SDL_MapGPUTransferBuffer(dev, tb, false));
    if (p) std::memcpy(out.data(), p, out.size());
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return out;
}

void save_png(SDL_GPUTexture *t, uint32_t w, uint32_t h, const std::filesystem::path &path) {
    std::vector<uint8_t> px = read_texture(t, w, h);
    SDL_Surface *s = SDL_CreateSurfaceFrom(int(w), int(h), SDL_PIXELFORMAT_ABGR8888, px.data(), int(w * 4));
    if (!s || !SDL_SavePNG(s, path.string().c_str())) LOG("vr: could not save %s: %s", path.string().c_str(), SDL_GetError());
    if (s) SDL_DestroySurface(s);
}

// Pipelines for replay: the game's state, the replay vertex shader for raw draws, and the PICA
// cull mode done by the GPU after the eye transform. `winding` picks which GPU front face
// matches PICA mode 1 (it depends on how the runtime's viewport flips rows).
SDL_GPUShader *vs_replay = nullptr;
std::map<std::string, SDL_GPUGraphicsPipeline *> replay_pipelines;

SDL_GPUGraphicsPipeline *replay_pipeline(const PipelineKey &k, uint32_t cull, int winding) {
    std::string key(reinterpret_cast<const char *>(&k), sizeof k);
    key += char(cull), key += char(winding);
    auto it = replay_pipelines.find(key);
    if (it != replay_pipelines.end()) return it->second;
    if (!vs_replay)
        vs_replay = make_shader(sm3dl_vr_replay, sizeof sm3dl_vr_replay, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    SDL_GPUVertexBufferDescription vb{};
    vb.slot = 0, vb.pitch = sizeof(GpuVertex), vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attrs[7];
    for (uint32_t i = 0; i < 6; i++) attrs[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16};
    attrs[6] = {6, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 0}; // the motion blend's input (unused here)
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
    // the draw's own fragment shader variant; SM3DL_VR_REPLAY_UBER=1 replays with the uber shader
    static const bool uber = std::getenv("SM3DL_VR_REPLAY_UBER") != nullptr;
    info.vertex_shader = vs_replay, info.fragment_shader = pica_fragment(k, uber);
    info.vertex_input_state.vertex_buffer_descriptions = &vb;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attrs;
    info.vertex_input_state.num_vertex_attributes = 7;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    if (cull == 1 || cull == 2) {
        // PICA mode 1 keeps clockwise triangles (in clip space, y up), mode 2 counter-clockwise
        bool keep_cw = (cull == 1) != (winding != 0);
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_BACK;
        info.rasterizer_state.front_face = keep_cw ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    } else {
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    }
    info.rasterizer_state.enable_depth_clip = false;
    auto &ds = info.depth_stencil_state;
    ds.enable_depth_test = k.has_depth;
    ds.compare_op = k.depth_test ? compare_op(k.depth_func) : SDL_GPU_COMPAREOP_ALWAYS;
    ds.enable_depth_write = k.has_depth && k.depth_write;
    ds.enable_stencil_test = k.has_depth && k.stencil;
    SDL_GPUStencilOpState so{stencil_op(k.stencil_fail), stencil_op(k.stencil_zpass), stencil_op(k.stencil_zfail),
                             compare_op(k.stencil_func)};
    ds.front_stencil_state = ds.back_stencil_state = so;
    ds.compare_mask = k.stencil_read, ds.write_mask = k.stencil_write;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = k.has_depth;
    info.target_info.depth_stencil_format = depth_format;
    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(dev, &info);
    if (!p) fatal("vr: replay pipeline: %s", SDL_GetError());
    replay_pipelines[key] = p;
    return p;
}

void write_capture() {
    std::FILE *bin = std::fopen((dir / "capture.bin").string().c_str(), "wb");
    std::FILE *js = std::fopen((dir / "capture.jsonl").string().c_str(), "w");
    if (!bin || !js) fatal("vr: cannot write the capture to %s", dir.string().c_str());
    uint64_t offset = 0;
    auto put = [&](const std::vector<GpuVertex> &v) {
        uint64_t at = offset;
        if (!v.empty()) std::fwrite(v.data(), sizeof(GpuVertex), v.size(), bin);
        offset += v.size() * sizeof(GpuVertex);
        return at;
    };
    for (size_t i = 0; i < surface_ids.size(); i++) {
        Surface *s = surface_ids[i];
        std::fprintf(js, "{\"type\":\"surface\",\"id\":%zu,\"addr\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"depth\":%d,"
                         "\"tw\":%u,\"th\":%u,\"scale\":%d,\"margin\":%d,\"snapshot\":%d}\n",
                     i, s->addr, s->width, s->height, s->format, int(s->depth), s->tw, s->th, s->scale, s->margin,
                     int(snapshots.count(s) != 0));
    }
    for (size_t i = 0; i < cameras.size(); i++) {
        const Camera &c = cameras[i];
        std::fprintf(js, "{\"type\":\"camera\",\"pass\":%zu,\"ok\":%d,\"vtable\":%u,\"view\":[", i, int(c.ok), c.vtable);
        for (int k = 0; k < 12; k++) std::fprintf(js, "%s%.9g", k ? "," : "", c.view[k]);
        std::fprintf(js, "],\"pos_at_up\":[");
        for (int k = 0; k < 9; k++) std::fprintf(js, "%s%.9g", k ? "," : "", c.pos_at_up[k]);
        std::fprintf(js, "],\"wide\":%d,\"fov\":%.9g,\"game_cot\":%.9g,\"real\":[", int(c.wide), c.fov, c.game_cot);
        for (int k = 0; k < 9; k++) std::fprintf(js, "%s%.9g", k ? "," : "", c.real[k]);
        std::fprintf(js, "],\"cap\":[");
        for (int k = 0; k < 9; k++) std::fprintf(js, "%s%.9g", k ? "," : "", c.cap[k]);
        std::fprintf(js, "]}\n");
    }
    for (size_t i = 0; i < events.size(); i++) {
        const Event &e = events[i];
        std::fprintf(js, "{\"type\":\"event\",\"i\":%zu,\"kind\":%d,\"draw\":%d,\"surface\":%d,\"top\":%d,\"right\":%d,\"ref\":%d}\n",
                     i, e.kind, e.draw, surface_id(e.surface), int(e.top), int(e.right_eye), e.ref);
    }
    for (size_t i = 0; i < draws.size(); i++) {
        const Draw &d = draws[i];
        const PipelineKey &k = d.key;
        uint64_t raw_at = put(d.raw), fin_at = put(d.fin);
        int tex_surface[3];
        for (int u = 0; u < 3; u++) {
            tex_surface[u] = -1;
            for (size_t s = 0; s < surface_ids.size(); s++)
                if (surface_ids[s]->tex == d.rec.tex[u]) tex_surface[u] = int(s);
        }
        std::fprintf(js,
                     "{\"type\":\"draw\",\"i\":%zu,\"pass\":%d,\"color\":%d,\"depth\":%d,\"cull\":%u,\"vs_entry\":%u,"
                     "\"blend\":%d,\"blend_cfg\":%u,\"color_mask\":%d,\"depth_test\":%d,\"depth_func\":%d,\"depth_write\":%d,"
                     "\"stencil\":%d,\"stencil_func\":%d,\"stencil_ops\":[%d,%d,%d],\"stencil_rw\":[%d,%d],\"stencil_ref\":%d,"
                     "\"wdepth\":%d,\"depth_map\":[%.9g,%.9g],\"refit\":%d,\"refit_m\":[%.9g,%.9g,%.9g,%.9g],\"ky\":%.9g,"
                     "\"viewport\":[%.6g,%.6g,%.6g,%.6g],\"scissor\":[%d,%d,%d,%d],\"tex\":[%llu,%llu,%llu],"
                     "\"tex_surface\":[%d,%d,%d],\"lighting\":%d,\"fog\":%d,"
                     "\"cached\":%d,\"raw_at\":%llu,\"raw_n\":%zu,\"fin_at\":%llu,\"fin_n\":%zu,\"has_in\":%d,\"out0\":[%.9g,%.9g,%.9g,%.9g],\"in0\":[",
                     i, d.pass, surface_id(d.rec.color), surface_id(d.rec.depth), d.cull, d.vs_entry, int(k.blend), k.blend_cfg,
                     int(k.color_mask), int(k.depth_test), int(k.depth_func), int(k.depth_write), int(k.stencil),
                     int(k.stencil_func), int(k.stencil_fail), int(k.stencil_zfail), int(k.stencil_zpass),
                     int(k.stencil_read), int(k.stencil_write), int(d.rec.stencil_ref), int(k.wdepth), d.rec.depth_map[0],
                     d.rec.depth_map[1], int(d.refit), d.refit_m[0], d.refit_m[1], d.refit_m[2], d.refit_m[3], d.ky,
                     d.rec.viewport.x, d.rec.viewport.y, d.rec.viewport.w, d.rec.viewport.h, d.rec.scissor.x, d.rec.scissor.y,
                     d.rec.scissor.w, d.rec.scissor.h, (unsigned long long)(uintptr_t)d.rec.tex[0],
                     (unsigned long long)(uintptr_t)d.rec.tex[1], (unsigned long long)(uintptr_t)d.rec.tex[2], tex_surface[0],
                     tex_surface[1], tex_surface[2], d.rec.fu.flags[0] & 1, (d.rec.fu.flags[0] >> 1) & 1, int(d.cached),
                     (unsigned long long)raw_at, d.raw.size(), (unsigned long long)fin_at, d.fin.size(), int(d.has_in),
                     d.out0[0], d.out0[1], d.out0[2], d.out0[3]);
        for (int r = 0; r < 16; r++)
            for (int c = 0; c < 4; c++) std::fprintf(js, "%s%.9g", r || c ? "," : "", d.in0[r][c]);
        std::fprintf(js, "],\"f\":[");
        for (int r = 0; r < 96; r++)
            for (int c = 0; c < 4; c++) std::fprintf(js, "%s%.9g", r || c ? "," : "", d.f[r][c]);
        std::fprintf(js, "]}\n");
    }
    std::fclose(bin);
    std::fclose(js);
}

struct Job {
    std::string name;
    int target = -1, until = 0, winding = 0;
    std::map<int, std::array<float, 16>> mats;
    std::map<int, std::pair<char, int>> modes;
};

std::vector<Job> read_jobs(const std::filesystem::path &path) {
    std::vector<Job> jobs;
    std::ifstream in(path);
    std::string line;
    Job j;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        std::string w;
        s >> w;
        if (w == "job") j = Job{}, s >> j.name;
        else if (w == "target") s >> j.target;
        else if (w == "until") s >> j.until;
        else if (w == "winding") s >> j.winding;
        else if (w == "mat") {
            int id;
            std::array<float, 16> m{};
            s >> id;
            for (float &x : m) s >> x;
            j.mats[id] = m;
        } else if (w == "draw") {
            int i, m;
            std::string mode;
            s >> i >> mode >> m;
            j.modes[i] = {mode.empty() ? 'f' : mode[0], m};
        } else if (w == "end") jobs.push_back(j);
    }
    return jobs;
}

void replay(const Job &job) {
    SDL_GPUCommandBuffer *cmd = acquire_commands();
    std::unordered_map<Surface *, SDL_GPUTexture *> targets;
    auto target = [&](Surface *s) -> SDL_GPUTexture * {
        if (!s) return nullptr;
        if (auto it = targets.find(s); it != targets.end()) return it->second;
        SDL_GPUTexture *t = s->depth ? make_texture(s->tw, s->th, depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)
                                     : make_texture(s->tw, s->th, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                                    SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        if (auto it = snapshots.find(s); it != snapshots.end()) {
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureLocation from{}, to{};
            from.texture = it->second, to.texture = t;
            SDL_CopyGPUTextureToTexture(copy, &from, &to, s->tw, s->th, 1, false);
            SDL_EndGPUCopyPass(copy);
        } else if (s->depth) {
            SDL_GPUDepthStencilTargetInfo dt{};
            dt.texture = t, dt.clear_depth = 1.0f, dt.clear_stencil = 0;
            dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
            dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_STORE;
            SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, nullptr, 0, &dt));
        } else {
            SDL_GPUColorTargetInfo ct{};
            ct.texture = t, ct.load_op = SDL_GPU_LOADOP_CLEAR, ct.store_op = SDL_GPU_STOREOP_STORE;
            SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr));
        }
        targets[s] = t;
        return t;
    };
    // vertices: each replayed draw's own range in one buffer
    std::vector<GpuVertex> verts;
    std::vector<uint32_t> first(draws.size(), 0), count(draws.size(), 0);
    int until = std::min<int>(job.until, int(events.size()));
    for (int e = 0; e < until; e++) {
        if (events[size_t(e)].kind != 0) continue;
        int i = events[size_t(e)].draw;
        auto m = job.modes.find(i);
        char mode = m == job.modes.end() ? 'f' : m->second.first;
        const auto &src = mode == 'r' ? draws[size_t(i)].raw : draws[size_t(i)].fin;
        if (mode == 'x') continue;
        first[size_t(i)] = uint32_t(verts.size()), count[size_t(i)] = uint32_t(src.size());
        verts.insert(verts.end(), src.begin(), src.end());
    }
    SDL_GPUBuffer *vbuf = nullptr;
    if (!verts.empty()) {
        uint32_t bytes = uint32_t(verts.size() * sizeof(GpuVertex));
        SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0};
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
        std::memcpy(SDL_MapGPUTransferBuffer(dev, tb, false), verts.data(), bytes);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        SDL_GPUBufferCreateInfo bi{SDL_GPU_BUFFERUSAGE_VERTEX, bytes, 0};
        vbuf = SDL_CreateGPUBuffer(dev, &bi);
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTransferBufferLocation from{tb, 0};
        SDL_GPUBufferRegion to{vbuf, 0, bytes};
        SDL_UploadToGPUBuffer(copy, &from, &to, false);
        SDL_EndGPUCopyPass(copy);
        SDL_ReleaseGPUTransferBuffer(dev, tb);
    }
    SDL_GPURenderPass *pass = nullptr;
    SDL_GPUTexture *bound_color = nullptr, *bound_depth = nullptr;
    auto end_pass = [&] {
        if (pass) SDL_EndGPURenderPass(pass);
        pass = nullptr, bound_color = bound_depth = nullptr;
    };
    for (int e = 0; e < until; e++) {
        const Event &ev = events[size_t(e)];
        if (ev.kind == 1) {
            end_pass();
            SDL_GPUTexture *t = target(ev.surface);
            if (ev.surface->depth) {
                SDL_GPUDepthStencilTargetInfo dt{};
                dt.texture = t, dt.clear_depth = ev.depth, dt.clear_stencil = ev.stencil;
                dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
                dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_STORE;
                SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, nullptr, 0, &dt));
            } else {
                SDL_GPUColorTargetInfo ct{};
                ct.texture = t, ct.clear_color = ev.color;
                ct.load_op = SDL_GPU_LOADOP_CLEAR, ct.store_op = SDL_GPU_STOREOP_STORE;
                SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr));
            }
            continue;
        }
        if (ev.kind != 0) continue;
        const Draw &d = draws[size_t(ev.draw)];
        auto m = job.modes.find(ev.draw);
        char mode = m == job.modes.end() ? 'f' : m->second.first;
        if (mode == 'x' || !count[size_t(ev.draw)] || !vbuf) continue;
        SDL_GPUTexture *color = target(d.rec.color), *depth = target(d.rec.depth);
        if (!pass || color != bound_color || depth != bound_depth) {
            end_pass();
            SDL_GPUColorTargetInfo ct{};
            ct.texture = color, ct.load_op = SDL_GPU_LOADOP_LOAD, ct.store_op = SDL_GPU_STOREOP_STORE;
            SDL_GPUDepthStencilTargetInfo dt{};
            dt.texture = depth;
            dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_STORE;
            pass = SDL_BeginGPURenderPass(cmd, &ct, 1, depth ? &dt : nullptr);
            bound_color = color, bound_depth = depth;
        }
        SDL_BindGPUGraphicsPipeline(pass, mode == 'r' ? replay_pipeline(d.key, d.cull, job.winding) : d.rec.pipeline);
        SDL_SetGPUViewport(pass, &d.rec.viewport);
        SDL_SetGPUScissor(pass, &d.rec.scissor);
        SDL_SetGPUStencilReference(pass, d.rec.stencil_ref);
        SDL_SetGPUBlendConstants(pass, d.rec.blend_const);
        SDL_GPUBufferBinding vb{vbuf, 0};
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_GPUTextureSamplerBinding tex[4] = {{d.rec.tex[0], d.rec.samp[0]}, {d.rec.tex[1], d.rec.samp[1]},
                                               {d.rec.tex[2], d.rec.samp[2]}, {d.lut ? d.lut : lut_tex, nearest_clamp}};
        for (int u = 0; u < 3; u++)
            for (auto &[s, t] : targets)
                if (!s->depth && s->tex == tex[u].texture && t != color) tex[u].texture = t;
        SDL_BindGPUFragmentSamplers(pass, 0, tex, 4);
        if (mode == 'r') {
            struct {
                float depth[4];
                float eye[16];
                float opts[4];
                float box[16]; // no table edges here: zero rows cut nothing
                float floor_plane[4];
                float ceiling_plane[4];
            } u{};
            std::memcpy(u.depth, d.rec.depth_map, sizeof u.depth);
            auto mt = job.mats.find(m->second.second);
            static constexpr float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(u.eye, mt == job.mats.end() ? I : mt->second.data(), sizeof u.eye);
            SDL_PushGPUVertexUniformData(cmd, 0, &u, sizeof u);
        } else {
            SDL_PushGPUVertexUniformData(cmd, 0, d.rec.depth_map, sizeof d.rec.depth_map);
        }
        SDL_PushGPUFragmentUniformData(cmd, 0, &d.rec.fu, sizeof d.rec.fu);
        SDL_DrawGPUPrimitives(pass, count[size_t(ev.draw)], 1, first[size_t(ev.draw)], 0);
    }
    end_pass();
    SDL_SubmitGPUCommandBuffer(cmd);
    if (job.target >= 0 && size_t(job.target) < surface_ids.size()) {
        Surface *s = surface_ids[size_t(job.target)];
        if (auto it = targets.find(s); it != targets.end()) save_png(it->second, s->tw, s->th, dir / (job.name + ".png"));
        else LOG("vr: job %s never drew its target", job.name.c_str());
    }
    if (vbuf) SDL_ReleaseGPUBuffer(dev, vbuf);
    for (auto &[s, t] : targets) SDL_ReleaseGPUTexture(dev, t);
}

void finish() {
    capturing = false;
    write_capture();
    LOG("vr: captured %zu draws, %zu events, %zu passes in %s", draws.size(), events.size(), cameras.size(),
        dir.string().c_str());
    std::ofstream((dir / "captured")).put('\n');
    // wait for the jobs (written by the analysis script), then replay them
    auto jobs_path = dir / "jobs.txt";
    for (int i = 0; i < 1200 && !std::filesystem::exists(jobs_path); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (std::filesystem::exists(jobs_path)) {
        auto jobs = read_jobs(jobs_path);
        for (const Job &j : jobs) replay(j);
        LOG("vr: replayed %zu jobs", jobs.size());
    } else {
        LOG("vr: no jobs arrived");
    }
    std::ofstream((dir / "replayed")).put('\n');
    for (auto &[s, t] : snapshots) SDL_ReleaseGPUTexture(dev, t);
    for (SDL_GPUTexture *t : refs) SDL_ReleaseGPUTexture(dev, t);
    for (SDL_GPUTexture *t : luts) SDL_ReleaseGPUTexture(dev, t);
    luts.clear();
    snapshots.clear(), refs.clear(), ref_surfaces.clear(), draws.clear(), events.clear(), cameras.clear();
    surface_ids.clear();
}

} // namespace vr

bool vr_capture_active() { return vr::capturing; }

// begin_draw, once the pipeline is known: the start of a captured draw
void vr_note_key(const PipelineKey &k) {
    vrl_note_key(k);
    vr::building_valid = false;
    if (!vr::capturing) return;
    vr::Draw &d = vr::building;
    d = vr::Draw{};
    d.key = k;
    d.cull = cur_cull;
    d.refit = cur_refit;
    d.refit_m[0] = refit_ax, d.refit_m[1] = refit_bx, d.refit_m[2] = refit_ay, d.refit_m[3] = refit_by;
    d.ky = cur_ky;
    d.vs_entry = regs[VS_ENTRY] & 0xFFFF;
    for (int r = 0; r < 96; r++)
        for (int c = 0; c < 4; c++) d.f[r][c] = vs.f[r][c];
    d.pass = vr::pass;
    if (size_t(vr::pass) >= vr::cameras.size()) vr::cameras.resize(size_t(vr::pass) + 1);
    // the camera as of the pass's last draw: a pass starts before the patch's render stage writes
    // the blended camera (and before the capture camera goes in), so its first draw sees the old one
    vr::cameras[size_t(vr::pass)] = vr::read_camera();
    vr::building_valid = true;
}

// pica.cpp's draw: the first vertex's shader input registers and its shaded output
void vr_note_input_impl(const float *in16x4, const float *out) {
    if (!vr::building_valid) return;
    std::memcpy(vr::building.in0, in16x4, sizeof vr::building.in0);
    for (int c = 0; c < 4; c++) vr::building.out0[c] = out[POS + c];
    vr::building.has_in = true;
}

void vr_raw_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2) {
    vrl_triangle(v0, v1, v2);
    if (!vr::building_valid) return;
    vr::building.raw.push_back(vr::raw_vertex(v0));
    vr::building.raw.push_back(vr::raw_vertex(v1));
    vr::building.raw.push_back(vr::raw_vertex(v2));
}

void vr_end_draw(bool pushed) {
    vrl_end_draw(pushed);
    if (!vr::building_valid) return;
    vr::building_valid = false;
    vr::Draw &d = vr::building;
    d.rec = cur;
    d.batch_index = pushed ? int(batch.size()) - 1 : -1;
    d.pending = pushed;
    vr::surface_id(cur.color), vr::surface_id(cur.depth);
    vr::draws.push_back(std::move(d));
    vr::Event e{0};
    e.draw = int(vr::draws.size()) - 1;
    vr::events.push_back(e);
}

// flush, after uploads and before the batch's draws: the vertices as drawn, and copies of
// targets the capture touches for the first time
void vr_before_draws(SDL_GPUCommandBuffer *cmd) {
    vrl_before_draws(cmd);
    if (!vr::capturing && vr::draws.empty()) return;
    // a batch can hold several versions of the tables (one texture each, DrawRec::lut)
    std::vector<std::pair<SDL_GPUTexture *, SDL_GPUTexture *>> copies; // the batch's -> the capture's
    for (auto &d : vr::draws) {
        if (!d.pending) continue;
        const bool in_batch = d.batch_index >= 0 && size_t(d.batch_index) < batch.size();
        SDL_GPUTexture *source = in_batch && batch[size_t(d.batch_index)].lut ? batch[size_t(d.batch_index)].lut : lut_tex;
        SDL_GPUTexture *lut = nullptr;
        for (const auto &[from, to] : copies)
            if (from == source) lut = to;
        if (!lut) {
            lut = make_texture(256, 25, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureLocation from{}, to{};
            from.texture = source, to.texture = lut;
            SDL_CopyGPUTextureToTexture(copy, &from, &to, 256, 25, 1, false);
            SDL_EndGPUCopyPass(copy);
            vr::luts.push_back(lut);
            copies.push_back({source, lut});
        }
        d.lut = lut;
        d.pending = false;
        if (!in_batch) continue;
        const DrawRec &b = batch[size_t(d.batch_index)];
        d.fin.assign(vertices.begin() + b.first, vertices.begin() + b.first + b.count);
        for (Surface *s : {b.color, b.depth}) {
            if (!s || vr::snapshots.count(s)) continue;
            bool filled = false;
            for (const auto &e : vr::events)
                if (e.kind == 1 && e.surface == s) filled = true;
            if (!filled) vr::snapshots[s] = vr::copy_of(cmd, s);
        }
    }
}

void vr_fill(Surface *s, uint32_t value, uint32_t control) {
    vrl_fill(s, value, control);
    if (!vr::capturing) return;
    vr::Event e{1};
    e.surface = s;
    vr::surface_id(s);
    if (s->depth) {
        float max = s->format == 0 ? 65535.0f : 16777215.0f;
        e.depth = float(value & (s->format == 0 ? 0xFFFF : 0xFFFFFF)) / max;
        e.stencil = s->format == 3 ? uint8_t(value >> 24) : 0;
    } else {
        uint8_t bytes[4];
        std::memcpy(bytes, &value, 4);
        uint32_t width = (control >> 8) & 3;
        Rgba c = width == 2 && s->format == FB_RGBA8 ? fb_decode(FB_RGBA8, bytes) : fb_decode(s->format, bytes);
        e.color = {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    }
    vr::events.push_back(e);
}

// display_transfer, after its flush: the game's own image, and the capture's start and end
void vr_transfer(Surface *src, bool top, bool right_eye) {
    vrl_transfer(src, top, right_eye);
    vr::init();
    if (!vr::enabled || !src) return;
    if (!vr::capturing) {
        if (!top || !std::filesystem::exists(vr::dir / "trigger")) return;
        std::error_code ec;
        std::filesystem::remove(vr::dir / "trigger", ec);
        for (const char *f : {"captured", "replayed", "jobs.txt"}) std::filesystem::remove(vr::dir / f, ec);
        vr::capturing = true, vr::lefts = 0, vr::pass = 0;
        LOG("vr: capture started");
        return;
    }
    vr::Event e{2};
    e.surface = src, e.top = top, e.right_eye = right_eye;
    vr::surface_id(src);
    SDL_GPUCommandBuffer *cmd = acquire_commands();
    vr::refs.push_back(vr::copy_of(cmd, src));
    submit_commands(cmd);
    vr::ref_surfaces.push_back(src);
    e.ref = int(vr::refs.size()) - 1;
    vr::save_png(vr::refs.back(), src->tw, src->th, vr::dir / ("ref_" + std::to_string(e.ref) + ".png"));
    vr::events.push_back(e);
    vr::pass++;
    if (top) vr::lefts++;
    // done after the right eye that follows the first left transfer, or at a second left transfer
    if ((right_eye && vr::lefts >= 1) || vr::lefts >= 2) vr::finish();
}

// The frozen-actor cache (src/vr_camera.cpp has the game side).
//
// The game tells it, per draw walk, the camera view and the command buffer span each actor's
// models were written to (vr_cache_span), and for an actor that is cached, the point in the buffer
// where its models would have gone (vr_cache_insert). A draw belongs to the span holding the
// command that started it; one started from a model's own cached command list belongs to the span
// holding the jump into it. An actor flagged for capture gets every draw of one run of its span
// kept: the state as drawn, the triangles before the CPU cull, the lighting and fog tables, its
// projection (c86..c89) and the walk's view. Its raw triangles go to a GPU buffer of their own once.
// From then on the walk skips it, and at the first draw of a run at or past its insertion point
// its draws go into the batch through the replay vertex stage with
//   E = refit * P_now * V_now * V_cap^-1 * P_cap^-1
// so they land where the game would have drawn them from the current camera, culled on the GPU.
namespace vrc {

struct Span {
    uint32_t lo, hi, actor;
    bool capture, compare; // keep its draws; or check them against its cache (it just woke)
    bool verify = false;   // still frozen and drawn live (SM3DL_VR_FROZEN=check): check against the cache
};
struct Insert {
    uint32_t at, actor;
};
struct Walk {
    uint64_t gen = 0;
    float view[12] = {};
    float pau[9] = {}; // the camera's position, target and up (the table's anchor)
    bool pau_ok = false;
    std::vector<Span> spans;
    std::vector<Insert> ins;
    uint32_t lo = ~0u, hi = 0;
    uint64_t cursor_run = 0;
    size_t cursor = 0;
    uint32_t run_max = 0; // the furthest command of it a draw came from in the current run
    Surface *last_color = nullptr, *last_depth = nullptr; // the targets of its last draw in this run
};
struct CDraw {
    DrawRec rec;
    PipelineKey key;
    uint32_t cull = 0;
    float p[16] = {}, refit[16] = {};
    float f[96][4];
    std::vector<GpuVertex> raw;
    SDL_GPUBuffer *vbuf = nullptr;
    SDL_GPUTexture *lut = nullptr;
    bool lut_pending = true;
    // worked out once, at its first insert: the replay pipeline, and (P_cap V_cap)^-1
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    float unproject[16];
};
// how far live draws are from the cached ones: world position, texture coordinates, colour
// A vertex has moved when it is further off than 1 unit plus 0.1% of its distance from the camera
// (unprojecting far vertices through two cameras costs that much float precision: static actors
// come out at up to about 0.03%); texture coordinates past 0.001, colour past 2/255. A draw has
// moved as a whole when its centre is off by more than 20 units or a quarter of its radius, and
// an actor when the centre of all its draws is (a rail it rides, a bird; one draw of a coin can
// orbit it). Anything else is animation in place (a coin turning, a flag waving, grass swaying,
// a texture scrolling).
struct Check {
    uint32_t draws = 0, mismatched = 0, vertices = 0, moved = 0, went = 0;
    double pos = 0, pos_sum = 0, uv = 0, color = 0, centre = 0;
    void add(const Check &o) {
        draws += o.draws, mismatched += o.mismatched, vertices += o.vertices, moved += o.moved, went += o.went;
        pos_sum += o.pos_sum;
        pos = std::max(pos, o.pos), uv = std::max(uv, o.uv), color = std::max(color, o.color);
        centre = std::max(centre, o.centre);
    }
    bool animates() const { return moved || uv > 1e-3 || color > 2.0 / 255; }
    bool went_somewhere() const { return mismatched || went; }
};
struct Entry {
    int state = 1; // 1 capturing, 2 ready, 3 can't be cached, 4 changes while frozen (3 and 4 stay live)
    uint64_t run = 0;
    float view[12] = {};
    std::vector<CDraw> draws;
    uint64_t verify_run = 0, alive_run = 0;
    size_t verify_next = 0;
    Check check;
    // the centre of all its draws, live and cached, and the cached extent, in the current check
    double live_sum[3] = {}, cap_sum[3] = {}, lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
    uint64_t points = 0;
    bool mismatched = false;
};

std::recursive_mutex lock;
std::deque<Walk> walks;
uint64_t run = 0;
std::unordered_map<uint32_t, Entry> entries;
// actors that just woke: their cache, to check the first live draws against it
struct Woke {
    Entry e;
    size_t next = 0;
    uint64_t run = 0;
    Check check;
};
std::unordered_map<uint32_t, Woke> woken;
bool building_compare = false, building_verify = false;
bool drop_changed = true; // false under SM3DL_VR_FROZEN=check, which only measures
Check verified; // all checks of frozen actors still drawn live, since the last log
std::vector<Entry> graveyard; // dropped entries whose GPU objects go at the next safe point
CDraw building;
uint32_t building_actor = 0;
bool building_valid = false;
// the span of the last jump into a list outside the walks (a model's own cached commands), by value
uint64_t jump_gen = 0, gen = 0;
Span jump_span{};
bool jump_has_span = false;
float p_now[16] = {};
bool have_p_now = false;
struct Stats {
    uint64_t frozen_draws = 0, other_span_draws = 0, loose_draws = 0, captured = 0, inserted_actors = 0,
             inserted_draws = 0, missed = 0, size_skips = 0, dead_textures = 0, no_p = 0, at_end = 0,
             changed_draws = 0, went_live = 0, animated_draws = 0, went_actors = 0, emit_ns = 0;
} stats;

void mat_mul(const float *a, const float *b, float *out) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    std::memcpy(out, r, sizeof r);
}
bool mat_inv(const float *m, float *out) {
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : double(j - 4 == i);
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++)
            if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
        if (std::fabs(a[piv][c]) < 1e-12) return false;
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
        for (int j = 0; j < 4; j++) out[i * 4 + j] = float(a[i][j + 4]);
    return true;
}
void view4(const float *v12, float *out) {
    std::memcpy(out, v12, 12 * sizeof(float));
    out[12] = out[13] = out[14] = 0, out[15] = 1;
}
// rows 86..89 of the uniform file as a projection (1-1's P), if they are one: its last row takes
// eye-space z to w (0 0 -1 0)
template <class F> bool projection_at(const F &f, float out[16]) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r * 4 + c] = f[86 + r][c];
    return std::fabs(out[12]) < 1e-4f && std::fabs(out[13]) < 1e-4f && std::fabs(out[14] + 1) < 1e-3f &&
           std::fabs(out[15]) < 1e-4f && std::fabs(out[0]) + std::fabs(out[1]) > 1e-3f;
}

Walk *walk_of(uint64_t g) {
    for (auto &w : walks)
        if (w.gen == g) return &w;
    return nullptr;
}

// the walk a command word is in and its span there (null between spans), newest walk first
bool find(uint32_t w, Walk *&walk, const Span *&span) {
    for (auto it = walks.rbegin(); it != walks.rend(); ++it) {
        if (w < it->lo || w >= it->hi + 0x1000) continue;
        auto &sp = it->spans;
        auto s = std::upper_bound(sp.begin(), sp.end(), w, [](uint32_t x, const Span &a) { return x < a.lo; });
        walk = &*it;
        span = nullptr;
        if (s != sp.begin() && w < (s - 1)->hi) span = &*(s - 1);
        return true;
    }
    return false;
}

void release(Entry &e) {
    for (CDraw &d : e.draws) {
        if (d.vbuf) vrl_release_buffer(d.vbuf);
        if (d.lut) vrl_release_texture(d.lut);
    }
    e.draws.clear();
}

} // namespace vrc

void vr_cache_emit(vrc::Entry &e, const vrc::Walk &walk, Surface *color, Surface *depth);

// run_command_list, before and after a run
void vr_cache_run(bool start) {
    std::lock_guard lk(vrc::lock);
    if (start) {
        vrc::run++;
        vrc::jump_gen = 0, vrc::jump_has_span = false;
        for (auto &e : vrc::graveyard) vrc::release(e);
        vrc::graveyard.clear();
        for (auto &[a, w] : vrc::woken)
            for (auto &d : w.e.draws) {
                if (d.vbuf) vrl_release_buffer(d.vbuf), d.vbuf = nullptr;
                if (d.lut) vrl_release_texture(d.lut), d.lut = nullptr;
            }
        return;
    }
    vrc::building_valid = false;
    // inserts after the walk's last live draw: they go in after it, into the same targets
    for (auto &w : vrc::walks) {
        if (w.cursor_run != vrc::run || !w.last_color) continue;
        while (w.cursor < w.ins.size()) {
            auto it = vrc::entries.find(w.ins[w.cursor++].actor);
            if (it != vrc::entries.end() && it->second.state == 2) vr_cache_emit(it->second, w, w.last_color, w.last_depth);
        }
        vrc::stats.at_end++;
    }
    for (auto &[actor, e] : vrc::entries) {
        if (e.state == 1 && e.run == vrc::run) e.state = 2;
        if (e.verify_run != vrc::run || !e.points) continue;
        // a check: did the actor as a whole go somewhere while frozen (a rail it rides, a bird)?
        // Then the game draws it from now on, or it would jump when it wakes. Animation in place
        // stays frozen in the cache.
        double shift = 0, extent = 0;
        for (int j = 0; j < 3; j++) {
            double d = (e.live_sum[j] - e.cap_sum[j]) / double(e.points);
            shift += d * d, extent += (e.hi[j] - e.lo[j]) * (e.hi[j] - e.lo[j]);
        }
        shift = std::sqrt(shift), extent = 0.5 * std::sqrt(extent);
        e.check.centre = std::max(e.check.centre, shift);
        bool went = e.mismatched || shift > std::max(20.0, 0.25 * extent);
        if (went) vrc::stats.went_actors++;
        if (went && vrc::drop_changed && e.state == 2) e.state = 4, vrc::stats.went_live++;
        for (int j = 0; j < 3; j++) e.live_sum[j] = e.cap_sum[j] = 0, e.lo[j] = 1e30, e.hi[j] = -1e30;
        e.points = 0, e.mismatched = false;
    }
    for (auto it = vrc::woken.begin(); it != vrc::woken.end();) {
        auto &w = it->second;
        if (w.run != vrc::run) {
            ++it;
            continue;
        }
        const vrc::Check &c = w.check;
        LOG("vr: woke %08x: %u of %zu cached draws checked against its first live ones, %u with other triangle counts, "
            "%u vertices, world distance max %.3f mean %.4f, centres off by up to %.2f, texture coordinates max %.4f, "
            "colour max %.4f",
            it->first, c.draws, w.e.draws.size(), c.mismatched, c.vertices, c.pos, c.vertices ? c.pos_sum / c.vertices : 0.0,
            c.centre, c.uv, c.color);
        it = vrc::woken.erase(it);
    }
    // a span this run went past without a draw: an actor with nothing to draw is cached as nothing
    for (auto &w : vrc::walks) {
        if (w.cursor_run == vrc::run) vrc::stats.missed += w.ins.size() - w.cursor;
        if (!w.run_max) continue;
        for (const auto &s : w.spans) {
            if (!s.capture || s.hi > w.run_max) continue;
            auto [it, fresh] = vrc::entries.try_emplace(s.actor);
            if (it->second.state == 1 && it->second.run == 0) it->second.state = 2;
        }
        w.run_max = 0;
    }
}

// a command buffer jump from command word `w`: draws in the list it starts belong to w's span
void vr_cache_jump(uint32_t w) {
    std::lock_guard lk(vrc::lock);
    vrc::Walk *walk;
    const vrc::Span *span;
    if (vrc::find(w, walk, span)) {
        vrc::jump_gen = walk->gen, vrc::jump_has_span = span != nullptr;
        if (span) vrc::jump_span = *span;
    }
}

// begin_draw, once the pipeline is known: whose draw this is, and the start of a cached draw
void vr_cache_note_key(const PipelineKey &k) {
    std::lock_guard lk(vrc::lock);
    vrc::building_valid = false;
    float p[16];
    if (vrc::projection_at(vs.f, p)) std::memcpy(vrc::p_now, p, sizeof p), vrc::have_p_now = true;
    if (vrc::walks.empty()) return;
    vrc::Walk *walk = nullptr;
    const vrc::Span *span = nullptr;
    bool direct = vrc::find(vr_cmd_word, walk, span);
    if (!direct) walk = vrc::walk_of(vrc::jump_gen), span = vrc::jump_has_span ? &vrc::jump_span : nullptr;
    if (!walk) return;
    if (direct) walk->run_max = std::max(walk->run_max, vr_cmd_word);
    if (!span) {
        vrc::stats.loose_draws++;
        return;
    }
    if (!span->actor) {
        vrc::stats.other_span_draws++;
        return;
    }
    vrc::stats.frozen_draws++;
    if (span->compare || span->verify) {
        if (span->compare) {
            auto w = vrc::woken.find(span->actor);
            if (w == vrc::woken.end() || (w->second.run && w->second.run != vrc::run)) return;
            w->second.run = vrc::run;
        } else {
            auto e = vrc::entries.find(span->actor);
            if (e == vrc::entries.end() || (e->second.state != 2 && e->second.state != 4)) return;
            if (e->second.verify_run != vrc::run) {
                e->second.verify_run = vrc::run, e->second.verify_next = 0;
            }
        }
        vrc::CDraw &d = vrc::building;
        d = vrc::CDraw{};
        if (!vrc::projection_at(vs.f, d.p)) return;
        std::memcpy(d.f[0], walk->view, sizeof walk->view); // the live view, for the check
        vrc::building_actor = span->actor;
        vrc::building_compare = span->compare, vrc::building_verify = span->verify;
        vrc::building_valid = true;
        return;
    }
    if (!span->capture) return;
    auto [it, fresh] = vrc::entries.try_emplace(span->actor);
    vrc::Entry &e = it->second;
    if (e.state != 1 || (e.run && e.run != vrc::run)) return;
    if (!e.run) e.run = vrc::run, std::memcpy(e.view, walk->view, sizeof e.view);
    vrc::CDraw &d = vrc::building;
    d = vrc::CDraw{};
    d.key = k;
    d.cull = cur_cull;
    if (!vrc::projection_at(vs.f, d.p)) {
        vrc::stats.no_p++;
        e.state = 3; // not a perspective draw with 1-1's layout: leave the actor live
        return;
    }
    for (int r = 0; r < 96; r++)
        for (int c = 0; c < 4; c++) d.f[r][c] = vs.f[r][c];
    vrc::building_actor = span->actor;
    vrc::building_compare = vrc::building_verify = false;
    vrc::building_valid = true;
}

namespace vrc {
// a raw vertex's world position, through (P V)^-1
void to_world(const float *pv_inv, const GpuVertex &g, double out[3]) {
    double q[4];
    for (int i = 0; i < 4; i++)
        q[i] = double(pv_inv[i * 4]) * g.pos[0] + double(pv_inv[i * 4 + 1]) * g.pos[1] + double(pv_inv[i * 4 + 2]) * g.pos[2] +
               double(pv_inv[i * 4 + 3]) * g.pos[3];
    for (int i = 0; i < 3; i++) out[i] = q[3] != 0 ? q[i] / q[3] : 0;
}
bool pv_inverse(const float *p, const float *view12, float *out) {
    float v[16], pv[16];
    view4(view12, v);
    mat_mul(p, v, pv);
    return mat_inv(pv, out);
}
// a live draw `d` (its view in d.f[0..2]) against cached draw `c` of entry `e`
void check_draw(Entry &e, const CDraw &c, const CDraw &d, Check &k) {
    k.draws++;
    if (c.raw.size() != d.raw.size()) {
        k.mismatched++, e.mismatched = true;
        return;
    }
    float live_inv[16], cap_inv[16];
    if (!pv_inverse(d.p, d.f[0], live_inv) || !pv_inverse(c.p, e.view, cap_inv)) return;
    double ca[3] = {}, cb[3] = {}, radius = 0;
    std::vector<double> wb;
    wb.reserve(c.raw.size() * 3);
    for (size_t i = 0; i < d.raw.size(); i++) {
        double a[3], b[3];
        to_world(live_inv, d.raw[i], a);
        to_world(cap_inv, c.raw[i], b);
        for (int j = 0; j < 3; j++) {
            ca[j] += a[j], cb[j] += b[j], wb.push_back(b[j]);
            e.live_sum[j] += a[j], e.cap_sum[j] += b[j], e.lo[j] = std::min(e.lo[j], b[j]), e.hi[j] = std::max(e.hi[j], b[j]);
        }
        e.points++;
        double dist = std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
        k.pos = std::max(k.pos, dist), k.pos_sum += dist, k.vertices++;
        if (dist > 1.0 + 0.001 * std::fabs(d.raw[i].pos[3])) k.moved++;
        for (int j = 0; j < 4; j++) {
            k.uv = std::max(k.uv, double(std::fabs(d.raw[i].tc01[j] - c.raw[i].tc01[j])));
            k.color = std::max(k.color, double(std::fabs(d.raw[i].color[j] - c.raw[i].color[j])));
        }
    }
    if (d.raw.empty()) return;
    double n = double(d.raw.size()), shift = 0;
    for (int j = 0; j < 3; j++) ca[j] /= n, cb[j] /= n, shift += (ca[j] - cb[j]) * (ca[j] - cb[j]);
    shift = std::sqrt(shift);
    for (size_t i = 0; i < wb.size(); i += 3) {
        double r = 0;
        for (int j = 0; j < 3; j++) r += (wb[i + j] - cb[j]) * (wb[i + j] - cb[j]);
        radius = std::max(radius, std::sqrt(r));
    }
    k.centre = std::max(k.centre, shift);
    if (shift > std::max(20.0, 0.25 * radius)) k.went++;
}
} // namespace vrc

void vr_cache_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2) {
    if (!vrc::building_valid) return;
    vrc::building.raw.push_back(vr::raw_vertex(v0));
    vrc::building.raw.push_back(vr::raw_vertex(v1));
    vrc::building.raw.push_back(vr::raw_vertex(v2));
}

// end_draw: the cached draw is complete
void vr_cache_end_draw(bool drawn) {
    std::lock_guard lk(vrc::lock);
    if (!vrc::building_valid) return;
    vrc::building_valid = false;
    if (vrc::building_compare) {
        auto w = vrc::woken.find(vrc::building_actor);
        if (w == vrc::woken.end()) return;
        vrc::Woke &k = w->second;
        if (k.next >= k.e.draws.size()) return;
        vrc::check_draw(k.e, k.e.draws[k.next++], vrc::building, k.check);
        return;
    }
    if (vrc::building_verify) {
        auto e = vrc::entries.find(vrc::building_actor);
        if (e == vrc::entries.end() || e->second.verify_next >= e->second.draws.size()) return;
        vrc::Check k;
        vrc::check_draw(e->second, e->second.draws[e->second.verify_next++], vrc::building, k);
        e->second.check.add(k);
        vrc::verified.add(k);
        if (k.animates()) vrc::stats.animated_draws++;
        if (k.went_somewhere()) vrc::stats.changed_draws++;
        return;
    }
    auto it = vrc::entries.find(vrc::building_actor);
    if (it == vrc::entries.end() || it->second.state != 1) return;
    vrc::CDraw &d = vrc::building;
    if (!drawn && d.raw.empty()) return;
    d.rec = cur;
    float r[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (cur_refit) r[0] = refit_ax, r[3] = refit_bx, r[5] = refit_ay, r[7] = refit_by;
    std::memcpy(d.refit, r, sizeof r);
    it->second.draws.push_back(std::move(d));
    vrc::stats.captured++;
}

// the textures alive now; the ones the cache draws count as used
uint64_t alive_run = 0;
size_t alive_sizes = 0;
std::unordered_map<SDL_GPUTexture *, CachedTexture *> alive;
// flush, before the batch's draws: the lighting and fog tables the cached draws were drawn with.
// A pending draw was kept from this batch, so its table texture (DrawRec::lut, one per version of
// the tables, shared by content and reused once the batch is gone) still holds what it read.
void vr_cache_before_draws(SDL_GPUCommandBuffer *cmd) {
    std::lock_guard lk(vrc::lock);
    for (auto &[actor, e] : vrc::entries)
        for (auto &d : e.draws) {
            if (!d.lut_pending) continue;
            d.lut = make_texture(256, 25, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureLocation from{}, to{};
            from.texture = d.rec.lut ? d.rec.lut : lut_tex, to.texture = d.lut;
            SDL_CopyGPUTextureToTexture(copy, &from, &to, 256, 25, 1, false);
            SDL_EndGPUCopyPass(copy);
            d.lut_pending = false;
        }
}

bool vr_cache_texture_alive(SDL_GPUTexture *t) {
    if (!t || t == dummy_tex) return true;
    // looked up again each run, and when textures or targets come or go (a flush can trim them)
    if (alive_run != vrc::run || alive_sizes != textures.size() * 65536 + surfaces.size()) {
        alive_run = vrc::run, alive_sizes = textures.size() * 65536 + surfaces.size();
        alive.clear();
        for (auto &[key, c] : textures) alive[c.tex] = &c;
        for (auto &s : surfaces) alive[s->tex] = nullptr;
    }
    auto it = alive.find(t);
    if (it == alive.end()) return false;
    if (it->second) it->second->last_used = use_clock; // still drawn, by the cache
    return true;
}

void vr_cache_emit(vrc::Entry &e, const vrc::Walk &walk, Surface *color, Surface *depth) {
    static const bool diag_noemit = std::getenv("SM3DL_VR_DIAG_NOEMIT") != nullptr; // measuring only
    if (diag_noemit) return;
    struct Timer {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~Timer() { vrc::stats.emit_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); }
    } timer;
    float v_now[16], pv_now[16];
    vrc::view4(walk.view, v_now);
    vrc::stats.inserted_actors++;
    bool check_textures = e.alive_run != vrc::run; // once a run is enough
    e.alive_run = vrc::run;
    for (vrc::CDraw &d : e.draws) {
        if (d.lut_pending || d.raw.empty()) continue;
        if ((d.rec.depth != nullptr) != (depth != nullptr) || d.rec.color->tw != color->tw || d.rec.color->th != color->th) {
            vrc::stats.size_skips++;
            continue;
        }
        bool alive = true;
        for (int u = 0; u < 3 && check_textures; u++) alive = alive && vr_cache_texture_alive(d.rec.tex[u]);
        if (!alive) {
            vrc::stats.dead_textures++;
            e.state = 3; // a texture it used is gone: let the game draw it again
            return;
        }
        if (!d.vbuf) {
            uint32_t bytes = uint32_t(d.raw.size() * sizeof(GpuVertex));
            SDL_GPUBufferCreateInfo bi{SDL_GPU_BUFFERUSAGE_VERTEX, bytes, 0};
            d.vbuf = SDL_CreateGPUBuffer(dev, &bi);
            SDL_GPUTransferBufferCreateInfo tbi{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0};
            SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
            if (!d.vbuf || !tb) {
                if (tb) SDL_ReleaseGPUTransferBuffer(dev, tb);
                e.state = 3;
                return;
            }
            std::memcpy(SDL_MapGPUTransferBuffer(dev, tb, false), d.raw.data(), bytes);
            SDL_UnmapGPUTransferBuffer(dev, tb);
            SDL_GPUCommandBuffer *cmd = acquire_commands();
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTransferBufferLocation from{tb, 0};
            SDL_GPUBufferRegion to{d.vbuf, 0, bytes};
            SDL_UploadToGPUBuffer(copy, &from, &to, false);
            SDL_EndGPUCopyPass(copy);
            submit_commands(cmd);
            SDL_ReleaseGPUTransferBuffer(dev, tb);
        }
        if (!d.pipeline) {
            if (!vrc::pv_inverse(d.p, e.view, d.unproject)) {
                e.state = 3;
                return;
            }
            d.pipeline = vr::replay_pipeline(d.key, d.cull, 0);
        }
        // E = refit * P_now * V_now * V_cap^-1 * P_cap^-1 (m is E without the refit, for the capture)
        float m[16];
        const float *pn = vrc::have_p_now ? vrc::p_now : d.p;
        vrc::mat_mul(pn, v_now, pv_now);
        vrc::mat_mul(pv_now, d.unproject, m);
        DrawRec r = d.rec;
        r.color = color, r.depth = depth;
        r.pipeline = d.pipeline;
        r.first = 0, r.count = uint32_t(d.raw.size());
        r.match = 0, r.tris = 0, r.ifirst = 0, r.interpolated = false, r.hud_part = 0;
        r.pause_sprite = r.hide_pause_title = false;
        r.vr_vbuf = d.vbuf, r.vr_lut = d.lut, r.lut = d.lut; // the cache's own copy, not the pool's
        vrc::mat_mul(d.refit, m, r.vr_eye);
        batch.push_back(r);
        vrc::stats.inserted_draws++;
        vrl_cached(r, d, color);
        if (vr::capturing) { // the capture keeps it as a raw draw already moved to this camera
            vr::Draw c{};
            c.rec = r;
            c.key = d.key, c.cull = d.cull, c.vs_entry = 0;
            c.refit = d.refit[0] != 1 || d.refit[3] != 0 || d.refit[5] != 1 || d.refit[7] != 0;
            c.refit_m[0] = d.refit[0], c.refit_m[1] = d.refit[3], c.refit_m[2] = d.refit[5], c.refit_m[3] = d.refit[7];
            std::memcpy(c.f, d.f, sizeof c.f);
            for (int row = 0; row < 4; row++)
                for (int col = 0; col < 4; col++) c.f[86 + row][col] = pn[row * 4 + col];
            c.raw = d.raw;
            for (GpuVertex &g : c.raw) {
                float q[4];
                for (int i = 0; i < 4; i++)
                    q[i] = m[i * 4] * g.pos[0] + m[i * 4 + 1] * g.pos[1] + m[i * 4 + 2] * g.pos[2] + m[i * 4 + 3] * g.pos[3];
                std::memcpy(g.pos, q, sizeof q);
            }
            c.pass = vr::pass, c.lut = d.lut, c.cached = true;
            if (size_t(vr::pass) >= vr::cameras.size()) vr::cameras.resize(size_t(vr::pass) + 1);
            vr::surface_id(color), vr::surface_id(depth);
            vr::draws.push_back(std::move(c));
            vr::Event ev{0};
            ev.draw = int(vr::draws.size()) - 1;
            vr::events.push_back(ev);
        }
    }
}

// begin_draw, once the live draw's targets are known: cached actors due at this point go first
void vr_cache_insert_due(Surface *color, Surface *depth) {
    std::lock_guard lk(vrc::lock);
    if (vrc::walks.empty()) return;
    vrc::Walk *walk = nullptr;
    const vrc::Span *span = nullptr;
    uint32_t w = vr_cmd_word;
    if (!vrc::find(w, walk, span)) {
        walk = vrc::walk_of(vrc::jump_gen);
        if (!walk) return;
        w = vrc::jump_has_span ? vrc::jump_span.lo : walk->lo;
    }
    if (walk->cursor_run != vrc::run) walk->cursor_run = vrc::run, walk->cursor = 0;
    walk->last_color = color, walk->last_depth = depth;
    while (walk->cursor < walk->ins.size() && walk->ins[walk->cursor].at <= w) {
        auto it = vrc::entries.find(walk->ins[walk->cursor++].actor);
        if (it != vrc::entries.end() && it->second.state == 2) vr_cache_emit(it->second, *walk, color, depth);
    }
}

void vr_cache_log_impl(uint32_t tick) {
    std::lock_guard lk(vrc::lock);
    int states[8] = {};
    size_t draws = 0, verts = 0;
    for (auto &[a, e] : vrc::entries) {
        states[e.state & 7]++;
        draws += e.draws.size();
        for (auto &d : e.draws) verts += d.raw.size();
    }
    // SM3DL_VR_FROZEN=check: each actor's checks since the last log
    if (!vrc::drop_changed)
        for (auto &[a, e] : vrc::entries) {
            const vrc::Check &c = e.check;
            if (!c.draws) continue;
            LOG("vr: check %08x: %u live draws, %u with other triangle counts, world distance max %.3f (%u vertices moved), "
                "centre off by up to %.1f, texture coordinates max %.4f, colour max %.4f",
                a, c.draws, c.mismatched, c.pos, c.moved, c.centre, c.uv, c.color);
            e.check = {};
        }
    if (vrc::verified.draws)
        LOG("vr: frozen check tick %u: %u live draws of frozen actors against their caches, %u with other triangle counts, "
            "world distance max %.3f mean %.4f, texture coordinates max %.4f, colour max %.4f",
            tick, vrc::verified.draws, vrc::verified.mismatched, vrc::verified.pos,
            vrc::verified.vertices ? vrc::verified.pos_sum / vrc::verified.vertices : 0.0, vrc::verified.uv, vrc::verified.color);
    vrc::verified = {};
    auto &s = vrc::stats;
    LOG("vr: frozen cache tick %u: %d capturing, %d cached (%zu draws, %zu vertices), %d left live, %d live as they move "
        "while frozen | since the last: "
        "draws in frozen spans %llu, in other spans %llu, outside any span %llu; captured %llu; inserted %llu actors, %llu "
        "draws (%llu runs ended with some); %llu inserts missed, %llu size skips, %llu dead textures, %llu without P; "
        "%llu checked draws animated in place, %llu moved, %llu checks found the actor moved, %llu actors went live; %.1f ms emitting",
        tick, states[1], states[2], draws, verts, states[3], states[4], (unsigned long long)s.frozen_draws,
        (unsigned long long)s.other_span_draws, (unsigned long long)s.loose_draws, (unsigned long long)s.captured,
        (unsigned long long)s.inserted_actors, (unsigned long long)s.inserted_draws, (unsigned long long)s.at_end, (unsigned long long)s.missed,
        (unsigned long long)s.size_skips, (unsigned long long)s.dead_textures, (unsigned long long)s.no_p,
        (unsigned long long)s.animated_draws, (unsigned long long)s.changed_draws, (unsigned long long)s.went_actors,
        (unsigned long long)s.went_live, s.emit_ns / 1e6);
    s = {};
}

// the game side's calls (src/vr_camera.cpp), from the draw walk
void vr_cache_walk_impl(const float view[12], const float pau[9]) {
    std::lock_guard lk(vrc::lock);
    vrc::Walk w;
    w.gen = ++vrc::gen;
    std::memcpy(w.view, view, sizeof w.view);
    if (pau) std::memcpy(w.pau, pau, sizeof w.pau), w.pau_ok = true;
    vrc::walks.push_back(std::move(w));
    if (vrc::walks.size() > 2) vrc::walks.pop_front();
}
void vr_cache_span_impl(uint32_t lo, uint32_t hi, uint32_t actor, int mode) {
    std::lock_guard lk(vrc::lock);
    if (vrc::walks.empty()) return;
    vrc::Walk &w = vrc::walks.back();
    vrc::Span s{lo, hi, actor, mode == 1, mode == 2, mode == 3};
    auto at = std::upper_bound(w.spans.begin(), w.spans.end(), lo, [](uint32_t x, const vrc::Span &a) { return x < a.lo; });
    w.spans.insert(at, s);
    w.lo = std::min(w.lo, lo), w.hi = std::max(w.hi, hi);
}
void vr_cache_insert_impl(uint32_t at, uint32_t actor) {
    std::lock_guard lk(vrc::lock);
    if (vrc::walks.empty()) return;
    vrc::Walk &w = vrc::walks.back();
    auto it = std::upper_bound(w.ins.begin(), w.ins.end(), at, [](uint32_t x, const vrc::Insert &a) { return x < a.at; });
    w.ins.insert(it, vrc::Insert{at, actor});
    w.lo = std::min(w.lo, at), w.hi = std::max(w.hi, at);
}
void vr_cache_measure_only_impl() {
    std::lock_guard lk(vrc::lock);
    vrc::drop_changed = false;
}
int vr_cache_state_impl(uint32_t actor) {
    std::lock_guard lk(vrc::lock);
    auto it = vrc::entries.find(actor);
    return it == vrc::entries.end() ? 0 : it->second.state;
}
void vr_cache_drop_impl(uint32_t actor, bool woke) {
    std::lock_guard lk(vrc::lock);
    auto it = vrc::entries.find(actor);
    if (it == vrc::entries.end()) return;
    if (const vrc::Check &c = it->second.check; c.draws)
        LOG("vr: checked %08x while frozen: %u live draws against the cache, %u with other triangle counts, world distance "
            "max %.3f mean %.4f (%u vertices moved), centres off by up to %.1f (%u draws moved as a whole; the actor's centre "
            "counts), texture "
            "coordinates max %.4f, colour max %.4f",
            actor, c.draws, c.mismatched, c.pos, c.vertices ? c.pos_sum / c.vertices : 0.0, c.moved, c.centre, c.went, c.uv,
            c.color);
    if (woke && it->second.state == 2) vrc::woken[actor].e = std::move(it->second);
    else vrc::graveyard.push_back(std::move(it->second));
    vrc::entries.erase(it);
}

#include "vr_live_gpu.inc"
