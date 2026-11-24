#pragma once

// std::atomic wait/notify for the vertex workers in pica.cpp. C++20 has them,
// but the Steam Frame build's libstdc++ (GCC 10, sniper) doesn't, so there it's
// a short spin and then a Linux futex on the value's low 32 bits. A change in
// the high bits only can't happen for the counters this waits on.
#include <atomic>
#include <version>

#if defined(__cpp_lib_atomic_wait)
template<class T>
inline void sm3dl_atomic_wait(const std::atomic<T> &a, T old, std::memory_order order) {
    a.wait(old, order);
}
template<class T>
inline void sm3dl_atomic_notify_one(std::atomic<T> &a) {
    a.notify_one();
}
#elif defined(__linux__)
#include <cstdint>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

template<class T>
inline uint32_t *sm3dl_futex_word(const std::atomic<T> &a) {
    static_assert(sizeof(std::atomic<T>) == sizeof(T) && sizeof(T) >= 4, "futex needs a plain 32/64-bit atomic");
    // Little-endian: the low word is at the start.
    return reinterpret_cast<uint32_t *>(const_cast<std::atomic<T> *>(&a));
}
template<class T>
inline void sm3dl_atomic_wait(const std::atomic<T> &a, T old, std::memory_order order) {
    for (int spin = 0; spin < 128; ++spin) {
        if (a.load(order) != old) return;
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    while (a.load(order) == old)
        syscall(SYS_futex, sm3dl_futex_word(a), FUTEX_WAIT_PRIVATE, uint32_t(uint64_t(old)), nullptr, nullptr, 0);
}
template<class T>
inline void sm3dl_atomic_notify_one(std::atomic<T> &a) {
    syscall(SYS_futex, sm3dl_futex_word(a), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
#else
#error "no atomic wait for this standard library"
#endif

// Spin for up to spin_ns, then sleep. `sleepers` counts the threads asleep on `a`, so a notifier
// can skip the system call while the waiter is still spinning (sm3dl_wake). Both sides use
// seq_cst, so either the notifier sees the sleeper or the sleeper sees the new value.
#include <chrono>
#include <cstdint>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

inline void sm3dl_cpu_relax() {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#endif
}

template<class T>
inline void sm3dl_spin_wait(const std::atomic<T> &a, T old, std::atomic<int> &sleepers, int64_t spin_ns) {
    if (a.load(std::memory_order_acquire) != old) return;
    if (spin_ns > 0) {
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 1;; ++i) {
            sm3dl_cpu_relax();
            if (a.load(std::memory_order_acquire) != old) return;
            if ((i & 31) == 0 && std::chrono::steady_clock::now() - start >= std::chrono::nanoseconds(spin_ns)) break;
        }
    }
    sleepers.fetch_add(1, std::memory_order_seq_cst);
    while (a.load(std::memory_order_seq_cst) == old) sm3dl_atomic_wait(a, old, std::memory_order_seq_cst);
    sleepers.fetch_sub(1, std::memory_order_relaxed);
}

// after changing `a` with a seq_cst operation
template<class T>
inline void sm3dl_wake(std::atomic<T> &a, std::atomic<int> &sleepers) {
    if (sleepers.load(std::memory_order_seq_cst)) sm3dl_atomic_notify_one(a);
}
