#include <ekit/chunk.hpp>
#include <ekit/memory.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using ekit::Chunk;
using ekit::ChunkArchetype;
using ekit::ChunkColumnDesc;
using ekit::ChunkColumnLayout;
using ekit::ChunkLocation;
using ekit::ChunkPool;
using ekit::ChunkView;
using ekit::ComponentTypeId;
using ekit::ConstChunkView;
using ekit::DenseStorageBackend;
using ekit::EkitException;
using ekit::Entity;
using ekit::LinearScratchResource;
using ekit::MemoryCategory;
using ekit::MemoryStatistics;
using ekit::TrackingMemoryResource;
using ekit::WorldConfig;

struct V5Pos {
    float x = 0.f;
    float y = 0.f;
    float z = 0.f;
    EKIT_COMPONENT(V5Pos);
};

struct V5Vel {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(V5Vel);
};

struct V5ByteFlag {
    std::uint8_t value = 0;
    EKIT_COMPONENT(V5ByteFlag);
};

struct alignas(64) V5Aligned64 {
    std::uint64_t values[8]{};
    EKIT_COMPONENT(V5Aligned64);
};
static_assert(alignof(V5Aligned64) == 64 && sizeof(V5Aligned64) == 64);

struct alignas(128) V5Aligned128 {
    std::uint64_t lanes[16]{};
    EKIT_COMPONENT(V5Aligned128);
};
static_assert(alignof(V5Aligned128) == 128 && sizeof(V5Aligned128) == 128);

struct alignas(256) V5Aligned256 {
    std::uint64_t lanes[32]{};
    EKIT_COMPONENT(V5Aligned256);
};
static_assert(alignof(V5Aligned256) == 256 && sizeof(V5Aligned256) == 256);

struct alignas(64) V5Oversized {
    std::uint64_t tag = 0;
    std::byte payload[20032 - sizeof(std::uint64_t)]{};
    EKIT_COMPONENT(V5Oversized);
};
static_assert(sizeof(V5Oversized) == 20032 && sizeof(V5Oversized) > 16384);

struct V5Tag {
    EKIT_TAG(V5Tag);
};

inline bool IsAligned(const void* ptr, std::size_t alignment) noexcept {
    return (reinterpret_cast<std::uintptr_t>(ptr) % alignment) == 0;
}

inline Entity MakeEntity(std::uint32_t id, std::uint16_t gen = 1) noexcept {
    return Entity(id, gen);
}

// ---------------------------------------------------------------------------
// 1. WorldConfig & MemoryStatistics
// ---------------------------------------------------------------------------

TEST(V05_WorldConfigPresetsAndNormalization) {
    CHECK(ekit::IsValidChunkSizePreset(8192));
    CHECK(ekit::IsValidChunkSizePreset(16384));
    CHECK(ekit::IsValidChunkSizePreset(32768));
    CHECK(ekit::IsValidChunkSizePreset(65536));
    CHECK(!ekit::IsValidChunkSizePreset(0));
    CHECK(!ekit::IsValidChunkSizePreset(4096));
    CHECK(!ekit::IsValidChunkSizePreset(24576));
    CHECK(!ekit::IsValidChunkSizePreset(131072));

    CHECK_EQ(ekit::NormalizeChunkSizeBytes(0), std::size_t{16384});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(1024), std::size_t{8192});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(8192), std::size_t{8192});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(12000), std::size_t{16384});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(16384), std::size_t{16384});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(20000), std::size_t{32768});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(32768), std::size_t{32768});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(40000), std::size_t{65536});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(65536), std::size_t{65536});
    CHECK_EQ(ekit::NormalizeChunkSizeBytes(262144), std::size_t{65536});

    CHECK_EQ(ekit::NormalizeChunkAlignment(0), std::size_t{64});
    CHECK_EQ(ekit::NormalizeChunkAlignment(16), std::size_t{64});
    CHECK_EQ(ekit::NormalizeChunkAlignment(64), std::size_t{64});
    CHECK_EQ(ekit::NormalizeChunkAlignment(96), std::size_t{128});
    CHECK_EQ(ekit::NormalizeChunkAlignment(256), std::size_t{256});

    WorldConfig def{};
    CHECK(def.memory_resource == nullptr);
    CHECK(def.ResolvedMemoryResource() == std::pmr::get_default_resource());
    CHECK(def.dense_backend == DenseStorageBackend::Contiguous);
    CHECK_EQ(def.ResolvedChunkSizeBytes(), std::size_t{16384});
    CHECK_EQ(def.ResolvedChunkAlignment(), std::size_t{64});

    TrackingMemoryResource tracker;
    WorldConfig custom{};
    custom.memory_resource = &tracker;
    custom.dense_backend = DenseStorageBackend::Chunked;
    custom.chunk_size_bytes = 24000;
    custom.chunk_alignment = 100;
    const WorldConfig norm = custom.Normalized();
    CHECK(norm.memory_resource == &tracker);
    CHECK(norm.dense_backend == DenseStorageBackend::Chunked);
    CHECK_EQ(norm.chunk_size_bytes, std::size_t{32768});
    CHECK_EQ(norm.chunk_alignment, std::size_t{128});

    MemoryStatistics stats{};
    stats.entity_memory = 100;
    stats.dense_component_memory = 200;
    stats.sparse_component_memory = 300;
    stats.chunk_memory = 400;
    stats.archetype_metadata_memory = 50;
    stats.query_cache_memory = 60;
    stats.event_memory = 70;
    stats.command_buffer_memory = 80;
    CHECK_EQ(stats.TotalCategoryBytes(), std::size_t{1260});

    // Verify all MemoryCategory enumerators exist.
    const std::array<MemoryCategory, 7> cats = {
        MemoryCategory::Persistent, MemoryCategory::Chunk,   MemoryCategory::Sparse,
        MemoryCategory::Temporary,  MemoryCategory::Command, MemoryCategory::Event,
        MemoryCategory::Scheduler,
    };
    CHECK_EQ(cats.size(), std::size_t{7});
}

// ---------------------------------------------------------------------------
// 2. TrackingMemoryResource
// ---------------------------------------------------------------------------

