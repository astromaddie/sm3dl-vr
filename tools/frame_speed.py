"""Command thread speed work for the Steam Frame (and every other build): counters for where
the command thread's time goes, logged with SM3DL_FPS (src/sm3dl_cmd_stats.h)."""


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Unexpected frame speed anchor: {old.splitlines()[0]!r}')
    return source.replace(old, new)


def pica_stats(source):
    source = once(source, '#include "sm3dl_atomic_wait.h"\n',
                  '#include "sm3dl_atomic_wait.h"\n#include "sm3dl_cmd_stats.h"\n')
    source = once(source, '''        if (active < 2) return fn(0, count);
        job = &fn;''', '''        if (active < 2) return fn(0, count);
        const int64_t fork_start = sm3dl_stats::now();
        job = &fn;''')
    source = once(source, '''        slice(0, fn, count);
        for (int left = pending.load(std::memory_order_acquire); left;
             left = pending.load(std::memory_order_acquire))
            sm3dl_atomic_wait(pending, left, std::memory_order_acquire);
''', '''        const int64_t forked = sm3dl_stats::now();
        sm3dl_stats::fork_ns.fetch_add(forked - fork_start, std::memory_order_relaxed);
        sm3dl_stats::forks.fetch_add(1, std::memory_order_relaxed);
        slice(0, fn, count);
        const int64_t own_done = sm3dl_stats::now();
        for (int left = pending.load(std::memory_order_acquire); left;
             left = pending.load(std::memory_order_acquire))
            sm3dl_atomic_wait(pending, left, std::memory_order_acquire);
        sm3dl_stats::join_ns.fetch_add(sm3dl_stats::now() - own_done, std::memory_order_relaxed);
''')
    source = once(source, '    auto t_setup = std::chrono::steady_clock::now();\n    begin_draw();\n',
                  '    auto t_setup = std::chrono::steady_clock::now();\n    sm3dl_stats::in_setup = true;\n'
                  '    begin_draw();\n    sm3dl_stats::in_setup = false;\n')
    source = once(source, '        assembler.push_range(n, [&](uint32_t i) -> const Vertex & { return shaded[i]; });\n',
                  '        const int64_t assemble_start = sm3dl_stats::now();\n'
                  '        assembler.push_range(n, [&](uint32_t i) -> const Vertex & { return shaded[i]; });\n'
                  '        sm3dl_stats::assemble_ns.fetch_add(sm3dl_stats::now() - assemble_start, std::memory_order_relaxed);\n')
    source = once(source, '''        assembler.push_range(n, [&](uint32_t i) -> const Vertex & {
            return shaded[size_t(slot[index_at(i)])];
        });
''', '''        const int64_t assemble_start = sm3dl_stats::now();
        assembler.push_range(n, [&](uint32_t i) -> const Vertex & {
            return shaded[size_t(slot[index_at(i)])];
        });
        sm3dl_stats::assemble_ns.fetch_add(sm3dl_stats::now() - assemble_start, std::memory_order_relaxed);
''')
    source = once(source, '    vertex_count += n;\n',
                  '    vertex_count += n;\n'
                  '    (n >= 512 ? sm3dl_stats::parallel_vertices : sm3dl_stats::serial_vertices)'
                  '.fetch_add(n, std::memory_order_relaxed);\n')
    source = once(source, '''    auto t0 = std::chrono::steady_clock::now();
    if (gpu::active()) gpu::begin_list();
    process_command_list(addr, size);
    auto t1 = std::chrono::steady_clock::now();
''', '''    auto t0 = std::chrono::steady_clock::now();
    const int64_t cpu0 = sm3dl_stats::thread_cpu();
    if (gpu::active()) gpu::begin_list();
    process_command_list(addr, size);
    auto t1 = std::chrono::steady_clock::now();
    sm3dl_stats::cpu_ns.fetch_add(sm3dl_stats::thread_cpu() - cpu0, std::memory_order_relaxed);
''')
    return once(source, '    // SM3DL_FPS: name what a slow list', '''    static const bool cmd_stats = std::getenv("SM3DL_FPS") != nullptr;
    static int64_t cmd_stats_since = sm3dl_stats::now();
    if (cmd_stats && sm3dl_stats::now() - cmd_stats_since >= 5'000'000'000) {
        using namespace sm3dl_stats;
        const double s = double(now() - cmd_stats_since) / 1e9, ms = 1e6 * s;
        cmd_stats_since = now();
        LOG("cmd: per second cpu %.0f ms, fork %.1f ms (%.0f jobs), join %.1f ms, assemble %.1f ms, textures %.1f ms, "
            "flushes %.0f (lut %.0f, read %.0f, other %.0f) %.1f ms (%.1f in setup): upload %.1f, record %.1f, "
            "submit %.1f, fence %.1f ms (%.0f waits); %.0f table swaps; %.2f M vertices serial, %.2f M parallel",
            cpu_ns.exchange(0) / ms, fork_ns.exchange(0) / ms, forks.exchange(0) / s, join_ns.exchange(0) / ms,
            assemble_ns.exchange(0) / ms, texture_ns.exchange(0) / ms,
            (flushes_lut.load() + flushes_read.load() + flushes_other.load()) / s, flushes_lut.exchange(0) / s,
            flushes_read.exchange(0) / s, flushes_other.exchange(0) / s, flush_ns.exchange(0) / ms,
            setup_flush_ns.exchange(0) / ms, upload_ns.exchange(0) / ms, record_ns.exchange(0) / ms,
            submit_ns.exchange(0) / ms, fence_ns.exchange(0) / ms, fence_waits.exchange(0) / s, lut_swaps.exchange(0) / s,
            serial_vertices.exchange(0) / s / 1e6, parallel_vertices.exchange(0) / s / 1e6);
    }
    // SM3DL_FPS: name what a slow list''')


