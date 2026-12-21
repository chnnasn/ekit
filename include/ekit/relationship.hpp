#pragma once
// ekit - relationship.hpp
//
// Entity Relationships / Scene Hierarchy built on explicit Sparse components
// (Parent and Children).
//
//   ekit::Hierarchy::RegisterHierarchy(world);
//   ekit::Hierarchy::SetParent(world, child, parent);
//   ekit::Hierarchy::ForEachDescendant(world, root, [](Entity e, std::size_t depth) { ... });
//   ekit::Hierarchy::DestroyHierarchy(world, root);

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "world.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Built-in Hierarchy Components
// ---------------------------------------------------------------------------

struct Parent {
    Entity entity{};
    EKIT_COMPONENT(Parent);
};

struct Children {
    std::vector<Entity> entities;
    EKIT_COMPONENT(Children);
};

enum class DestroyHierarchyPolicy : std::uint8_t {
    DestroySubtree,
    OrphanChildren
};

// ---------------------------------------------------------------------------
// Hierarchy Operations (stateless utility operating on World)
// ---------------------------------------------------------------------------

class Hierarchy {
public:
    // Explicitly registers Parent and Children as Sparse components. Idempotent.
    static inline void RegisterHierarchy(World& world) {
        world.RegisterSparseComponent<Parent>();
        world.RegisterSparseComponent<Children>();
    }

    // Attaches `child` under `parent`.
    // - Validates both entities are alive and `child != parent`.
    // - Prevents cycles by walking `parent`'s ancestor chain; throws
    //   std::logic_error without modifying the hierarchy if a cycle would form
    //   or if a pre-existing cycle prevents reaching a root.
    // - Strong exception safety: if adding/updating Parent or Children throws
    //   (e.g. during an active visit or OOM), rolls back cleanly leaving the
    //   previous hierarchy intact.
    static inline void SetParent(World& world, Entity child, Entity parent) {
        // Explicit registration check up front (throws EkitException if unregistered).
        (void)world.GetComponentTypeId<Parent>();
        (void)world.GetComponentTypeId<Children>();

        if (!world.IsAlive(child)) {
            throw EkitException("ekit::Hierarchy::SetParent: child entity is invalid or dead.");
        }
        if (!world.IsAlive(parent)) {
            throw EkitException("ekit::Hierarchy::SetParent: parent entity is invalid or dead.");
        }
        if (child == parent) {
            throw std::logic_error(
                "ekit::Hierarchy::SetParent: cannot set an entity as its own parent (cycle detected).");
        }

        const Parent* existing_parent = world.TryGet<Parent>(child);
        if (existing_parent != nullptr && existing_parent->entity == parent) {
            return; // idempotent
        }
        const bool had_parent = (existing_parent != nullptr);
        const Entity old_parent = had_parent ? existing_parent->entity : Entity::Null;

        // Cycle prevention: walk ancestors of `parent` until reaching a root.
        const std::size_t max_steps = world.GetAliveEntityCount() + 1;
        bool reached_root = false;
        Entity cursor = parent;
        for (std::size_t steps = 0; steps < max_steps; ++steps) {
            if (cursor == child) {
                throw std::logic_error(
                    "ekit::Hierarchy::SetParent: cycle detected (child is already an ancestor of parent).");
            }
            const Parent* p = world.TryGet<Parent>(cursor);
            if (p == nullptr || !world.IsAlive(p->entity)) {
                reached_root = true;
                break;
            }
            cursor = p->entity;
        }
        if (!reached_root) {
            throw std::logic_error(
                "ekit::Hierarchy::SetParent: pre-existing cycle detected in ancestor chain of parent.");
        }

        // Step 1: Attach `child` to `parent`'s Children list first so any OOM
        // or active-visit failure occurs before touching `old_parent` or `child`.
        bool added_new_children_comp = false;
        if (Children* list = world.TryGet<Children>(parent)) {
            list->entities.push_back(child);
        } else {
            Children fresh;
            fresh.entities.push_back(child);
            world.Add<Children>(parent, std::move(fresh));
            added_new_children_comp = true;
        }

        auto rollback_new_parent = [&]() {
            if (added_new_children_comp) {
                world.Remove<Children>(parent);
            } else if (Children* list = world.TryGet<Children>(parent);
                       list != nullptr && !list->entities.empty()) {
                list->entities.pop_back();
            }
        };

        // Step 2: Set `child`'s Parent component.
        try {
            world.Set<Parent>(child, Parent{parent});
        } catch (...) {
            rollback_new_parent();
            throw;
        }

        // Step 3: Detach `child` from `old_parent`'s Children list. If removing
        // an emptied Children component throws (e.g. active visit), roll back
        // both Step 2 and Step 1 so the entire operation is atomic.
        if (had_parent && world.IsAlive(old_parent)) {
            if (Children* old_list = world.TryGet<Children>(old_parent)) {
                auto& vec = old_list->entities;
                const auto count_remaining = static_cast<std::size_t>(
                    std::count_if(vec.begin(), vec.end(),
                                  [child](Entity e) { return e != child; }));
                if (count_remaining == 0) {
                    try {
                        world.Remove<Children>(old_parent);
                    } catch (...) {
                        // Restore child's Parent in-place (noexcept POD write)
                        // and revert new parent's Children list.
                        world.Get<Parent>(child).entity = old_parent;
                        rollback_new_parent();
                        throw;
                    }
                } else {
                    vec.erase(std::remove(vec.begin(), vec.end(), child), vec.end());
                }
            }
        }
    }

