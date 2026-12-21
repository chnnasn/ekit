#pragma once
// ekit - chunk.hpp
//
// Fixed-size SoA Chunk storage backend (Unity DOTS style) for ekit v0.5.0+.
// Entities sharing the same archetype are packed into fixed-size aligned memory
// blocks (8/16/32/64 KiB presets, or dedicated blocks for oversized components),
// with contiguous per-component columns and chunk-level change version tracking.

#include "component.hpp"
#include "core.hpp"
#include "entity.hpp"
#include "memory.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace ekit {

static_assert(std::is_trivially_copyable_v<Entity> && std::is_trivially_destructible_v<Entity>,
              "ekit::Entity must be trivially copyable and trivially destructible for Chunk storage.");

// ---------------------------------------------------------------------------
// Column descriptors & computed chunk layout
// ---------------------------------------------------------------------------

struct ChunkColumnDesc {
    ComponentTypeId type_id = kInvalidComponentTypeId;
    std::size_t size = 0;
    std::size_t alignment = 1;
};

struct ChunkColumnLayout {
    ComponentTypeId type_id = kInvalidComponentTypeId;
    std::size_t size = 0;
    std::size_t alignment = 1;
    std::size_t offset_in_chunk = 0;
};

struct ChunkLocation {
    std::uint32_t chunk_index = 0;
    std::uint32_t row_in_chunk = 0;

    constexpr bool operator==(const ChunkLocation&) const noexcept = default;
};

namespace detail {

inline constexpr std::size_t NormalizeColumnAlignment(std::size_t alignment) noexcept {
    if (alignment <= 1) {
        return 1;
    }
    constexpr std::size_t kMaxPow2 =
        std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    if (alignment >= kMaxPow2) {
        return kMaxPow2;
    }
    return std::bit_ceil(alignment);
}

inline constexpr std::optional<std::size_t> CheckedAlignUp(std::size_t value,
                                                           std::size_t align) noexcept {
    if (align <= 1) {
        return value;
    }
    const std::size_t rem = value & (align - 1);
    if (rem == 0) {
        return value;
    }
    const std::size_t pad = align - rem;
    if (value > (std::numeric_limits<std::size_t>::max)() - pad) {
        return std::nullopt;
    }
    return value + pad;
}

struct ComputedChunkLayout {
    std::vector<ChunkColumnLayout> layouts;
    std::uint32_t entities_per_chunk = 0;
    std::size_t block_bytes = 0;
    std::size_t block_alignment = kDefaultChunkAlignment;
    std::size_t per_entity_bytes = sizeof(Entity);
    bool is_oversized = false;
};

inline std::optional<std::size_t> RequiredChunkBytes(
    std::size_t capacity,
    const std::vector<ChunkColumnLayout>& layouts,
    const std::vector<std::size_t>& placement_order,
    std::vector<std::size_t>* out_offsets) noexcept {
    if (capacity == 0) {
        return std::size_t{0};
    }
    constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)();
    if (capacity > kMaxSize / sizeof(Entity)) {
        return std::nullopt;
    }
    std::size_t cursor = capacity * sizeof(Entity);

    if (out_offsets != nullptr) {
        out_offsets->assign(layouts.size(), 0);
    }

    for (std::size_t col_idx : placement_order) {
        const ChunkColumnLayout& col = layouts[col_idx];
        if (col.size == 0) {
            continue;
        }
        const auto aligned = CheckedAlignUp(cursor, col.alignment);
        if (!aligned.has_value()) {
            return std::nullopt;
        }
        if (capacity > kMaxSize / col.size) {
            return std::nullopt;
        }
        const std::size_t col_bytes = capacity * col.size;
        if (*aligned > kMaxSize - col_bytes) {
            return std::nullopt;
        }
        if (out_offsets != nullptr) {
            (*out_offsets)[col_idx] = *aligned;
        }
        cursor = *aligned + col_bytes;
    }

    return cursor;
}

