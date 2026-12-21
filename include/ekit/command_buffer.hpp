#pragma once
// ekit - command_buffer.hpp
//
// CommandBuffer records deferred structural mutations (Create, Destroy, Add,
// Set, Remove, Patch, SetName) into a chunked arena and plays them back safely
// outside query iteration or after parallel passes.
//
//   ekit::CommandBuffer commands(world);
//   auto writer = commands.AsParallelWriter();
//   world.Query<Health>().ForEachParallel(pool, [&](Entity e, Health& h) {
//       if (h.hp <= 0) writer.Destroy(e);
//   });
//   commands.Playback();
//
// Deferred entity creation returns a distinct strong-typed DeferredEntity
// handle that is mapped to a real Entity during Playback().

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "world.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace ekit {

namespace detail {

inline std::atomic<std::uint64_t>& NextCommandBufferId() {
    static std::atomic<std::uint64_t> counter{1};
    return counter;
}

inline std::atomic<std::uint32_t>& NextDeferredEpoch() {
    static std::atomic<std::uint32_t> counter{1};
    return counter;
}

// Chunked bump-allocator for command payloads. Blocks are retained across
// Clear()/Playback() cycles so steady-state recording performs zero heap
// allocations per command.
class CommandArena {
public:
    static constexpr std::size_t kDefaultBlockSize = 4096;
    static constexpr std::size_t kDefaultAlign = alignof(std::max_align_t);

    CommandArena() = default;
    ~CommandArena() { Release(); }

    CommandArena(const CommandArena&) = delete;
    CommandArena& operator=(const CommandArena&) = delete;

    void* Allocate(std::size_t size, std::size_t align) {
        if (size == 0) size = 1;
        if (align < kDefaultAlign) align = kDefaultAlign;

        while (current_block_ < blocks_.size()) {
            Block& blk = blocks_[current_block_];
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(blk.data);
            const std::uintptr_t cur = base + offset_;
            const std::uintptr_t aligned = (cur + (align - 1)) & ~(static_cast<std::uintptr_t>(align) - 1);
            const std::size_t next_offset = static_cast<std::size_t>(aligned - base) + size;
            if (next_offset <= blk.capacity) {
                offset_ = next_offset;
                return reinterpret_cast<void*>(aligned);
            }
            ++current_block_;
            offset_ = 0;
        }

        const std::size_t cap = (std::max)(kDefaultBlockSize, size + align);
        std::byte* mem = static_cast<std::byte*>(::operator new(cap, std::align_val_t(align)));
        blocks_.push_back(Block{mem, cap, align});
        current_block_ = blocks_.size() - 1;
        offset_ = size;
        return mem;
    }

    void Reset() noexcept {
        current_block_ = 0;
        offset_ = 0;
    }

private:
    struct Block {
        std::byte* data = nullptr;
        std::size_t capacity = 0;
        std::size_t align = kDefaultAlign;
    };

    void Release() noexcept {
        for (const auto& blk : blocks_) {
            if (blk.data) {
                ::operator delete(blk.data, std::align_val_t(blk.align));
            }
        }
        blocks_.clear();
        current_block_ = 0;
        offset_ = 0;
    }

    std::vector<Block> blocks_;
    std::size_t current_block_ = 0;
    std::size_t offset_ = 0;
};

} // namespace detail

// Strong-typed handle representing an entity scheduled for deferred creation
// in a CommandBuffer. Cannot be implicitly converted to ekit::Entity.
class DeferredEntity {
public:
    static const DeferredEntity Null;

    constexpr DeferredEntity() noexcept = default;

    constexpr bool IsValid() const noexcept {
        return id_ != 0;
    }

    constexpr explicit operator bool() const noexcept {
        return IsValid();
    }

    constexpr bool operator==(const DeferredEntity& other) const noexcept {
        return id_ == other.id_;
    }

    constexpr auto operator<=>(const DeferredEntity& other) const noexcept {
        return id_ <=> other.id_;
    }

    constexpr std::uint64_t RawValue() const noexcept {
        return id_;
    }

private:
    friend class CommandBuffer;

    constexpr DeferredEntity(std::uint32_t epoch, std::uint32_t slot, std::uint64_t sort_key) noexcept
        : id_((static_cast<std::uint64_t>(epoch) << 32) | static_cast<std::uint64_t>(slot)),
          sort_key_(sort_key) {}

    constexpr std::uint32_t Epoch() const noexcept {
        return static_cast<std::uint32_t>(id_ >> 32);
    }

