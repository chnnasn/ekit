#pragma once
// ekit - diagnostics.hpp
//
// Diagnostics, profiling data structures, query plan explanation, and
// structural invariant validation for ekit Worlds.
//
// This header intentionally avoids including world.hpp directly so query.hpp,
// scheduler.hpp, and world.hpp can include it without circular dependencies.
// WorldValidator methods instantiate cleanly whenever World is complete.

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ekit {

class World;

// ---------------------------------------------------------------------------
// Scheduler Profiling Structures
// ---------------------------------------------------------------------------

struct SystemProfileEntry {
    std::string name;
    double last_ms = 0.0;
    double total_ms = 0.0;
    double max_ms = 0.0;
    std::uint64_t run_count = 0;
    std::uint64_t skip_count = 0;

    inline double AverageMs() const noexcept {
        return run_count > 0 ? total_ms / static_cast<double>(run_count) : 0.0;
    }
};

struct SchedulerProfile {
    std::vector<SystemProfileEntry> systems;
    double total_frame_ms = 0.0;
    std::uint64_t frames = 0;

    inline std::string FormatTable() const {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(3);

        const double avg_frame_ms =
            frames > 0 ? total_frame_ms / static_cast<double>(frames) : 0.0;
        oss << "SchedulerProfile (frames=" << frames
            << ", total=" << total_frame_ms << " ms"
            << ", avg=" << avg_frame_ms << " ms/frame)\n";

        if (systems.empty()) {
            oss << "  (no systems recorded)\n";
            return oss.str();
        }

        std::size_t name_width = std::size_t{6}; // "System"
        for (const auto& entry : systems) {
            name_width = (std::max)(name_width, entry.name.size());
        }
        name_width += 2;

        oss << std::left << std::setw(static_cast<int>(name_width)) << "System"
            << std::right << std::setw(11) << "Last(ms)"
            << std::setw(11) << "Avg(ms)"
            << std::setw(11) << "Max(ms)"
            << std::setw(12) << "Total(ms)"
            << std::setw(10) << "Runs"
            << std::setw(10) << "Skips" << '\n';

        oss << std::string(name_width + 65, '-') << '\n';

        for (const auto& entry : systems) {
            oss << std::left << std::setw(static_cast<int>(name_width)) << entry.name
                << std::right << std::setw(11) << entry.last_ms
                << std::setw(11) << entry.AverageMs()
                << std::setw(11) << entry.max_ms
                << std::setw(12) << entry.total_ms
                << std::setw(10) << entry.run_count
                << std::setw(10) << entry.skip_count << '\n';
        }
        return oss.str();
    }
};

// ---------------------------------------------------------------------------
// Query Explain Plan
// ---------------------------------------------------------------------------

struct QueryExplainPlan {
    std::vector<std::string> required;
    std::vector<std::string> excluded;
    std::vector<std::string> any_of;
    std::vector<std::string> optional;
    std::vector<std::string> changed;
    std::string driver;
    std::size_t matched_archetypes = 0;
    std::size_t candidate_entities = 0;
    bool has_predicate = false;
    bool has_enable_filter = false;

    inline std::string Format() const {
        auto format_list = [](const std::vector<std::string>& items) -> std::string {
            std::string out = "[";
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (i != 0) out += ", ";
                out += items[i];
            }
            out += "]";
            return out;
        };

        std::ostringstream oss;
        oss << "QueryExplainPlan:\n"
            << "  Required:           " << format_list(required) << '\n'
            << "  Excluded:           " << format_list(excluded) << '\n'
            << "  AnyOf:              " << format_list(any_of) << '\n'
            << "  Optional:           " << format_list(optional) << '\n'
            << "  Changed:            " << format_list(changed) << '\n'
            << "  Driver:             " << (driver.empty() ? "<none>" : driver) << '\n'
            << "  Matched Archetypes: " << matched_archetypes << '\n'
            << "  Candidate Entities: " << candidate_entities << '\n'
            << "  Has Predicate:      " << (has_predicate ? "true (not evaluated)" : "false") << '\n'
            << "  Has Enable Filter:  " << (has_enable_filter ? "true" : "false") << '\n';
        return oss.str();
    }
};

// ---------------------------------------------------------------------------
// World Structural Validation
// ---------------------------------------------------------------------------

struct ValidationIssue {
    std::string category;
    std::string message;
    Entity entity{};
};

struct ValidationReport {
    bool ok = true;
    std::vector<ValidationIssue> issues;