inline ComputedChunkLayout ComputeChunkLayout(std::span<const ChunkColumnDesc> columns,
                                              std::size_t requested_chunk_bytes,
                                              std::size_t requested_chunk_alignment) {
    ComputedChunkLayout result;
    const std::size_t target_bytes = NormalizeChunkSizeBytes(requested_chunk_bytes);
    std::size_t block_align = NormalizeChunkAlignment(requested_chunk_alignment);
    block_align = (std::max)(block_align, NormalizeColumnAlignment(alignof(Entity)));

    result.layouts.reserve(columns.size());
    std::vector<std::size_t> placement_order;
    placement_order.reserve(columns.size());

    std::size_t per_entity = sizeof(Entity);
    constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)();

    for (std::size_t i = 0; i < columns.size(); ++i) {
        const ChunkColumnDesc& desc = columns[i];
        const std::size_t col_align =
            (desc.size == 0) ? std::size_t{1} : NormalizeColumnAlignment(desc.alignment);
        if (desc.size != 0) {
            if ((desc.size % col_align) != 0) {
                throw EkitException(
                    "ekit: chunk column size must be a multiple of its alignment.");
            }
            block_align = (std::max)(block_align, col_align);
            if (desc.size > kMaxSize - per_entity) {
                throw EkitException("ekit: chunk archetype component sizes overflow size_t.");
            }
            per_entity += desc.size;
            placement_order.push_back(i);
        }
        result.layouts.push_back(ChunkColumnLayout{
            desc.type_id,
            desc.size,
            col_align,
            0,
        });
    }

    // Place columns with larger alignment first to minimize internal padding.
    std::stable_sort(placement_order.begin(), placement_order.end(),
                     [&result](std::size_t a, std::size_t b) {
                         return result.layouts[a].alignment > result.layouts[b].alignment;
                     });

    result.block_alignment = block_align;
    result.per_entity_bytes = per_entity;

    std::vector<std::size_t> offsets;
    const auto bytes_for_one =
        RequiredChunkBytes(1, result.layouts, placement_order, &offsets);
    if (!bytes_for_one.has_value()) {
        throw EkitException("ekit: chunk layout size overflow for a single entity.");
    }

    if (*bytes_for_one > target_bytes) {
        // Oversized entity: allocate a dedicated chunk holding 1 entity rather
        // than failing or dividing by zero.
        const auto aligned_total = CheckedAlignUp(*bytes_for_one, block_align);
        if (!aligned_total.has_value()) {
            throw EkitException("ekit: oversized chunk block size alignment overflow.");
        }
        result.entities_per_chunk = 1;
        result.is_oversized = true;
        result.block_bytes = *aligned_total;
        for (std::size_t i = 0; i < result.layouts.size(); ++i) {
            result.layouts[i].offset_in_chunk = offsets[i];
        }
        return result;
    }

    // Exact binary search for the maximum capacity that fits in target_bytes.
    std::size_t upper = target_bytes / per_entity;
    const std::size_t max_u32 =
        static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
    if (upper > max_u32) {
        upper = max_u32;
    }
    if (upper < 1) {
        upper = 1;
    }

    std::size_t lo = 1;
    std::size_t hi = upper;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo + 1) / 2;
        const auto req = RequiredChunkBytes(mid, result.layouts, placement_order, nullptr);
        if (req.has_value() && *req <= target_bytes) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }

    const auto final_req = RequiredChunkBytes(lo, result.layouts, placement_order, &offsets);
    if (!final_req.has_value() || *final_req > target_bytes) {
        throw EkitException("ekit: failed to compute valid chunk layout.");
    }

    const auto aligned_block = CheckedAlignUp(target_bytes, block_align);
    if (!aligned_block.has_value()) {
        throw EkitException("ekit: chunk block size alignment overflow.");
    }

    result.entities_per_chunk = static_cast<std::uint32_t>(lo);
    result.block_bytes = *aligned_block;
    result.is_oversized = false;
    for (std::size_t i = 0; i < result.layouts.size(); ++i) {
        result.layouts[i].offset_in_chunk = offsets[i];
    }
    return result;
}

} // namespace detail

// ---------------------------------------------------------------------------
// ChunkPool
// ---------------------------------------------------------------------------

// Single-threaded pool of freed raw chunk blocks keyed by exact
// (byte size, alignment), delegating backing allocations to a
// std::pmr::memory_resource.
// Lifetime contract: ChunkPool is non-copyable and non-movable and MUST
// outlive all Chunk and ChunkArchetype instances bound to it.
class ChunkPool {
public:
    explicit ChunkPool(std::pmr::memory_resource* resource = nullptr) noexcept
        : resource_(resource != nullptr ? resource : std::pmr::get_default_resource()) {}

    ~ChunkPool() {
        TrimExcess();
        assert(ActiveCount() == 0 &&
               "ekit::ChunkPool destroyed while bound chunks are still active.");
    }

    ChunkPool(const ChunkPool&) = delete;
    ChunkPool& operator=(const ChunkPool&) = delete;
    ChunkPool(ChunkPool&&) = delete;
    ChunkPool& operator=(ChunkPool&&) = delete;

    void* Acquire(std::size_t bytes, std::size_t alignment) {
        if (bytes == 0) {
            throw EkitException("ekit::ChunkPool::Acquire: chunk byte size must be > 0.");
        }
        const std::size_t norm_align = NormalizePoolAlignment(alignment);
        for (Bucket& bucket : buckets_) {
            if (bucket.bytes == bytes && bucket.alignment == norm_align) {
                if (!bucket.free_blocks.empty()) {
                    void* ptr = bucket.free_blocks.back();
                    bucket.free_blocks.pop_back();
                    --pooled_count_;
                    pooled_bytes_ -= bytes;
                    return ptr;
                }
                break;
            }
        }

        void* ptr = resource_->allocate(bytes, norm_align);
        allocated_bytes_ += bytes;
        ++total_blocks_;
        return ptr;
    }

    void Release(void* ptr, std::size_t bytes, std::size_t alignment) noexcept {
        if (ptr == nullptr || bytes == 0) {
            return;
        }
        const std::size_t norm_align = NormalizePoolAlignment(alignment);
        try {
            for (Bucket& bucket : buckets_) {
                if (bucket.bytes == bytes && bucket.alignment == norm_align) {
                    bucket.free_blocks.push_back(ptr);
                    ++pooled_count_;
                    pooled_bytes_ += bytes;
                    return;
                }
            }
            Bucket bucket;
            bucket.bytes = bytes;
            bucket.alignment = norm_align;
            bucket.free_blocks.push_back(ptr);
            buckets_.push_back(std::move(bucket));
            ++pooled_count_;
            pooled_bytes_ += bytes;
        } catch (...) {
            // Never leak on metadata OOM: fall back to direct deallocation.
            resource_->deallocate(ptr, bytes, norm_align);
            allocated_bytes_ -= bytes;
            --total_blocks_;
        }
    }

    void TrimExcess() noexcept {
        for (Bucket& bucket : buckets_) {
            for (void* ptr : bucket.free_blocks) {
                resource_->deallocate(ptr, bucket.bytes, bucket.alignment);
                allocated_bytes_ -= bucket.bytes;
                --total_blocks_;
            }
            bucket.free_blocks.clear();
        }
        std::vector<Bucket>{}.swap(buckets_);
        pooled_count_ = 0;
        pooled_bytes_ = 0;
    }

    std::size_t PooledCount() const noexcept {
        return pooled_count_;
    }

    std::size_t PooledBytes() const noexcept {
        return pooled_bytes_;
    }