TEST(V05_TrackingMemoryResourceAccountingAndAlignment) {
    TrackingMemoryResource tracker;
    TrackingMemoryResource other;

    CHECK(tracker.is_equal(tracker));
    CHECK(!tracker.is_equal(other));
    CHECK(tracker.Upstream() == std::pmr::get_default_resource());
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.PeakBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    CHECK_EQ(tracker.TotalAllocations(), std::size_t{0});
    CHECK_EQ(tracker.TotalDeallocations(), std::size_t{0});

    void* p1 = tracker.allocate(512, 64);
    CHECK(p1 != nullptr);
    CHECK(IsAligned(p1, 64));
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{512});
    CHECK_EQ(tracker.PeakBytes(), std::size_t{512});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{1});
    CHECK_EQ(tracker.TotalAllocations(), std::size_t{1});

    void* p2 = tracker.allocate(1024, 128);
    CHECK(p2 != nullptr);
    CHECK(IsAligned(p2, 128));
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{1536});
    CHECK_EQ(tracker.PeakBytes(), std::size_t{1536});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{2});
    CHECK_EQ(tracker.TotalAllocations(), std::size_t{2});

    void* p3 = tracker.allocate(2048, 256);
    CHECK(p3 != nullptr);
    CHECK(IsAligned(p3, 256));
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{3584});
    CHECK_EQ(tracker.PeakBytes(), std::size_t{3584});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{3});

    tracker.deallocate(p2, 1024, 128);
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{2560});
    CHECK_EQ(tracker.PeakBytes(), std::size_t{3584});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{2});
    CHECK_EQ(tracker.TotalDeallocations(), std::size_t{1});

    tracker.ResetPeak();
    CHECK_EQ(tracker.PeakBytes(), std::size_t{2560});

    tracker.deallocate(p1, 512, 64);
    tracker.deallocate(p3, 2048, 256);
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    CHECK_EQ(tracker.TotalAllocations(), std::size_t{3});
    CHECK_EQ(tracker.TotalDeallocations(), std::size_t{3});
    CHECK_EQ(tracker.TotalAllocatedBytes(), std::size_t{3584});
}

TEST(V05_TrackingMemoryResourceThreadSafety) {
    TrackingMemoryResource tracker;
    constexpr int kThreads = 4;
    constexpr int kIters = 500;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&tracker, t]() {
            for (int i = 0; i < kIters; ++i) {
                const std::size_t sz = static_cast<std::size_t>(64 + ((i + t) % 8) * 32);
                void* p = tracker.allocate(sz, 64);
                std::memset(p, static_cast<int>(t), sz);
                tracker.deallocate(p, sz, 64);
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    CHECK_EQ(tracker.TotalAllocations(), static_cast<std::size_t>(kThreads * kIters));
    CHECK_EQ(tracker.TotalDeallocations(), static_cast<std::size_t>(kThreads * kIters));
    CHECK(tracker.PeakBytes() > 0);
}

// ---------------------------------------------------------------------------
// 3. LinearScratchResource
// ---------------------------------------------------------------------------

TEST(V05_LinearScratchResourceStackBufferAndSpill) {
    TrackingMemoryResource upstream;
    alignas(64) std::byte stack_buf[512]{};

    {
        LinearScratchResource scratch(stack_buf, sizeof(stack_buf), &upstream);
        CHECK_EQ(scratch.Capacity(), sizeof(stack_buf));
        CHECK_EQ(scratch.UsedBytes(), std::size_t{0});
        CHECK_EQ(upstream.TotalAllocations(), std::size_t{0});

        void* a = scratch.allocate(100, 16);
        void* b = scratch.allocate(128, 64);
        CHECK(IsAligned(a, 16));
        CHECK(IsAligned(b, 64));
        CHECK_EQ(upstream.TotalAllocations(), std::size_t{0});
        CHECK_EQ(scratch.AllocationCount(), std::size_t{2});
        CHECK_EQ(scratch.UsedBytes(), std::size_t{228});

        // Spill past stack_buf into upstream.
        void* c = scratch.allocate(1024, 128);
        CHECK(IsAligned(c, 128));
        CHECK_EQ(upstream.TotalAllocations(), std::size_t{1});
        CHECK(upstream.CurrentBytes() >= 1024);

        const std::size_t allocs_before_reset = upstream.TotalAllocations();
        scratch.Reset();
        CHECK_EQ(scratch.UsedBytes(), std::size_t{0});
        CHECK_EQ(scratch.AllocationCount(), std::size_t{0});

        // Re-allocating the same working set after Reset() reuses stack_buf +
        // owned slab with ZERO additional upstream allocations!
        void* a2 = scratch.allocate(100, 16);
        void* b2 = scratch.allocate(128, 64);
        void* c2 = scratch.allocate(1024, 128);
        CHECK(a2 == a);
        CHECK(IsAligned(b2, 64));
        CHECK(IsAligned(c2, 128));
        CHECK_EQ(upstream.TotalAllocations(), allocs_before_reset);

        scratch.Release();
        CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
        CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
        CHECK_EQ(scratch.Capacity(), sizeof(stack_buf));
    }

    CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
    CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
}

TEST(V05_LinearScratchResourceWithPmrContainer) {
    TrackingMemoryResource upstream;
    {
        LinearScratchResource scratch(4096, &upstream);
        CHECK_EQ(upstream.ActiveAllocations(), std::size_t{1});
        CHECK_EQ(scratch.Capacity(), std::size_t{4096});

        {
            std::pmr::vector<std::uint64_t> values(&scratch);
            for (std::uint64_t i = 0; i < 1000; ++i) {
                values.push_back(i * 3);
            }
            CHECK_EQ(values.size(), std::size_t{1000});
            CHECK_EQ(values[999], std::uint64_t{2997});
        }

        const std::size_t total_after_first_pass = upstream.TotalAllocations();
        scratch.Reset();
        {
            std::pmr::vector<std::uint64_t> values(&scratch);
            for (std::uint64_t i = 0; i < 1000; ++i) {
                values.push_back(i * 7);
            }
            CHECK_EQ(values[500], std::uint64_t{3500});
        }
        CHECK_EQ(upstream.TotalAllocations(), total_after_first_pass);
    }
    CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
    CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 4. ChunkPool
// ---------------------------------------------------------------------------

TEST(V05_ChunkPoolAcquireReleaseReuseAndTrim) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
        CHECK_EQ(pool.AllocatedBytes(), std::size_t{0});

        void* b1 = pool.Acquire(16384, 64);
        void* b2 = pool.Acquire(16384, 64);
        void* b3 = pool.Acquire(16384, 128);
        CHECK(IsAligned(b1, 64));
        CHECK(IsAligned(b2, 64));
        CHECK(IsAligned(b3, 128));
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{3});
        CHECK_EQ(pool.AllocatedBytes(), std::size_t{16384 * 3});
        CHECK_EQ(pool.ActiveCount(), std::size_t{3});

        // Release b1 and verify exact block reuse on matching (size, align).
        pool.Release(b1, 16384, 64);
        CHECK_EQ(pool.PooledCount(), std::size_t{1});
        CHECK_EQ(pool.PooledBytes(), std::size_t{16384});
        CHECK_EQ(pool.ActiveCount(), std::size_t{2});
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{3});

        void* b1_reused = pool.Acquire(16384, 64);
        CHECK(b1_reused == b1);
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
        CHECK_EQ(tracker.TotalAllocations(), std::size_t{3});

        // Release 64-aligned block, then request 128-aligned: must NOT reuse
        // the 64-aligned bucket!
        pool.Release(b1_reused, 16384, 64);
        void* b4 = pool.Acquire(16384, 128);
        CHECK(b4 != b1_reused);
        CHECK(IsAligned(b4, 128));
        CHECK_EQ(pool.PooledCount(), std::size_t{1});
        CHECK_EQ(tracker.TotalAllocations(), std::size_t{4});

        // TrimExcess frees idle pooled blocks while keeping checked-out blocks live.
        pool.TrimExcess();
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
        CHECK_EQ(pool.PooledBytes(), std::size_t{0});
        CHECK_EQ(pool.AllocatedBytes(), std::size_t{16384 * 3});
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{3});

        // Release remaining blocks; destructor must free all of them.
        pool.Release(b2, 16384, 64);
        pool.Release(b3, 16384, 128);
        pool.Release(b4, 16384, 128);
        CHECK_EQ(pool.PooledCount(), std::size_t{3});
    }

    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 5. Standalone Chunk
