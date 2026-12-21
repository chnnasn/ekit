#pragma once
// ekit - dynamic_buffer.hpp
//
// DynamicBuffer<T, InlineCapacity> - Unity DOTS-style per-entity dynamic array
// component with Small Buffer Optimization (SBO).
//
// Up to `InlineCapacity` elements live inline in aligned storage inside the
// component with zero heap allocations. When Size() exceeds InlineCapacity,
// the buffer seamlessly spills to heap storage. Non-trivial, copy-only,
// over-aligned, and move-only element types T are fully supported.
//
// DynamicBuffer<T, InlineCapacity> is declared as an ekit component with a
// Sparse storage preference so non-trivial/dynamic buffers live safely in
// World's paged sparse storage.

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace ekit {

namespace detail {

template<typename T, std::size_t InlineCapacity>
struct InlineBufferStorage {
    alignas(T) std::byte bytes[InlineCapacity * sizeof(T)];

    T* RawInlinePtr() noexcept {
        return reinterpret_cast<T*>(bytes);
    }

    const T* RawInlinePtr() const noexcept {
        return reinterpret_cast<const T*>(bytes);
    }
};

template<typename T>
struct InlineBufferStorage<T, 0> {
    T* RawInlinePtr() noexcept {
        return nullptr;
    }

    const T* RawInlinePtr() const noexcept {
        return nullptr;
    }
};

} // namespace detail

// ---------------------------------------------------------------------------
// DynamicBuffer<T, InlineCapacity>
// ---------------------------------------------------------------------------

template<typename T, std::size_t InlineCapacity = 8>
class DynamicBuffer : private detail::InlineBufferStorage<T, InlineCapacity> {
    static_assert(!std::is_reference_v<T>,
                  "ekit::DynamicBuffer: element type T cannot be a reference.");
    static_assert(!std::is_const_v<T> && !std::is_volatile_v<T>,
                  "ekit::DynamicBuffer: element type T must be unqualified.");

    using InlineBase = detail::InlineBufferStorage<T, InlineCapacity>;

    static constexpr bool kMoveOnRelocate =
        std::is_nothrow_move_constructible_v<T> || !std::is_copy_constructible_v<T>;

    static constexpr bool kNothrowMoveOps =
        (InlineCapacity == 0) ||
        (kMoveOnRelocate ? std::is_nothrow_move_constructible_v<T>
                         : std::is_nothrow_copy_constructible_v<T>);

public:
    using element_type = T;
    using value_type = T;
    static constexpr std::size_t inline_capacity = InlineCapacity;

    DynamicBuffer() noexcept
        : data_(InlineCapacity > 0 ? InlineBase::RawInlinePtr() : nullptr),
          size_(0),
          capacity_(InlineCapacity) {}

    DynamicBuffer(std::initializer_list<T> init)
        requires std::is_copy_constructible_v<T>
        : DynamicBuffer() {
        Reserve(init.size());
        for (const T& item : init) {
            Emplace(item);
        }
    }

    ~DynamicBuffer() {
        DestroyElements();
        DeallocateHeap();
    }

    DynamicBuffer(const DynamicBuffer& other)
        requires std::is_copy_constructible_v<T>
        : DynamicBuffer() {
        if (other.size_ == 0) {
            return;
        }
        if (other.size_ > InlineCapacity) {
            T* heap = AllocateHeap(other.size_);
            std::size_t constructed = 0;
            try {
                for (; constructed < other.size_; ++constructed) {
                    std::construct_at(heap + constructed, other.ElementAt(constructed));
                }
            } catch (...) {
                DestroyRange(heap, constructed);
                std::allocator<T>{}.deallocate(heap, other.size_);
                throw;
            }
            data_ = heap;
            size_ = other.size_;
            capacity_ = other.size_;
        } else {
            std::size_t constructed = 0;
            try {
                for (; constructed < other.size_; ++constructed) {
                    std::construct_at(data_ + constructed, other.ElementAt(constructed));
                }
            } catch (...) {
                DestroyRange(data_, constructed);
                throw;
            }
            size_ = other.size_;
        }
    }

    DynamicBuffer& operator=(const DynamicBuffer& other)
        requires std::is_copy_constructible_v<T>
    {
        if (this == &other) {
            return *this;
        }
        if (other.size_ == 0) {
            Clear();
            return *this;
        }
        if constexpr (kNothrowMoveOps) {
            DynamicBuffer copy(other);
            *this = std::move(copy);
            return *this;
        } else {
            // Build the full copy on heap first so *this remains completely
            // untouched if any element copy constructor throws (strong guarantee).
            const std::size_t new_cap = other.size_;
            T* fresh = AllocateHeap(new_cap);
            std::size_t constructed = 0;
            try {
                for (; constructed < other.size_; ++constructed) {
                    std::construct_at(fresh + constructed, other.ElementAt(constructed));
                }
            } catch (...) {
                DestroyRange(fresh, constructed);
                std::allocator<T>{}.deallocate(fresh, new_cap);
                throw;
            }
            DestroyElements();
            DeallocateHeap();
            data_ = fresh;
            size_ = other.size_;
            capacity_ = new_cap;
            return *this;
        }
    }

    DynamicBuffer(DynamicBuffer&& other) noexcept(kNothrowMoveOps)
        requires(InlineCapacity == 0 || std::is_move_constructible_v<T> ||
                 std::is_copy_constructible_v<T>)
        : DynamicBuffer() {
        MoveFrom(other);
    }

    DynamicBuffer& operator=(DynamicBuffer&& other) noexcept(kNothrowMoveOps)
        requires(InlineCapacity == 0 || std::is_move_constructible_v<T> ||
                 std::is_copy_constructible_v<T>)
    {
        if (this == &other) {
            return *this;
        }
        if (!other.IsInline() && other.data_ != nullptr) {
            DestroyElements();
            DeallocateHeap();
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = (InlineCapacity > 0) ? other.InlineBase::RawInlinePtr() : nullptr;
            other.size_ = 0;
            other.capacity_ = InlineCapacity;
            return *this;
        }
        if constexpr (kNothrowMoveOps) {
            DestroyElements();
            DeallocateHeap();
            MoveFrom(other);
            return *this;
        } else {
            if (other.size_ == 0) {
                Clear();
                return *this;
            }
            // Strong exception safety for potentially-throwing inline moves/copies:
            // construct into fresh heap storage before destroying *this.
            const std::size_t new_cap = other.size_;
            T* fresh = AllocateHeap(new_cap);
            std::size_t constructed = 0;
            try {
                for (; constructed < other.size_; ++constructed) {
                    if constexpr (kMoveOnRelocate) {
                        std::construct_at(fresh + constructed,
                                          std::move(other.ElementAt(constructed)));
                    } else {
                        std::construct_at(fresh + constructed,
                                          std::as_const(other.ElementAt(constructed)));
                    }
                }
            } catch (...) {
                DestroyRange(fresh, constructed);
                std::allocator<T>{}.deallocate(fresh, new_cap);
                throw;
            }
            DestroyElements();
            DeallocateHeap();
            data_ = fresh;
            size_ = other.size_;
            capacity_ = new_cap;
            other.DestroyElements();
            return *this;
        }
    }

    // -----------------------------------------------------------------------
    // Modifiers (PascalCase API)
    // -----------------------------------------------------------------------

    T& Add(const T& value)
        requires std::is_copy_constructible_v<T>
    {
        return Emplace(value);
    }

    T& Add(T&& value)
        requires std::is_move_constructible_v<T>
    {
        return Emplace(std::move(value));
    }

    template<typename... Args>
    T& Emplace(Args&&... args) {
        if (size_ == capacity_) {
            const std::size_t new_cap = GrowCapacity(size_ + 1);
            T* fresh = AllocateHeap(new_cap);
            bool new_elem_constructed = false;
            std::size_t moved = 0;
            try {
                // Construct the new element first while the old buffer is still
                // alive so aliased arguments (e.g. buf.Add(buf[0])) stay valid.
                std::construct_at(fresh + size_, std::forward<Args>(args)...);
                new_elem_constructed = true;
                for (; moved < size_; ++moved) {
                    if constexpr (kMoveOnRelocate) {
                        std::construct_at(fresh + moved, std::move(ElementAt(moved)));
                    } else {
                        std::construct_at(fresh + moved, std::as_const(ElementAt(moved)));
                    }
                }
            } catch (...) {
                DestroyRange(fresh, moved);
                if (new_elem_constructed) {
                    std::destroy_at(std::launder(fresh + size_));
                }
                std::allocator<T>{}.deallocate(fresh, new_cap);
                throw;
            }
            const std::size_t old_size = size_;
            DestroyElements();
            DeallocateHeap();
            data_ = fresh;
            size_ = old_size + 1;
            capacity_ = new_cap;
            return ElementAt(old_size);
        }
        T* slot = std::construct_at(data_ + size_, std::forward<Args>(args)...);
        ++size_;
        return *slot;
    }

    // Order-preserving removal at `index` (shifts trailing elements left).
    void RemoveAt(std::size_t index) {
        CheckBounds(index);
        for (std::size_t i = index; i + 1 < size_; ++i) {
            if constexpr (std::is_move_assignable_v<T>) {
                ElementAt(i) = std::move(ElementAt(i + 1));
            } else {
                ElementAt(i) = std::as_const(ElementAt(i + 1));
            }
        }
        --size_;
        std::destroy_at(std::launder(data_ + size_));
    }

    // O(1) unordered removal at `index` (moves back element into slot).
    void RemoveAtSwapBack(std::size_t index) {
        CheckBounds(index);
        const std::size_t last = size_ - 1;
        if (index != last) {
            if constexpr (std::is_move_assignable_v<T>) {
                ElementAt(index) = std::move(ElementAt(last));
            } else {
                ElementAt(index) = std::as_const(ElementAt(last));
            }
        }
        --size_;
        std::destroy_at(std::launder(data_ + size_));
    }

    void PopBack() {
        if (size_ == 0) {
            throw std::out_of_range("ekit::DynamicBuffer: PopBack called on empty buffer.");
        }
        --size_;
        std::destroy_at(std::launder(data_ + size_));
    }

    void Reserve(std::size_t new_cap) {
        if (new_cap <= capacity_) {
            return;
        }
        T* fresh = AllocateHeap(new_cap);
        std::size_t moved = 0;
        try {
            for (; moved < size_; ++moved) {
                if constexpr (kMoveOnRelocate) {
                    std::construct_at(fresh + moved, std::move(ElementAt(moved)));
                } else {
                    std::construct_at(fresh + moved, std::as_const(ElementAt(moved)));
                }
            }
        } catch (...) {
            DestroyRange(fresh, moved);
            std::allocator<T>{}.deallocate(fresh, new_cap);
            throw;
        }
        const std::size_t old_size = size_;
        DestroyElements();
        DeallocateHeap();
        data_ = fresh;
        size_ = old_size;
        capacity_ = new_cap;
    }

    void Resize(std::size_t new_size)
        requires std::is_default_constructible_v<T>
    {
        if (new_size < size_) {
            for (std::size_t i = new_size; i < size_; ++i) {
                std::destroy_at(std::launder(data_ + i));
            }
            size_ = new_size;
            return;
        }
        if (new_size > size_) {
            Reserve(new_size);
            while (size_ < new_size) {
                std::construct_at(data_ + size_);
                ++size_;
            }
        }
    }

    void Resize(std::size_t new_size, const T& value)
        requires std::is_copy_constructible_v<T>
    {
        if (new_size < size_) {
            for (std::size_t i = new_size; i < size_; ++i) {
                std::destroy_at(std::launder(data_ + i));
            }
            size_ = new_size;
            return;
        }
        if (new_size > size_) {
            if (new_size > capacity_) {
                // Copy `value` before reallocating so aliased arguments
                // (e.g. buf.Resize(n, buf[0])) stay valid.
                T copy(value);
                Reserve(new_size);
                while (size_ < new_size) {
                    std::construct_at(data_ + size_, copy);
                    ++size_;
                }
            } else {
                while (size_ < new_size) {
                    std::construct_at(data_ + size_, value);
                    ++size_;
                }
            }
        }
    }

    void Clear() noexcept {
        DestroyElements();
    }

    // -----------------------------------------------------------------------
    // Capacity & State
    // -----------------------------------------------------------------------

    std::size_t Size() const noexcept { return size_; }
    std::size_t Capacity() const noexcept { return capacity_; }
    bool Empty() const noexcept { return size_ == 0; }

    bool IsInline() const noexcept {
        if constexpr (InlineCapacity > 0) {
            return data_ == InlineBase::RawInlinePtr();
        } else {
            return false;
        }
    }

    // -----------------------------------------------------------------------
    // Element Access & Iteration
    // -----------------------------------------------------------------------

    std::span<T> AsSpan() noexcept { return std::span<T>(LiveData(), size_); }
    std::span<const T> AsSpan() const noexcept { return std::span<const T>(LiveData(), size_); }

    T& operator[](std::size_t index) noexcept { return ElementAt(index); }
    const T& operator[](std::size_t index) const noexcept { return ElementAt(index); }

    T& At(std::size_t index) {
        CheckBounds(index);
        return ElementAt(index);
    }

    const T& At(std::size_t index) const {
        CheckBounds(index);
        return ElementAt(index);
    }

    T& Front() {
        if (size_ == 0) {
            throw std::out_of_range("ekit::DynamicBuffer: Front called on empty buffer.");
        }
        return ElementAt(0);
    }

    const T& Front() const {
        if (size_ == 0) {
            throw std::out_of_range("ekit::DynamicBuffer: Front called on empty buffer.");
        }
        return ElementAt(0);
    }

    T& Back() {
        if (size_ == 0) {
            throw std::out_of_range("ekit::DynamicBuffer: Back called on empty buffer.");
        }
        return ElementAt(size_ - 1);
    }

    const T& Back() const {
        if (size_ == 0) {
            throw std::out_of_range("ekit::DynamicBuffer: Back called on empty buffer.");
        }
        return ElementAt(size_ - 1);
    }

    T* Data() noexcept { return LiveData(); }
    const T* Data() const noexcept { return LiveData(); }

    T* begin() noexcept { return LiveData(); }
    T* end() noexcept { return LiveData() + size_; }
    const T* begin() const noexcept { return LiveData(); }
    const T* end() const noexcept { return LiveData() + size_; }
    const T* cbegin() const noexcept { return LiveData(); }
    const T* cend() const noexcept { return LiveData() + size_; }

private:
    T* LiveData() noexcept {
        return size_ != 0 ? std::launder(data_) : data_;
    }

    const T* LiveData() const noexcept {
        return size_ != 0 ? std::launder(data_) : data_;
    }

    T& ElementAt(std::size_t index) noexcept {
        return *std::launder(data_ + index);
    }

    const T& ElementAt(std::size_t index) const noexcept {
        return *std::launder(data_ + index);
    }

    static void DestroyRange(T* ptr, std::size_t count) noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            std::destroy_at(std::launder(ptr + i));
        }
    }

    static T* AllocateHeap(std::size_t count) {
        if (count > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) {
            throw std::bad_alloc();
        }
        return std::allocator<T>{}.allocate(count);
    }

    std::size_t GrowCapacity(std::size_t min_cap) const noexcept {
        std::size_t doubled = (capacity_ == 0) ? 4 : capacity_ * 2;
        if (doubled < capacity_) {
            doubled = min_cap;
        }
        return (std::max)(doubled, min_cap);
    }

    void CheckBounds(std::size_t index) const {
        if (index >= size_) {
            throw std::out_of_range("ekit::DynamicBuffer: index out of range.");
        }
    }

    void DestroyElements() noexcept {
        if (size_ != 0) {
            DestroyRange(data_, size_);
            size_ = 0;
        }
    }

    void DeallocateHeap() noexcept {
        if (!IsInline() && data_ != nullptr) {
            std::allocator<T>{}.deallocate(data_, capacity_);
        }
        data_ = (InlineCapacity > 0) ? InlineBase::RawInlinePtr() : nullptr;
        capacity_ = InlineCapacity;
    }

    void MoveFrom(DynamicBuffer& other) noexcept(kNothrowMoveOps) {
        if (!other.IsInline() && other.data_ != nullptr) {
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = (InlineCapacity > 0) ? other.InlineBase::RawInlinePtr() : nullptr;
            other.size_ = 0;
            other.capacity_ = InlineCapacity;
            return;
        }
        if constexpr (InlineCapacity > 0) {
            if constexpr (kNothrowMoveOps) {
                for (std::size_t i = 0; i < other.size_; ++i) {
                    if constexpr (kMoveOnRelocate) {
                        std::construct_at(data_ + i, std::move(other.ElementAt(i)));
                    } else {
                        std::construct_at(data_ + i, std::as_const(other.ElementAt(i)));
                    }
                }
            } else {
                std::size_t constructed = 0;
                try {
                    for (; constructed < other.size_; ++constructed) {
                        if constexpr (kMoveOnRelocate) {
                            std::construct_at(data_ + constructed,
                                              std::move(other.ElementAt(constructed)));
                        } else {
                            std::construct_at(data_ + constructed,
                                              std::as_const(other.ElementAt(constructed)));
                        }
                    }
                } catch (...) {
                    DestroyRange(data_, constructed);
                    throw;
                }
            }
            size_ = other.size_;
            other.DestroyElements();
        }
    }

    T* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t capacity_ = InlineCapacity;
};