    // Total bytes currently owned from the upstream memory_resource
    // (checked-out active chunks + idle pooled chunks).
    std::size_t AllocatedBytes() const noexcept {
        return allocated_bytes_;
    }

    std::size_t ActiveBytes() const noexcept {
        return allocated_bytes_ - pooled_bytes_;
    }

    std::size_t ActiveCount() const noexcept {
        return total_blocks_ - pooled_count_;
    }

    std::pmr::memory_resource* MemoryResource() const noexcept {
        return resource_;
    }

private:
    struct Bucket {
        std::size_t bytes = 0;
        std::size_t alignment = kDefaultChunkAlignment;
        std::vector<void*> free_blocks;
    };

    static constexpr std::size_t NormalizePoolAlignment(std::size_t alignment) noexcept {
        return (std::max)(detail::NormalizeColumnAlignment(alignment), alignof(std::max_align_t));
    }

    std::pmr::memory_resource* resource_;
    std::vector<Bucket> buckets_;
    std::size_t allocated_bytes_ = 0;
    std::size_t pooled_bytes_ = 0;
    std::size_t pooled_count_ = 0;
    std::size_t total_blocks_ = 0;
};

// ---------------------------------------------------------------------------
// Chunk
// ---------------------------------------------------------------------------

// A single fixed-size aligned SoA memory block holding `count` (<= `capacity`)
// entities and their dense component columns, plus per-column change versions.
struct Chunk {
    std::uint32_t count = 0;
    std::uint32_t capacity = 0;
    std::vector<std::uint64_t> column_versions;

    Chunk() = default;

    // Archetype-managed constructor sharing the archetype's computed layout.
    Chunk(const std::vector<ChunkColumnLayout>* shared_layout,
          std::uint32_t cap,
          std::size_t bytes,
          std::size_t align,
          ChunkPool* pool,
          std::pmr::memory_resource* fallback_resource)
        : count(0),
          capacity(cap),
          column_versions(shared_layout != nullptr ? shared_layout->size() : 0, 0),
          shared_layout_(shared_layout),
          block_bytes_(bytes),
          block_alignment_(NormalizeChunkAlignment(align)),
          pool_(pool),
          resource_(pool != nullptr
                        ? nullptr
                        : (fallback_resource != nullptr ? fallback_resource
                                                        : std::pmr::get_default_resource())) {
        if (bytes > 0) {
            if (pool_ != nullptr) {
                data_ = static_cast<std::byte*>(pool_->Acquire(block_bytes_, block_alignment_));
            } else {
                data_ = static_cast<std::byte*>(
                    resource_->allocate(block_bytes_, block_alignment_));
            }
        }
    }

    // Standalone constructor allocating directly from a std::pmr::memory_resource.
    explicit Chunk(std::span<const ChunkColumnDesc> columns,
                   std::size_t chunk_size_bytes = kDefaultChunkSizeBytes,
                   std::pmr::memory_resource* resource = nullptr,
                   std::size_t chunk_alignment = kDefaultChunkAlignment) {
        auto computed = detail::ComputeChunkLayout(columns, chunk_size_bytes, chunk_alignment);
        owned_layout_ = std::move(computed.layouts);
        column_versions.assign(owned_layout_.size(), 0);
        capacity = computed.entities_per_chunk;
        block_bytes_ = computed.block_bytes;
        block_alignment_ = computed.block_alignment;
        resource_ = resource != nullptr ? resource : std::pmr::get_default_resource();
        data_ = static_cast<std::byte*>(resource_->allocate(block_bytes_, block_alignment_));
    }

    Chunk(std::initializer_list<ChunkColumnDesc> columns,
          std::size_t chunk_size_bytes = kDefaultChunkSizeBytes,
          std::pmr::memory_resource* resource = nullptr,
          std::size_t chunk_alignment = kDefaultChunkAlignment)
        : Chunk(std::span<const ChunkColumnDesc>(columns.begin(), columns.size()),
                chunk_size_bytes,
                resource,
                chunk_alignment) {}

    ~Chunk() {
        ReleaseBlock();
    }

    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;

    Chunk(Chunk&& other) noexcept
        : count(std::exchange(other.count, 0)),
          capacity(std::exchange(other.capacity, 0)),
          column_versions(std::move(other.column_versions)),
          data_(std::exchange(other.data_, nullptr)),
          shared_layout_(std::exchange(other.shared_layout_, nullptr)),
          owned_layout_(std::move(other.owned_layout_)),
          block_bytes_(std::exchange(other.block_bytes_, 0)),
          block_alignment_(std::exchange(other.block_alignment_, kDefaultChunkAlignment)),
          pool_(std::exchange(other.pool_, nullptr)),
          resource_(std::exchange(other.resource_, nullptr)) {}

    Chunk& operator=(Chunk&& other) noexcept {
        if (this != &other) {
            ReleaseBlock();
            count = std::exchange(other.count, 0);
            capacity = std::exchange(other.capacity, 0);
            column_versions = std::move(other.column_versions);
            data_ = std::exchange(other.data_, nullptr);
            shared_layout_ = std::exchange(other.shared_layout_, nullptr);
            owned_layout_ = std::move(other.owned_layout_);
            block_bytes_ = std::exchange(other.block_bytes_, 0);
            block_alignment_ = std::exchange(other.block_alignment_, kDefaultChunkAlignment);
            pool_ = std::exchange(other.pool_, nullptr);
            resource_ = std::exchange(other.resource_, nullptr);
        }
        return *this;
    }

    std::span<const ChunkColumnLayout> Layouts() const noexcept {
        if (shared_layout_ != nullptr) {
            return std::span<const ChunkColumnLayout>(*shared_layout_);
        }
        return std::span<const ChunkColumnLayout>(owned_layout_);
    }