// ---------------------------------------------------------------------------

TEST(V05_StandaloneChunkConstructionAndRAII) {
    TrackingMemoryResource tracker;
    {
        Chunk chunk({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                     ChunkColumnDesc{2, sizeof(V5Vel), alignof(V5Vel)}},
                    16384, &tracker);
        CHECK_EQ(chunk.Count(), std::uint32_t{0});
        CHECK(chunk.Capacity() > 0);
        CHECK_EQ(chunk.BlockBytes(), std::size_t{16384});
        CHECK(IsAligned(chunk.Entities(), 64));
        CHECK(IsAligned(chunk.ColumnData(0), alignof(V5Pos)));
        CHECK(IsAligned(chunk.ColumnData(1), alignof(V5Vel)));

        chunk.Entities()[0] = MakeEntity(42, 3);
        chunk.ColumnDataAs<V5Pos>(0)[0] = V5Pos{1.f, 2.f, 3.f};
        chunk.ColumnDataAs<V5Vel>(1)[0] = V5Vel{4.f, 5.f};
        chunk.count = 1;
        chunk.SetColumnVersion(0, 11);
        CHECK_EQ(chunk.ColumnVersion(0), std::uint64_t{11});
        CHECK_EQ(chunk.ColumnVersion(1), std::uint64_t{0});

        Chunk moved(std::move(chunk));
        CHECK_EQ(moved.Count(), std::uint32_t{1});
        CHECK_EQ(moved.Entities()[0].GetIndex(), std::uint32_t{42});
        CHECK_EQ(moved.ColumnDataAs<V5Pos>(0)[0].z, 3.f);
        CHECK_EQ(moved.ColumnVersion(0), std::uint64_t{11});
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{1});
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 6. ChunkArchetype: Presets, Layout, Over-Aligned, Oversized, Zero-Size Tags
// ---------------------------------------------------------------------------

TEST(V05_ChunkArchetypeSizePresetsAndSoALayout) {
    const std::array<std::size_t, 4> presets = {8192, 16384, 32768, 65536};
    std::uint32_t prev_cap = 0;

    for (std::size_t preset : presets) {
        TrackingMemoryResource tracker;
        {
            ChunkPool pool(&tracker);
            ChunkArchetype arch(
                {ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                 ChunkColumnDesc{2, sizeof(V5Vel), alignof(V5Vel)},
                 ChunkColumnDesc{3, sizeof(V5ByteFlag), alignof(V5ByteFlag)}},
                preset, &pool);

            CHECK_EQ(arch.ChunkBlockBytes(), preset);
            CHECK(!arch.IsOversized());
            CHECK(arch.EntitiesPerChunk() > prev_cap);
            prev_cap = arch.EntitiesPerChunk();

            // Verify every column fits inside preset and is properly aligned.
            const std::uint32_t cap = arch.EntitiesPerChunk();
            for (const ChunkColumnLayout& col : arch.Layouts()) {
                CHECK_EQ(col.offset_in_chunk % col.alignment, std::size_t{0});
                CHECK(col.offset_in_chunk >= cap * sizeof(Entity));
                CHECK(col.offset_in_chunk + cap * col.size <= preset);
            }

            // Fill 2 full chunks + 1 partial chunk.
            const std::uint32_t total = cap * 2 + 5;
            for (std::uint32_t i = 0; i < total; ++i) {
                const ChunkLocation loc = arch.AllocateRow(MakeEntity(i + 1));
                arch.Get<V5Pos>(loc, 0) = V5Pos{static_cast<float>(i), 1.f, 2.f};
                arch.Get<V5Vel>(loc, 1) = V5Vel{static_cast<float>(i) * 0.5f, -1.f};
                arch.Get<V5ByteFlag>(loc, 2) = V5ByteFlag{static_cast<std::uint8_t>(i & 0xFFu)};
            }
            CHECK_EQ(arch.ChunkCount(), std::size_t{3});
            CHECK_EQ(arch.EntityCount(), static_cast<std::size_t>(total));
            CHECK_EQ(arch.ReservedBytes(), preset * 3);
            CHECK(arch.UsedBytes() <= arch.ReservedBytes());

            // Verify SoA iteration sees every entity with exact values.
            std::uint32_t seen = 0;
            arch.ForEachChunk([&](ChunkView view) {
                const auto ents = view.Entities();
                const V5Pos* pos = view.Column<V5Pos>(0);
                const V5Vel* vel = view.Column<V5Vel>(1);
                const V5ByteFlag* flags = view.Column<V5ByteFlag>(2);
                CHECK(IsAligned(pos, alignof(V5Pos)));
                CHECK(IsAligned(vel, alignof(V5Vel)));
                for (std::uint32_t r = 0; r < view.Count(); ++r) {
                    const std::uint32_t idx = ents[r].GetIndex() - 1;
                    CHECK_EQ(pos[r].x, static_cast<float>(idx));
                    CHECK_EQ(vel[r].vx, static_cast<float>(idx) * 0.5f);
                    CHECK_EQ(flags[r].value, static_cast<std::uint8_t>(idx & 0xFFu));
                    ++seen;
                }
            });
            CHECK_EQ(seen, total);
        }
        CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    }
}

TEST(V05_ChunkArchetypeOverAlignedComponents) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch(
            {ChunkColumnDesc{1, sizeof(V5ByteFlag), alignof(V5ByteFlag)},
             ChunkColumnDesc{2, sizeof(V5Aligned64), alignof(V5Aligned64)},
             ChunkColumnDesc{3, sizeof(V5Aligned128), alignof(V5Aligned128)},
             ChunkColumnDesc{4, sizeof(V5Aligned256), alignof(V5Aligned256)}},
            16384, &pool);

        CHECK_EQ(arch.ChunkBlockAlignment(), std::size_t{256});
        CHECK(arch.EntitiesPerChunk() >= 1);

        const std::uint32_t total = arch.EntitiesPerChunk() * 2 + 3;
        for (std::uint32_t i = 0; i < total; ++i) {
            const ChunkLocation loc = arch.AllocateRow(MakeEntity(i + 1));
            arch.Get<V5ByteFlag>(loc, 0).value = static_cast<std::uint8_t>(i & 0xFFu);
            arch.Get<V5Aligned64>(loc, 1).values[0] = i * 10ull;
            arch.Get<V5Aligned128>(loc, 2).lanes[15] = i * 20ull;
            arch.Get<V5Aligned256>(loc, 3).lanes[31] = i * 30ull;
        }

        CHECK_EQ(arch.ChunkCount(), std::size_t{3});

        const ChunkArchetype& const_arch = arch;
        std::uint32_t verified = 0;
        const_arch.ForEachChunk([&](ConstChunkView view) {
            const auto* c64 = view.Column<V5Aligned64>(1);
            const auto* c128 = view.Column<V5Aligned128>(2);
            const auto* c256 = view.Column<V5Aligned256>(3);
            CHECK(IsAligned(view.RawChunk().RawData(), 256));
            CHECK(IsAligned(c64, 64));
            CHECK(IsAligned(c128, 128));
            CHECK(IsAligned(c256, 256));
            for (std::uint32_t r = 0; r < view.Count(); ++r) {
                const std::uint32_t idx = view.Entities()[r].GetIndex() - 1;
                CHECK_EQ(c64[r].values[0], idx * 10ull);
                CHECK_EQ(c128[r].lanes[15], idx * 20ull);
                CHECK_EQ(c256[r].lanes[31], idx * 30ull);
                ++verified;
            }
        });
        CHECK_EQ(verified, total);
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

TEST(V05_ChunkArchetypeOversizedComponent) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch(
            {ChunkColumnDesc{1, sizeof(V5Oversized), alignof(V5Oversized)},
             ChunkColumnDesc{2, sizeof(V5Pos), alignof(V5Pos)}},
            16384, &pool);

        CHECK(arch.IsOversized());
        CHECK_EQ(arch.EntitiesPerChunk(), std::uint32_t{1});
        CHECK(arch.ChunkBlockBytes() >= sizeof(Entity) + sizeof(V5Oversized) + sizeof(V5Pos));
        CHECK_EQ(arch.ChunkBlockAlignment(), std::size_t{64});

        const ChunkLocation loc0 = arch.AllocateRow(MakeEntity(100));
        const ChunkLocation loc1 = arch.AllocateRow(MakeEntity(200));
        const ChunkLocation loc2 = arch.AllocateRow(MakeEntity(300));
        CHECK_EQ(arch.ChunkCount(), std::size_t{3});
        CHECK_EQ(loc0.chunk_index, std::uint32_t{0});
        CHECK_EQ(loc1.chunk_index, std::uint32_t{1});
        CHECK_EQ(loc2.chunk_index, std::uint32_t{2});

        CHECK(IsAligned(arch.GetRaw(loc0, 0), alignof(V5Oversized)));
        arch.Get<V5Oversized>(loc0, 0).tag = 1111;
        arch.Get<V5Oversized>(loc1, 0).tag = 2222;
        arch.Get<V5Oversized>(loc2, 0).tag = 3333;
        arch.Get<V5Pos>(loc2, 1) = V5Pos{7.f, 8.f, 9.f};

        // SwapRemove entity 100 -> entity 300 moves into chunk 0, chunk 2 returns to pool.
        const auto moved = arch.SwapRemove(loc0);
        CHECK(moved.has_value());
        CHECK(*moved == MakeEntity(300));
        CHECK_EQ(arch.ChunkCount(), std::size_t{2});
        CHECK_EQ(pool.PooledCount(), std::size_t{1});
        CHECK_EQ(arch.Get<V5Oversized>(loc0, 0).tag, std::uint64_t{3333});
        CHECK_EQ(arch.Get<V5Pos>(loc0, 1).z, 9.f);

        // Re-allocating reuses the pooled oversized chunk!
        const std::size_t allocs_before = tracker.TotalAllocations();
        const ChunkLocation loc3 = arch.AllocateRow(MakeEntity(400));
        CHECK_EQ(loc3.chunk_index, std::uint32_t{2});
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
        CHECK_EQ(tracker.TotalAllocations(), allocs_before);
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

TEST(V05_ChunkArchetypeZeroSizeTagsAndEmptyColumns) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype without_tag({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)}}, 16384,
                                   &pool);
        ChunkArchetype with_tag({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                                 ChunkColumnDesc{2, 0, alignof(V5Tag)}},
                                16384, &pool);

        // Zero-size tag consumes zero bytes per entity.
        CHECK_EQ(with_tag.EntitiesPerChunk(), without_tag.EntitiesPerChunk());

        const ChunkLocation loc = with_tag.AllocateRow(MakeEntity(1));
        CHECK(with_tag.GetRaw(loc, 0) != nullptr);
        CHECK(with_tag.GetRaw(loc, 1) == nullptr);
        CHECK_THROWS_AS((void)with_tag.Get<V5Tag>(loc, 1), EkitException);

        with_tag.ForEachChunk([](ChunkView view) {
            CHECK(view.Column<V5Pos>(0) != nullptr);
            CHECK(view.RawColumn(1) == nullptr);
            CHECK(view.Column<V5Tag>(1) == nullptr);
            CHECK(view.ColumnSpan<V5Tag>(1).empty());
        });

        // Tag-only archetype (all columns size 0) and 0-column archetype.
        ChunkArchetype tag_only({ChunkColumnDesc{10, 0, 1}}, 8192, &pool);
        CHECK_EQ(tag_only.EntitiesPerChunk(), static_cast<std::uint32_t>(8192 / sizeof(Entity)));
        const ChunkLocation tloc = tag_only.AllocateRow(MakeEntity(9));
        CHECK(tag_only.EntityAt(tloc) == MakeEntity(9));
        CHECK(tag_only.GetRaw(tloc, 0) == nullptr);

        ChunkArchetype entity_only({}, 8192, &pool);
        CHECK_EQ(entity_only.EntitiesPerChunk(),
                 static_cast<std::uint32_t>(8192 / sizeof(Entity)));
        const ChunkLocation eloc = entity_only.AllocateRow(MakeEntity(77));
        CHECK(entity_only.EntityAt(eloc) == MakeEntity(77));
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 7. Cross-Chunk SwapRemove & Change Version Propagation
// ---------------------------------------------------------------------------

