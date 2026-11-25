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
            "submit %.1f, fence %.1f ms (%.0f waits); %.0f table swaps; %.0f table uploads; %.2f M vertices serial, "
            "%.2f M parallel",
            cpu_ns.exchange(0) / ms, fork_ns.exchange(0) / ms, forks.exchange(0) / s, join_ns.exchange(0) / ms,
            assemble_ns.exchange(0) / ms, texture_ns.exchange(0) / ms,
            (flushes_lut.load() + flushes_read.load() + flushes_other.load()) / s, flushes_lut.exchange(0) / s,
            flushes_read.exchange(0) / s, flushes_other.exchange(0) / s, flush_ns.exchange(0) / ms,
            setup_flush_ns.exchange(0) / ms, upload_ns.exchange(0) / ms, record_ns.exchange(0) / ms,
            submit_ns.exchange(0) / ms, fence_ns.exchange(0) / ms, fence_waits.exchange(0) / s, lut_swaps.exchange(0) / s,
            lut_uploads.exchange(0) / s,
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


def pica_lane_names(source):
    """Name the vertex lanes (lane1 to lane7) so perf and top -H tell them apart."""
    source = once(source, '#include "sm3dl_atomic_wait.h"\n',
                  '#include "sm3dl_atomic_wait.h"\n#ifdef __linux__\n#include <pthread.h>\n#endif\n')
    return once(source, '    void loop(int lane) {\n        coherent_select_performance_cores();\n',
                '    void loop(int lane) {\n        coherent_select_performance_cores();\n#ifdef __linux__\n'
                '        char lane_name[16];\n        std::snprintf(lane_name, sizeof lane_name, "lane%d", lane);\n'
                '        pthread_setname_np(pthread_self(), lane_name);\n#endif\n')


def pica_big_core(source):
    """Command lists run on the biggest core and the vertex lanes stay off it (src/sm3dl_big_core.h)."""
    source = once(source, '#include "sm3dl_atomic_wait.h"\n',
                  '#include "sm3dl_atomic_wait.h"\n#include "sm3dl_big_core.h"\n')
    # (the VR build puts its skipped-frame check in front of this)
    source = once(source, 'void run_command_list(uint32_t addr, uint32_t size) {\n',
                  'void run_command_list(uint32_t addr, uint32_t size) {\n'
                  '    const sm3dl_big_core::ListScope big_core;\n')
    # the lanes are counted inside the first list, where this thread has the big core alone
    source = once(source, '        if (sched_getaffinity(0, sizeof allowed, &allowed) == 0)\n            hw = CPU_COUNT(&allowed);\n',
                  '        if (sm3dl_big_core::allowed(allowed))\n            hw = CPU_COUNT(&allowed);\n')
    source = once(source, '        uint64_t seen = 0;\n        for (;;) {\n',
                  '        uint64_t seen = 0;\n        int placed = -1;\n        for (;;) {\n')
    return once(source, '            if (!state[lane].compare_exchange_strong(expected, RUNNING, std::memory_order_acq_rel)) continue;\n'
                        '            take(*job, job_count);\n',
                '            if (!state[lane].compare_exchange_strong(expected, RUNNING, std::memory_order_acq_rel)) continue;\n'
                '            sm3dl_big_core::place_lane(placed);\n'
                '            take(*job, job_count);\n')


def gpu_big_core(source):
    """The variant builder starts inside a command list, so it gets its cores back first."""
    source = once(source, '// GPU renderer (SDL_GPU). See gpu.h.\n',
                  '// GPU renderer (SDL_GPU). See gpu.h.\n#include "sm3dl_big_core.h"\n')
    return once(source, 'void pica_spec_worker() {\n', 'void pica_spec_worker() {\n    sm3dl_big_core::background_thread();\n')


def kernel_thread_names(source):
    """Name each guest thread after its entry point (g plus the address), for perf and top -H."""
    source = once(source, '#include <random>\n',
                  '#include <random>\n#ifdef __linux__\n#include <cstdio>\n#include <pthread.h>\n#endif\n')
    return once(source, '    lk.unlock();\n    fn(&t->ctx);\n',
                '#ifdef __linux__\n    char thread_name[16];\n'
                '    std::snprintf(thread_name, sizeof thread_name, "g%08x", unsigned(t->entry));\n'
                '    pthread_setname_np(pthread_self(), thread_name);\n#endif\n    lk.unlock();\n    fn(&t->ctx);\n')