    void RebindSharedLayout(const std::vector<ChunkColumnLayout>* shared_layout) noexcept {
        shared_layout_ = shared_layout;
    }

    void* ColumnData(std::size_t col_idx) noexcept {
        const auto layouts = Layouts();
        if (data_ == nullptr || col_idx >= layouts.size() || layouts[col_idx].size == 0) {
            return nullptr;
        }
        return data_ + layouts[col_idx].offset_in_chunk;
    }

    const void* ColumnData(std::size_t col_idx) const noexcept {
        const auto layouts = Layouts();
        if (data_ == nullptr || col_idx >= layouts.size() || layouts[col_idx].size == 0) {
            return nullptr;
        }
        return data_ + layouts[col_idx].offset_in_chunk;
    }

    template<typename T>
    T* ColumnDataAs(std::size_t col_idx) noexcept {
        using U = std::remove_const_t<T>;
        static_assert(
            std::is_trivially_copyable_v<U> && std::is_trivially_destructible_v<U>,
            "ekit::Chunk::ColumnDataAs<T> requires a trivially copyable and trivially destructible type.");
        const auto layouts = Layouts();
        if (data_ == nullptr || col_idx >= layouts.size() || layouts[col_idx].size != sizeof(U) ||
            layouts[col_idx].alignment < alignof(U)) {
            return nullptr;
        }
        return std::launder(reinterpret_cast<T*>(data_ + layouts[col_idx].offset_in_chunk));
    }

    template<typename T>
    const T* ColumnDataAs(std::size_t col_idx) const noexcept {
        using U = std::remove_const_t<T>;
        static_assert(
            std::is_trivially_copyable_v<U> && std::is_trivially_destructible_v<U>,
            "ekit::Chunk::ColumnDataAs<T> requires a trivially copyable and trivially destructible type.");
        const auto layouts = Layouts();
        if (data_ == nullptr || col_idx >= layouts.size() || layouts[col_idx].size != sizeof(U) ||
            layouts[col_idx].alignment < alignof(U)) {
            return nullptr;
        }
        return std::launder(
            reinterpret_cast<const T*>(data_ + layouts[col_idx].offset_in_chunk));
    }

    Entity* Entities() noexcept {
        return data_ != nullptr ? std::launder(reinterpret_cast<Entity*>(data_)) : nullptr;
    }

    const Entity* Entities() const noexcept {
        return data_ != nullptr ? std::launder(reinterpret_cast<const Entity*>(data_)) : nullptr;
    }

    std::byte* RawData() noexcept {
        return data_;
    }

    const std::byte* RawData() const noexcept {
        return data_;
    }

    std::uint32_t Count() const noexcept {
        return count;
    }

    std::uint32_t Capacity() const noexcept {
        return capacity;
    }

    bool IsFull() const noexcept {
        return count >= capacity;
    }

    bool IsEmpty() const noexcept {
        return count == 0;
    }

    std::size_t BlockBytes() const noexcept {
        return block_bytes_;
    }

    std::size_t BlockAlignment() const noexcept {
        return block_alignment_;
    }

    std::uint64_t ColumnVersion(std::size_t col_idx) const noexcept {
        if (col_idx >= column_versions.size()) {
            return 0;
        }
        return column_versions[col_idx];
    }

    void SetColumnVersion(std::size_t col_idx, std::uint64_t version) noexcept {
        if (col_idx < column_versions.size()) {
            column_versions[col_idx] = version;
        }
    }

    void TouchColumnVersion(std::size_t col_idx, std::uint64_t version) noexcept {
        if (col_idx < column_versions.size() && version > column_versions[col_idx]) {
            column_versions[col_idx] = version;
        }
    }

private:
    void ReleaseBlock() noexcept {
        if (data_ != nullptr) {
            if (pool_ != nullptr) {
                pool_->Release(data_, block_bytes_, block_alignment_);
            } else if (resource_ != nullptr) {
                resource_->deallocate(data_, block_bytes_, block_alignment_);
            }
            data_ = nullptr;
        }
    }

    std::byte* data_ = nullptr;
    const std::vector<ChunkColumnLayout>* shared_layout_ = nullptr;
    std::vector<ChunkColumnLayout> owned_layout_;
    std::size_t block_bytes_ = 0;
    std::size_t block_alignment_ = kDefaultChunkAlignment;
    ChunkPool* pool_ = nullptr;
    std::pmr::memory_resource* resource_ = nullptr;
};

// ---------------------------------------------------------------------------
// ChunkView / ConstChunkView
// ---------------------------------------------------------------------------

class ChunkArchetype;

class ChunkView {
public:
    ChunkView(Chunk* chunk,
              std::uint32_t chunk_index,
              const std::vector<std::int16_t>* col_of_type) noexcept
        : chunk_(chunk), chunk_index_(chunk_index), col_of_type_(col_of_type) {}

    std::uint32_t ChunkIndex() const noexcept {
        return chunk_index_;
    }

    std::uint32_t Count() const noexcept {
        return chunk_->Count();
    }

    std::uint32_t Capacity() const noexcept {
        return chunk_->Capacity();
    }

    std::span<const Entity> Entities() const noexcept {
        return std::span<const Entity>(chunk_->Entities(), chunk_->Count());
    }

    std::size_t ColumnCount() const noexcept {
        return chunk_->Layouts().size();
    }

    std::ptrdiff_t ColumnIndex(ComponentTypeId type_id) const noexcept {
        if (col_of_type_ == nullptr ||
            static_cast<std::size_t>(type_id) >= col_of_type_->size()) {
            return -1;
        }
        return static_cast<std::ptrdiff_t>((*col_of_type_)[type_id]);
    }

    void* RawColumn(std::size_t col_idx) const noexcept {
        return chunk_->ColumnData(col_idx);
    }