// ---------------------------------------------------------------------------
// Component & Storage Traits
// ---------------------------------------------------------------------------

template<typename T, std::size_t InlineCap>
struct IsComponent<DynamicBuffer<T, InlineCap>, void> : std::true_type {};

template<typename T>
struct IsDynamicBuffer : std::false_type {};

template<typename T, std::size_t InlineCap>
struct IsDynamicBuffer<DynamicBuffer<T, InlineCap>> : std::true_type {};

template<typename T>
struct PrefersSparseStorage : std::false_type {};

template<typename T, std::size_t InlineCap>
struct PrefersSparseStorage<DynamicBuffer<T, InlineCap>> : std::true_type {};

// ---------------------------------------------------------------------------
// Free World Helpers (forwardable from World without circular includes)
// ---------------------------------------------------------------------------

class World;

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline ComponentTypeId RegisterBuffer(WorldT& world) {
    return world.template RegisterSparseComponent<DynamicBuffer<T, InlineCap>>();
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline bool IsBufferRegistered(const WorldT& world) {
    return world.template IsComponentRegistered<DynamicBuffer<T, InlineCap>>();
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline DynamicBuffer<T, InlineCap>& AddBuffer(WorldT& world, Entity entity) {
    return world.template Add<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline DynamicBuffer<T, InlineCap>& GetBuffer(WorldT& world, Entity entity) {
    return world.template Get<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline const DynamicBuffer<T, InlineCap>& GetBuffer(const WorldT& world, Entity entity) {
    return world.template Get<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline DynamicBuffer<T, InlineCap>* TryGetBuffer(WorldT& world, Entity entity) {
    return world.template TryGet<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline const DynamicBuffer<T, InlineCap>* TryGetBuffer(const WorldT& world, Entity entity) {
    return world.template TryGet<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline bool HasBuffer(const WorldT& world, Entity entity) {
    return world.template Has<DynamicBuffer<T, InlineCap>>(entity);
}

template<typename T, std::size_t InlineCap = 8, typename WorldT = World>
    requires std::same_as<WorldT, World>
inline bool RemoveBuffer(WorldT& world, Entity entity) {
    return world.template Remove<DynamicBuffer<T, InlineCap>>(entity);
}

} // namespace ekit