    // Detaches `child` from its current parent (if any) and removes its Parent component.
    // Consistent with GetParent/DestroyHierarchy: safe no-op when dead or unregistered.
    static inline void RemoveParent(World& world, Entity child) {
        if (!world.IsAlive(child) || !world.IsComponentRegistered<Parent>()) {
            return;
        }
        const Parent* p = world.TryGet<Parent>(child);
        if (p == nullptr) {
            return;
        }
        const Entity old_parent = p->entity;
        // Remove Parent first so an active-visit structural guard throws before
        // mutating old_parent's Children list.
        world.Remove<Parent>(child);
        if (world.IsComponentRegistered<Children>()) {
            DetachChildFromParentList(world, child, old_parent);
        }
    }

    // Returns `child`'s parent entity, or Entity::Null if none, dead, or unregistered.
    static inline Entity GetParent(const World& world, Entity child) {
        if (!world.IsAlive(child) || !world.IsComponentRegistered<Parent>()) {
            return Entity::Null;
        }
        const Parent* p = world.TryGet<Parent>(child);
        if (p == nullptr || !world.IsAlive(p->entity)) {
            return Entity::Null;
        }
        return p->entity;
    }

    // Returns a read-only span of direct children of `parent` (empty if none).
    static inline std::span<const Entity> GetChildren(const World& world, Entity parent) {
        if (!world.IsAlive(parent) || !world.IsComponentRegistered<Children>()) {
            return {};
        }
        const Children* ch = world.TryGet<Children>(parent);
        if (ch == nullptr) {
            return {};
        }
        return std::span<const Entity>(ch->entities.data(), ch->entities.size());
    }

    // Visits every alive direct child of `parent` in order.
    // Snapshots children before invoking `fn` so callback reparenting/removal
    // cannot invalidate the span or cause use-after-free.
    template<typename Fn>
    static void ForEachChild(const World& world, Entity parent, Fn&& fn) {
        static_assert(std::is_invocable_v<Fn&, Entity>,
                      "ekit::Hierarchy::ForEachChild: callback must accept (Entity).");
        const auto span = GetChildren(world, parent);
        if (span.empty()) {
            return;
        }
        constexpr std::size_t kInlineSnapshot = 16;
        if (span.size() <= kInlineSnapshot) {
            Entity snapshot[kInlineSnapshot];
            const std::size_t n = span.size();
            for (std::size_t i = 0; i < n; ++i) {
                snapshot[i] = span[i];
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (world.IsAlive(snapshot[i])) {
                    std::invoke(fn, snapshot[i]);
                }
            }
        } else {
            std::vector<Entity> snapshot(span.begin(), span.end());
            for (Entity child : snapshot) {
                if (world.IsAlive(child)) {
                    std::invoke(fn, child);
                }
            }
        }
    }

    // Depth-first pre-order traversal of all descendants of `root`.
    // Depth is 1 for direct children of `root`, 2 for grandchildren, etc.
    // Callback may accept (Entity descendant, std::size_t depth) or (Entity descendant).
    // Tracks visited entities to guard against corrupt cycles or callback reparenting.
    template<typename Fn>
    static void ForEachDescendant(const World& world, Entity root, Fn&& fn) {
        static_assert(std::is_invocable_v<Fn&, Entity, std::size_t> ||
                          std::is_invocable_v<Fn&, Entity>,
                      "ekit::Hierarchy::ForEachDescendant: callback must accept "
                      "(Entity, std::size_t) or (Entity).");
        if (!world.IsAlive(root) || !world.IsComponentRegistered<Children>()) {
            return;
        }

        std::unordered_set<Entity> visited;
        visited.insert(root);

        std::vector<std::pair<Entity, std::size_t>> stack;
        const auto root_children = GetChildren(world, root);
        stack.reserve(root_children.size());
        for (std::size_t i = root_children.size(); i > 0; --i) {
            stack.emplace_back(root_children[i - 1], std::size_t{1});
        }

        while (!stack.empty()) {
            const auto [current, depth] = stack.back();
            stack.pop_back();
            if (!world.IsAlive(current) || !visited.insert(current).second) {
                continue;
            }
            if constexpr (std::is_invocable_v<Fn&, Entity, std::size_t>) {
                std::invoke(fn, current, depth);
            } else {
                std::invoke(fn, current);
            }
            if (!world.IsAlive(current)) {
                continue;
            }
            const auto kids = GetChildren(world, current);
            for (std::size_t i = kids.size(); i > 0; --i) {
                if (visited.find(kids[i - 1]) == visited.end()) {
                    stack.emplace_back(kids[i - 1], depth + 1);
                }
            }
        }
    }

