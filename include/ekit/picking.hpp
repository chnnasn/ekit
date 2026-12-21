#pragma once

#include "world.hpp"

#include <cstdint>
#include <limits>
#include <vector>

namespace ekit {

// One table per picking pass. Retain the table alongside its GPU readback.
// IDs are local to this table, including when two frames are in flight.
class PickingMap {
public:
    using Id = std::int32_t;
    static constexpr Id Invalid = -1;

    explicit PickingMap(const World& world) : world_id_(world.WorldId()) {}

    void Reserve(std::size_t count) { entities_.reserve(count); }

    // Record a handle from the source World. Multiple draws can share the ID.
    [[nodiscard]] Id Add(Entity entity) {
        if (!entity) return Invalid;
        if (entities_.size() > (std::numeric_limits<Id>::max)()) {
            throw EkitException("ekit: picking IDs exhausted for this pass.");
        }
        const auto id = static_cast<Id>(entities_.size());
        entities_.push_back(entity);
        return id;
    }

    [[nodiscard]] Entity Resolve(const World& world, Id id) const {
        if (world.WorldId() != world_id_ || id < 0 ||
            static_cast<std::size_t>(id) >= entities_.size()) return Entity::Null;
        const auto entity = entities_[static_cast<std::size_t>(id)];
        return world.IsAlive(entity) ? entity : Entity::Null;
    }

private:
    std::uint64_t world_id_;
    std::vector<Entity> entities_;
};

} // namespace ekit