    inline void AddIssue(std::string category, std::string message, Entity entity = Entity::Null) {
        ok = false;
        issues.push_back(ValidationIssue{std::move(category), std::move(message), entity});
    }

    inline std::string Format() const {
        std::ostringstream oss;
        if (ok && issues.empty()) {
            oss << "ValidationReport: OK (0 issues)\n";
            return oss.str();
        }
        oss << "ValidationReport: FAILED (" << issues.size() << " issue"
            << (issues.size() == 1 ? "" : "s") << ")\n";
        for (const auto& issue : issues) {
            oss << "  [" << issue.category << "] ";
            if (issue.entity.IsValid()) {
                oss << "(entity=" << issue.entity.GetIndex()
                    << ", gen=" << issue.entity.GetGeneration() << ") ";
            }
            oss << issue.message << '\n';
        }
        return oss.str();
    }

    explicit operator bool() const noexcept { return ok; }
};

class WorldValidator {
public:
    // Validates all structural invariants of `world`:
    //   - Alive entity count, handle/generation consistency, and name maps
    //   - Entity <-> Archetype bidirectional row/column integrity
    //   - Archetype schema sorting, column sizes, alignment, and row uniqueness
    //   - Sparse storage membership, liveness, and uniqueness
    //   - Enableable component disabled-count consistency
    //   - Free-list integrity (when World exposes FreeList() & EntitySlotCount())
    template<typename WorldT = World>
        requires std::same_as<std::remove_cvref_t<WorldT>, World>
    static ValidationReport Validate(const WorldT& world) {
        ValidationReport report;
        const auto& archetypes = world.Archetypes();
        const auto& sparse_storages = world.SparseStorages();

        // 1. Alive entity set & handle/name/archetype forward references.
        std::vector<Entity> alive_entities;
        alive_entities.reserve(world.GetAliveEntityCount());
        std::unordered_set<EntityId> alive_indices;
        alive_indices.reserve(world.GetAliveEntityCount());

        world.ForEachEntity([&](Entity e) {
            alive_entities.push_back(e);
            if (!e.IsValid()) {
                report.AddIssue("entity", "Null/invalid entity encountered during alive iteration.", e);
                return;
            }
            const EntityId idx = e.GetIndex();
            if (idx == 0) {
                report.AddIssue("entity", "Reserved null slot 0 marked alive.", e);
            }
            if (e.GetGeneration() == 0) {
                report.AddIssue("entity", "Alive entity has generation 0 (exhausted/invalid).", e);
            }
            if (!alive_indices.insert(idx).second) {
                report.AddIssue("entity", "Duplicate entity index encountered in alive set.", e);
            }
            const bool alive_ok = world.IsAlive(e);
            if (!alive_ok) {
                report.AddIssue("entity", "ForEachEntity yielded an entity where IsAlive() is false.", e);
            }
            const bool slot_ok = (world.GetEntity(idx) == e);
            if (!slot_ok) {
                report.AddIssue("entity", "GetEntity(index) does not match iterated Entity handle.", e);
            }
            // Guard unchecked table indexing so corrupted indices never read out of bounds.
            if (!alive_ok || !slot_ok) {
                return;
            }
            if (world.EntityAtUnchecked(idx) != e) {
                report.AddIssue("entity", "EntityAtUnchecked(index) does not match iterated Entity handle.", e);
            }

            const std::size_t aid = world.EntityArchetype(idx);
            const std::size_t row = world.EntityRow(idx);
            if (aid >= archetypes.size() || !archetypes[aid]) {
                report.AddIssue("archetype",
                                "Alive entity points to an out-of-range or null archetype (" +
                                    std::to_string(aid) + ").",
                                e);
            } else {
                const Archetype& a = *archetypes[aid];
                if (row >= a.RowCount()) {
                    report.AddIssue("archetype",
                                    "Alive entity row (" + std::to_string(row) +
                                        ") is out of range for archetype " + std::to_string(aid) +
                                        " (rows=" + std::to_string(a.RowCount()) + ").",
                                    e);
                } else if (a.entities[row] != idx) {
                    report.AddIssue("archetype",
                                    "Archetype back-reference mismatch: expected entity index " +
                                        std::to_string(idx) + " at (" + std::to_string(aid) + ", " +
                                        std::to_string(row) + "), found " +
                                        std::to_string(a.entities[row]) + ".",
                                    e);
                }
            }

            const std::string& name = world.GetName(e);
            if (!name.empty()) {
                const Entity found = world.Find(name);
                if (found != e) {
                    report.AddIssue("name",
                                    "Entity name '" + name +
                                        "' does not resolve back to this entity via World::Find().",
                                    e);
                }
            }
        });

        if (alive_entities.size() != world.GetAliveEntityCount()) {
            report.AddIssue("entity",
                            "Alive entity count mismatch: GetAliveEntityCount()=" +
                                std::to_string(world.GetAliveEntityCount()) +
                                ", iterated=" + std::to_string(alive_entities.size()) + ".");
        }

        // 2. Archetype internal consistency & cross-archetype row uniqueness.
        std::unordered_set<EntityId> seen_in_archetypes;
        seen_in_archetypes.reserve(world.GetAliveEntityCount());
        std::unordered_set<ComponentTypeId> enableable_dense_ids;
        std::size_t total_archetype_rows = 0;

        for (std::size_t aid = 0; aid < archetypes.size(); ++aid) {
            if (!archetypes[aid]) {
                report.AddIssue("archetype", "Archetype slot " + std::to_string(aid) + " is null.");
                continue;
            }
            const Archetype& a = *archetypes[aid];
            const std::size_t col_count = a.types.size();

            if (a.sizes.size() != col_count || a.aligns.size() != col_count ||
                a.columns.size() != col_count) {
                report.AddIssue("archetype",
                                "Archetype " + std::to_string(aid) +
                                    " has mismatched metadata/column array lengths.");
            }

            for (std::size_t k = 0; k < col_count; ++k) {
                const ComponentTypeId cid = a.types[k];
                if (cid == kInvalidComponentTypeId) {
                    report.AddIssue("archetype",
                                    "Archetype " + std::to_string(aid) +
                                        " contains kInvalidComponentTypeId.");
                }
                if (k > 0 && a.types[k - 1] >= cid) {
                    report.AddIssue("archetype",
                                    "Archetype " + std::to_string(aid) +
                                        " types are not strictly sorted ascending.");
                }
                if (!world.IsDenseLayoutId(cid)) {
                    report.AddIssue("archetype",
                                    "Archetype " + std::to_string(aid) +
                                        " contains non-dense component id " + std::to_string(cid) + ".");
                }
                if (a.ColumnIndex(cid) != static_cast<std::ptrdiff_t>(k)) {
                    report.AddIssue("archetype",
                                    "Archetype " + std::to_string(aid) +
                                        " col_of_type lookup mismatch for component id " +
                                        std::to_string(cid) + ".");
                }
                if (world.IsEnableableId(cid)) {
                    enableable_dense_ids.insert(cid);
                }
                if (k < a.sizes.size() && k < a.columns.size()) {
                    const std::size_t expected_bytes = a.RowCount() * a.sizes[k];
                    if (a.columns[k].Size() != expected_bytes) {
                        report.AddIssue("archetype",
                                        "Archetype " + std::to_string(aid) + " column " +
                                            std::to_string(k) + " byte size mismatch: expected " +
                                            std::to_string(expected_bytes) + ", got " +
                                            std::to_string(a.columns[k].Size()) + ".");
                    }
                    if (a.columns[k].Capacity() < a.columns[k].Size()) {
                        report.AddIssue("archetype",
                                        "Archetype " + std::to_string(aid) + " column " +
                                            std::to_string(k) + " capacity is smaller than size.");
                    }
                    if (k < a.aligns.size() && a.columns[k].Data() != nullptr && a.aligns[k] > 0) {
                        const auto addr = reinterpret_cast<std::uintptr_t>(a.columns[k].Data());
                        if (addr % a.aligns[k] != 0) {
                            report.AddIssue("archetype",
                                            "Archetype " + std::to_string(aid) + " column " +
                                                std::to_string(k) + " data pointer is misaligned.");
                        }
                    }
                }
            }

            // Reverse check on col_of_type entries.
            for (std::size_t cid = 0; cid < a.col_of_type.size(); ++cid) {
                const std::int16_t col = a.col_of_type[cid];
                if (col >= 0) {
                    if (static_cast<std::size_t>(col) >= a.types.size() ||
                        a.types[static_cast<std::size_t>(col)] != static_cast<ComponentTypeId>(cid)) {
                        report.AddIssue("archetype",
                                        "Archetype " + std::to_string(aid) +
                                            " col_of_type contains stale entry for component id " +
                                            std::to_string(cid) + ".");
                    }
                }
            }

            total_archetype_rows += a.RowCount();
            for (std::size_t row = 0; row < a.RowCount(); ++row) {
                const EntityId idx = a.entities[row];
                const Entity live = world.GetEntity(idx);
                if (!live.IsValid()) {
                    report.AddIssue("archetype",
                                    "Archetype " + std::to_string(aid) + " row " +
                                        std::to_string(row) + " holds dead/invalid entity index " +
                                        std::to_string(idx) + ".");
                    continue;
                }
                if (!seen_in_archetypes.insert(idx).second) {
                    report.AddIssue("archetype",
                                    "Entity appears in multiple archetype rows.", live);
                }
                if (world.EntityArchetype(idx) != aid || world.EntityRow(idx) != row) {
                    report.AddIssue("archetype",
                                    "Entity location table disagrees with archetype row (" +
                                        std::to_string(aid) + ", " + std::to_string(row) + ").",
                                    live);
                }
            }
        }

        if (total_archetype_rows != world.GetAliveEntityCount()) {
            report.AddIssue("archetype",
                            "Total archetype rows (" + std::to_string(total_archetype_rows) +
                                ") does not equal alive entity count (" +
                                std::to_string(world.GetAliveEntityCount()) + ").");
        }

        // 3. Sparse storage consistency (liveness, uniqueness, Contains match, enableable count).
        for (std::size_t raw_id = 0; raw_id < sparse_storages.size(); ++raw_id) {
            const auto cid = static_cast<ComponentTypeId>(raw_id);
            const IComponentStorage* storage = sparse_storages[raw_id].get();
            if (!storage) {
                if (world.IsSparseId(cid)) {
                    report.AddIssue("sparse",
                                    "Sparse component id " + std::to_string(cid) +
                                        " has a null storage pointer.");
                }
                continue;
            }
            if (!world.IsSparseId(cid)) {
                report.AddIssue("sparse",
                                "Non-sparse component id " + std::to_string(cid) +
                                    " has an allocated sparse storage.");
            }
            const auto& ents = storage->Entities();
            if (ents.size() != storage->Size()) {
                report.AddIssue("sparse",
                                "Sparse storage '" + std::string(storage->GetTypeName()) +
                                    "' Entities().size() (" + std::to_string(ents.size()) +
                                    ") != Size() (" + std::to_string(storage->Size()) + ").");
            }

            std::unordered_set<EntityId> seen_in_pool;
            seen_in_pool.reserve(ents.size());
            std::size_t disabled_count = 0;
            const EnableBitSet* enable_bits =
                world.IsEnableableId(cid) ? world.GetEnableBitSet(cid) : nullptr;

            for (EntityId idx : ents) {
                const Entity live = world.GetEntity(idx);
                if (!live.IsValid()) {
                    report.AddIssue("sparse",
                                    "Sparse storage '" + std::string(storage->GetTypeName()) +
                                        "' contains dead/invalid entity index " +
                                        std::to_string(idx) + ".");
                }
                if (!seen_in_pool.insert(idx).second) {
                    report.AddIssue("sparse",
                                    "Sparse storage '" + std::string(storage->GetTypeName()) +
                                        "' contains duplicate entity index " +
                                        std::to_string(idx) + ".",
                                    live);
                }
                if (!storage->Contains(idx)) {
                    report.AddIssue("sparse",
                                    "Sparse storage '" + std::string(storage->GetTypeName()) +
                                        "' sparse index missing for entity in dense list.",
                                    live);
                }
                if (enable_bits && !enable_bits->Test(idx)) {
                    ++disabled_count;
                }
            }

            if (enable_bits && disabled_count != enable_bits->DisabledCount()) {
                report.AddIssue("enableable",
                                "EnableBitSet disabled count mismatch for sparse component '" +
                                    std::string(storage->GetTypeName()) + "': recorded=" +
                                    std::to_string(enable_bits->DisabledCount()) +
                                    ", actual=" + std::to_string(disabled_count) + ".");
            }
        }

        // 4. Enableable dense component disabled-count consistency.
        for (ComponentTypeId cid : enableable_dense_ids) {
            const EnableBitSet* enable_bits = world.GetEnableBitSet(cid);
            if (!enable_bits) {
                report.AddIssue("enableable",
                                "Enableable component id " + std::to_string(cid) +
                                    " has a null EnableBitSet.");
                continue;
            }
            std::size_t disabled_count = 0;
            for (const auto& a : archetypes) {
                if (!a || a->ColumnIndex(cid) < 0) continue;
                for (EntityId idx : a->entities) {
                    if (!enable_bits->Test(idx)) {
                        ++disabled_count;
                    }
                }
            }
            if (disabled_count != enable_bits->DisabledCount()) {
                report.AddIssue("enableable",
                                "EnableBitSet disabled count mismatch for dense component id " +
                                    std::to_string(cid) + ": recorded=" +
                                    std::to_string(enable_bits->DisabledCount()) +
                                    ", actual=" + std::to_string(disabled_count) + ".");
            }
        }

        // 5. Optional free-list & slot-conservation checks (active when World exposes
        //    FreeList() and EntitySlotCount() inspection accessors).
        if constexpr (requires(const WorldT& w) {
            { w.FreeList() } -> std::convertible_to<const std::vector<EntityId>&>;
            { w.EntitySlotCount() } -> std::convertible_to<std::size_t>;
        }) {
            const auto& free_list = world.FreeList();
            const std::size_t slot_count = world.EntitySlotCount();
            if (slot_count == 0) {
                report.AddIssue("free_list",
                                "EntitySlotCount() is 0; reserved null slot 0 is missing.");
            } else {
                if (world.GetEntity(0).IsValid() || world.EntityAtUnchecked(0) != Entity::Null) {
                    report.AddIssue("free_list",
                                    "Reserved slot 0 is not Entity::Null.");
                }
            }

            std::unordered_set<EntityId> seen_free;
            seen_free.reserve(free_list.size());
            for (EntityId idx : free_list) {
                if (idx == 0 || static_cast<std::size_t>(idx) >= slot_count) {
                    report.AddIssue("free_list",
                                    "Free-list contains out-of-range entity slot " +
                                        std::to_string(idx) + " (slot_count=" +
                                        std::to_string(slot_count) + ").");
                    continue;
                }
                if (!seen_free.insert(idx).second) {
                    report.AddIssue("free_list",
                                    "Free-list contains duplicate entity slot " +
                                        std::to_string(idx) + ".");
                }
                const Entity live = world.GetEntity(idx);
                if (live.IsValid()) {
                    report.AddIssue("free_list",
                                    "Free-list contains a currently alive entity slot.", live);
                }
                const Entity stored = world.EntityAtUnchecked(idx);
                if (stored.GetGeneration() == 0) {
                    report.AddIssue("free_list",
                                    "Free-list contains retired slot " + std::to_string(idx) +
                                        " with generation 0.");
                }
            }

            // Slot conservation: every slot in [1, slot_count) must be either alive,
            // on the free list, or retired (generation == 0).
            std::size_t slot_alive_count = 0;
            std::size_t slot_retired_count = 0;
            for (std::size_t raw = 1; raw < slot_count; ++raw) {
                const auto idx = static_cast<EntityId>(raw);
                if (world.GetEntity(idx).IsValid()) {
                    ++slot_alive_count;
                } else {
                    const Entity stored = world.EntityAtUnchecked(idx);
                    if (stored.GetGeneration() == 0) {
                        ++slot_retired_count;
                    } else if (!seen_free.contains(idx)) {
                        report.AddIssue("free_list",
                                        "Dead non-retired entity slot " + std::to_string(idx) +
                                            " is missing from free_list.");
                    }
                }
            }
            if (slot_count > 0 &&
                slot_alive_count + seen_free.size() + slot_retired_count + 1 != slot_count) {
                report.AddIssue("free_list",
                                "Entity slot conservation violated: alive(" +
                                    std::to_string(slot_alive_count) + ") + free(" +
                                    std::to_string(seen_free.size()) + ") + retired(" +
                                    std::to_string(slot_retired_count) + ") + 1 != slot_count(" +
                                    std::to_string(slot_count) + ").");
            }
        }

        // 6. Dense column pointer table consistency (when World exposes DenseColumnPtrs()).
        if constexpr (requires(const WorldT& w) {
            { w.DenseColumnPtrs() } -> std::convertible_to<const std::vector<std::vector<std::byte*>>&>;
        }) {
            const auto& dense_ptrs = world.DenseColumnPtrs();
            for (std::size_t aid = 0; aid < archetypes.size(); ++aid) {
                if (!archetypes[aid]) continue;
                const Archetype& a = *archetypes[aid];
                for (std::size_t k = 0; k < a.types.size(); ++k) {
                    const ComponentTypeId cid = a.types[k];
                    if (world.IsTagId(cid)) continue;
                    if (static_cast<std::size_t>(cid) >= dense_ptrs.size() ||
                        aid >= dense_ptrs[cid].size()) {
                        report.AddIssue("archetype",
                                        "dense_column_ptrs_ missing entry for dense component id " +
                                            std::to_string(cid) + " in archetype " +
                                            std::to_string(aid) + ".");
                    } else if (k < a.columns.size() && dense_ptrs[cid][aid] != a.columns[k].Data()) {
                        report.AddIssue("archetype",
                                        "dense_column_ptrs_ pointer mismatch for dense component id " +
                                            std::to_string(cid) + " in archetype " +
                                            std::to_string(aid) + ".");
                    }
                }
            }
            for (std::size_t cid = 0; cid < dense_ptrs.size(); ++cid) {
                const auto typed_cid = static_cast<ComponentTypeId>(cid);
                const bool is_dense = world.IsDenseLayoutId(typed_cid) && !world.IsTagId(typed_cid);
                const auto& row = dense_ptrs[cid];
                if (!is_dense) {
                    if (!row.empty()) {
                        report.AddIssue("archetype",
                                        "dense_column_ptrs_[" + std::to_string(cid) +
                                            "] is non-empty for a non-dense component id.");
                    }
                    continue;
                }
                if (row.size() != archetypes.size()) {
                    report.AddIssue("archetype",
                                    "dense_column_ptrs_[" + std::to_string(cid) + "] length (" +
                                        std::to_string(row.size()) + ") != archetypes.size() (" +
                                        std::to_string(archetypes.size()) + ").");
                    continue;
                }
                for (std::size_t aid = 0; aid < archetypes.size(); ++aid) {
                    if (!archetypes[aid]) continue;
                    const std::ptrdiff_t col = archetypes[aid]->ColumnIndex(typed_cid);
                    if (col >= 0 && static_cast<std::size_t>(col) >= archetypes[aid]->columns.size()) {
                        continue;
                    }
                    const std::byte* expected =
                        (col >= 0) ? archetypes[aid]->columns[static_cast<std::size_t>(col)].Data()
                                   : nullptr;
                    if (row[aid] != expected) {
                        report.AddIssue("archetype",
                                        "dense_column_ptrs_[" + std::to_string(cid) + "][" +
                                            std::to_string(aid) + "] disagrees with archetype column.");
                    }
                }
            }
        }

        return report;
    }