def pica_lut_dirty(source):
    """Which lighting tables the game wrote since gpu.cpp last looked (gpu_lut_cache)."""
    source = once(source, 'uint32_t lighting_lut_version = 0;\n',
                  'uint32_t lighting_lut_version = 0;\nuint32_t lighting_lut_dirty = ~0u;\n')
    return once(source, '            if (table < 24) lighting_lut[table][at & 0xFF] = value, lighting_lut_version++;\n',
                '            if (table < 24)\n'
                '                lighting_lut[table][at & 0xFF] = value, lighting_lut_version++, lighting_lut_dirty |= 1u << table;\n')


def internal_lut_dirty(source):
    return once(source, 'extern uint32_t lighting_lut_version; // bumped by every LUT write\n',
                'extern uint32_t lighting_lut_version; // bumped by every LUT write\n'
                'extern uint32_t lighting_lut_dirty;   // a bit per lighting table written since gpu.cpp looked\n')


def gpu_lut_cache(source):
    """Lighting and fog table textures cached by content. The game rewrites the same handful of
    tables for nearly every material, about 7,000 times a second in 1-1, and each rewrite took a
    texture of its own and a 51 KB upload. Now each table's content gets an id (hashed, then
    compared in full), the 24 lighting ids plus the fog id pick a texture, and a texture is only
    uploaded the first time its content shows up. A cached texture only gets new content when it's
    evicted, and only one no draw in the batch being built reads is evicted (the GPU runs batches
    in order, and SDL orders the copy after earlier batches' reads)."""
    source = once(source, '#include "sm3dl_cmd_stats.h"\n', '#include "sm3dl_cmd_stats.h"\n#include <array>\n')
    start = source.index('// tables earlier draws in the batch still need, waiting for its copy pass')
    end = source.index('uint32_t lut_version_done = ~0u, fog_done[128];')
    source = source[:start] + '''// table versions waiting for the next copy pass (cached textures new to the GPU)
struct LutVersion {
    SDL_GPUTexture *tex;
    std::vector<float> pixels;
};
std::vector<LutVersion> lut_versions;
''' + source[end:]
    start = source.index('void update_luts(bool lighting, bool fog) {')
    end = source.index('float f16(uint32_t v) {')
    source = source[:start] + '''// one id per distinct table content (a lighting table's 256 words or the fog table's 128)
struct LutTable {
    uint64_t hash;
    std::vector<uint32_t> words;
};
std::vector<LutTable> lut_tables;
std::unordered_multimap<uint64_t, uint32_t> lut_table_index;
using LutKey = std::array<uint32_t, 25>; // the 24 lighting tables' ids, then the fog table's
struct LutKeyHash {
    size_t operator()(const LutKey &k) const {
        return size_t(hash_bytes(reinterpret_cast<const uint8_t *>(k.data()), sizeof k));
    }
};
struct LutEntry {
    SDL_GPUTexture *tex;
    uint64_t used; // the last batch (lut_batch) that reads it
};
std::unordered_map<LutKey, LutEntry, LutKeyHash> lut_cache;
std::vector<SDL_GPUTexture *> lut_spare;
LutKey lut_ids{}; // the tables as they are now
LutKey lut_key{}; // what lut_tex holds
LutEntry *lut_current = nullptr;
uint64_t lut_batch = 1;
bool lut_ids_ready = false;
constexpr size_t LUT_TEXTURES = 384, LUT_TABLES = 8192;

uint32_t lut_table_id(const uint32_t *words, size_t n) {
    const uint64_t h = hash_bytes(reinterpret_cast<const uint8_t *>(words), n * 4) ^ n;
    for (auto [it, end] = lut_table_index.equal_range(h); it != end; ++it) {
        const auto &t = lut_tables[it->second];
        if (t.words.size() == n && std::memcmp(t.words.data(), words, n * 4) == 0) return it->second;
    }
    lut_tables.push_back({h, std::vector<uint32_t>(words, words + n)});
    lut_table_index.emplace(h, uint32_t(lut_tables.size() - 1));
    return uint32_t(lut_tables.size() - 1);
}

// only between batches: no draw waiting to go out reads a cached texture then
void lut_forget_all() {
    for (auto &[key, e] : lut_cache) lut_spare.push_back(e.tex);
    lut_cache.clear(), lut_tables.clear(), lut_table_index.clear();
    lut_current = nullptr;
    lut_key.fill(~0u);
    lut_ids_ready = false;
}

// the copy pass that would have filled these textures never ran (its batch is dropped too)
void lut_drop_pending() {
    for (const auto &v : lut_versions)
        for (auto it = lut_cache.begin(); it != lut_cache.end(); ++it)
            if (it->second.tex == v.tex) {
                if (&it->second == lut_current) lut_current = nullptr, lut_key.fill(~0u);
                lut_spare.push_back(v.tex);
                lut_cache.erase(it);
                break;
            }
    lut_versions.clear();
}

void update_luts(bool lighting, bool fog) {
    static bool started = false;
    if (!started) { // lut_tex starts out taken to hold an all-zero fog table, as before
        static const uint32_t zeros[128] = {};
        started = true;
        lut_key.fill(~0u);
        lut_key[24] = lut_table_id(zeros, 128);
    }
    if (!lut_ids_ready) {
        lut_ids_ready = true;
        lighting_lut_dirty = ~0u;
        std::memcpy(fog_done, fog_lut, sizeof fog_done);
        lut_ids[24] = lut_table_id(fog_lut, 128);
    }
    if (lighting_lut_dirty) {
        for (int t = 0; t < 24; t++)
            if ((lighting_lut_dirty >> t) & 1) lut_ids[size_t(t)] = lut_table_id(lighting_lut[t], 256);
        lighting_lut_dirty = 0;
    }
    if (std::memcmp(fog_done, fog_lut, sizeof fog_done) != 0) {
        std::memcpy(fog_done, fog_lut, sizeof fog_done);
        lut_ids[24] = lut_table_id(fog_lut, 128);
    }
    const bool lights_changed = lighting && std::memcmp(lut_ids.data(), lut_key.data(), 24 * sizeof(uint32_t)) != 0;
    const bool fog_changed = fog && lut_ids[24] != lut_key[24];
    if (!lights_changed && !fog_changed) return;
    sm3dl_stats::lut_swaps.fetch_add(1, std::memory_order_relaxed);
    if (lut_tables.size() > LUT_TABLES) { // a lot of distinct tables: start over
        if (!batch.empty()) sm3dl_stats::flush_reason = 1, flush();
        lut_forget_all();
        update_luts(lighting, fog);
        return;
    }
    auto it = lut_cache.find(lut_ids);
    if (it == lut_cache.end()) {
        SDL_GPUTexture *tex = nullptr;
        if (!lut_spare.empty()) {
            tex = lut_spare.back();
            lut_spare.pop_back();
        } else if (lut_cache.size() < LUT_TEXTURES) {
            tex = make_texture(256, 25, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        }
        if (!tex) { // full: take the least recently used one that no draw in this batch reads
            auto oldest = lut_cache.end();
            for (auto e = lut_cache.begin(); e != lut_cache.end(); ++e)
                if (e->second.used < lut_batch && &e->second != lut_current &&
                    (oldest == lut_cache.end() || e->second.used < oldest->second.used))
                    oldest = e;
            if (oldest == lut_cache.end()) { // all of them are: send the batch first
                sm3dl_stats::flush_reason = 1, flush();
                for (auto e = lut_cache.begin(); e != lut_cache.end(); ++e)
                    if (&e->second != lut_current && (oldest == lut_cache.end() || e->second.used < oldest->second.used))
                        oldest = e;
            }
            tex = oldest->second.tex;
            lut_cache.erase(oldest);
        }
        std::vector<float> pixels(256 * 25 * 2);
        for (int t = 0; t < 24; t++)
            for (int i = 0; i < 256; i++) {
                uint32_t e = lighting_lut[t][i];
                float diff = float((e >> 12) & 0x7FF) / 2047.0f;
                pixels[(t * 256 + i) * 2] = float(e & 0xFFF) / 4095.0f;
                pixels[(t * 256 + i) * 2 + 1] = (e >> 23) & 1 ? -diff : diff;
            }
        for (int i = 0; i < 128; i++) {
            uint32_t e = fog_lut[i];
            pixels[(24 * 256 + i) * 2] = float((e >> 13) & 0x7FF) / 2047.0f;
            pixels[(24 * 256 + i) * 2 + 1] = float(int32_t(e << 19) >> 19) / 2047.0f;
        }
        lut_versions.push_back({tex, std::move(pixels)});
        sm3dl_stats::lut_uploads.fetch_add(1, std::memory_order_relaxed);
        it = lut_cache.emplace(lut_ids, LutEntry{tex, lut_batch}).first;
    }
    it->second.used = lut_batch;
    lut_current = &it->second;
    lut_key = lut_ids;
    lut_tex = it->second.tex;
}

''' + source[end:]
    # the pending versions are what the copy pass uploads now; lut_upload stays false
    source = once(source, '        texture_uploads.clear(), surface_loads.clear(), lut_versions.clear();\n        return;',
                  '        texture_uploads.clear(), surface_loads.clear(), lut_drop_pending();\n        return;')
    source = once(source, '    if (batch.empty() && texture_uploads.empty() && surface_loads.empty() && depth_clears.empty() && !lut_upload)\n',
                  '    if (batch.empty() && texture_uploads.empty() && surface_loads.empty() && depth_clears.empty() && !lut_upload &&\n'
                  '        lut_versions.empty())\n')
    # a new batch starts: its first draws read the table texture that's current now
    return once(source, '    lut_free.insert(lut_free.end(), lut_busy.begin(), lut_busy.end());\n    lut_busy.clear();\n',
                '    ++lut_batch;\n    if (lut_current) lut_current->used = lut_batch;\n')