    template<typename T>
    T* Column(std::size_t col_idx) const noexcept {
        return chunk_->ColumnDataAs<T>(col_idx);
    }

    template<typename T>
    T* ColumnByTypeId(ComponentTypeId type_id) const noexcept {
        const std::ptrdiff_t idx = ColumnIndex(type_id);
        if (idx < 0) {
            return nullptr;
        }
        return chunk_->ColumnDataAs<T>(static_cast<std::size_t>(idx));
    }

    template<typename T>
    T* Column() const noexcept {
        const ComponentTypeId id = ComponentTypeIdOf<std::remove_const_t<T>>();
        if (id == kInvalidComponentTypeId) {
            return nullptr;
        }
        return ColumnByTypeId<T>(id);
    }

    template<typename T>
    std::span<T> ColumnSpan(std::size_t col_idx) const noexcept {
        T* ptr = Column<T>(col_idx);
        return ptr != nullptr ? std::span<T>(ptr, chunk_->Count()) : std::span<T>{};
    }

    template<typename T>
    std::span<T> ColumnSpan() const noexcept {
        T* ptr = Column<T>();
        return ptr != nullptr ? std::span<T>(ptr, chunk_->Count()) : std::span<T>{};
    }

    std::uint64_t ColumnVersion(std::size_t col_idx) const noexcept {
        return chunk_->ColumnVersion(col_idx);
    }

    void SetColumnVersion(std::size_t col_idx, std::uint64_t version) const noexcept {
        chunk_->SetColumnVersion(col_idx, version);
    }

    void TouchColumnVersion(std::size_t col_idx, std::uint64_t version) const noexcept {
        chunk_->TouchColumnVersion(col_idx, version);
    }

    bool ColumnChangedSince(std::size_t col_idx, std::uint64_t since_version) const noexcept {
        return chunk_->ColumnVersion(col_idx) > since_version;
    }

    const Chunk& RawChunk() const noexcept {
        return *chunk_;
    }

private:
    Chunk* chunk_;
    std::uint32_t chunk_index_;
    const std::vector<std::int16_t>* col_of_type_;
};

class ConstChunkView {
public:
    ConstChunkView(const Chunk* chunk,
                   std::uint32_t chunk_index,
                   const std::vector<std::int16_t>* col_of_type) noexcept
        : chunk_(chunk), chunk_index_(chunk_index), col_of_type_(col_of_type) {}

    std::uint32_t ChunkIndex() const noexcept {
        return chunk_index_;
    }

    std::uint32_t Count() const noexcept {
        return chunk_->Count();
    }

    std::uint32_t Capacity() const noexcept {
        return chunk_->Capacity();
    }

    std::span<const Entity> Entities() const noexcept {
        return std::span<const Entity>(chunk_->Entities(), chunk_->Count());
    }

    std::size_t ColumnCount() const noexcept {
        return chunk_->Layouts().size();
    }

    std::ptrdiff_t ColumnIndex(ComponentTypeId type_id) const noexcept {
        if (col_of_type_ == nullptr ||
            static_cast<std::size_t>(type_id) >= col_of_type_->size()) {
            return -1;
        }
        return static_cast<std::ptrdiff_t>((*col_of_type_)[type_id]);
    }

    const void* RawColumn(std::size_t col_idx) const noexcept {
        return chunk_->ColumnData(col_idx);
    }

    template<typename T>
    const T* Column(std::size_t col_idx) const noexcept {
        return chunk_->ColumnDataAs<const T>(col_idx);
    }

    template<typename T>
    const T* ColumnByTypeId(ComponentTypeId type_id) const noexcept {
        const std::ptrdiff_t idx = ColumnIndex(type_id);
        if (idx < 0) {
            return nullptr;
        }
        return chunk_->ColumnDataAs<const T>(static_cast<std::size_t>(idx));
    }

    template<typename T>
    const T* Column() const noexcept {
        const ComponentTypeId id = ComponentTypeIdOf<std::remove_const_t<T>>();
        if (id == kInvalidComponentTypeId) {
            return nullptr;
        }
        return ColumnByTypeId<T>(id);
    }

    template<typename T>
    std::span<const T> ColumnSpan(std::size_t col_idx) const noexcept {
        const T* ptr = Column<T>(col_idx);
        return ptr != nullptr ? std::span<const T>(ptr, chunk_->Count()) : std::span<const T>{};
    }

    template<typename T>
    std::span<const T> ColumnSpan() const noexcept {
        const T* ptr = Column<T>();
        return ptr != nullptr ? std::span<const T>(ptr, chunk_->Count()) : std::span<const T>{};
    }

    std::uint64_t ColumnVersion(std::size_t col_idx) const noexcept {
        return chunk_->ColumnVersion(col_idx);
    }

    bool ColumnChangedSince(std::size_t col_idx, std::uint64_t since_version) const noexcept {
        return chunk_->ColumnVersion(col_idx) > since_version;
    }

    const Chunk& RawChunk() const noexcept {
        return *chunk_;
    }

private:
    const Chunk* chunk_;
    std::uint32_t chunk_index_;
    const std::vector<std::int16_t>* col_of_type_;
};

// ---------------------------------------------------------------------------
// ChunkArchetype
// ---------------------------------------------------------------------------

// Manages all entities of a single archetype across fixed-size SoA Chunks.
// Maintains the packed invariant: chunks [0 .. N-2] are always full and only
// the trailing chunk may be partially filled, keeping O(1) AllocateRow and
// O(1) SwapRemove while returning empty trailing chunks directly to ChunkPool.
class ChunkArchetype {
public:
    ChunkArchetype() = default;