    constexpr std::uint32_t Slot() const noexcept {
        return static_cast<std::uint32_t>(id_ & 0xFFFFFFFFull);
    }

    std::uint64_t id_ = 0;
    std::uint64_t sort_key_ = (std::numeric_limits<std::uint64_t>::max)();
};

inline constexpr DeferredEntity DeferredEntity::Null{};

class CommandBuffer {
    struct CommandHeader {
        using ExecFn = void (*)(World&, std::vector<Entity>&, std::uint32_t, void*);
        using DestroyFn = void (*)(void*) noexcept;

        ExecFn exec = nullptr;
        DestroyFn destroy = nullptr;
        void* payload = nullptr;
        std::uint64_t sort_key = 0;
        std::uint32_t stream_id = 0;
        std::uint32_t seq = 0;
    };

    struct CommandStream {
        std::uint32_t stream_id = 0;
        std::thread::id owner_tid{};
        std::vector<CommandHeader> headers;
        detail::CommandArena arena;

        ~CommandStream() {
            Clear();
        }

        void Clear() noexcept {
            for (auto& hdr : headers) {
                if (hdr.destroy && hdr.payload) {
                    hdr.destroy(hdr.payload);
                }
                hdr.payload = nullptr;
            }
            headers.clear();
            arena.Reset();
        }
    };

    struct Target {
        Entity real = Entity::Null;
        DeferredEntity deferred = DeferredEntity::Null;
        bool is_deferred = false;

        static Target From(Entity e) noexcept {
            return Target{e, DeferredEntity::Null, false};
        }
        static Target From(DeferredEntity d) noexcept {
            return Target{Entity::Null, d, true};
        }
    };

    static Entity ResolveTarget(const Target& target, const std::vector<Entity>& resolved,
                                std::uint32_t epoch) noexcept {
        if (!target.is_deferred) {
            return target.real;
        }
        if (!target.deferred.IsValid() || target.deferred.Epoch() != epoch) {
            return Entity::Null;
        }
        const std::uint32_t slot = target.deferred.Slot();
        if (slot == 0 || static_cast<std::size_t>(slot) > resolved.size()) {
            return Entity::Null;
        }
        return resolved[static_cast<std::size_t>(slot) - 1];
    }

    template<typename Payload>
    static void DestroyPayload(void* ptr) noexcept {
        static_cast<Payload*>(ptr)->~Payload();
    }

    template<typename Payload, typename ExecTag, typename... Args>
    void PushCommand(CommandStream& stream, std::uint64_t sort_key, Args&&... args) {
        void* mem = stream.arena.Allocate(sizeof(Payload), alignof(Payload));
        Payload* obj = ::new (mem) Payload{std::forward<Args>(args)...};

        CommandHeader hdr;
        hdr.exec = &ExecTag::Run;
        hdr.destroy = std::is_trivially_destructible_v<Payload> ? nullptr : &DestroyPayload<Payload>;
        hdr.payload = obj;
        hdr.sort_key = sort_key;
        hdr.stream_id = stream.stream_id;
        hdr.seq = static_cast<std::uint32_t>(stream.headers.size());
        try {
            stream.headers.push_back(hdr);
        } catch (...) {
            if (hdr.destroy) hdr.destroy(obj);
            throw;
        }
    }

    // ---- Command payloads & execution tags --------------------------------