def gpu_stats(source):
    source = once(source, '#include "gpu.h"\n', '#include "gpu.h"\n#include "sm3dl_cmd_stats.h"\n')
    source = once(source, '        if (!SDL_WaitForGPUFences(dev, true, &previous_fence, 1)) gpu_failure("command retirement");\n',
                  '        const int64_t fence_start = sm3dl_stats::now();\n'
                  '        if (!SDL_WaitForGPUFences(dev, true, &previous_fence, 1)) gpu_failure("command retirement");\n'
                  '        sm3dl_stats::fence_ns.fetch_add(sm3dl_stats::now() - fence_start, std::memory_order_relaxed);\n'
                  '        sm3dl_stats::fence_waits.fetch_add(1, std::memory_order_relaxed);\n')
    source = once(source, '    if (!batch.empty()) flush(); // earlier draws keep the old tables',
                  '    if (!batch.empty()) sm3dl_stats::flush_reason = 1, flush(); // earlier draws keep the old tables')
    source = once(source, 'return overlaps(d.color); })) flush();',
                  'return overlaps(d.color); })) sm3dl_stats::flush_reason = 2, flush();')
    source = once(source, '''        return;
    flush_count++;
''', '''        return;
    flush_count++;
    const int64_t flush_start = sm3dl_stats::now();
    const int flush_reason = sm3dl_stats::flush_reason;
    sm3dl_stats::flush_reason = 0;
''')
    source = once(source, '    upload_pending(cmd, &vbuf);\n',
                  '    const int64_t upload_start = sm3dl_stats::now();\n    upload_pending(cmd, &vbuf);\n'
                  '    const int64_t record_start = sm3dl_stats::now();\n'
                  '    sm3dl_stats::upload_ns.fetch_add(record_start - upload_start, std::memory_order_relaxed);\n')
    source = once(source, '    if (vbuf) draw_course_pause(cmd, vbuf);\n    submit_commands(cmd);\n',
                  '    if (vbuf) draw_course_pause(cmd, vbuf);\n'
                  '    const int64_t submit_start = sm3dl_stats::now();\n'
                  '    sm3dl_stats::record_ns.fetch_add(submit_start - record_start, std::memory_order_relaxed);\n'
                  '    submit_commands(cmd);\n'
                  '    sm3dl_stats::submit_ns.fetch_add(sm3dl_stats::now() - submit_start, std::memory_order_relaxed);\n')
    source = once(source, '    if (use_clock - trimmed >= 120) trimmed = use_clock, trim_caches(600); // ~10 s unused\n}',
                  '''    if (use_clock - trimmed >= 120) trimmed = use_clock, trim_caches(600); // ~10 s unused
    const int64_t flush_time = sm3dl_stats::now() - flush_start;
    sm3dl_stats::flush_ns.fetch_add(flush_time, std::memory_order_relaxed);
    if (sm3dl_stats::in_setup) sm3dl_stats::setup_flush_ns.fetch_add(flush_time, std::memory_order_relaxed);
    (flush_reason == 1 ? sm3dl_stats::flushes_lut : flush_reason == 2 ? sm3dl_stats::flushes_read
                                                                       : sm3dl_stats::flushes_other)
        .fetch_add(1, std::memory_order_relaxed);
}''')
    return once(source, '        d.tex[unit] = texture_for(t, mipmaps);\n',
                '        const int64_t texture_start = sm3dl_stats::now();\n'
                '        d.tex[unit] = texture_for(t, mipmaps);\n'
                '        sm3dl_stats::texture_ns.fetch_add(sm3dl_stats::now() - texture_start, std::memory_order_relaxed);\n')