def gpu_vertex_buffer(source):
    """One vertex buffer kept across batches instead of one created and released per batch. Each
    upload cycles it (SDL hands out a backing buffer no earlier batch still reads, and reuses those
    once the GPU is done with them), so the GPU sees the same data as before."""
    source = once(source, 'SDL_GPUTransferBuffer *batch_upload = nullptr;\n',
                  'SDL_GPUTransferBuffer *batch_upload = nullptr;\n'
                  'SDL_GPUBuffer *batch_vertices = nullptr;\nuint32_t vertex_capacity = 0;\n')
    source = once(source, '''        SDL_GPUBufferCreateInfo bi{SDL_GPU_BUFFERUSAGE_VERTEX, uint32_t(vbytes), 0};
        *vbuf = SDL_CreateGPUBuffer(dev, &bi);
        if (!*vbuf) out_of_gpu_memory(), *vbuf = SDL_CreateGPUBuffer(dev, &bi);
        if (*vbuf) { // otherwise this batch isn't drawn
            SDL_GPUTransferBufferLocation src{tb, uint32_t(vert_at)};
            SDL_GPUBufferRegion dst{*vbuf, 0, uint32_t(vbytes)};
            SDL_UploadToGPUBuffer(copy, &src, &dst, false);
        }''', '''        if (vbytes > vertex_capacity) {
            SDL_GPUBufferCreateInfo bi{SDL_GPU_BUFFERUSAGE_VERTEX, batch_capacity(vbytes), 0};
            SDL_GPUBuffer *larger = SDL_CreateGPUBuffer(dev, &bi);
            if (!larger) out_of_gpu_memory(), larger = SDL_CreateGPUBuffer(dev, &bi);
            if (larger) {
                if (batch_vertices) SDL_ReleaseGPUBuffer(dev, batch_vertices);
                batch_vertices = larger, vertex_capacity = bi.size;
            }
        }
        if (vbytes <= vertex_capacity) { // otherwise this batch isn't drawn
            *vbuf = batch_vertices;
            SDL_GPUTransferBufferLocation src{tb, uint32_t(vert_at)};
            SDL_GPUBufferRegion dst{*vbuf, 0, uint32_t(vbytes)};
            SDL_UploadToGPUBuffer(copy, &src, &dst, true);
        }''')
    return once(source, '    if (vbuf) SDL_ReleaseGPUBuffer(dev, vbuf);\n    batch.clear();\n', '    batch.clear();\n')



