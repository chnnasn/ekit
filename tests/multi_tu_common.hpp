#pragma once
// Shared declarations for Multi-TU ODR verification (tests/multi_tu_a.cpp & multi_tu_b.cpp).

#include <ekit/ekit.hpp>
#include <ekit/version.hpp>
#include <ekit/config.hpp>
#include <ekit/concepts.hpp>
#include <ekit/diagnostics.hpp>

#include <cstddef>
#include <string>

namespace ekit_multi_tu {

struct SharedPosition {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(SharedPosition);
};

struct SharedVelocity {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(SharedVelocity);
};

struct SharedLabel {
    std::string text;
    EKIT_COMPONENT(SharedLabel);
};

struct SharedActiveTag {
    EKIT_TAG(SharedActiveTag);
};

struct SharedConfig {
    float dt = 1.f;
    EKIT_RESOURCE(SharedConfig);
};

using AssertFailFn = void (*)(const char*, const char*, const char*, int) noexcept;

struct TuBResult {
    ekit::ComponentTypeId pos_id = ekit::kInvalidComponentTypeId;
    ekit::ComponentTypeId vel_id = ekit::kInvalidComponentTypeId;
    ekit::ComponentTypeId label_id = ekit::kInvalidComponentTypeId;
    ekit::ResourceTypeId config_id = ekit::kInvalidResourceTypeId;
    std::size_t moved_count = 0;
    bool validator_ok = false;
    std::size_t profile_len = 0;
    ekit::VersionInfo version{};
    AssertFailFn assert_fail_fn = nullptr;
};

TuBResult RunFromTuB(ekit::World& world);

} // namespace ekit_multi_tu