    ChunkArchetype(std::span<const ChunkColumnDesc> columns,
                   std::size_t chunk_size_bytes = kDefaultChunkSizeBytes,
                   ChunkPool* pool = nullptr,
                   std::size_t chunk_alignment = kDefaultChunkAlignment,
                   std::pmr::memory_resource* fallback_resource = nullptr)
        : pool_(pool),
          fallback_resource_(fallback_resource != nullptr ? fallback_resource
                                                          : std::pmr::get_default_resource()) {
        InitLayout(columns, chunk_size_bytes, chunk_alignment);
    }

    ChunkArchetype(std::initializer_list<ChunkColumnDesc> columns,
                   std::size_t chunk_size_bytes = kDefaultChunkSizeBytes,
                   ChunkPool* pool = nullptr,
                   std::size_t chunk_alignment = kDefaultChunkAlignment,
                   std::pmr::memory_resource* fallback_resource = nullptr)
        : ChunkArchetype(std::span<const ChunkColumnDesc>(columns.begin(), columns.size()),
                         chunk_size_bytes,
                         pool,
                         chunk_alignment,
                         fallback_resource) {}

    ChunkArchetype(const ChunkArchetype&) = delete;
    ChunkArchetype& operator=(const ChunkArchetype&) = delete;

    ChunkArchetype(ChunkArchetype&& other) noexcept
        : layouts_(std::move(other.layouts_)),
          col_of_type_(std::move(other.col_of_type_)),
          chunks_(std::move(other.chunks_)),
          entities_per_chunk_(std::exchange(other.entities_per_chunk_, 0)),
          block_bytes_(std::exchange(other.block_bytes_, 0)),
          block_alignment_(std::exchange(other.block_alignment_, kDefaultChunkAlignment)),
          per_entity_bytes_(std::exchange(other.per_entity_bytes_, sizeof(Entity))),
          is_oversized_(std::exchange(other.is_oversized_, false)),
          entity_count_(std::exchange(other.entity_count_, 0)),
          pool_(std::exchange(other.pool_, nullptr)),
          fallback_resource_(other.fallback_resource_) {
        RebindChunkLayouts();
    }

    ChunkArchetype& operator=(ChunkArchetype&& other) noexcept {
        if (this != &other) {
            chunks_.clear();
            layouts_ = std::move(other.layouts_);
            col_of_type_ = std::move(other.col_of_type_);
            chunks_ = std::move(other.chunks_);
            entities_per_chunk_ = std::exchange(other.entities_per_chunk_, 0);
            block_bytes_ = std::exchange(other.block_bytes_, 0);
            block_alignment_ = std::exchange(other.block_alignment_, kDefaultChunkAlignment);
            per_entity_bytes_ = std::exchange(other.per_entity_bytes_, sizeof(Entity));
            is_oversized_ = std::exchange(other.is_oversized_, false);
            entity_count_ = std::exchange(other.entity_count_, 0);
            pool_ = std::exchange(other.pool_, nullptr);
            fallback_resource_ = other.fallback_resource_;
            RebindChunkLayouts();
        }
        return *this;
    }