    // Validates a single entity handle and all its storage references.
    template<typename WorldT = World>
        requires std::same_as<std::remove_cvref_t<WorldT>, World>
    static ValidationReport ValidateEntity(const WorldT& world, Entity e) {
        ValidationReport report;
        if (!e.IsValid()) {
            report.AddIssue("entity", "Null or invalid entity handle.", e);
            return report;
        }
        if (!world.IsAlive(e)) {
            report.AddIssue("entity", "Entity is not alive (destroyed or stale generation).", e);
            return report;
        }

        const EntityId idx = e.GetIndex();
        if (idx == 0) {
            report.AddIssue("entity", "Entity uses reserved null slot 0.", e);
        }
        if (e.GetGeneration() == 0) {
            report.AddIssue("entity", "Entity has invalid generation 0.", e);
        }
        if (world.GetEntity(idx) != e) {
            report.AddIssue("entity", "World::GetEntity(index) does not match handle.", e);
        }
        if (world.EntityAtUnchecked(idx) != e) {
            report.AddIssue("entity", "World::EntityAtUnchecked(index) does not match handle.", e);
        }

        const auto& archetypes = world.Archetypes();
        const std::size_t aid = world.EntityArchetype(idx);
        const std::size_t row = world.EntityRow(idx);
        if (aid >= archetypes.size() || !archetypes[aid]) {
            report.AddIssue("archetype",
                            "Entity points to out-of-range or null archetype " +
                                std::to_string(aid) + ".",
                            e);
        } else {
            const Archetype& a = *archetypes[aid];
            if (row >= a.RowCount()) {
                report.AddIssue("archetype",
                                "Entity row " + std::to_string(row) +
                                    " is out of bounds for archetype " + std::to_string(aid) + ".",
                                e);
            } else {
                if (a.entities[row] != idx) {
                    report.AddIssue("archetype",
                                    "Archetype row back-reference does not match entity.", e);
                }
                for (std::size_t k = 0; k < a.columns.size() && k < a.sizes.size(); ++k) {
                    if (a.sizes[k] != 0 && a.columns[k].Size() < (row + 1) * a.sizes[k]) {
                        report.AddIssue("archetype",
                                        "Archetype column " + std::to_string(k) +
                                            " is too small for entity row " + std::to_string(row) + ".",
                                        e);
                    }
                }
            }
        }

        for (const auto& storage_ptr : world.SparseStorages()) {
            if (!storage_ptr) continue;
            const auto& ents = storage_ptr->Entities();
            const auto count = std::count(ents.begin(), ents.end(), idx);
            if (storage_ptr->Contains(idx)) {
                if (count != 1) {
                    report.AddIssue("sparse",
                                    "Sparse storage '" + std::string(storage_ptr->GetTypeName()) +
                                        "' reports Contains(entity)==true but dense occurrence count is " +
                                        std::to_string(count) + ".",
                                    e);
                }
            } else if (count != 0) {
                report.AddIssue("sparse",
                                "Sparse storage '" + std::string(storage_ptr->GetTypeName()) +
                                    "' reports Contains(entity)==false but entity appears " +
                                    std::to_string(count) + " time(s) in dense entity list.",
                                e);
            }
        }

        const std::string& name = world.GetName(e);
        if (!name.empty() && world.Find(name) != e) {
            report.AddIssue("name",
                            "Entity name '" + name + "' does not resolve back via World::Find().",
                            e);
        }

        return report;
    }

