#pragma once
// ekit - memory.hpp
//
// Custom std::pmr::memory_resource allocators, World memory/storage
// configuration, and memory statistics reporting for ekit v0.5.0+.

#include "core.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Memory categories & storage backend selection
// ---------------------------------------------------------------------------

enum class MemoryCategory : std::uint8_t {
    Persistent,
    Chunk,
    Sparse,
    Temporary,
    Command,
    Event,
    Scheduler,
};

enum class DenseStorageBackend : std::uint8_t {
    Contiguous,
    Chunked,
};

// ---------------------------------------------------------------------------
// Chunk configuration presets & validation helpers
// ---------------------------------------------------------------------------

inline constexpr std::size_t kMinChunkSizeBytes = 8192;
inline constexpr std::size_t kDefaultChunkSizeBytes = 16384;
inline constexpr std::size_t kMaxChunkSizeBytes = 65536;
inline constexpr std::size_t kDefaultChunkAlignment = 64;

inline constexpr bool IsValidChunkSizePreset(std::size_t bytes) noexcept {
    return bytes == 8192 || bytes == 16384 || bytes == 32768 || bytes == 65536;
}

// Clamps/normalizes a requested chunk size into the supported preset set
// {8192, 16384, 32768, 65536}. A request of 0 selects the default (16 KiB).
inline constexpr std::size_t NormalizeChunkSizeBytes(std::size_t requested) noexcept {
    if (requested == 0) {
        return kDefaultChunkSizeBytes;
    }
    if (requested <= 8192) {
        return 8192;
    }
    if (requested <= 16384) {
        return 16384;
    }
    if (requested <= 32768) {
        return 32768;
    }
    return 65536;
}

// Normalizes a requested chunk alignment to a power of two >= 64 bytes.
inline constexpr std::size_t NormalizeChunkAlignment(std::size_t requested) noexcept {
    if (requested <= kDefaultChunkAlignment) {
        return kDefaultChunkAlignment;
    }
    constexpr std::size_t kMaxPow2 =
        std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    if (requested >= kMaxPow2) {
        return kMaxPow2;
    }
    return std::bit_ceil(requested);
}

// ---------------------------------------------------------------------------
// World configuration
// ---------------------------------------------------------------------------

struct WorldConfig {
    // Optional custom PMR allocator for World dense archetype columns.
    // When nullptr (default), World uses direct aligned ::operator new / ::operator delete
    // for zero virtual-dispatch overhead.
    std::pmr::memory_resource* memory_resource = nullptr;

    // Preferred dense storage backend hint recorded on WorldConfig.
    // Note: World's built-in archetypes use memory_resource-backed aligned SoA columns;
    // ChunkArchetype and ChunkPool (chunk.hpp) provide the explicit opt-in chunked backend.
    DenseStorageBackend dense_backend = DenseStorageBackend::Contiguous;
    std::size_t chunk_size_bytes = kDefaultChunkSizeBytes;
    std::size_t chunk_alignment = kDefaultChunkAlignment;

    std::pmr::memory_resource* ResolvedMemoryResource() const noexcept {
        return memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource();
    }

    constexpr std::size_t ResolvedChunkSizeBytes() const noexcept {
        return NormalizeChunkSizeBytes(chunk_size_bytes);
    }

    constexpr std::size_t ResolvedChunkAlignment() const noexcept {
        return NormalizeChunkAlignment(chunk_alignment);
    }

    WorldConfig Normalized() const noexcept {
        return WorldConfig{
            ResolvedMemoryResource(),
            dense_backend,
            ResolvedChunkSizeBytes(),
            ResolvedChunkAlignment(),
        };
    }
};

// ---------------------------------------------------------------------------
// Memory statistics snapshot
// ---------------------------------------------------------------------------

