#pragma once

// Force-included into the C++ sources of the Steam Frame build. The sniper
// sysroot's libstdc++ is GCC 10's, which predates a few C++20 library pieces
// the runtime uses. Each shim only applies when the library lacks it.
#ifdef __cplusplus
#include <version>
#include <cstring>
#include <type_traits>

#ifndef __cpp_lib_bit_cast
namespace std {
template<class To, class From>
constexpr To bit_cast(const From &from) noexcept {
    static_assert(sizeof(To) == sizeof(From) && is_trivially_copyable_v<To> && is_trivially_copyable_v<From>);
    return __builtin_bit_cast(To, from);
}
} // namespace std
#endif
#endif