    struct CreatePayload {
        std::uint32_t slot;
        bool has_name;
        std::string name;
    };
    struct ExecCreate {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t, void* raw) {
            auto* p = static_cast<CreatePayload*>(raw);
            Entity e = p->has_name ? world.Create(p->name) : world.Create();
            resolved[static_cast<std::size_t>(p->slot) - 1] = e;
        }
    };

    struct DestroyPayloadCmd {
        Target target;
    };
    struct ExecDestroy {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<DestroyPayloadCmd*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (world.IsAlive(e)) {
                world.Destroy(e);
            }
        }
    };

    struct SetNamePayload {
        Target target;
        std::string name;
    };
    struct ExecSetName {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<SetNamePayload*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (world.IsAlive(e)) {
                world.SetName(e, p->name);
            }
        }
    };

    template<typename T, typename... DecayedArgs>
    struct AddPayload {
        Target target;
        std::tuple<DecayedArgs...> args;
    };
    template<typename T, typename... DecayedArgs>
    struct ExecAdd {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<AddPayload<T, DecayedArgs...>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            std::apply([&](auto&... a) { world.template Add<T>(e, std::move(a)...); }, p->args);
        }
    };

    template<typename T, typename... DecayedArgs>
    struct ExecSet {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<AddPayload<T, DecayedArgs...>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            std::apply([&](auto&... a) { world.template Set<T>(e, std::move(a)...); }, p->args);
        }
    };

    template<typename T>
    struct RemovePayload {
        Target target;
    };
    template<typename T>
    struct ExecRemove {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<RemovePayload<T>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            world.template Remove<T>(e);
        }
    };

    template<typename T, typename Fn>
    struct PatchPayload {
        Target target;
        Fn fn;
    };
    template<typename T, typename Fn>
    struct ExecPatch {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<PatchPayload<T, Fn>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            if (!world.template Has<T>(e)) return;
            world.template Patch<T>(e, p->fn);
        }
    };

    template<typename T>
    struct ExecAddTag {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<RemovePayload<T>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            world.template AddTag<T>(e);
        }
    };

    template<typename T>
    struct ExecRemoveTag {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<RemovePayload<T>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            world.template RemoveTag<T>(e);
        }
    };

    template<typename T>
    struct SetEnabledPayload {
        Target target;
        bool enabled;
    };
    template<typename T>
    struct ExecSetEnabled {
        static void Run(World& world, std::vector<Entity>& resolved, std::uint32_t epoch, void* raw) {
            auto* p = static_cast<SetEnabledPayload<T>*>(raw);
            Entity e = ResolveTarget(p->target, resolved, epoch);
            if (!world.IsAlive(e)) return;
            if (!world.template Has<T>(e)) return;
            world.template SetEnabled<T>(e, p->enabled);
        }
    };

    // ---- Unified recording helpers ----------------------------------------

    DeferredEntity RecordCreate(CommandStream& stream, std::uint64_t sort_key,
                                bool has_name, std::string_view name) {
        const std::uint32_t slot = next_deferred_slot_.fetch_add(1, std::memory_order_relaxed);
        if (slot == 0) {
            throw EkitException("ekit: CommandBuffer deferred entity slots exhausted.");
        }
        PushCommand<CreatePayload, ExecCreate>(
            stream, sort_key, slot, has_name, has_name ? std::string(name) : std::string{});
        return DeferredEntity(epoch_, slot, sort_key);
    }

    void RecordDestroy(CommandStream& stream, std::uint64_t sort_key, Target target) {
        PushCommand<DestroyPayloadCmd, ExecDestroy>(stream, sort_key, target);
    }

    void RecordSetName(CommandStream& stream, std::uint64_t sort_key, Target target,
                       std::string_view name) {
        PushCommand<SetNamePayload, ExecSetName>(stream, sort_key, target, std::string(name));
    }

    template<typename T, typename... Args>
    void RecordAdd(CommandStream& stream, std::uint64_t sort_key, Target target, Args&&... args) {
        static_assert(IsComponent<T>::value,
                      "ekit: CommandBuffer::Add requires a declared component (EKIT_COMPONENT(T)).");
        using Payload = AddPayload<T, std::decay_t<Args>...>;
        using Tag = ExecAdd<T, std::decay_t<Args>...>;
        PushCommand<Payload, Tag>(stream, sort_key, target,
                                  std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...));
    }

    template<typename T, typename... Args>
    void RecordSet(CommandStream& stream, std::uint64_t sort_key, Target target, Args&&... args) {
        static_assert(IsComponent<T>::value,
                      "ekit: CommandBuffer::Set requires a declared component (EKIT_COMPONENT(T)).");
        using Payload = AddPayload<T, std::decay_t<Args>...>;
        using Tag = ExecSet<T, std::decay_t<Args>...>;
        PushCommand<Payload, Tag>(stream, sort_key, target,
                                  std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...));
    }

    template<typename T>
    void RecordRemove(CommandStream& stream, std::uint64_t sort_key, Target target) {
        static_assert(IsComponent<T>::value,
                      "ekit: CommandBuffer::Remove requires a declared component (EKIT_COMPONENT(T)).");
        PushCommand<RemovePayload<T>, ExecRemove<T>>(stream, sort_key, target);
    }

    template<typename T, typename F>
    void RecordPatch(CommandStream& stream, std::uint64_t sort_key, Target target, F&& fn) {
        static_assert(IsComponent<T>::value,
                      "ekit: CommandBuffer::Patch requires a declared component (EKIT_COMPONENT(T)).");
        static_assert(std::is_invocable_v<std::decay_t<F>&, T&>,
                      "ekit: CommandBuffer::Patch requires a callable accepting (T&).");
        using Fn = std::decay_t<F>;
        PushCommand<PatchPayload<T, Fn>, ExecPatch<T, Fn>>(stream, sort_key, target,
                                                           std::forward<F>(fn));
    }

    template<typename T>
    void RecordAddTag(CommandStream& stream, std::uint64_t sort_key, Target target) {
        static_assert(IsTag<T>::value,
                      "ekit: CommandBuffer::AddTag requires a type declared with EKIT_TAG(T).");
        PushCommand<RemovePayload<T>, ExecAddTag<T>>(stream, sort_key, target);
    }

    template<typename T>
    void RecordRemoveTag(CommandStream& stream, std::uint64_t sort_key, Target target) {
        static_assert(IsTag<T>::value,
                      "ekit: CommandBuffer::RemoveTag requires a type declared with EKIT_TAG(T).");
        PushCommand<RemovePayload<T>, ExecRemoveTag<T>>(stream, sort_key, target);
    }

    template<typename T>
    void RecordSetEnabled(CommandStream& stream, std::uint64_t sort_key, Target target, bool enabled) {
        static_assert(IsEnableable<T>::value,
                      "ekit: CommandBuffer::SetEnabled requires a component marked with EKIT_ENABLEABLE().");
        PushCommand<SetEnabledPayload<T>, ExecSetEnabled<T>>(stream, sort_key, target, enabled);
    }

    CommandStream* GetOrCreateParallelStream(std::thread::id tid) {
        std::lock_guard<std::mutex> lock(parallel_mutex_);
        for (auto& s : parallel_streams_) {
            if (s->owner_tid == tid) {
                return s.get();
            }
        }
        auto s = std::make_unique<CommandStream>();
        s->stream_id = static_cast<std::uint32_t>(parallel_streams_.size()) + 1;
        s->owner_tid = tid;
        CommandStream* raw = s.get();
        parallel_streams_.push_back(std::move(s));
        return raw;
    }