struct MemoryStatistics {
    std::size_t entity_memory = 0;
    std::size_t dense_component_memory = 0;
    std::size_t sparse_component_memory = 0;
    std::size_t chunk_memory = 0;
    std::size_t archetype_metadata_memory = 0;
    std::size_t query_cache_memory = 0;
    std::size_t event_memory = 0;
    std::size_t command_buffer_memory = 0;
    std::size_t reserved_memory = 0;
    std::size_t used_memory = 0;
    std::size_t unused_capacity = 0;
    std::size_t active_allocations = 0;
    std::size_t total_allocations = 0;

    constexpr std::size_t TotalCategoryBytes() const noexcept {
        return entity_memory + dense_component_memory + sparse_component_memory + chunk_memory +
               archetype_metadata_memory + query_cache_memory + event_memory +
               command_buffer_memory;
    }
};

// ---------------------------------------------------------------------------
// TrackingMemoryResource
// ---------------------------------------------------------------------------

// Thread-safe std::pmr::memory_resource wrapper that delegates all allocations
// to an upstream resource while recording live bytes, peak bytes, and
// allocation/deallocation counts.
class TrackingMemoryResource : public std::pmr::memory_resource {
public:
    explicit TrackingMemoryResource(
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource()) noexcept
        : upstream_(upstream != nullptr ? upstream : std::pmr::get_default_resource()) {}

    TrackingMemoryResource(const TrackingMemoryResource&) = delete;
    TrackingMemoryResource& operator=(const TrackingMemoryResource&) = delete;
    TrackingMemoryResource(TrackingMemoryResource&&) = delete;
    TrackingMemoryResource& operator=(TrackingMemoryResource&&) = delete;

    std::size_t CurrentBytes() const noexcept {
        return current_bytes_.load(std::memory_order_seq_cst);
    }

    std::size_t PeakBytes() const noexcept {
        return peak_bytes_.load(std::memory_order_seq_cst);
    }

    std::size_t ActiveAllocations() const noexcept {
        return active_allocations_.load(std::memory_order_acquire);
    }

    std::size_t TotalAllocations() const noexcept {
        return total_allocations_.load(std::memory_order_acquire);
    }

    std::size_t TotalDeallocations() const noexcept {
        return total_deallocations_.load(std::memory_order_acquire);
    }

    std::size_t TotalAllocatedBytes() const noexcept {
        return total_allocated_bytes_.load(std::memory_order_acquire);
    }

    std::pmr::memory_resource* Upstream() const noexcept {
        return upstream_;
    }

    void ResetPeak() noexcept {
        const std::size_t cur = current_bytes_.load(std::memory_order_seq_cst);
        peak_bytes_.store(cur, std::memory_order_seq_cst);
        // Re-check current_bytes_ after the store so a concurrent allocation
        // cannot leave peak_bytes_ < current_bytes_.
        const std::size_t after = current_bytes_.load(std::memory_order_seq_cst);
        std::size_t prev = peak_bytes_.load(std::memory_order_seq_cst);
        while (after > prev &&
               !peak_bytes_.compare_exchange_weak(prev, after,
                                                  std::memory_order_seq_cst,
                                                  std::memory_order_seq_cst)) {
        }
    }

protected:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        void* ptr = upstream_->allocate(bytes, alignment);
        const std::size_t now =
            current_bytes_.fetch_add(bytes, std::memory_order_seq_cst) + bytes;
        std::size_t prev_peak = peak_bytes_.load(std::memory_order_seq_cst);
        while (now > prev_peak &&
               !peak_bytes_.compare_exchange_weak(prev_peak, now,
                                                  std::memory_order_seq_cst,
                                                  std::memory_order_seq_cst)) {
        }
        active_allocations_.fetch_add(1, std::memory_order_acq_rel);
        total_allocations_.fetch_add(1, std::memory_order_relaxed);
        total_allocated_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        return ptr;
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        upstream_->deallocate(p, bytes, alignment);
        current_bytes_.fetch_sub(bytes, std::memory_order_seq_cst);
        active_allocations_.fetch_sub(1, std::memory_order_acq_rel);
        total_deallocations_.fetch_add(1, std::memory_order_relaxed);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

private:
    std::pmr::memory_resource* upstream_;
    std::atomic<std::size_t> current_bytes_{0};
    std::atomic<std::size_t> peak_bytes_{0};
    std::atomic<std::size_t> active_allocations_{0};
    std::atomic<std::size_t> total_allocations_{0};
    std::atomic<std::size_t> total_deallocations_{0};
    std::atomic<std::size_t> total_allocated_bytes_{0};
};