def gpu_luts(source):
    """Lighting and fog tables: each version a batch uses gets a texture of its own, so a table
    change no longer sends the batch to the GPU first. Mario's materials switch tables most draws,
    which split each frame into ~140 batches."""
    source = once(source, 'bool lut_upload = false;\n', '''bool lut_upload = false;
// tables earlier draws in the batch still need, waiting for its copy pass, and the textures this
// batch's draws read (lut_tex included) or that are free to take
struct LutVersion {
    SDL_GPUTexture *tex;
    std::vector<float> pixels;
};
std::vector<LutVersion> lut_versions;
std::vector<SDL_GPUTexture *> lut_busy, lut_free;
''')
    source = once(source, '    float depth_map[4];\n    uint32_t first, count;\n',
                  '    float depth_map[4];\n    SDL_GPUTexture *lut = nullptr; // the lighting and fog tables it reads\n'
                  '    uint32_t first, count;\n')
    source = once(source,
                  '    if (!batch.empty()) sm3dl_stats::flush_reason = 1, flush(); // earlier draws keep the old tables\n',
                  '''    if (!batch.empty()) { // earlier draws keep the old tables
        if (lut_busy.size() >= 255) {
            sm3dl_stats::flush_reason = 1, flush();
        } else {
            if (lut_upload) lut_versions.push_back({lut_tex, lut_pixels});
            lut_busy.push_back(lut_tex);
            if (lut_free.empty())
                lut_free.push_back(make_texture(256, 25, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER));
            lut_tex = lut_free.back();
            lut_free.pop_back();
            sm3dl_stats::lut_swaps.fetch_add(1, std::memory_order_relaxed);
        }
    }
''')
    source = once(source, '    if (lut_upload) total += lut_pixels.size() * sizeof(float);\n',
                  '    if (lut_upload) total += lut_pixels.size() * sizeof(float);\n'
                  '    for (const auto &v : lut_versions) total += v.pixels.size() * sizeof(float);\n')
    source = once(source, '''        for (auto &l : surface_loads) l.surface->reload = true;
        texture_uploads.clear(), surface_loads.clear();
        return;''', '''        for (auto &l : surface_loads) l.surface->reload = true;
        texture_uploads.clear(), surface_loads.clear(), lut_versions.clear();
        return;''')
    source = once(source, '''        at += lut_pixels.size() * sizeof(float);
    }
''', '''        at += lut_pixels.size() * sizeof(float);
    }
    std::vector<size_t> version_at;
    for (const auto &v : lut_versions) {
        std::memcpy(map + at, v.pixels.data(), v.pixels.size() * sizeof(float));
        version_at.push_back(at);
        at += v.pixels.size() * sizeof(float);
    }
''')
    source = once(source, '''        dst.texture = lut_tex, dst.w = 256, dst.h = 25, dst.d = 1;
        SDL_UploadToGPUTexture(copy, &src, &dst, false);
    }
''', '''        dst.texture = lut_tex, dst.w = 256, dst.h = 25, dst.d = 1;
        SDL_UploadToGPUTexture(copy, &src, &dst, false);
    }
    for (size_t i = 0; i < lut_versions.size(); ++i) {
        SDL_GPUTextureTransferInfo src{tb, uint32_t(version_at[i]), 256, 25};
        SDL_GPUTextureRegion dst{};
        dst.texture = lut_versions[i].tex, dst.w = 256, dst.h = 25, dst.d = 1;
        SDL_UploadToGPUTexture(copy, &src, &dst, false);
    }
''')
    source = once(source, '    lut_upload = false;\n}\n', '    lut_upload = false;\n    lut_versions.clear();\n}\n')
    source = once(source, '    update_luts(lighting, fog);\n', '    update_luts(lighting, fog);\n    d.lut = lut_tex;\n')
    source = once(source, '{d.tex[0], d.samp[0]}, {d.tex[1], d.samp[1]}, {d.tex[2], d.samp[2]}, {lut_tex, nearest_clamp}};',
                  '{d.tex[0], d.samp[0]}, {d.tex[1], d.samp[1]}, {d.tex[2], d.samp[2]}, {d.lut ? d.lut : lut_tex, nearest_clamp}};')
    source = once(source, '''{d.tex[2], d.samp[2]},
                                                   {lut_tex, nearest_clamp}};''', '''{d.tex[2], d.samp[2]},
                                                   {d.lut ? d.lut : lut_tex, nearest_clamp}};''')
    # once the batch is sent, its old tables are free again (the GPU runs batches in order)
    return once(source, '    batch.clear();\n    vertices.clear();\n    tri_ids.clear();\n',
                '    batch.clear();\n    vertices.clear();\n    tri_ids.clear();\n'
                '    lut_free.insert(lut_free.end(), lut_busy.begin(), lut_busy.end());\n    lut_busy.clear();\n')