public:
    // Thread-safe handle for recording commands from parallel loops (e.g. ForEachParallel).
    class ParallelWriter {
    public:
        // Helper bound to an explicit deterministic sort key.
        class KeyedWriter {
        public:
            DeferredEntity Create() const {
                return writer_.buffer_->RecordCreate(writer_.AcquireStream(), sort_key_, false, {});
            }

            DeferredEntity Create(std::string_view name) const {
                return writer_.buffer_->RecordCreate(writer_.AcquireStream(), sort_key_, true, name);
            }

            void Destroy(Entity e) const {
                writer_.buffer_->RecordDestroy(writer_.AcquireStream(), sort_key_, Target::From(e));
            }
            void Destroy(DeferredEntity e) const {
                writer_.buffer_->RecordDestroy(writer_.AcquireStream(), sort_key_, Target::From(e));
            }

            void SetName(Entity e, std::string_view name) const {
                writer_.buffer_->RecordSetName(writer_.AcquireStream(), sort_key_, Target::From(e), name);
            }
            void SetName(DeferredEntity e, std::string_view name) const {
                writer_.buffer_->RecordSetName(writer_.AcquireStream(), sort_key_, Target::From(e), name);
            }

            template<typename T, typename... Args>
            void Add(Entity e, Args&&... args) const {
                writer_.buffer_->RecordAdd<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                              std::forward<Args>(args)...);
            }
            template<typename T, typename... Args>
            void Add(DeferredEntity e, Args&&... args) const {
                writer_.buffer_->RecordAdd<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                              std::forward<Args>(args)...);
            }

            template<typename T, typename... Args>
            void Emplace(Entity e, Args&&... args) const {
                Add<T>(e, std::forward<Args>(args)...);
            }
            template<typename T, typename... Args>
            void Emplace(DeferredEntity e, Args&&... args) const {
                Add<T>(e, std::forward<Args>(args)...);
            }

            template<typename T, typename... Args>
            void Set(Entity e, Args&&... args) const {
                writer_.buffer_->RecordSet<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                              std::forward<Args>(args)...);
            }
            template<typename T, typename... Args>
            void Set(DeferredEntity e, Args&&... args) const {
                writer_.buffer_->RecordSet<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                              std::forward<Args>(args)...);
            }

            template<typename T, typename... Args>
            void AddOrReplace(Entity e, Args&&... args) const {
                Set<T>(e, std::forward<Args>(args)...);
            }
            template<typename T, typename... Args>
            void AddOrReplace(DeferredEntity e, Args&&... args) const {
                Set<T>(e, std::forward<Args>(args)...);
            }

            template<typename T>
            void Remove(Entity e) const {
                writer_.buffer_->RecordRemove<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }
            template<typename T>
            void Remove(DeferredEntity e) const {
                writer_.buffer_->RecordRemove<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }

            template<typename T, typename F>
            void Patch(Entity e, F&& fn) const {
                writer_.buffer_->RecordPatch<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                                std::forward<F>(fn));
            }
            template<typename T, typename F>
            void Patch(DeferredEntity e, F&& fn) const {
                writer_.buffer_->RecordPatch<T>(writer_.AcquireStream(), sort_key_, Target::From(e),
                                                std::forward<F>(fn));
            }

            template<typename T>
            void AddTag(Entity e) const {
                writer_.buffer_->RecordAddTag<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }
            template<typename T>
            void AddTag(DeferredEntity e) const {
                writer_.buffer_->RecordAddTag<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }

            template<typename T>
            void RemoveTag(Entity e) const {
                writer_.buffer_->RecordRemoveTag<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }
            template<typename T>
            void RemoveTag(DeferredEntity e) const {
                writer_.buffer_->RecordRemoveTag<T>(writer_.AcquireStream(), sort_key_, Target::From(e));
            }

            template<typename T>
            void SetEnabled(Entity e, bool enabled) const {
                writer_.buffer_->RecordSetEnabled<T>(writer_.AcquireStream(), sort_key_, Target::From(e), enabled);
            }
            template<typename T>
            void SetEnabled(DeferredEntity e, bool enabled) const {
                writer_.buffer_->RecordSetEnabled<T>(writer_.AcquireStream(), sort_key_, Target::From(e), enabled);
            }
            template<typename T> void Enable(Entity e) const { SetEnabled<T>(e, true); }
            template<typename T> void Enable(DeferredEntity e) const { SetEnabled<T>(e, true); }
            template<typename T> void Disable(Entity e) const { SetEnabled<T>(e, false); }
            template<typename T> void Disable(DeferredEntity e) const { SetEnabled<T>(e, false); }

        private:
            friend class ParallelWriter;
            KeyedWriter(const ParallelWriter& writer, std::uint64_t sort_key) noexcept
                : writer_(writer), sort_key_(sort_key) {}
            const ParallelWriter& writer_;
            std::uint64_t sort_key_;
        };

        // Returns a writer whose recorded commands are deterministically sorted
        // by `sort_key` during Playback().
        KeyedWriter At(std::uint64_t sort_key) const noexcept {
            return KeyedWriter(*this, sort_key);
        }

        DeferredEntity Create() const {
            return buffer_->RecordCreate(AcquireStream(), (std::numeric_limits<std::uint64_t>::max)(),
                                         false, {});
        }
        DeferredEntity Create(std::string_view name) const {
            return buffer_->RecordCreate(AcquireStream(), (std::numeric_limits<std::uint64_t>::max)(),
                                         true, name);
        }

        void Destroy(Entity e) const {
            buffer_->RecordDestroy(AcquireStream(), e.RawValue(), Target::From(e));
        }
        void Destroy(DeferredEntity e) const {
            buffer_->RecordDestroy(AcquireStream(), e.sort_key_, Target::From(e));
        }

        void SetName(Entity e, std::string_view name) const {
            buffer_->RecordSetName(AcquireStream(), e.RawValue(), Target::From(e), name);
        }
        void SetName(DeferredEntity e, std::string_view name) const {
            buffer_->RecordSetName(AcquireStream(), e.sort_key_, Target::From(e), name);
        }

        template<typename T, typename... Args>
        void Add(Entity e, Args&&... args) const {
            buffer_->RecordAdd<T>(AcquireStream(), e.RawValue(), Target::From(e),
                                  std::forward<Args>(args)...);
        }
        template<typename T, typename... Args>
        void Add(DeferredEntity e, Args&&... args) const {
            buffer_->RecordAdd<T>(AcquireStream(), e.sort_key_, Target::From(e),
                                  std::forward<Args>(args)...);
        }

        template<typename T, typename... Args>
        void Emplace(Entity e, Args&&... args) const {
            Add<T>(e, std::forward<Args>(args)...);
        }
        template<typename T, typename... Args>
        void Emplace(DeferredEntity e, Args&&... args) const {
            Add<T>(e, std::forward<Args>(args)...);
        }

        template<typename T, typename... Args>
        void Set(Entity e, Args&&... args) const {
            buffer_->RecordSet<T>(AcquireStream(), e.RawValue(), Target::From(e),
                                  std::forward<Args>(args)...);
        }
        template<typename T, typename... Args>
        void Set(DeferredEntity e, Args&&... args) const {
            buffer_->RecordSet<T>(AcquireStream(), e.sort_key_, Target::From(e),
                                  std::forward<Args>(args)...);
        }

        template<typename T, typename... Args>
        void AddOrReplace(Entity e, Args&&... args) const {
            Set<T>(e, std::forward<Args>(args)...);
        }
        template<typename T, typename... Args>
        void AddOrReplace(DeferredEntity e, Args&&... args) const {
            Set<T>(e, std::forward<Args>(args)...);
        }

        template<typename T>
        void Remove(Entity e) const {
            buffer_->RecordRemove<T>(AcquireStream(), e.RawValue(), Target::From(e));
        }
        template<typename T>
        void Remove(DeferredEntity e) const {
            buffer_->RecordRemove<T>(AcquireStream(), e.sort_key_, Target::From(e));
        }

        template<typename T, typename F>
        void Patch(Entity e, F&& fn) const {
            buffer_->RecordPatch<T>(AcquireStream(), e.RawValue(), Target::From(e),
                                    std::forward<F>(fn));
        }
        template<typename T, typename F>
        void Patch(DeferredEntity e, F&& fn) const {
            buffer_->RecordPatch<T>(AcquireStream(), e.sort_key_, Target::From(e),
                                    std::forward<F>(fn));
        }

        template<typename T>
        void AddTag(Entity e) const {
            buffer_->RecordAddTag<T>(AcquireStream(), e.RawValue(), Target::From(e));
        }
        template<typename T>
        void AddTag(DeferredEntity e) const {
            buffer_->RecordAddTag<T>(AcquireStream(), e.sort_key_, Target::From(e));
        }

        template<typename T>
        void RemoveTag(Entity e) const {
            buffer_->RecordRemoveTag<T>(AcquireStream(), e.RawValue(), Target::From(e));
        }
        template<typename T>
        void RemoveTag(DeferredEntity e) const {
            buffer_->RecordRemoveTag<T>(AcquireStream(), e.sort_key_, Target::From(e));
        }

        template<typename T>
        void SetEnabled(Entity e, bool enabled) const {
            buffer_->RecordSetEnabled<T>(AcquireStream(), e.RawValue(), Target::From(e), enabled);
        }
        template<typename T>
        void SetEnabled(DeferredEntity e, bool enabled) const {
            buffer_->RecordSetEnabled<T>(AcquireStream(), e.sort_key_, Target::From(e), enabled);
        }
        template<typename T> void Enable(Entity e) const { SetEnabled<T>(e, true); }
        template<typename T> void Enable(DeferredEntity e) const { SetEnabled<T>(e, true); }
        template<typename T> void Disable(Entity e) const { SetEnabled<T>(e, false); }
        template<typename T> void Disable(DeferredEntity e) const { SetEnabled<T>(e, false); }

    private:
        friend class CommandBuffer;
        explicit ParallelWriter(CommandBuffer* buffer) noexcept
            : buffer_(buffer), buffer_uid_(buffer->buffer_uid_) {}

        CommandStream& AcquireStream() const {
            thread_local struct Cache {
                std::uint64_t buffer_uid = 0;
                CommandStream* stream = nullptr;
            } tls;
            if (tls.buffer_uid == buffer_uid_) {
                return *tls.stream;
            }
            CommandStream* s = buffer_->GetOrCreateParallelStream(std::this_thread::get_id());
            tls.buffer_uid = buffer_uid_;
            tls.stream = s;
            return *s;
        }

        CommandBuffer* buffer_;
        std::uint64_t buffer_uid_;
    };

    explicit CommandBuffer(World& world)
        : world_(&world),
          buffer_uid_(detail::NextCommandBufferId().fetch_add(1, std::memory_order_relaxed)),
          epoch_(detail::NextDeferredEpoch().fetch_add(1, std::memory_order_relaxed)) {
        serial_stream_.stream_id = 0;
    }

    ~CommandBuffer() {
        Clear();
    }

    CommandBuffer(const CommandBuffer&) = delete;
    CommandBuffer& operator=(const CommandBuffer&) = delete;
    CommandBuffer(CommandBuffer&&) = delete;
    CommandBuffer& operator=(CommandBuffer&&) = delete;

    // ---- Serial recording API ---------------------------------------------

    DeferredEntity Create() {
        return RecordCreate(serial_stream_, 0, false, {});
    }

    DeferredEntity Create(std::string_view name) {
        return RecordCreate(serial_stream_, 0, true, name);
    }

    void Destroy(Entity e) {
        RecordDestroy(serial_stream_, 0, Target::From(e));
    }
    void Destroy(DeferredEntity e) {
        RecordDestroy(serial_stream_, 0, Target::From(e));
    }

    void SetName(Entity e, std::string_view name) {
        RecordSetName(serial_stream_, 0, Target::From(e), name);
    }
    void SetName(DeferredEntity e, std::string_view name) {
        RecordSetName(serial_stream_, 0, Target::From(e), name);
    }

    template<typename T, typename... Args>
    void Add(Entity e, Args&&... args) {
        RecordAdd<T>(serial_stream_, 0, Target::From(e), std::forward<Args>(args)...);
    }
    template<typename T, typename... Args>
    void Add(DeferredEntity e, Args&&... args) {
        RecordAdd<T>(serial_stream_, 0, Target::From(e), std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    void Emplace(Entity e, Args&&... args) {
        Add<T>(e, std::forward<Args>(args)...);
    }
    template<typename T, typename... Args>
    void Emplace(DeferredEntity e, Args&&... args) {
        Add<T>(e, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    void Set(Entity e, Args&&... args) {
        RecordSet<T>(serial_stream_, 0, Target::From(e), std::forward<Args>(args)...);
    }
    template<typename T, typename... Args>
    void Set(DeferredEntity e, Args&&... args) {
        RecordSet<T>(serial_stream_, 0, Target::From(e), std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    void AddOrReplace(Entity e, Args&&... args) {
        Set<T>(e, std::forward<Args>(args)...);
    }
    template<typename T, typename... Args>
    void AddOrReplace(DeferredEntity e, Args&&... args) {
        Set<T>(e, std::forward<Args>(args)...);
    }

    template<typename T>
    void Remove(Entity e) {
        RecordRemove<T>(serial_stream_, 0, Target::From(e));
    }
    template<typename T>
    void Remove(DeferredEntity e) {
        RecordRemove<T>(serial_stream_, 0, Target::From(e));
    }

    template<typename T, typename F>
    void Patch(Entity e, F&& fn) {
        RecordPatch<T>(serial_stream_, 0, Target::From(e), std::forward<F>(fn));
    }
    template<typename T, typename F>
    void Patch(DeferredEntity e, F&& fn) {
        RecordPatch<T>(serial_stream_, 0, Target::From(e), std::forward<F>(fn));
    }

    template<typename T>
    void AddTag(Entity e) {
        RecordAddTag<T>(serial_stream_, 0, Target::From(e));
    }
    template<typename T>
    void AddTag(DeferredEntity e) {
        RecordAddTag<T>(serial_stream_, 0, Target::From(e));
    }

    template<typename T>
    void RemoveTag(Entity e) {
        RecordRemoveTag<T>(serial_stream_, 0, Target::From(e));
    }
    template<typename T>
    void RemoveTag(DeferredEntity e) {
        RecordRemoveTag<T>(serial_stream_, 0, Target::From(e));
    }

    template<typename T>
    void SetEnabled(Entity e, bool enabled) {
        RecordSetEnabled<T>(serial_stream_, 0, Target::From(e), enabled);
    }
    template<typename T>
    void SetEnabled(DeferredEntity e, bool enabled) {
        RecordSetEnabled<T>(serial_stream_, 0, Target::From(e), enabled);
    }
    template<typename T> void Enable(Entity e) { SetEnabled<T>(e, true); }
    template<typename T> void Enable(DeferredEntity e) { SetEnabled<T>(e, true); }
    template<typename T> void Disable(Entity e) { SetEnabled<T>(e, false); }
    template<typename T> void Disable(DeferredEntity e) { SetEnabled<T>(e, false); }

    ParallelWriter AsParallelWriter() noexcept {
        return ParallelWriter(this);
    }

    // ---- Inspection & playback --------------------------------------------

    std::size_t Size() const noexcept {
        std::size_t total = (pending_queue_.size() - pending_cursor_) + serial_stream_.headers.size();
        for (const auto& s : parallel_streams_) {
            total += s->headers.size();
        }
        return total;
    }

    bool Empty() const noexcept {
        return Size() == 0;
    }

    // Returns the real Entity created for `deferred` during Playback(), or
    // Entity::Null if not yet played back, cleared, or from another buffer.
    Entity Resolve(DeferredEntity deferred) const noexcept {
        if (!deferred.IsValid() || deferred.Epoch() != epoch_) {
            return Entity::Null;
        }
        const std::uint32_t slot = deferred.Slot();
        if (slot == 0 || static_cast<std::size_t>(slot) > resolved_entities_.size()) {
            return Entity::Null;
        }
        return resolved_entities_[static_cast<std::size_t>(slot) - 1];
    }

    void Clear() noexcept {
        for (std::size_t i = pending_cursor_; i < pending_queue_.size(); ++i) {
            auto& hdr = pending_queue_[i];
            if (hdr.destroy && hdr.payload) {
                hdr.destroy(hdr.payload);
            }
            hdr.payload = nullptr;
        }
        pending_queue_.clear();
        pending_cursor_ = 0;

        serial_stream_.Clear();
        for (auto& s : parallel_streams_) {
            s->Clear();
        }
        resolved_entities_.clear();
        next_deferred_slot_.store(1, std::memory_order_relaxed);
        epoch_ = detail::NextDeferredEpoch().fetch_add(1, std::memory_order_relaxed);
    }

    void Playback() {
        Playback(*world_);
    }

    void Playback(World& target_world) {
        if (target_world.WorldId() != world_->WorldId()) {
            throw EkitException("ekit: CommandBuffer cannot be played back on a different World.");
        }
        if (playing_back_) {
            throw EkitException("ekit: re-entrant CommandBuffer::Playback is not allowed.");
        }
        target_world.RequireStructuralAccess();

        // Merge any newly recorded commands into pending_queue_.
        bool has_parallel = false;
        std::size_t parallel_count = 0;
        for (const auto& s : parallel_streams_) {
            if (!s->headers.empty()) {
                has_parallel = true;
                parallel_count += s->headers.size();
            }
        }

        if (!serial_stream_.headers.empty() || has_parallel) {
            const std::size_t base_offset = pending_queue_.size();
            pending_queue_.reserve(base_offset + serial_stream_.headers.size() + parallel_count);

            for (const auto& hdr : serial_stream_.headers) {
                pending_queue_.push_back(hdr);
            }
            serial_stream_.headers.clear();

            if (has_parallel) {
                const std::size_t par_begin = pending_queue_.size();
                for (auto& s : parallel_streams_) {
                    for (const auto& hdr : s->headers) {
                        pending_queue_.push_back(hdr);
                    }
                    s->headers.clear();
                }
                // Deterministic merge of parallel streams by (sort_key, stream_id, seq).
                std::sort(pending_queue_.begin() + static_cast<std::ptrdiff_t>(par_begin),
                          pending_queue_.end(),
                          [](const CommandHeader& a, const CommandHeader& b) {
                              if (a.sort_key != b.sort_key) return a.sort_key < b.sort_key;
                              if (a.stream_id != b.stream_id) return a.stream_id < b.stream_id;
                              return a.seq < b.seq;
                          });
            }
        }

        if (pending_cursor_ >= pending_queue_.size()) {
            return;
        }

        const std::size_t deferred_count =
            static_cast<std::size_t>(next_deferred_slot_.load(std::memory_order_relaxed)) - 1;
        if (resolved_entities_.size() < deferred_count) {
            resolved_entities_.resize(deferred_count, Entity::Null);
        }

        struct PlaybackGuard {
            bool& flag;
            ~PlaybackGuard() { flag = false; }
        };
        playing_back_ = true;
        PlaybackGuard guard{playing_back_};

        while (pending_cursor_ < pending_queue_.size()) {
            CommandHeader& hdr = pending_queue_[pending_cursor_];
            ++pending_cursor_;
            struct PayloadGuard {
                CommandHeader& h;
                ~PayloadGuard() {
                    if (h.destroy && h.payload) {
                        h.destroy(h.payload);
                    }
                    h.payload = nullptr;
                }
            } payload_guard{hdr};
            hdr.exec(target_world, resolved_entities_, epoch_, hdr.payload);
        }

        // All commands completed cleanly: recycle arenas and headers for next frame.
        pending_queue_.clear();
        pending_cursor_ = 0;
        serial_stream_.arena.Reset();
        for (auto& s : parallel_streams_) {
            s->arena.Reset();
        }
    }

private:
    World* world_;
    std::uint64_t buffer_uid_;
    std::uint32_t epoch_;
    std::atomic<std::uint32_t> next_deferred_slot_{1};
    bool playing_back_ = false;

    CommandStream serial_stream_;
    std::mutex parallel_mutex_;
    std::vector<std::unique_ptr<CommandStream>> parallel_streams_;

    std::vector<CommandHeader> pending_queue_;
    std::size_t pending_cursor_ = 0;
    std::vector<Entity> resolved_entities_;
};

} // namespace ekit