TEST(V05_ChunkArchetypeSwapRemoveAcrossBoundaries) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                             ChunkColumnDesc{2, sizeof(V5Vel), alignof(V5Vel)}},
                            8192, &pool);

        const std::uint32_t cap = arch.EntitiesPerChunk();
        const std::uint32_t count = cap * 3 + 2; // 4 chunks (3 full + 2 in chunk 3)

        std::unordered_map<Entity, ChunkLocation> locations;
        locations.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const Entity e = MakeEntity(i + 1);
            const ChunkLocation loc = arch.AllocateRow(e);
            arch.Get<V5Pos>(loc, 0) = V5Pos{static_cast<float>(i), static_cast<float>(i * 2), 0.f};
            arch.Get<V5Vel>(loc, 1) = V5Vel{static_cast<float>(i) + 0.25f, -3.f};
            locations[e] = loc;
        }
        CHECK_EQ(arch.ChunkCount(), std::size_t{4});

        auto remove_entity = [&](Entity e) {
            const auto it = locations.find(e);
            CHECK(it != locations.end());
            const ChunkLocation loc = it->second;
            const auto moved = arch.SwapRemove(loc);
            locations.erase(it);
            if (moved.has_value()) {
                locations[*moved] = loc;
            }
        };

        // Remove from chunk 0 row 0 -> moves last row of chunk 3.
        remove_entity(MakeEntity(1));
        CHECK_EQ(arch.ChunkCount(), std::size_t{4});
        CHECK_EQ(arch.ChunkAt(3).Count(), std::uint32_t{1});

        // Remove another from chunk 0 -> chunk 3 becomes empty and returns to pool!
        remove_entity(MakeEntity(5));
        CHECK_EQ(arch.ChunkCount(), std::size_t{3});
        CHECK_EQ(pool.PooledCount(), std::size_t{1});

        // Remove from chunk 1 middle and from the very last slot of chunk 2.
        remove_entity(MakeEntity(cap + 10));
        const Entity tail = arch.EntityAt(
            ChunkLocation{static_cast<std::uint32_t>(arch.ChunkCount() - 1),
                          arch.ChunkAt(static_cast<std::uint32_t>(arch.ChunkCount() - 1)).Count() -
                              1});
        const ChunkLocation tail_loc = locations[tail];
        const auto moved_tail = arch.SwapRemove(tail_loc);
        CHECK(!moved_tail.has_value());
        locations.erase(tail);

        // Verify packed invariant: every chunk before the last is 100% full.
        for (std::uint32_t c = 0; c + 1 < arch.ChunkCount(); ++c) {
            CHECK_EQ(arch.ChunkAt(c).Count(), arch.EntitiesPerChunk());
        }

        // Verify every surviving entity's location and component payload.
        CHECK_EQ(arch.EntityCount(), locations.size());
        for (const auto& [e, loc] : locations) {
            CHECK(arch.EntityAt(loc) == e);
            const std::uint32_t idx = e.GetIndex() - 1;
            const V5Pos& p = arch.Get<V5Pos>(loc, 0);
            const V5Vel& v = arch.Get<V5Vel>(loc, 1);
            CHECK_EQ(p.x, static_cast<float>(idx));
            CHECK_EQ(p.y, static_cast<float>(idx * 2));
            CHECK_EQ(v.vx, static_cast<float>(idx) + 0.25f);
        }
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