def pica_workers(source):
    """Cheaper fork and join for the vertex workers: a lane spins a little before it sleeps, the
    command thread spins while it waits for the lanes, and nobody makes a wake-up system call for
    a thread that isn't asleep. SM3DL_VERTEX_SPIN_US sets the lanes' spin (default 50)."""
    source = once(source, '''            generation[i].fetch_add(1, std::memory_order_release);
            sm3dl_atomic_notify_one(generation[i]);''', '''            generation[i].fetch_add(1, std::memory_order_seq_cst);
            sm3dl_wake(generation[i], sleepers[i]);''')
    source = once(source, '''            sm3dl_atomic_wait(pending, left, std::memory_order_acquire);
''', '''            sm3dl_spin_wait(pending, left, joiner_sleeping, int64_t(2'000'000));
''')
    source = once(source, '''            sm3dl_atomic_wait(generation[lane], seen, std::memory_order_acquire);
''', '''            static const int64_t spin_ns = [] {
                const char *value = std::getenv("SM3DL_VERTEX_SPIN_US");
                return int64_t(value ? std::atoi(value) : 50) * 1000;
            }();
            sm3dl_spin_wait(generation[lane], seen, sleepers[lane], spin_ns);
''')
    source = once(source, '''            if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1) sm3dl_atomic_notify_one(pending);''',
                  '''            if (pending.fetch_sub(1, std::memory_order_seq_cst) == 1) sm3dl_wake(pending, joiner_sleeping);''')
    return once(source, '''    std::atomic<uint64_t> generation[8]{};
''', '''    std::atomic<uint64_t> generation[8]{};
    std::atomic<int> sleepers[8]{}, joiner_sleeping{0};
''')


def pica_mid_draws(source):
    """Draws from SM3DL_PARALLEL_MIN vertices (default 512, as before) up go to the vertex
    workers too. Each distinct vertex is shaded once either way, so the vertices are the same; the
    w the draw reports is still its last index's."""
    source = once(source, '    } else if (n >= 512) {\n', '''    } else if (n >= parallel_min) {
''')
    source = once(source, '''    const CoherentVertexFetch plan(loader, map);
''', '''    const CoherentVertexFetch plan(loader, map);
    static const uint32_t parallel_min = [] {
        const char *value = std::getenv("SM3DL_PARALLEL_MIN");
        return value && std::atoi(value) > 0 ? uint32_t(std::atoi(value)) : 512u;
    }();
''')
    return once(source, '        if (!shaded.empty()) w = shaded.back().a[POS + 3];\n',
                '        if (!shaded.empty()) w = shaded.back().a[POS + 3];\n'
                '        if (n < 512) w = shaded[size_t(slot[index_at(n - 1)])].a[POS + 3];\n')