def gpu_opaque_variant(source, shader_path):
    """Draws with the alpha test off use a copy of the fragment shader without its discard
    (src/sm3dl_pica_variants.inc, tools/pica_variants.py). With a discard anywhere in the shader,
    Adreno runs the depth test after shading, so hidden fragments got the whole shader too. The
    discard never runs with the alpha test off, so the result is the same. In 1-1 that took GPU time
    from about 995 to about 850 ms a second."""
    import hashlib
    from pathlib import Path
    inc = Path(__file__).resolve().parent.parent / 'src' / 'sm3dl_pica_variants.inc'
    recorded = inc.read_text(encoding='utf-8').splitlines()[1].split()[-1]
    actual = hashlib.sha256(Path(shader_path).read_bytes()).hexdigest()
    if recorded != actual:
        raise ValueError(f'{inc} was built from another pica.frag; run tools/pica_variants.py again')
    source = once(source, '#include "sm3dl_lcd.inc"\n', '#include "sm3dl_lcd.inc"\n#include "sm3dl_pica_variants.inc"\n')
    source = once(source, 'stencil_zfail, stencil_zpass, stencil_read, stencil_write, has_depth, wdepth, pad[2];',
                  'stencil_zfail, stencil_zpass, stencil_read, stencil_write, has_depth, wdepth, opaque, pad[1];')
    source = once(source, 'SDL_GPUShader *vs_pica, *fs_pica, *fs_pica_wdepth, *vs_full, *fs_blit;',
                  'SDL_GPUShader *fs_pica_opaque = nullptr, *fs_pica_opaque_wdepth = nullptr; // no alpha test\n'
                  'SDL_GPUShader *vs_pica, *fs_pica, *fs_pica_wdepth, *vs_full, *fs_blit;')
    source = once(source, '    info.vertex_shader = vs_pica, info.fragment_shader = k.wdepth ? fs_pica_wdepth : fs_pica;\n',
                  '    info.vertex_shader = vs_pica, info.fragment_shader = k.wdepth ? fs_pica_wdepth : fs_pica;\n'
                  '    if (k.opaque && fs_pica_opaque && fs_pica_opaque_wdepth)\n'
                  '        info.fragment_shader = k.wdepth ? fs_pica_opaque_wdepth : fs_pica_opaque;\n')
    source = once(source, '    if (!vs_pica || !fs_pica || !fs_pica_wdepth || !vs_full || !fs_blit) return false;\n',
                  '    if (!vs_pica || !fs_pica || !fs_pica_wdepth || !vs_full || !fs_blit) return false;\n'
                  '    fs_pica_opaque = make_shader(SM3DL_pica_opaque_frag, sizeof SM3DL_pica_opaque_frag,\n'
                  '                                 SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 1);\n'
                  '    fs_pica_opaque_wdepth = make_shader(SM3DL_pica_opaque_wdepth_frag, sizeof SM3DL_pica_opaque_wdepth_frag,\n'
                  '                                        SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 1);\n')
    return once(source, '    k.wdepth = k.has_depth && wbuffer; // the shader writes the depth (see pica.frag)\n',
                '    k.wdepth = k.has_depth && wbuffer; // the shader writes the depth (see pica.frag)\n'
                '    k.opaque = (u.misc[2] & 8) == 0; // no alpha test: the shader without its discard\n')