TEST(V05_ChunkChangeVersionFilteringAndPropagation) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                             ChunkColumnDesc{2, sizeof(V5Vel), alignof(V5Vel)}},
                            8192, &pool);

        const std::uint32_t cap = arch.EntitiesPerChunk();
        // Create 3 chunks.
        for (std::uint32_t i = 0; i < cap * 2 + 4; ++i) {
            const ChunkLocation loc = arch.AllocateRow(MakeEntity(i + 1));
            arch.Get<V5Pos>(loc, 0).x = static_cast<float>(i);
        }
        CHECK_EQ(arch.ChunkCount(), std::size_t{3});

        // Initially all column versions are 0.
        CHECK(!arch.ChunkChangedSince(0, 0, 0));
        CHECK(!arch.ChunkChangedSince(1, 0, 0));
        CHECK(!arch.ChunkChangedSince(2, 0, 0));

        // Touch chunk 0 col 0 at v5, chunk 2 col 0 at v10, chunk 1 col 1 at v8.
        arch.TouchColumnVersion(0, 0, 5);
        arch.TouchColumnVersion(2, 0, 10);
        arch.TouchColumnVersion(1, 1, 8);

        // Monotonic guard: touching with a smaller version must not regress.
        arch.TouchColumnVersion(2, 0, 3);
        CHECK_EQ(arch.ColumnVersion(2, 0), std::uint64_t{10});

        CHECK(arch.ChunkChangedSince(0, 0, 4));
        CHECK(!arch.ChunkChangedSince(0, 0, 5));
        CHECK(!arch.ChunkChangedSince(1, 0, 0));
        CHECK(arch.ChunkChangedSince(2, 0, 5));
        CHECK(arch.ChunkChangedSince(1, 1, 7));

        std::vector<std::uint32_t> visited;
        arch.ForEachChunkChangedSince(0, 5, [&](ChunkView view) {
            visited.push_back(view.ChunkIndex());
        });
        CHECK_EQ(visited.size(), std::size_t{1});
        CHECK_EQ(visited[0], std::uint32_t{2});

        // SwapRemove from chunk 1 (col 0 version == 0) moves an entity from
        // chunk 2 (col 0 version == 10) into chunk 1 -> chunk 1 col 0 must now
        // report version >= 10 so changed queries don't miss the moved entity!
        const auto moved = arch.SwapRemove(ChunkLocation{1, 0});
        CHECK(moved.has_value());
        CHECK_EQ(arch.ColumnVersion(1, 0), std::uint64_t{10});
        CHECK(arch.ChunkChangedSince(1, 0, 5));
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 8. Move Semantics & Overflow Safety
// ---------------------------------------------------------------------------