def gpu_fence(source):
    """The retirement wait every 64 submissions: if the fence has already signalled there's
    nothing to wait for, and SDL_WaitForGPUFences would still take SDL's submit lock, which the
    presenting thread can hold for most of a refresh."""
    return once(source, '''        if (!SDL_WaitForGPUFences(dev, true, &previous_fence, 1)) gpu_failure("command retirement");
        sm3dl_stats::fence_ns.fetch_add(sm3dl_stats::now() - fence_start, std::memory_order_relaxed);
        sm3dl_stats::fence_waits.fetch_add(1, std::memory_order_relaxed);
''', '''        if (!SDL_QueryGPUFence(dev, previous_fence)) {
            if (!SDL_WaitForGPUFences(dev, true, &previous_fence, 1)) gpu_failure("command retirement");
            sm3dl_stats::fence_waits.fetch_add(1, std::memory_order_relaxed);
        }
        sm3dl_stats::fence_ns.fetch_add(sm3dl_stats::now() - fence_start, std::memory_order_relaxed);
''')


def pica_chunked_workers(source):
    """Lanes take chunks of a draw from a shared counter, the command thread included, and a lane
    that hasn't woken by the time the work is gone is told to skip it. The command thread then
    only waits for chunks already being shaded, never for a lane to wake up. Every vertex still
    lands in its own slot, so the result doesn't depend on who shaded it."""
    start = source.index('        const int64_t fork_start = sm3dl_stats::now();\n        job = &fn;')
    end = source.index('\n};\n\nWorkers &workers() {')
    return source[:start] + '''        const int64_t fork_start = sm3dl_stats::now();
        job = &fn;
        job_count = count;
        chunk = std::max<size_t>(16, count / (active * 8));
        next.store(0, std::memory_order_relaxed);
        for (size_t i = 1; i < active; ++i) {
            state[i].store(NOTIFIED, std::memory_order_seq_cst);
            generation[i].fetch_add(1, std::memory_order_seq_cst);
            sm3dl_wake(generation[i], sleepers[i]);
        }
        const int64_t forked = sm3dl_stats::now();
        sm3dl_stats::fork_ns.fetch_add(forked - fork_start, std::memory_order_relaxed);
        sm3dl_stats::forks.fetch_add(1, std::memory_order_relaxed);
        take(fn, count);
        const int64_t own_done = sm3dl_stats::now();
        for (size_t i = 1; i < active; ++i) {
            int expected = NOTIFIED;
            if (state[i].compare_exchange_strong(expected, IDLE, std::memory_order_acq_rel)) continue;
            for (unsigned spin = 0; state[i].load(std::memory_order_acquire) != IDLE; ++spin) {
                if (spin < 4096) sm3dl_cpu_relax();
                else std::this_thread::yield();
            }
        }
        sm3dl_stats::join_ns.fetch_add(sm3dl_stats::now() - own_done, std::memory_order_relaxed);
    }

private:
    enum : int { IDLE = 0, NOTIFIED = 1, RUNNING = 2 };
    int lanes = 1;
    std::atomic<uint64_t> generation[8]{};
    std::atomic<int> sleepers[8]{}, state[8]{};
    std::atomic<size_t> next{0};
    size_t chunk = 64, job_count = 0;
    const std::function<void(size_t, size_t)> *job = nullptr;

    void take(const std::function<void(size_t, size_t)> &fn, size_t count) {
        for (;;) {
            const size_t begin = next.fetch_add(chunk, std::memory_order_relaxed);
            if (begin >= count) return;
            fn(begin, std::min(count, begin + chunk));
        }
    }
    void loop(int lane) {
        coherent_select_performance_cores();
        uint64_t seen = 0;
        for (;;) {
            static const int64_t spin_ns = [] {
                const char *value = std::getenv("SM3DL_VERTEX_SPIN_US");
                return int64_t(value ? std::atoi(value) : 50) * 1000;
            }();
            sm3dl_spin_wait(generation[lane], seen, sleepers[lane], spin_ns);
            seen = generation[lane].load(std::memory_order_acquire);
            int expected = NOTIFIED;
            if (!state[lane].compare_exchange_strong(expected, RUNNING, std::memory_order_acq_rel)) continue;
            take(*job, job_count);
            state[lane].store(IDLE, std::memory_order_release);
        }
    }''' + source[end:]
