#pragma once

// Where the GPU command thread's time goes, for SM3DL_FPS (tools/frame_speed.py adds the
// counters to pica.cpp and gpu.cpp). One thread at a time runs command lists (gsp's gx_lock),
// so relaxed atomics are plenty.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>

namespace sm3dl_stats {

inline std::atomic<int64_t> cpu_ns{0};          // command thread CPU time inside command lists
inline std::atomic<int64_t> fork_ns{0};         // waking vertex workers
inline std::atomic<int64_t> join_ns{0};         // waiting for them after its own slice
inline std::atomic<int64_t> forks{0};           // parallel shading jobs
inline std::atomic<int64_t> serial_vertices{0}, parallel_vertices{0};
inline std::atomic<int64_t> assemble_ns{0};     // primitive assembly and triangle setup after shading
inline std::atomic<int64_t> texture_ns{0};      // texture lookups in draw setup
inline std::atomic<int64_t> flush_ns{0}, setup_flush_ns{0}; // all batch flushes, those inside draw setup
inline std::atomic<int64_t> flushes_lut{0}, flushes_read{0}, flushes_other{0};
inline std::atomic<int64_t> upload_ns{0}, record_ns{0}, submit_ns{0}, fence_ns{0}, fence_waits{0};
inline std::atomic<int64_t> lut_swaps{0};     // draws that switch to other lighting or fog tables
inline std::atomic<int64_t> lut_uploads{0};   // table contents new to the texture cache
inline int flush_reason = 0; // 1: a lighting or fog table changed, 2: a CPU read of drawn memory
inline bool in_setup = false;

inline int64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline int64_t thread_cpu() {
// MinGW defines the clock but has it in winpthreads, which this static build doesn't link: the
// CPU column reads 0 on Windows, where these counters aren't used
#if defined(CLOCK_THREAD_CPUTIME_ID) && !defined(_WIN32)
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
#else
    return 0;
#endif
}

} // namespace sm3dl_stats