SPEC_RUNTIME = r'''
// ---- PICA fragment shader variants (src/sm3dl_pica_spec.inc, tools/pica_spec.py) ----
// Each draw's setup (sm3dl_pica_spec_key) picks a variant: the specialised shader with that setup
// written into its spec constants' default values, made the first time a pipeline needs it. The
// driver folds the constants, so a variant only runs the stages, lights and table reads its draws
// use. Variant 0 is the uber shader (SM3DL_PICA_SPEC=0, or if a variant can't be made).
struct PicaSpecBlob {
    const uint32_t *words;
    size_t count;
    std::vector<uint32_t> at; // per constant: the word that holds its default value
};
struct PicaSpecVariant {
    std::array<int32_t, SM3DL_PICA_SPEC_COUNT> key{};
    SDL_GPUShader *fs[4] = {}; // [opaque * 2 + wdepth]
    bool failed[4] = {};
};
std::mutex pica_spec_lock;
std::vector<PicaSpecVariant> pica_spec_variants(1);
std::unordered_map<std::string, uint32_t> pica_spec_ids;
const bool pica_spec_on = [] {
    const char *e = std::getenv("SM3DL_PICA_SPEC");
    return !(e && e[0] == '0');
}();
const bool pica_spec_log = std::getenv("SM3DL_FPS") != nullptr;

// where each spec constant's default value sits (OpDecorate SpecId, then OpSpecConstant)
PicaSpecBlob pica_spec_blob(const uint32_t *words, size_t count) {
    PicaSpecBlob b{words, count, std::vector<uint32_t>(SM3DL_PICA_SPEC_COUNT, 0)};
    std::unordered_map<uint32_t, uint32_t> spec_of; // result id -> SpecId
    for (size_t i = 5; i < count;) {
        const uint32_t n = words[i] >> 16, op = words[i] & 0xFFFF;
        if (n == 0) break;
        if (op == 71 && n >= 4 && words[i + 2] == 1) spec_of[words[i + 1]] = words[i + 3]; // OpDecorate SpecId
        if (op == 50 && n == 4) { // OpSpecConstant type id value
            auto it = spec_of.find(words[i + 2]);
            if (it != spec_of.end() && it->second < SM3DL_PICA_SPEC_COUNT) b.at[it->second] = uint32_t(i + 3);
        }
        i += n;
    }
    for (uint32_t w : b.at)
        if (!w) b.count = 0; // a constant is missing: unusable
    if (!b.count) LOG("spec: a shader blob lacks its constants, using the uber shader");
    return b;
}

uint32_t pica_spec_variant(const FragUniforms &u) {
    if (!pica_spec_on) return 0;
    std::array<int32_t, SM3DL_PICA_SPEC_COUNT> key;
    sm3dl_pica_spec_key(u, key.data());
    std::string bytes(reinterpret_cast<const char *>(key.data()), sizeof key);
    std::lock_guard lk(pica_spec_lock);
    auto [it, fresh] = pica_spec_ids.try_emplace(std::move(bytes), uint32_t(pica_spec_variants.size()));
    if (fresh) {
        pica_spec_variants.emplace_back().key = key;
        if (pica_spec_log) {
            char text[SM3DL_PICA_SPEC_COUNT * 12];
            size_t at = 0;
            for (int i = 0; i < SM3DL_PICA_SPEC_COUNT && at + 12 < sizeof text; i++)
                at += size_t(std::snprintf(text + at, sizeof text - at, i ? ",%d" : "%d", key[size_t(i)]));
            LOG("spec: variant %u key %s", it->second, text);
        }
    }
    return it->second;
}

// the fragment shader for a pipeline; uber picks the uber shader whatever the key says
SDL_GPUShader *pica_fragment(const PipelineKey &k, bool uber = false) {
    if (uber) return k.wdepth ? fs_pica_wdepth : fs_pica;
    SDL_GPUShader *base = k.wdepth ? fs_pica_wdepth : fs_pica;
    if (k.opaque && fs_pica_opaque && fs_pica_opaque_wdepth) base = k.wdepth ? fs_pica_opaque_wdepth : fs_pica_opaque;
    if (!k.spec) return base;
    static const PicaSpecBlob blobs[4] = {
        pica_spec_blob(SM3DL_pica_spec, sizeof SM3DL_pica_spec / 4),
        pica_spec_blob(SM3DL_pica_spec_wdepth, sizeof SM3DL_pica_spec_wdepth / 4),
        pica_spec_blob(SM3DL_pica_spec_opaque, sizeof SM3DL_pica_spec_opaque / 4),
        pica_spec_blob(SM3DL_pica_spec_opaque_wdepth, sizeof SM3DL_pica_spec_opaque_wdepth / 4)};
    const int form = (k.opaque ? 2 : 0) + (k.wdepth ? 1 : 0);
    std::lock_guard lk(pica_spec_lock);
    if (k.spec >= pica_spec_variants.size()) return base;
    PicaSpecVariant &v = pica_spec_variants[k.spec];
    if (!v.fs[form] && !v.failed[form]) {
        const PicaSpecBlob &b = blobs[form];
        if (!b.count) {
            v.failed[form] = true;
            return base;
        }
        std::vector<uint32_t> words(b.words, b.words + b.count);
        for (int i = 0; i < SM3DL_PICA_SPEC_COUNT; i++) words[b.at[size_t(i)]] = uint32_t(v.key[size_t(i)]);
        SDL_GPUShaderCreateInfo info{};
        info.code = reinterpret_cast<const Uint8 *>(words.data()), info.code_size = words.size() * 4;
        info.entrypoint = "main";
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        info.num_samplers = 4;
        info.num_uniform_buffers = 1;
        v.fs[form] = SDL_CreateGPUShader(dev, &info);
        if (!v.fs[form]) {
            v.failed[form] = true;
            LOG("spec: variant %u: %s", k.spec, SDL_GetError());
        }
    }
    return v.fs[form] ? v.fs[form] : base;
}

'''