    // Allocates a zero-initialized row for `e` in the last non-full chunk (or
    // acquires a fresh chunk from ChunkPool if all existing chunks are full).
    ChunkLocation AllocateRow(Entity e) {
        if (entities_per_chunk_ == 0) {
            throw EkitException("ekit::ChunkArchetype: archetype is uninitialized.");
        }
        if (chunks_.empty() || chunks_.back().IsFull()) {
            if (chunks_.size() >=
                static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)())) {
                throw EkitException("ekit::ChunkArchetype: chunk count exceeds uint32_t limit.");
            }
            chunks_.emplace_back(&layouts_, entities_per_chunk_, block_bytes_, block_alignment_,
                                 pool_, fallback_resource_);
        }

        const std::uint32_t chunk_idx = static_cast<std::uint32_t>(chunks_.size() - 1);
        Chunk& chunk = chunks_[chunk_idx];
        const std::uint32_t row = chunk.count;

        std::construct_at(reinterpret_cast<Entity*>(chunk.RawData()) + row, e);
        for (std::size_t col = 0; col < layouts_.size(); ++col) {
            const std::size_t sz = layouts_[col].size;
            if (sz != 0) {
                std::byte* dst = chunk.RawData() + layouts_[col].offset_in_chunk +
                                 static_cast<std::size_t>(row) * sz;
                std::memset(dst, 0, sz);
            }
        }

        ++chunk.count;
        ++entity_count_;
        return ChunkLocation{chunk_idx, row};
    }

    // Removes the row at `loc` by swapping in the last row of the last chunk
    // (preserving packed density across chunks). Returns the moved entity if
    // another entity was relocated into `loc`, or std::nullopt if `loc` was
    // already the last row. Empty trailing chunks are released back to ChunkPool.
    std::optional<Entity> SwapRemove(ChunkLocation loc) {
        if (loc.chunk_index >= chunks_.size() ||
            loc.row_in_chunk >= chunks_[loc.chunk_index].count) {
            throw EkitException("ekit::ChunkArchetype::SwapRemove: ChunkLocation out of range.");
        }

        const std::uint32_t last_chunk_idx = static_cast<std::uint32_t>(chunks_.size() - 1);
        Chunk& last_chunk = chunks_[last_chunk_idx];
        if (last_chunk.count == 0) {
            throw EkitException(
                "ekit::ChunkArchetype::SwapRemove: invariant violation (empty trailing chunk).");
        }
        const std::uint32_t last_row = last_chunk.count - 1;

        std::optional<Entity> moved_entity = std::nullopt;
        if (loc.chunk_index != last_chunk_idx || loc.row_in_chunk != last_row) {
            Chunk& dst_chunk = chunks_[loc.chunk_index];
            const Entity moved = last_chunk.Entities()[last_row];
            std::construct_at(reinterpret_cast<Entity*>(dst_chunk.RawData()) + loc.row_in_chunk,
                              moved);

            for (std::size_t col = 0; col < layouts_.size(); ++col) {
                const std::size_t sz = layouts_[col].size;
                if (sz != 0) {
                    std::byte* dst = dst_chunk.RawData() + layouts_[col].offset_in_chunk +
                                     static_cast<std::size_t>(loc.row_in_chunk) * sz;
                    const std::byte* src = last_chunk.RawData() + layouts_[col].offset_in_chunk +
                                           static_cast<std::size_t>(last_row) * sz;
                    std::memcpy(dst, src, sz);
                }
                // Propagate chunk-level change version if the moved entity came
                // from a chunk with a newer modification version.
                if (last_chunk.column_versions[col] > dst_chunk.column_versions[col]) {
                    dst_chunk.column_versions[col] = last_chunk.column_versions[col];
                }
            }
            moved_entity = moved;
        }

        --last_chunk.count;
        --entity_count_;

        if (last_chunk.count == 0) {
            chunks_.pop_back();
        }
        return moved_entity;
    }

    void* GetRaw(ChunkLocation loc, std::size_t col_idx) noexcept {
        if (loc.chunk_index >= chunks_.size() || col_idx >= layouts_.size() ||
            layouts_[col_idx].size == 0) {
            return nullptr;
        }
        Chunk& chunk = chunks_[loc.chunk_index];
        if (loc.row_in_chunk >= chunk.count) {
            return nullptr;
        }
        return chunk.RawData() + layouts_[col_idx].offset_in_chunk +
               static_cast<std::size_t>(loc.row_in_chunk) * layouts_[col_idx].size;
    }

    const void* GetRaw(ChunkLocation loc, std::size_t col_idx) const noexcept {
        if (loc.chunk_index >= chunks_.size() || col_idx >= layouts_.size() ||
            layouts_[col_idx].size == 0) {
            return nullptr;
        }
        const Chunk& chunk = chunks_[loc.chunk_index];
        if (loc.row_in_chunk >= chunk.count) {
            return nullptr;
        }
        return chunk.RawData() + layouts_[col_idx].offset_in_chunk +
               static_cast<std::size_t>(loc.row_in_chunk) * layouts_[col_idx].size;
    }

    template<typename T>
    T& Get(ChunkLocation loc, std::size_t col_idx) {
        using U = std::remove_const_t<T>;
        static_assert(
            std::is_trivially_copyable_v<U> && std::is_trivially_destructible_v<U>,
            "ekit::ChunkArchetype::Get<T> requires a trivially copyable and trivially destructible type.");
        ValidateTypedAccess<T>(loc, col_idx);
        return *std::launder(reinterpret_cast<T*>(GetRaw(loc, col_idx)));
    }

    template<typename T>
    const T& Get(ChunkLocation loc, std::size_t col_idx) const {
        using U = std::remove_const_t<T>;
        static_assert(
            std::is_trivially_copyable_v<U> && std::is_trivially_destructible_v<U>,
            "ekit::ChunkArchetype::Get<T> requires a trivially copyable and trivially destructible type.");
        ValidateTypedAccess<T>(loc, col_idx);
        return *std::launder(reinterpret_cast<const T*>(GetRaw(loc, col_idx)));
    }

    template<typename T>
    void Write(ChunkLocation loc, std::size_t col_idx, const T& value) {
        static_assert(
            std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
            "ekit::ChunkArchetype::Write<T> requires a trivially copyable and trivially destructible type.");
        ValidateTypedAccess<T>(loc, col_idx);
        if constexpr (std::is_copy_constructible_v<T>) {
            std::construct_at(reinterpret_cast<T*>(GetRaw(loc, col_idx)), value);
        } else {
            std::memcpy(GetRaw(loc, col_idx), &value, sizeof(T));
        }
    }

    Entity EntityAt(ChunkLocation loc) const {
        if (loc.chunk_index >= chunks_.size() ||
            loc.row_in_chunk >= chunks_[loc.chunk_index].count) {
            throw EkitException("ekit::ChunkArchetype::EntityAt: ChunkLocation out of range.");
        }
        return chunks_[loc.chunk_index].Entities()[loc.row_in_chunk];
    }

    void TouchColumnVersion(std::uint32_t chunk_idx,
                            std::size_t col_idx,
                            std::uint64_t version) noexcept {
        if (chunk_idx < chunks_.size()) {
            chunks_[chunk_idx].TouchColumnVersion(col_idx, version);
        }
    }

    std::uint64_t ColumnVersion(std::uint32_t chunk_idx, std::size_t col_idx) const noexcept {
        if (chunk_idx >= chunks_.size()) {
            return 0;
        }
        return chunks_[chunk_idx].ColumnVersion(col_idx);
    }

    bool ChunkChangedSince(std::uint32_t chunk_idx,
                           std::size_t col_idx,
                           std::uint64_t since_version) const noexcept {
        if (chunk_idx >= chunks_.size()) {
            return false;
        }
        return chunks_[chunk_idx].ColumnVersion(col_idx) > since_version;
    }

    template<typename Fn>
    void ForEachChunk(Fn&& fn) {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(chunks_.size()); ++i) {
            Chunk& chunk = chunks_[i];
            if (chunk.count == 0) {
                continue;
            }
            ChunkView view(&chunk, i, &col_of_type_);
            fn(view);
        }
    }

    template<typename Fn>
    void ForEachChunk(Fn&& fn) const {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(chunks_.size()); ++i) {
            const Chunk& chunk = chunks_[i];
            if (chunk.count == 0) {
                continue;
            }
            ConstChunkView view(&chunk, i, &col_of_type_);
            fn(view);
        }
    }

    template<typename Fn>
    void ForEachChunkChangedSince(std::size_t col_idx, std::uint64_t since_version, Fn&& fn) {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(chunks_.size()); ++i) {
            Chunk& chunk = chunks_[i];
            if (chunk.count == 0 || chunk.ColumnVersion(col_idx) <= since_version) {
                continue;
            }
            ChunkView view(&chunk, i, &col_of_type_);
            fn(view);
        }
    }

    template<typename Fn>
    void ForEachChunkChangedSince(std::size_t col_idx,
                                  std::uint64_t since_version,
                                  Fn&& fn) const {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(chunks_.size()); ++i) {
            const Chunk& chunk = chunks_[i];
            if (chunk.count == 0 || chunk.ColumnVersion(col_idx) <= since_version) {
                continue;
            }
            ConstChunkView view(&chunk, i, &col_of_type_);
            fn(view);
        }
    }

    std::ptrdiff_t ColumnIndex(ComponentTypeId type_id) const noexcept {
        if (static_cast<std::size_t>(type_id) >= col_of_type_.size()) {
            return -1;
        }
        return static_cast<std::ptrdiff_t>(col_of_type_[type_id]);
    }

    const std::vector<ChunkColumnLayout>& Layouts() const noexcept {
        return layouts_;
    }

    std::size_t ColumnCount() const noexcept {
        return layouts_.size();
    }

    std::size_t ChunkCount() const noexcept {
        return chunks_.size();
    }

    std::size_t EntityCount() const noexcept {
        return entity_count_;
    }

    std::uint32_t EntitiesPerChunk() const noexcept {
        return entities_per_chunk_;
    }

    std::size_t ChunkBlockBytes() const noexcept {
        return block_bytes_;
    }

    std::size_t ChunkBlockAlignment() const noexcept {
        return block_alignment_;
    }

    bool IsOversized() const noexcept {
        return is_oversized_;
    }

    std::size_t UsedBytes() const noexcept {
        return entity_count_ * per_entity_bytes_;
    }

    std::size_t ReservedBytes() const noexcept {
        return chunks_.size() * block_bytes_;
    }

    const Chunk& ChunkAt(std::uint32_t chunk_idx) const {
        if (chunk_idx >= chunks_.size()) {
            throw EkitException("ekit::ChunkArchetype::ChunkAt: chunk_idx out of range.");
        }
        return chunks_[chunk_idx];
    }

    void Clear() noexcept {
        chunks_.clear();
        entity_count_ = 0;
    }

    void TrimExcess() {
        chunks_.shrink_to_fit();
        if (pool_ != nullptr) {
            pool_->TrimExcess();
        }
    }