// ---------------------------------------------------------------------------
// LinearScratchResource
// ---------------------------------------------------------------------------

// Fast single-threaded monotonic/arena scratch allocator backed by an optional
// caller-supplied buffer and/or upstream std::pmr::memory_resource.
// Deallocations are no-ops; call Reset() between frames to reuse allocated
// slabs with zero upstream traffic, or Release() to return all slabs upstream.
class LinearScratchResource : public std::pmr::memory_resource {
public:
    explicit LinearScratchResource(
        std::size_t initial_capacity = 65536,
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource())
        : upstream_(upstream != nullptr ? upstream : std::pmr::get_default_resource()),
          initial_block_size_(initial_capacity > 0 ? initial_capacity : 4096),
          next_block_size_(initial_block_size_) {
        if (initial_capacity > 0) {
            AllocateBlock(initial_capacity, alignof(std::max_align_t));
            next_owned_index_ = 1;
        }
    }

    LinearScratchResource(
        void* buffer,
        std::size_t buffer_size,
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource()) noexcept
        : upstream_(upstream != nullptr ? upstream : std::pmr::get_default_resource()),
          initial_buffer_((buffer != nullptr && buffer_size > 0)
                              ? static_cast<std::byte*>(buffer)
                              : nullptr),
          initial_buffer_size_(initial_buffer_ != nullptr ? buffer_size : 0),
          current_ptr_(initial_buffer_),
          remaining_(initial_buffer_size_),
          initial_block_size_(initial_buffer_size_ > 0 ? initial_buffer_size_ : 4096),
          next_block_size_(initial_block_size_) {}

    ~LinearScratchResource() override {
        Release();
    }

    LinearScratchResource(const LinearScratchResource&) = delete;
    LinearScratchResource& operator=(const LinearScratchResource&) = delete;
    LinearScratchResource(LinearScratchResource&&) = delete;
    LinearScratchResource& operator=(LinearScratchResource&&) = delete;

    // Rewinds the bump cursor to the beginning while retaining already
    // allocated slabs for zero-allocation reuse on subsequent passes.
    void Reset() noexcept {
        used_bytes_ = 0;
        allocation_count_ = 0;
        if (initial_buffer_ != nullptr) {
            current_ptr_ = initial_buffer_;
            remaining_ = initial_buffer_size_;
            next_owned_index_ = 0;
        } else if (!owned_blocks_.empty()) {
            current_ptr_ = owned_blocks_[0].ptr;
            remaining_ = owned_blocks_[0].size;
            next_owned_index_ = 1;
        } else {
            current_ptr_ = nullptr;
            remaining_ = 0;
            next_owned_index_ = 0;
        }
    }

    // Frees all dynamically acquired slabs back to the upstream resource and
    // resets the cursor and growth size to the initial configuration.
    void Release() noexcept {
        for (const Block& block : owned_blocks_) {
            upstream_->deallocate(block.ptr, block.size, block.alignment);
        }
        owned_blocks_.clear();
        owned_capacity_ = 0;
        used_bytes_ = 0;
        allocation_count_ = 0;
        next_owned_index_ = 0;
        next_block_size_ = initial_block_size_;
        current_ptr_ = initial_buffer_;
        remaining_ = initial_buffer_size_;
    }

    std::size_t UsedBytes() const noexcept {
        return used_bytes_;
    }

    std::size_t Capacity() const noexcept {
        return initial_buffer_size_ + owned_capacity_;
    }

    std::size_t AllocationCount() const noexcept {
        return allocation_count_;
    }