SPEC_ASYNC = r'''
SDL_GPUGraphicsPipeline *pipeline_now(const PipelineKey &k) {
    std::string key(reinterpret_cast<const char *>(&k), sizeof k);
    auto it = pipelines.find(key);
    if (it != pipelines.end()) return it->second;
    int64_t t0 = now_ns();
    SDL_GPUGraphicsPipeline *p = pipeline_build(k);
    pipelines[key] = p;
    costs.pipelines++, costs.pipeline_ns += now_ns() - t0;
    return p;
}

// A variant pipeline takes Turnip about 100 ms to build (the whole template goes through the
// compiler before the constants fold away), so variants are built on a worker thread and a draw
// uses the uber shader's pipeline until its variant is ready. Both give the same picture.
// SM3DL_PICA_SPEC=sync builds them on the spot instead.
const bool pica_spec_async = [] {
    const char *e = std::getenv("SM3DL_PICA_SPEC");
    return !(e && std::strcmp(e, "sync") == 0);
}();
std::mutex pica_spec_jobs_lock;
std::condition_variable pica_spec_jobs_wake;
std::deque<PipelineKey> pica_spec_jobs;
std::unordered_set<std::string> pica_spec_queued;
std::unordered_map<std::string, SDL_GPUGraphicsPipeline *> pica_spec_built; // by the worker, not yet taken
std::unordered_map<std::string, SDL_GPUGraphicsPipeline *> pica_spec_live;  // command threads (they take turns)
uint64_t pica_spec_built_count = 0, pica_spec_build_ns = 0;

void pica_spec_worker() {
    for (;;) {
        PipelineKey k;
        {
            std::unique_lock lk(pica_spec_jobs_lock);
            pica_spec_jobs_wake.wait(lk, [] { return !pica_spec_jobs.empty(); });
            k = pica_spec_jobs.front();
            pica_spec_jobs.pop_front();
        }
        const int64_t t0 = now_ns();
        SDL_GPUGraphicsPipeline *p = pipeline_build(k);
        const int64_t t = now_ns() - t0;
        std::lock_guard lk(pica_spec_jobs_lock);
        pica_spec_built[std::string(reinterpret_cast<const char *>(&k), sizeof k)] = p;
        pica_spec_built_count++, pica_spec_build_ns += uint64_t(t);
        if (pica_spec_log && (pica_spec_built_count & 31) == 0)
            LOG("spec: %llu variant pipelines built in the background, %.0f ms each on average, %zu waiting",
                (unsigned long long)pica_spec_built_count, pica_spec_build_ns / 1e6 / double(pica_spec_built_count),
                pica_spec_jobs.size());
    }
}

SDL_GPUGraphicsPipeline *pipeline(const PipelineKey &k) {
    if (!k.spec || !pica_spec_async) return pipeline_now(k);
    std::string key(reinterpret_cast<const char *>(&k), sizeof k);
    auto it = pica_spec_live.find(key);
    if (it != pica_spec_live.end()) return it->second;
    {
        std::lock_guard lk(pica_spec_jobs_lock);
        auto b = pica_spec_built.find(key);
        if (b != pica_spec_built.end()) {
            SDL_GPUGraphicsPipeline *p = b->second;
            pica_spec_built.erase(b);
            pica_spec_live[key] = p;
            return p;
        }
        if (pica_spec_queued.insert(key).second) {
            static std::once_flag started;
            std::call_once(started, [] { std::thread(pica_spec_worker).detach(); });
            pica_spec_jobs.push_back(k);
            pica_spec_jobs_wake.notify_one();
        }
    }
    PipelineKey base = k;
    base.spec = 0;
    return pipeline_now(base);
}
'''