private:
    void InitLayout(std::span<const ChunkColumnDesc> columns,
                    std::size_t chunk_size_bytes,
                    std::size_t chunk_alignment) {
        if (columns.size() >
            static_cast<std::size_t>((std::numeric_limits<std::int16_t>::max)())) {
            throw EkitException(
                "ekit::ChunkArchetype: column count exceeds INT16_MAX lookup limit.");
        }
        auto computed = detail::ComputeChunkLayout(columns, chunk_size_bytes, chunk_alignment);
        layouts_ = std::move(computed.layouts);
        entities_per_chunk_ = computed.entities_per_chunk;
        block_bytes_ = computed.block_bytes;
        block_alignment_ = computed.block_alignment;
        per_entity_bytes_ = computed.per_entity_bytes;
        is_oversized_ = computed.is_oversized;

        std::size_t max_id = 0;
        for (const ChunkColumnLayout& col : layouts_) {
            max_id = (std::max)(max_id, static_cast<std::size_t>(col.type_id));
        }
        col_of_type_.assign(max_id + 1, -1);
        for (std::size_t k = 0; k < layouts_.size(); ++k) {
            if (layouts_[k].type_id != kInvalidComponentTypeId) {
                if (col_of_type_[layouts_[k].type_id] != -1) {
                    throw EkitException(
                        "ekit::ChunkArchetype: duplicate ComponentTypeId in column descriptors.");
                }
                col_of_type_[layouts_[k].type_id] = static_cast<std::int16_t>(k);
            }
        }
    }

    void RebindChunkLayouts() noexcept {
        for (Chunk& chunk : chunks_) {
            chunk.RebindSharedLayout(&layouts_);
        }
    }

    template<typename T>
    void ValidateTypedAccess(ChunkLocation loc, std::size_t col_idx) const {
        using U = std::remove_const_t<T>;
        if (loc.chunk_index >= chunks_.size() ||
            loc.row_in_chunk >= chunks_[loc.chunk_index].count) {
            throw EkitException("ekit::ChunkArchetype::Get: ChunkLocation out of range.");
        }
        if (col_idx >= layouts_.size()) {
            throw EkitException("ekit::ChunkArchetype::Get: column index out of range.");
        }
        if (layouts_[col_idx].size == 0) {
            throw EkitException(
                "ekit::ChunkArchetype::Get: cannot access data of a zero-size tag column.");
        }
        if (layouts_[col_idx].size != sizeof(U)) {
            throw EkitException("ekit::ChunkArchetype::Get: component size mismatch.");
        }
        if (layouts_[col_idx].alignment < alignof(U)) {
            throw EkitException(
                "ekit::ChunkArchetype::Get: component alignment exceeds column alignment.");
        }
    }

    std::vector<ChunkColumnLayout> layouts_;
    std::vector<std::int16_t> col_of_type_;
    std::vector<Chunk> chunks_;
    std::uint32_t entities_per_chunk_ = 0;
    std::size_t block_bytes_ = 0;
    std::size_t block_alignment_ = kDefaultChunkAlignment;
    std::size_t per_entity_bytes_ = sizeof(Entity);
    bool is_oversized_ = false;
    std::size_t entity_count_ = 0;
    ChunkPool* pool_ = nullptr;
    std::pmr::memory_resource* fallback_resource_ = std::pmr::get_default_resource();
};

} // namespace ekit
