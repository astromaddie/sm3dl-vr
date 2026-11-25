// Command lists on the Steam Frame's big core.
//
// Steam gives the game cpu3-7: four Cortex-A720s (cpu_capacity 855 and 803) and one Cortex-X4
// (cpu7, 1024). Logic waits on the command lists, so they're the serial path, and the scheduler
// left them on whichever core they started on while the vertex lanes spun on the X4 as often as
// not. While a guest thread runs a command list it's held on the biggest core, and the lanes stay
// off it. Outside a list every thread has the cores it had before. Threads started inside a list
// inherit the big core alone, so the lanes and the shader variant builder set their own cores.
//
// On by default; SM3DL_BIG_CORE=0 turns it off. The corrupt textures it seemed to cause (run c1)
// were SDL's memory defragmenting racing the game's uploads, which the placement only made more
// likely; the patched SDL doesn't defragment (tools/sdl_xr.py). SM3DL_BIG_CORE_FILE (diagnostic
// runs): on only while that file exists, looked at twice a second, so one run can measure both.
// Included by pica.cpp (tools/frame_speed.py, pica_big_core).
#pragma once

#include "log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#ifdef __linux__
#include <sched.h>
#endif

namespace sm3dl_big_core {
#ifdef __linux__
struct Cores {
    cpu_set_t all, big, rest;
    int big_cpu = -1;
};

// the allowed cores, and the one with the highest capacity if it's the only one that high
inline const Cores &cores() {
    static const Cores c = [] {
        Cores c{};
        CPU_ZERO(&c.all);
        CPU_ZERO(&c.big);
        CPU_ZERO(&c.rest);
        if (sched_getaffinity(0, sizeof c.all, &c.all) != 0 || CPU_COUNT(&c.all) < 3) return c;
        int best = -1, best_capacity = 0, second = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
            if (!CPU_ISSET(cpu, &c.all)) continue;
            char path[96];
            std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
            int capacity = 0;
            if (FILE *f = std::fopen(path, "r")) {
                if (std::fscanf(f, "%d", &capacity) != 1) capacity = 0;
                std::fclose(f);
            }
            if (capacity > best_capacity) second = best_capacity, best_capacity = capacity, best = cpu;
            else if (capacity > second) second = capacity;
        }
        if (best < 0 || best_capacity <= second) return c;
        c.big_cpu = best;
        CPU_SET(best, &c.big);
        c.rest = c.all;
        CPU_CLR(best, &c.rest);
        LOG("cpu: command lists go to cpu%d (capacity %d, the next is %d), the vertex lanes to the other %d cores",
            best, best_capacity, second, CPU_COUNT(&c.rest));
        return c;
    }();
    return c;
}

inline bool on() {
    static const char *file = std::getenv("SM3DL_BIG_CORE_FILE");
    static const bool setting = [] {
        const char *v = std::getenv("SM3DL_BIG_CORE");
        return !v || std::atoi(v) != 0;
    }();
    if (!file) return setting;
    static std::atomic<int64_t> checked{0};
    static std::atomic<bool> present{false};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - checked.load(std::memory_order_relaxed) > 500) {
        checked.store(now, std::memory_order_relaxed);
        std::error_code ec;
        const bool p = std::filesystem::exists(file, ec);
        if (p != present.exchange(p)) LOG("cpu: big core for command lists %s (%s)", p ? "on" : "off", file);
    }
    return present.load(std::memory_order_relaxed);
}

// run_command_list: held on the big core until the list is done
struct ListScope {
    bool placed = false;
    ListScope() {
        const Cores &c = cores();
        if (c.big_cpu >= 0 && on()) placed = sched_setaffinity(0, sizeof c.big, &c.big) == 0;
    }
    ~ListScope() {
        if (placed) sched_setaffinity(0, sizeof cores().all, &cores().all);
    }
    ListScope(const ListScope &) = delete;
    ListScope &operator=(const ListScope &) = delete;
};

// The cores the process has. A thread that's in a command list is held on one core, so its own
// mask isn't the answer (the vertex lanes are counted from inside the first list).
inline bool allowed(cpu_set_t &out) {
    if (CPU_COUNT(&cores().all) > 0) {
        out = cores().all;
        return true;
    }
    return sched_getaffinity(0, sizeof out, &out) == 0;
}

// A thread started from inside a command list inherits the big core alone. Background threads
// (the shader variant builder) call this first to get their cores back, off the big core.
inline void background_thread() {
    const Cores &c = cores();
    if (c.big_cpu >= 0) sched_setaffinity(0, sizeof c.all, on() ? &c.rest : &c.all);
}

// a vertex lane before it takes work: off the big core while lists go there (state: -1 unset)
inline void place_lane(int &state) {
    const Cores &c = cores();
    if (c.big_cpu < 0) return;
    const int want = on() ? 1 : 0;
    if (want == state) return;
    state = want;
    sched_setaffinity(0, sizeof c.all, want ? &c.rest : &c.all);
}
#else
struct ListScope {};
inline void place_lane(int &) {}
inline void background_thread() {}
#endif
} // namespace sm3dl_big_core