    // Validates the storage backend (dense archetype columns or sparse pool)
    // of a single component or tag type `T`.
    template<typename T, typename WorldT = World>
        requires std::same_as<std::remove_cvref_t<WorldT>, World>
    static ValidationReport ValidateStorage(const WorldT& world) {
        using Raw = std::remove_cvref_t<T>;
        static_assert(IsComponent<Raw>::value || IsTag<Raw>::value,
                      "ekit: ValidateStorage<T> requires a declared component or tag type.");

        ValidationReport report;
        if (!world.template IsComponentRegistered<Raw>()) {
            report.AddIssue("storage",
                            std::string("Component '") + ComponentNameOf<Raw>() +
                                "' is not registered in this World.");
            return report;
        }

        const ComponentTypeId id = world.template GetComponentTypeId<Raw>();
        const EnableBitSet* enable_bits =
            world.IsEnableableId(id) ? world.GetEnableBitSet(id) : nullptr;
        if constexpr (IsEnableable<Raw>::value) {
            if (!world.IsEnableableId(id) || enable_bits == nullptr) {
                report.AddIssue("enableable",
                                std::string("Enableable component '") + ComponentNameOf<Raw>() +
                                    "' is missing its EnableBitSet in this World.");
            }
        }

        if (world.IsSparseId(id)) {
            const auto& sparse_storages = world.SparseStorages();
            if (static_cast<std::size_t>(id) >= sparse_storages.size() || !sparse_storages[id]) {
                report.AddIssue("storage",
                                std::string("Sparse component '") + ComponentNameOf<Raw>() +
                                    "' has no allocated sparse storage.");
                return report;
            }
            const IComponentStorage& storage = *sparse_storages[id];
            const auto& ents = storage.Entities();
            if (ents.size() != storage.Size()) {
                report.AddIssue("storage",
                                std::string("Sparse storage '") + ComponentNameOf<Raw>() +
                                    "' Entities().size() != Size().");
            }
            const ComponentStorage<Raw>* typed_storage = nullptr;
            if constexpr (!IsTag<Raw>::value) {
                if (!world.IsSparseTagId(id)) {
                    typed_storage = &world.template GetSparseStorage<Raw>();
                }
            }

            std::unordered_set<EntityId> seen;
            seen.reserve(ents.size());
            std::size_t disabled_count = 0;

            for (EntityId idx : ents) {
                const Entity live = world.GetEntity(idx);
                if (!live.IsValid()) {
                    report.AddIssue("storage",
                                    std::string("Sparse storage '") + ComponentNameOf<Raw>() +
                                        "' holds dead entity index " + std::to_string(idx) + ".");
                }
                if (!seen.insert(idx).second) {
                    report.AddIssue("storage",
                                    std::string("Sparse storage '") + ComponentNameOf<Raw>() +
                                        "' holds duplicate entity index " + std::to_string(idx) + ".",
                                    live);
                }
                if (!storage.Contains(idx)) {
                    report.AddIssue("storage",
                                    std::string("Sparse storage '") + ComponentNameOf<Raw>() +
                                        "' sparse index missing for entity.",
                                    live);
                }
                if (typed_storage != nullptr && typed_storage->TryGet(idx) == nullptr) {
                    report.AddIssue("storage",
                                    std::string("Typed sparse storage '") +
                                        ComponentNameOf<Raw>() +
                                        "' TryGet returned null for present entity.",
                                    live);
                }
                if (typed_storage != nullptr && live.IsValid() && typed_storage->TryGet(live) == nullptr) {
                    report.AddIssue("storage",
                                    std::string("Typed sparse storage '") +
                                        ComponentNameOf<Raw>() +
                                        "' generation-verified TryGet(Entity) returned null for live entity.",
                                    live);
                }
                if (enable_bits && !enable_bits->Test(idx)) {
                    ++disabled_count;
                }
            }

            if (enable_bits && disabled_count != enable_bits->DisabledCount()) {
                report.AddIssue("enableable",
                                std::string("EnableBitSet disabled count mismatch for '") +
                                    ComponentNameOf<Raw>() + "'.");
            }
            return report;
        }

        // Dense component or dense tag validation.
        if (!world.IsDenseLayoutId(id)) {
            report.AddIssue("storage",
                            std::string("Component '") + ComponentNameOf<Raw>() +
                                "' is neither sparse nor dense-layout.");
            return report;
        }

        const ComponentInfo& info = world.GetComponentInfo(id);
        const std::size_t expected_size = world.IsTagId(id) ? std::size_t{0} : sizeof(Raw);
        const std::size_t expected_align = world.IsTagId(id) ? std::size_t{1} : alignof(Raw);
        if (info.size != expected_size) {
            report.AddIssue("storage",
                            std::string("ComponentInfo::size mismatch for '") +
                                ComponentNameOf<Raw>() + "': expected " +
                                std::to_string(expected_size) + ", got " +
                                std::to_string(info.size) + ".");
        }
        if (info.align != expected_align) {
            report.AddIssue("storage",
                            std::string("ComponentInfo::align mismatch for '") +
                                ComponentNameOf<Raw>() + "': expected " +
                                std::to_string(expected_align) + ", got " +
                                std::to_string(info.align) + ".");
        }

        std::size_t disabled_count = 0;
        const auto& archetypes = world.Archetypes();
        for (std::size_t aid = 0; aid < archetypes.size(); ++aid) {
            if (!archetypes[aid]) continue;
            const Archetype& a = *archetypes[aid];
            const std::ptrdiff_t col = a.ColumnIndex(id);
            if (col < 0) continue;

            const auto ucol = static_cast<std::size_t>(col);
            if (ucol >= a.types.size() || a.types[ucol] != id) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " column index does not match component type id.");
                continue;
            }
            if (ucol >= a.sizes.size() || ucol >= a.aligns.size() || ucol >= a.columns.size()) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " has mismatched metadata/column array lengths for '" +
                                    ComponentNameOf<Raw>() + "'.");
                continue;
            }
            if (a.sizes[ucol] != expected_size) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " column element size mismatch for '" +
                                    ComponentNameOf<Raw>() + "'.");
            }
            if (a.aligns[ucol] != expected_align) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " column alignment mismatch for '" +
                                    ComponentNameOf<Raw>() + "'.");
            }
            if (a.columns[ucol].Size() != a.RowCount() * expected_size) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " column byte size mismatch for '" +
                                    ComponentNameOf<Raw>() + "'.");
            }
            if (a.columns[ucol].Capacity() < a.columns[ucol].Size()) {
                report.AddIssue("storage",
                                "Archetype " + std::to_string(aid) +
                                    " column capacity < size for '" +
                                    ComponentNameOf<Raw>() + "'.");
            }
            if (a.columns[ucol].Data() != nullptr && expected_align > 0) {
                const auto addr = reinterpret_cast<std::uintptr_t>(a.columns[ucol].Data());
                if (addr % expected_align != 0) {
                    report.AddIssue("storage",
                                    "Archetype " + std::to_string(aid) +
                                        " column data pointer is misaligned for '" +
                                        ComponentNameOf<Raw>() + "'.");
                }
            }
            for (std::size_t row = 0; row < a.RowCount(); ++row) {
                const EntityId idx = a.entities[row];
                const Entity live = world.GetEntity(idx);
                if (!live.IsValid()) {
                    report.AddIssue("storage",
                                    "Archetype " + std::to_string(aid) +
                                        " contains dead entity index " + std::to_string(idx) + ".");
                } else if (world.EntityArchetype(idx) != aid || world.EntityRow(idx) != row) {
                    report.AddIssue("storage",
                                    "Entity back-reference mismatch in archetype " +
                                        std::to_string(aid) + ".",
                                    live);
                }
                if (enable_bits && !enable_bits->Test(idx)) {
                    ++disabled_count;
                }
            }
        }

        if (enable_bits && disabled_count != enable_bits->DisabledCount()) {
            report.AddIssue("enableable",
                            std::string("EnableBitSet disabled count mismatch for '") +
                                ComponentNameOf<Raw>() + "'.");
        }

        return report;
    }
};

} // namespace ekit