    // Destroys `root` according to `policy`:
    // - Always detaches `root` from its own parent first.
    // - DestroySubtree: destroys all descendants bottom-up (children before parent).
    // - OrphanChildren: detaches direct children and destroys only `root`.
    static inline void DestroyHierarchy(
        World& world, Entity root,
        DestroyHierarchyPolicy policy = DestroyHierarchyPolicy::DestroySubtree) {
        if (!world.IsAlive(root)) {
            return;
        }

        // Detach `root` from its own parent first.
        RemoveParent(world, root);

        if (policy == DestroyHierarchyPolicy::OrphanChildren) {
            if (world.IsComponentRegistered<Children>()) {
                const auto span = GetChildren(world, root);
                std::vector<Entity> direct_children(span.begin(), span.end());
                for (Entity child : direct_children) {
                    if (world.IsAlive(child) && world.IsComponentRegistered<Parent>()) {
                        world.Remove<Parent>(child);
                    }
                }
            }
            world.Destroy(root);
            return;
        }

        // DestroySubtree: collect in pre-order (guarded against corrupt cycles),
        // then destroy in reverse order (bottom-up: leaves before parents).
        std::vector<Entity> order;
        std::unordered_set<Entity> visited;
        std::vector<Entity> stack;
        stack.push_back(root);

        while (!stack.empty()) {
            const Entity cur = stack.back();
            stack.pop_back();
            if (!world.IsAlive(cur) || !visited.insert(cur).second) {
                continue;
            }
            order.push_back(cur);
            const auto kids = GetChildren(world, cur);
            for (std::size_t i = kids.size(); i > 0; --i) {
                stack.push_back(kids[i - 1]);
            }
        }

        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            if (world.IsAlive(*it)) {
                world.Destroy(*it);
            }
        }
    }

    // Validates global hierarchy invariants across `world`:
    // - Every Parent link points to a live non-self parent whose Children list
    //   contains the child exactly once.
    // - Every Children entry points to a live non-self child whose Parent links
    //   back to that parent, with no duplicates.
    // - No cycles exist anywhere in the Parent graph.
    static inline bool ValidateHierarchy(const World& world) {
        const bool has_parent_reg = world.IsComponentRegistered<Parent>();
        const bool has_children_reg = world.IsComponentRegistered<Children>();
        if (!has_parent_reg && !has_children_reg) {
            return true;
        }

        bool valid = true;
        std::vector<Entity> parent_holders;

        world.ForEachEntity([&](Entity e) {
            if (!valid) {
                return;
            }
            if (has_parent_reg) {
                if (const Parent* p = world.TryGet<Parent>(e)) {
                    parent_holders.push_back(e);
                    if (!world.IsAlive(p->entity) || p->entity == e) {
                        valid = false;
                        return;
                    }
                    if (!has_children_reg) {
                        valid = false;
                        return;
                    }
                    const Children* parent_kids = world.TryGet<Children>(p->entity);
                    if (parent_kids == nullptr) {
                        valid = false;
                        return;
                    }
                    const auto matches = std::count(
                        parent_kids->entities.begin(), parent_kids->entities.end(), e);
                    if (matches != 1) {
                        valid = false;
                        return;
                    }
                }
            }
            if (has_children_reg) {
                if (const Children* ch = world.TryGet<Children>(e)) {
                    std::unordered_set<Entity> seen;
                    seen.reserve(ch->entities.size());
                    for (Entity child : ch->entities) {
                        if (!world.IsAlive(child) || child == e || !seen.insert(child).second) {
                            valid = false;
                            return;
                        }
                        if (!has_parent_reg) {
                            valid = false;
                            return;
                        }
                        const Parent* cp = world.TryGet<Parent>(child);
                        if (cp == nullptr || cp->entity != e) {
                            valid = false;
                            return;
                        }
                    }
                }
            }
        });

        if (!valid) {
            return false;
        }

        // Cycle detection via 3-color DFS (0 = unvisited, 1 = visiting, 2 = done).
        std::unordered_map<Entity, std::uint8_t> state;
        state.reserve(parent_holders.size());
        for (Entity start : parent_holders) {
            if (state[start] == 2) {
                continue;
            }
            std::vector<Entity> path;
            Entity cur = start;
            while (true) {
                auto& s = state[cur];
                if (s == 1) {
                    return false; // cycle detected
                }
                if (s == 2) {
                    break;
                }
                s = 1;
                path.push_back(cur);
                const Parent* p = world.TryGet<Parent>(cur);
                if (p == nullptr) {
                    break;
                }
                cur = p->entity;
            }
            for (Entity visited_node : path) {
                state[visited_node] = 2;
            }
        }

        return true;
    }

private:
    static inline void DetachChildFromParentList(World& world, Entity child, Entity old_parent) {
        if (!world.IsAlive(old_parent) || !world.IsComponentRegistered<Children>()) {
            return;
        }
        Children* ch = world.TryGet<Children>(old_parent);
        if (ch == nullptr) {
            return;
        }
        auto& vec = ch->entities;
        vec.erase(std::remove(vec.begin(), vec.end(), child), vec.end());
        if (vec.empty()) {
            world.Remove<Children>(old_parent);
        }
    }
};

} // namespace ekit
