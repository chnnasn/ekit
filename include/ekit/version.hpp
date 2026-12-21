#pragma once
// ekit - version.hpp
//
// Compile-time and runtime library version metadata for ekit.

#define EKIT_VERSION_MAJOR 1
#define EKIT_VERSION_MINOR 0
#define EKIT_VERSION_PATCH 0
#define EKIT_VERSION_STRING "1.0.0"
#define EKIT_VERSION_NUMBER \
    ((EKIT_VERSION_MAJOR * 10000) + (EKIT_VERSION_MINOR * 100) + EKIT_VERSION_PATCH)

namespace ekit {

struct VersionInfo {
    int major = EKIT_VERSION_MAJOR;
    int minor = EKIT_VERSION_MINOR;
    int patch = EKIT_VERSION_PATCH;
    const char* string = EKIT_VERSION_STRING;

    constexpr int Number() const noexcept {
        return major * 10000 + minor * 100 + patch;
    }

    constexpr bool operator==(const VersionInfo& other) const noexcept {
        return major == other.major && minor == other.minor && patch == other.patch;
    }
};

inline constexpr VersionInfo kVersion{
    EKIT_VERSION_MAJOR,
    EKIT_VERSION_MINOR,
    EKIT_VERSION_PATCH,
    EKIT_VERSION_STRING
};

inline constexpr VersionInfo GetVersion() noexcept {
    return kVersion;
}

} // namespace ekit