    std::size_t BlockCount() const noexcept {
        return (initial_buffer_ != nullptr ? std::size_t{1} : std::size_t{0}) +
               owned_blocks_.size();
    }

    std::pmr::memory_resource* Upstream() const noexcept {
        return upstream_;
    }

protected:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        const std::size_t alloc_bytes = (bytes == 0) ? std::size_t{1} : bytes;
        const std::size_t norm_align = NormalizeAlignment(alignment);

        if (void* ptr = TryAllocateFromCurrent(alloc_bytes, norm_align); ptr != nullptr) {
            return ptr;
        }

        // Scan reusable owned slabs without mutating cursor state until a fit
        // is found, preserving strong exception safety if upstream throws.
        for (std::size_t scan = next_owned_index_; scan < owned_blocks_.size(); ++scan) {
            const Block& block = owned_blocks_[scan];
            void* aligned_ptr = block.ptr;
            std::size_t space = block.size;
            if (std::align(norm_align, alloc_bytes, aligned_ptr, space) != nullptr) {
                auto* byte_ptr = static_cast<std::byte*>(aligned_ptr);
                current_ptr_ = byte_ptr + alloc_bytes;
                remaining_ = space - alloc_bytes;
                next_owned_index_ = scan + 1;
                used_bytes_ += alloc_bytes;
                ++allocation_count_;
                return aligned_ptr;
            }
        }

        const std::size_t block_align = (std::max)(norm_align, alignof(std::max_align_t));
        const std::size_t block_size = (std::max)(next_block_size_, alloc_bytes);
        AllocateBlock(block_size, block_align);
        next_owned_index_ = owned_blocks_.size();

        if (next_block_size_ <= (std::numeric_limits<std::size_t>::max)() / 2) {
            next_block_size_ = (std::max)(next_block_size_ * 2, block_size);
        }

        void* ptr = TryAllocateFromCurrent(alloc_bytes, norm_align);
        if (ptr == nullptr) {
            throw std::bad_alloc();
        }
        return ptr;
    }

    void do_deallocate(void* /*p*/, std::size_t /*bytes*/, std::size_t /*alignment*/) override {
        // Monotonic arena: memory is reclaimed via Reset() or Release().
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

private:
    struct Block {
        std::byte* ptr = nullptr;
        std::size_t size = 0;
        std::size_t alignment = alignof(std::max_align_t);
    };

    static std::size_t NormalizeAlignment(std::size_t alignment) noexcept {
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

    void* TryAllocateFromCurrent(std::size_t bytes, std::size_t alignment) noexcept {
        if (current_ptr_ == nullptr) {
            return nullptr;
        }
        void* aligned_ptr = current_ptr_;
        std::size_t space = remaining_;
        if (std::align(alignment, bytes, aligned_ptr, space) == nullptr) {
            return nullptr;
        }
        auto* byte_ptr = static_cast<std::byte*>(aligned_ptr);
        current_ptr_ = byte_ptr + bytes;
        remaining_ = space - bytes;
        used_bytes_ += bytes;
        ++allocation_count_;
        return aligned_ptr;
    }

    void AllocateBlock(std::size_t size, std::size_t alignment) {
        owned_blocks_.reserve(owned_blocks_.size() + 1);
        auto* raw = static_cast<std::byte*>(upstream_->allocate(size, alignment));
        owned_blocks_.push_back(Block{raw, size, alignment});
        owned_capacity_ += size;
        current_ptr_ = raw;
        remaining_ = size;
    }

    std::pmr::memory_resource* upstream_;
    std::byte* initial_buffer_ = nullptr;
    std::size_t initial_buffer_size_ = 0;
    std::byte* current_ptr_ = nullptr;
    std::size_t remaining_ = 0;
    std::size_t initial_block_size_ = 4096;
    std::size_t next_block_size_ = 4096;
    std::size_t owned_capacity_ = 0;
    std::size_t used_bytes_ = 0;
    std::size_t allocation_count_ = 0;
    std::size_t next_owned_index_ = 0;
    std::vector<Block> owned_blocks_;
};

} // namespace ekit
