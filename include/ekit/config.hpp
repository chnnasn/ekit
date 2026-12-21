#pragma once
// ekit - config.hpp
//
// Compile-time feature toggles and assertion utilities.
// All diagnostic/validation toggles default to zero-overhead in Release builds.

#include <cstdio>
#include <cstdlib>

// Runtime assertions: enabled by default in Debug builds, compiled out under NDEBUG.
#ifndef EKIT_ENABLE_ASSERTS
#  ifdef NDEBUG
#    define EKIT_ENABLE_ASSERTS 0
#  else
#    define EKIT_ENABLE_ASSERTS 1
#  endif
#endif

// Scheduler profiling opt-in macro (0 = off by default, zero overhead).
#ifndef EKIT_ENABLE_PROFILING
#  define EKIT_ENABLE_PROFILING 0
#endif

// Extra runtime structural validation opt-in macro (0 = off by default).
#ifndef EKIT_ENABLE_VALIDATION
#  define EKIT_ENABLE_VALIDATION 0
#endif

namespace ekit {

inline constexpr bool kEnableAsserts = (EKIT_ENABLE_ASSERTS != 0);
inline constexpr bool kEnableProfiling = (EKIT_ENABLE_PROFILING != 0);
inline constexpr bool kEnableValidation = (EKIT_ENABLE_VALIDATION != 0);

namespace detail {

[[noreturn]] inline void AssertFail(const char* expr, const char* msg,
                                    const char* file, int line) noexcept {
    std::fprintf(stderr, "ekit assertion failed: (%s) - %s [%s:%d]\n",
                 expr ? expr : "", msg ? msg : "", file ? file : "<unknown>", line);
    std::fflush(stderr);
    std::abort();
}

} // namespace detail

} // namespace ekit

#if EKIT_ENABLE_ASSERTS
#  define EKIT_ASSERT(cond, msg)                                                                  \
       do {                                                                                       \
           if (!(cond)) {                                                                         \
               ::ekit::detail::AssertFail(#cond, (msg), __FILE__, __LINE__);                      \
           }                                                                                      \
       } while (false)
#else
#  define EKIT_ASSERT(cond, msg)                                                                  \
       do {                                                                                       \
           (void)sizeof(static_cast<bool>(cond));                                                 \
           (void)sizeof(msg);                                                                     \
       } while (false)
#endif