TEST(V05_ChunkArchetypeMoveAndOverflowGuard) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype a({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)}}, 8192, &pool);
        const ChunkLocation loc = a.AllocateRow(MakeEntity(123));
        a.Write<V5Pos>(loc, 0, V5Pos{9.f, 8.f, 7.f});

        ChunkArchetype b(std::move(a));
        CHECK_EQ(b.EntityCount(), std::size_t{1});
        CHECK_EQ(b.Get<V5Pos>(loc, 0).x, 9.f);

        ChunkArchetype c;
        c = std::move(b);
        CHECK_EQ(c.EntityCount(), std::size_t{1});
        CHECK_EQ(c.Get<V5Pos>(loc, 0).z, 7.f);
        CHECK(c.EntityAt(loc) == MakeEntity(123));

        // Overflow guard on impossible component size (aligned multiple of 8).
        constexpr std::size_t kHugeAligned =
            ((std::numeric_limits<std::size_t>::max)() / 8) * 8;
        CHECK_THROWS_AS(ChunkArchetype({ChunkColumnDesc{1, kHugeAligned, 8}}, 16384, &pool),
                        EkitException);
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 8b. Regression Tests (v0.5.0 Review Fixes)
// ---------------------------------------------------------------------------

TEST(V05_LinearScratchResourceEdgeCasesAndBadAllocSafety) {
    // 1. allocate(0, align) at exact slab boundary must not alias or return one-past-the-end.
    {
        TrackingMemoryResource upstream;
        alignas(64) std::byte stack_buf[64]{};
        {
            LinearScratchResource scratch(stack_buf, sizeof(stack_buf), &upstream);
            void* full = scratch.allocate(64, 64);
            CHECK(full == stack_buf);
            CHECK_EQ(upstream.TotalAllocations(), std::size_t{0});

            void* z0 = scratch.allocate(0, 16);
            void* z1 = scratch.allocate(0, 16);
            CHECK(z0 != nullptr);
            CHECK(z1 != nullptr);
            CHECK(z0 != stack_buf + sizeof(stack_buf));
            CHECK(z1 != stack_buf + sizeof(stack_buf));
            CHECK(z0 != z1);
            CHECK(IsAligned(z0, 16));
            CHECK(IsAligned(z1, 16));
            CHECK(upstream.TotalAllocations() >= 1);
        }
        CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
        CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
    }

    // 2. Buffer ctor with (buf, 0) ignores the empty buffer cleanly.
    {
        TrackingMemoryResource upstream;
        alignas(16) std::byte dummy[16]{};
        {
            LinearScratchResource scratch(dummy, 0, &upstream);
            CHECK_EQ(scratch.Capacity(), std::size_t{0});
            CHECK_EQ(scratch.BlockCount(), std::size_t{0});
            void* p = scratch.allocate(32, 16);
            CHECK(p != nullptr);
            CHECK(IsAligned(p, 16));
            CHECK_EQ(upstream.ActiveAllocations(), std::size_t{1});
        }
        CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
        CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
    }

    // 3. Release() resets next_block_size_ back to initial_block_size_.
    {
        TrackingMemoryResource upstream;
        {
            LinearScratchResource scratch(256, &upstream);
            CHECK_EQ(upstream.CurrentBytes(), std::size_t{256});
            (void)scratch.allocate(256, 16);
            (void)scratch.allocate(512, 16);
            (void)scratch.allocate(1024, 16);
            CHECK(upstream.CurrentBytes() >= 1792);

            scratch.Release();
            CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
            CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});

            void* fresh = scratch.allocate(32, 16);
            CHECK(fresh != nullptr);
            CHECK_EQ(upstream.CurrentBytes(), std::size_t{256});
            CHECK_EQ(scratch.Capacity(), std::size_t{256});
        }
        CHECK_EQ(upstream.CurrentBytes(), std::size_t{0});
        CHECK_EQ(upstream.ActiveAllocations(), std::size_t{0});
    }

    // 4. Strong exception safety on std::bad_alloc (stack buffer + null upstream).
    {
        alignas(64) std::byte stack_buf[256]{};
        LinearScratchResource scratch(stack_buf, sizeof(stack_buf),
                                      std::pmr::null_memory_resource());
        void* first = scratch.allocate(128, 16);
        CHECK(first != nullptr);
        CHECK_THROWS_AS((void)scratch.allocate(1024, 16), std::bad_alloc);
        // Remaining 128 bytes in stack_buf must still be intact and usable.
        void* second = scratch.allocate(64, 16);
        CHECK(second != nullptr);
        CHECK(static_cast<std::byte*>(second) >= stack_buf + 128);
        CHECK(static_cast<std::byte*>(second) + 64 <= stack_buf + sizeof(stack_buf));
    }

    // 5. Strong exception safety when scanning reusable owned slabs after Reset().
    {
        struct FailingUpstream : std::pmr::memory_resource {
            bool fail = false;
            std::pmr::memory_resource* inner = std::pmr::get_default_resource();
            void* do_allocate(std::size_t bytes, std::size_t alignment) override {
                if (fail) {
                    throw std::bad_alloc();
                }
                return inner->allocate(bytes, alignment);
            }
            void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
                inner->deallocate(p, bytes, alignment);
            }
            bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
                return this == &other;
            }
        } upstream;

        LinearScratchResource scratch(128, &upstream);
        (void)scratch.allocate(128, 16);
        (void)scratch.allocate(256, 16); // acquires second slab (>= 256 bytes)
        scratch.Reset();
        (void)scratch.allocate(64, 16); // half of first slab used

        upstream.fail = true;
        // Too large for remaining first slab and second slab -> throws bad_alloc.
        CHECK_THROWS_AS((void)scratch.allocate(4096, 16), std::bad_alloc);
        // First slab's remaining 64 bytes AND second slab must still be reusable!
        void* p_first = scratch.allocate(64, 16);
        void* p_second = scratch.allocate(200, 16);
        CHECK(p_first != nullptr);
        CHECK(p_second != nullptr);
    }
}

