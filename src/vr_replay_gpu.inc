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
    SDL_GPUVertexAttribute attrs[6];
    for (uint32_t i = 0; i < 6; i++) attrs[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16};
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
    info.vertex_shader = vs_replay, info.fragment_shader = k.wdepth ? fs_pica_wdepth : fs_pica;
    info.vertex_input_state.vertex_buffer_descriptions = &vb;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attrs;
    info.vertex_input_state.num_vertex_attributes = 6;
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
                     "\"raw_at\":%llu,\"raw_n\":%zu,\"fin_at\":%llu,\"fin_n\":%zu,\"has_in\":%d,\"out0\":[%.9g,%.9g,%.9g,%.9g],\"in0\":[",
                     i, d.pass, surface_id(d.rec.color), surface_id(d.rec.depth), d.cull, d.vs_entry, int(k.blend), k.blend_cfg,
                     int(k.color_mask), int(k.depth_test), int(k.depth_func), int(k.depth_write), int(k.stencil),
                     int(k.stencil_func), int(k.stencil_fail), int(k.stencil_zfail), int(k.stencil_zpass),
                     int(k.stencil_read), int(k.stencil_write), int(d.rec.stencil_ref), int(k.wdepth), d.rec.depth_map[0],
                     d.rec.depth_map[1], int(d.refit), d.refit_m[0], d.refit_m[1], d.refit_m[2], d.refit_m[3], d.ky,
                     d.rec.viewport.x, d.rec.viewport.y, d.rec.viewport.w, d.rec.viewport.h, d.rec.scissor.x, d.rec.scissor.y,
                     d.rec.scissor.w, d.rec.scissor.h, (unsigned long long)(uintptr_t)d.rec.tex[0],
                     (unsigned long long)(uintptr_t)d.rec.tex[1], (unsigned long long)(uintptr_t)d.rec.tex[2], tex_surface[0],
                     tex_surface[1], tex_surface[2], d.rec.fu.flags[0] & 1, (d.rec.fu.flags[0] >> 1) & 1,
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
    if (!vr::building_valid) return;
    vr::building.raw.push_back(vr::raw_vertex(v0));
    vr::building.raw.push_back(vr::raw_vertex(v1));
    vr::building.raw.push_back(vr::raw_vertex(v2));
}

void vr_end_draw(bool pushed) {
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
