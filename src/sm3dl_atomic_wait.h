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