def gpu_spec_variants(source, shader_path):
    """Fragment shader variants per draw setup (tools/pica_spec.py). On the Frame the uber shader
    was about 85% of GPU time in 1-1; each draw now gets a shader with only what its setup uses."""
    import hashlib
    from pathlib import Path
    inc = Path(__file__).resolve().parent.parent / 'src' / 'sm3dl_pica_spec.inc'
    recorded = inc.read_text(encoding='utf-8').splitlines()[1].split()[-1]
    actual = hashlib.sha256(Path(shader_path).read_bytes()).hexdigest()
    if recorded != actual:
        raise ValueError(f'{inc} was built from another pica.frag; run tools/pica_spec.py again')
    source = once(source, 'static_assert(sizeof(FragUniforms) == 1600, "must match the shader\'s uniform block");\n',
                  'static_assert(sizeof(FragUniforms) == 1600, "must match the shader\'s uniform block");\n'
                  '#include "sm3dl_pica_spec.inc"\n')
    source = once(source, '#include <memory>\n',
                  '#include <memory>\n#include <condition_variable>\n#include <mutex>\n#include <thread>\n')
    source = once(source, 'stencil_zfail, stencil_zpass, stencil_read, stencil_write, has_depth, wdepth, opaque, pad[1];\n',
                  'stencil_zfail, stencil_zpass, stencil_read, stencil_write, has_depth, wdepth, opaque, pad[1];\n'
                  '    uint32_t spec; // fragment shader variant (pica_spec_variant), 0: the uber shader\n')
    # pipeline() becomes pipeline_build() (no cache) plus pipeline_now() (the cache, as before) and
    # pipeline(), which builds variant pipelines on a worker thread (SPEC_ASYNC)
    source = once(source, 'SDL_GPUGraphicsPipeline *pipeline(const PipelineKey &k) {\n'
                          '    std::string key(reinterpret_cast<const char *>(&k), sizeof k);\n'
                          '    auto it = pipelines.find(key);\n'
                          '    if (it != pipelines.end()) return it->second;\n'
                          '    int64_t t0 = now_ns();\n',
                  SPEC_RUNTIME + 'SDL_GPUGraphicsPipeline *pipeline_build(const PipelineKey &k) {\n')
    source = once(source, '    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(dev, &info);\n'
                          '    if (!p) fatal("GPU pipeline: %s", SDL_GetError());\n'
                          '    pipelines[key] = p;\n'
                          '    costs.pipelines++, costs.pipeline_ns += now_ns() - t0;\n'
                          '    return p;\n}\n',
                  '    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(dev, &info);\n'
                  '    if (!p) fatal("GPU pipeline: %s", SDL_GetError());\n'
                  '    return p;\n}\n' + SPEC_ASYNC)
    source = once(source, '    info.vertex_shader = vs_pica, info.fragment_shader = k.wdepth ? fs_pica_wdepth : fs_pica;\n'
                          '    if (k.opaque && fs_pica_opaque && fs_pica_opaque_wdepth)\n'
                          '        info.fragment_shader = k.wdepth ? fs_pica_opaque_wdepth : fs_pica_opaque;\n',
                  '    info.vertex_shader = vs_pica, info.fragment_shader = pica_fragment(k);\n')
    return once(source, '    k.opaque = (u.misc[2] & 8) == 0; // no alpha test: the shader without its discard\n',
                '    k.opaque = (u.misc[2] & 8) == 0; // no alpha test: the shader without its discard\n'
                '    k.spec = pica_spec_variant(u);\n')