TEST(V05_TrackingMemoryResourceConcurrentResetPeak) {
    TrackingMemoryResource tracker;
    void* baseline = tracker.allocate(512, 64);

    std::atomic<bool> stop{false};
    std::thread resetter([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            tracker.ResetPeak();
        }
    });

    std::vector<std::thread> workers;
    for (int t = 0; t < 3; ++t) {
        workers.emplace_back([&tracker]() {
            for (int i = 0; i < 300; ++i) {
                void* p = tracker.allocate(256, 64);
                tracker.deallocate(p, 256, 64);
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    stop.store(true, std::memory_order_relaxed);
    resetter.join();

    CHECK_EQ(tracker.CurrentBytes(), std::size_t{512});
    CHECK(tracker.PeakBytes() >= tracker.CurrentBytes());

    tracker.deallocate(baseline, 512, 64);
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

TEST(V05_ChunkPoolNonMovableAndSoleEntitySwapRemove) {
    static_assert(!std::is_copy_constructible_v<ChunkPool>);
    static_assert(!std::is_copy_assignable_v<ChunkPool>);
    static_assert(!std::is_move_constructible_v<ChunkPool>);
    static_assert(!std::is_move_assignable_v<ChunkPool>);

    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)}}, 8192, &pool);

        const ChunkLocation loc = arch.AllocateRow(MakeEntity(1));
        arch.Write<V5Pos>(loc, 0, V5Pos{1.f, 2.f, 3.f});
        CHECK_EQ(arch.ChunkCount(), std::size_t{1});
        CHECK_EQ(arch.EntityCount(), std::size_t{1});

        const auto moved = arch.SwapRemove(loc);
        CHECK(!moved.has_value());
        CHECK_EQ(arch.EntityCount(), std::size_t{0});
        CHECK_EQ(arch.ChunkCount(), std::size_t{0});
        CHECK_EQ(pool.PooledCount(), std::size_t{1});
        CHECK_EQ(pool.ActiveCount(), std::size_t{0});

        const std::size_t allocs_before = tracker.TotalAllocations();
        const ChunkLocation loc2 = arch.AllocateRow(MakeEntity(2));
        CHECK_EQ(loc2.chunk_index, std::uint32_t{0});
        CHECK_EQ(loc2.row_in_chunk, std::uint32_t{0});
        CHECK_EQ(tracker.TotalAllocations(), allocs_before);
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

TEST(V05_ChunkArchetypeValidationAndLargeChunkAlignment) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);

        // 1. Reject non-multiple-of-alignment column size.
        CHECK_THROWS_AS(ChunkArchetype({ChunkColumnDesc{1, 12, 8}}, 16384, &pool), EkitException);

        // 2. Reject duplicate non-zero ComponentTypeId.
        CHECK_THROWS_AS(ChunkArchetype({ChunkColumnDesc{7, sizeof(V5Pos), alignof(V5Pos)},
                                        ChunkColumnDesc{7, sizeof(V5Vel), alignof(V5Vel)}},
                                       16384, &pool),
                        EkitException);

        // 3. Reject misaligned Get<T> and mismatched ColumnDataAs<T>.
        ChunkArchetype low_align(
            {ChunkColumnDesc{1, sizeof(V5Aligned64), 4},
             ChunkColumnDesc{2, sizeof(V5Pos), alignof(V5Pos)}},
            16384, &pool);
        const ChunkLocation loc = low_align.AllocateRow(MakeEntity(10));
        CHECK_THROWS_AS((void)low_align.Get<V5Aligned64>(loc, 0), EkitException);
        CHECK_THROWS_AS((void)low_align.Get<V5Vel>(loc, 1), EkitException);

        low_align.ForEachChunk([](ChunkView view) {
            CHECK(view.Column<V5Aligned64>(0) == nullptr);
            CHECK(view.Column<V5Vel>(1) == nullptr);
            CHECK(view.Column<V5Pos>(1) != nullptr);
            static_assert(std::is_const_v<std::remove_reference_t<decltype(view.RawChunk())>>);
        });

        // 4. chunk_alignment > chunk_size_bytes (e.g., 16 KiB align on 8 KiB preset).
        ChunkArchetype large_align({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)}}, 8192,
                                   &pool, 16384);
        CHECK_EQ(large_align.ChunkBlockAlignment(), std::size_t{16384});
        CHECK(large_align.ChunkBlockBytes() >= large_align.ChunkBlockAlignment());
        CHECK_EQ(large_align.ChunkBlockBytes() % large_align.ChunkBlockAlignment(),
                 std::size_t{0});

        const ChunkLocation la_loc = large_align.AllocateRow(MakeEntity(99));
        large_align.Write<V5Pos>(la_loc, 0, V5Pos{4.f, 5.f, 6.f});
        CHECK(IsAligned(large_align.ChunkAt(0).RawData(), 16384));
        CHECK_EQ(large_align.Get<V5Pos>(la_loc, 0).y, 5.f);
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// 9. High-Volume 50,000-Entity Create / Delete / Reuse Stress Test
// ---------------------------------------------------------------------------

TEST(V05_ChunkArchetypeStress50kEntitiesAndPoolReuse) {
    TrackingMemoryResource tracker;
    {
        ChunkPool pool(&tracker);
        ChunkArchetype arch({ChunkColumnDesc{1, sizeof(V5Pos), alignof(V5Pos)},
                             ChunkColumnDesc{2, sizeof(V5Vel), alignof(V5Vel)}},
                            16384, &pool);

        constexpr std::uint32_t kInitialCount = 50000;
        constexpr std::uint32_t kDeleteCount = 30000;

        std::vector<Entity> live_entities;
        live_entities.reserve(kInitialCount);
        std::unordered_map<Entity, ChunkLocation> locations;
        locations.reserve(kInitialCount);

        for (std::uint32_t i = 0; i < kInitialCount; ++i) {
            const Entity e = MakeEntity(i + 1, 1);
            const ChunkLocation loc = arch.AllocateRow(e);
            arch.Get<V5Pos>(loc, 0) =
                V5Pos{static_cast<float>(i), static_cast<float>(i) * 0.5f, 1.f};
            arch.Get<V5Vel>(loc, 1) = V5Vel{static_cast<float>(i & 1023u), 2.f};
            live_entities.push_back(e);
            locations.emplace(e, loc);
        }

        CHECK_EQ(arch.EntityCount(), static_cast<std::size_t>(kInitialCount));
        const std::size_t peak_chunks = arch.ChunkCount();
        const std::size_t allocs_after_initial = tracker.TotalAllocations();
        CHECK_EQ(allocs_after_initial, peak_chunks);

        // Pseudo-randomly delete 30,000 entities while tracking SwapRemove moves.
        std::mt19937 rng(0xE05050u);
        for (std::uint32_t d = 0; d < kDeleteCount; ++d) {
            const std::size_t pick = rng() % live_entities.size();
            const Entity victim = live_entities[pick];
            live_entities[pick] = live_entities.back();
            live_entities.pop_back();

            const auto it = locations.find(victim);
            CHECK(it != locations.end());
            const ChunkLocation loc = it->second;
            const auto moved = arch.SwapRemove(loc);
            locations.erase(it);
            if (moved.has_value()) {
                locations[*moved] = loc;
            }
        }

        CHECK_EQ(arch.EntityCount(), static_cast<std::size_t>(kInitialCount - kDeleteCount));
        CHECK(pool.PooledCount() > 0);

        // Recreate 30,000 new entities: ALL chunks must come from ChunkPool
        // with ZERO additional upstream allocations!
        for (std::uint32_t i = 0; i < kDeleteCount; ++i) {
            const std::uint32_t id = kInitialCount + i + 1;
            const Entity e = MakeEntity(id, 2);
            const ChunkLocation loc = arch.AllocateRow(e);
            const std::uint32_t key = id - 1;
            arch.Get<V5Pos>(loc, 0) =
                V5Pos{static_cast<float>(key), static_cast<float>(key) * 0.5f, 1.f};
            arch.Get<V5Vel>(loc, 1) = V5Vel{static_cast<float>(key & 1023u), 2.f};
            live_entities.push_back(e);
            locations.emplace(e, loc);
        }

        CHECK_EQ(arch.EntityCount(), static_cast<std::size_t>(kInitialCount));
        CHECK_EQ(tracker.TotalAllocations(), allocs_after_initial);
        CHECK_EQ(pool.PooledCount(), std::size_t{0});

        // Verify all 50,000 live entities via ForEachChunk.
        std::size_t visited = 0;
        arch.ForEachChunk([&](ChunkView view) {
            const auto ents = view.Entities();
            const V5Pos* pos = view.Column<V5Pos>(0);
            const V5Vel* vel = view.Column<V5Vel>(1);
            for (std::uint32_t r = 0; r < view.Count(); ++r) {
                const Entity e = ents[r];
                const auto it = locations.find(e);
                CHECK(it != locations.end());
                CHECK_EQ(it->second.chunk_index, view.ChunkIndex());
                CHECK_EQ(it->second.row_in_chunk, r);
                const std::uint32_t key = e.GetIndex() - 1;
                CHECK_EQ(pos[r].x, static_cast<float>(key));
                CHECK_EQ(vel[r].vx, static_cast<float>(key & 1023u));
                ++visited;
            }
        });
        CHECK_EQ(visited, static_cast<std::size_t>(kInitialCount));

        // Clear all entities and trim pool -> zero live upstream memory.
        arch.Clear();
        CHECK_EQ(arch.EntityCount(), std::size_t{0});
        CHECK_EQ(arch.ChunkCount(), std::size_t{0});
        CHECK_EQ(pool.PooledCount(), peak_chunks);

        arch.TrimExcess();
        CHECK_EQ(pool.PooledCount(), std::size_t{0});
        CHECK_EQ(pool.AllocatedBytes(), std::size_t{0});
        CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
        CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    }
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
}

} // namespace
