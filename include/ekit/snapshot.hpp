#pragma once
// ekit - snapshot.hpp
//
// Explicit, zero-dependency binary serialization, full World snapshots,
// cross-entity handle remapping, schema version migration, and incremental
// delta snapshots built on top of ekit's change/removal tracking.
//
// Design principles:
// - Endian-explicit (little-endian) BinaryWriter / BinaryReader with strict
//   bounds checking (never UB or out-of-bounds reads on corrupt input).
// - Explicit opt-in registration via SnapshotManager::RegisterSerializable<T>.
// - Safe default ComponentSerializer<T> for trivially copyable types; explicit
//   compile-time refusal (static_assert) for non-trivially-copyable types
//   unless the user provides a ComponentSerializer<T> specialization.
// - Integrity validation via magic header, format version, 64-bit FNV-1a
//   payload checksum, and full Phase 1 structural + dry-run deserialization
//   checks BEFORE mutating the target World or SnapshotEntityMap.

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "world.hpp"
#include "reflection.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Checksum Utility (64-bit FNV-1a)
// ---------------------------------------------------------------------------

inline std::uint64_t ComputeFnv1a64(std::span<const std::byte> data) noexcept {
    constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
    constexpr std::uint64_t kFnvPrime = 1099511628211ull;
    std::uint64_t hash = kFnvOffsetBasis;
    for (std::byte b : data) {
        hash ^= static_cast<std::uint64_t>(std::to_integer<unsigned char>(b));
        hash *= kFnvPrime;
    }
    return hash;
}

// ---------------------------------------------------------------------------
// Endian-Explicit (Little-Endian) BinaryArchive: BinaryWriter & BinaryReader
// ---------------------------------------------------------------------------

class BinaryWriter {
public:
    BinaryWriter() = default;

    void Reserve(std::size_t bytes) { buffer_.reserve(bytes); }
    void Clear() noexcept { buffer_.clear(); }

    const std::vector<std::byte>& Data() const noexcept { return buffer_; }
    std::size_t Size() const noexcept { return buffer_.size(); }

    void WriteUInt8(std::uint8_t value) {
        buffer_.push_back(static_cast<std::byte>(value));
    }

    void WriteBool(bool value) {
        WriteUInt8(value ? 1u : 0u);
    }

    void WriteUInt16(std::uint16_t value) {
        const std::array<std::byte, 2> bytes = {
            static_cast<std::byte>(value & 0xFFu),
            static_cast<std::byte>((value >> 8) & 0xFFu)
        };
        WriteBytes(bytes);
    }

    void WriteUInt32(std::uint32_t value) {
        const std::array<std::byte, 4> bytes = {
            static_cast<std::byte>(value & 0xFFu),
            static_cast<std::byte>((value >> 8) & 0xFFu),
            static_cast<std::byte>((value >> 16) & 0xFFu),
            static_cast<std::byte>((value >> 24) & 0xFFu)
        };
        WriteBytes(bytes);
    }

    void WriteUInt64(std::uint64_t value) {
        const std::array<std::byte, 8> bytes = {
            static_cast<std::byte>(value & 0xFFull),
            static_cast<std::byte>((value >> 8) & 0xFFull),
            static_cast<std::byte>((value >> 16) & 0xFFull),
            static_cast<std::byte>((value >> 24) & 0xFFull),
            static_cast<std::byte>((value >> 32) & 0xFFull),
            static_cast<std::byte>((value >> 40) & 0xFFull),
            static_cast<std::byte>((value >> 48) & 0xFFull),
            static_cast<std::byte>((value >> 56) & 0xFFull)
        };
        WriteBytes(bytes);
    }

    void WriteInt32(std::int32_t value) {
        WriteUInt32(std::bit_cast<std::uint32_t>(value));
    }

    void WriteInt64(std::int64_t value) {
        WriteUInt64(std::bit_cast<std::uint64_t>(value));
    }

    void WriteFloat(float value) {
        WriteUInt32(std::bit_cast<std::uint32_t>(value));
    }

    void WriteDouble(double value) {
        WriteUInt64(std::bit_cast<std::uint64_t>(value));
    }

    void WriteBytes(const void* data, std::size_t size) {
        if (size == 0) {
            return;
        }
        if (!data) {
            throw std::invalid_argument("ekit: BinaryWriter::WriteBytes received a null pointer.");
        }
        const auto* ptr = static_cast<const std::byte*>(data);
        buffer_.insert(buffer_.end(), ptr, ptr + size);
    }

    void WriteBytes(std::span<const std::byte> bytes) {
        if (!bytes.empty()) {
            buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
        }
    }

    void WriteString(std::string_view str) {
        if (str.size() > (std::numeric_limits<std::uint32_t>::max)()) {
            throw EkitException("ekit: BinaryWriter::WriteString string exceeds uint32 length limit.");
        }
        WriteUInt32(static_cast<std::uint32_t>(str.size()));
        WriteBytes(str.data(), str.size());
    }

    // Serializes a trivially copyable value.
    // Note: Scalar arithmetic types are encoded in explicit little-endian byte
    // order. Aggregate POD structs are written byte-for-byte in host layout
    // (including any compiler padding); for cross-architecture or schema-evolving
    // structs, specialize ComponentSerializer<T> and write fields explicitly.
    template<typename T>
    void WritePod(const T& value) {
        using Base = std::remove_cvref_t<T>;
        static_assert(std::is_trivially_copyable_v<Base>,
                      "ekit: BinaryWriter::WritePod<T> requires a trivially copyable type.");
        if constexpr (std::is_same_v<Base, bool>) {
            WriteBool(value);
        } else if constexpr (std::is_same_v<Base, std::uint8_t>) {
            WriteUInt8(value);
        } else if constexpr (std::is_same_v<Base, std::uint16_t>) {
            WriteUInt16(value);
        } else if constexpr (std::is_same_v<Base, std::uint32_t>) {
            WriteUInt32(value);
        } else if constexpr (std::is_same_v<Base, std::uint64_t>) {
            WriteUInt64(value);
        } else if constexpr (std::is_same_v<Base, std::int32_t>) {
            WriteInt32(value);
        } else if constexpr (std::is_same_v<Base, std::int64_t>) {
            WriteInt64(value);
        } else if constexpr (std::is_same_v<Base, float>) {
            WriteFloat(value);
        } else if constexpr (std::is_same_v<Base, double>) {
            WriteDouble(value);
        } else {
            auto bytes = std::bit_cast<std::array<std::byte, sizeof(Base)>>(value);
            if constexpr (std::is_arithmetic_v<Base> && std::endian::native == std::endian::big) {
                std::reverse(bytes.begin(), bytes.end());
            }
            WriteBytes(bytes);
        }
    }

private:
    std::vector<std::byte> buffer_;
};

class BinaryReader {
public:
    BinaryReader(const std::byte* data, std::size_t size)
        : data_(data), size_(size), offset_(0) {
        if (size_ > 0 && data_ == nullptr) {
            throw EkitException("ekit: BinaryReader received a null data pointer with non-zero size.");
        }
    }

    explicit BinaryReader(std::span<const std::byte> data)
        : BinaryReader(data.data(), data.size()) {}

    explicit BinaryReader(const std::vector<std::byte>& data)
        : BinaryReader(data.data(), data.size()) {}

    std::size_t Remaining() const noexcept { return size_ - offset_; }
    std::size_t Position() const noexcept { return offset_; }
    bool AtEnd() const noexcept { return offset_ == size_; }

    std::uint8_t ReadUInt8() {
        RequireAvailable(1);
        const auto value = std::to_integer<std::uint8_t>(data_[offset_]);
        offset_ += 1;
        return value;
    }

    bool ReadBool() {
        const std::uint8_t raw = ReadUInt8();
        if (raw > 1u) {
            throw EkitException("ekit: BinaryReader encountered invalid boolean byte value.");
        }
        return raw != 0u;
    }

    std::uint16_t ReadUInt16() {
        RequireAvailable(2);
        const std::uint16_t v =
            static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(data_[offset_])) |
            static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(data_[offset_ + 1]) << 8);
        offset_ += 2;
        return v;
    }

    std::uint32_t ReadUInt32() {
        RequireAvailable(4);
        const std::uint32_t v =
            static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(data_[offset_])) |
            (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(data_[offset_ + 1])) << 8) |
            (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(data_[offset_ + 2])) << 16) |
            (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(data_[offset_ + 3])) << 24);
        offset_ += 4;
        return v;
    }

    std::uint64_t ReadUInt64() {
        RequireAvailable(8);
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            v |= static_cast<std::uint64_t>(std::to_integer<std::uint64_t>(data_[offset_ + i])) << (i * 8);
        }
        offset_ += 8;
        return v;
    }

    std::int32_t ReadInt32() {
        return std::bit_cast<std::int32_t>(ReadUInt32());
    }

    std::int64_t ReadInt64() {
        return std::bit_cast<std::int64_t>(ReadUInt64());
    }

    float ReadFloat() {
        return std::bit_cast<float>(ReadUInt32());
    }

    double ReadDouble() {
        return std::bit_cast<double>(ReadUInt64());
    }

    void ReadBytes(void* out, std::size_t size) {
        if (size == 0) {
            return;
        }
        RequireAvailable(size);
        if (!out) {
            throw std::invalid_argument("ekit: BinaryReader::ReadBytes received a null output pointer.");
        }
        std::memcpy(out, data_ + offset_, size);
        offset_ += size;
    }

    std::span<const std::byte> ReadSpan(std::size_t size) {
        RequireAvailable(size);
        const std::span<const std::byte> slice(size == 0 ? nullptr : data_ + offset_, size);
        offset_ += size;
        return slice;
    }

    std::string ReadString() {
        const std::uint32_t len = ReadUInt32();
        RequireAvailable(len);
        std::string result(len, '\0');
        if (len > 0) {
            std::memcpy(result.data(), data_ + offset_, len);
            offset_ += len;
        }
        return result;
    }

    // Deserializes a trivially copyable value written by BinaryWriter::WritePod.
    // See BinaryWriter::WritePod regarding scalar endianness vs raw struct layout.
    template<typename T>
    T ReadPod() {
        using Base = std::remove_cvref_t<T>;
        static_assert(std::is_trivially_copyable_v<Base>,
                      "ekit: BinaryReader::ReadPod<T> requires a trivially copyable type.");
        if constexpr (std::is_same_v<Base, bool>) {
            return ReadBool();
        } else if constexpr (std::is_same_v<Base, std::uint8_t>) {
            return ReadUInt8();
        } else if constexpr (std::is_same_v<Base, std::uint16_t>) {
            return ReadUInt16();
        } else if constexpr (std::is_same_v<Base, std::uint32_t>) {
            return ReadUInt32();
        } else if constexpr (std::is_same_v<Base, std::uint64_t>) {
            return ReadUInt64();
        } else if constexpr (std::is_same_v<Base, std::int32_t>) {
            return ReadInt32();
        } else if constexpr (std::is_same_v<Base, std::int64_t>) {
            return ReadInt64();
        } else if constexpr (std::is_same_v<Base, float>) {
            return ReadFloat();
        } else if constexpr (std::is_same_v<Base, double>) {
            return ReadDouble();
        } else {
            std::array<std::byte, sizeof(Base)> bytes{};
            ReadBytes(bytes.data(), bytes.size());
            if constexpr (std::is_arithmetic_v<Base> && std::endian::native == std::endian::big) {
                std::reverse(bytes.begin(), bytes.end());
            }
            return std::bit_cast<Base>(bytes);
        }
    }

private:
    void RequireAvailable(std::size_t n) const {
        if (n > size_ - offset_ || (n > 0 && data_ == nullptr)) {
            throw EkitException(
                "ekit: BinaryReader unexpected end of stream (truncated or corrupt input).");
        }
    }

    const std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t offset_ = 0;
};

// ---------------------------------------------------------------------------
// SnapshotEntityMap - Persisted Entity Raw Handle <-> Live Entity Handle
// ---------------------------------------------------------------------------

class SnapshotEntityMap {
public:
    // Strong-exception-safe bidirectional binding between saved_raw and live_entity.
    void Bind(std::uint64_t saved_raw, Entity live_entity) {
        if (saved_raw == 0 || !live_entity.IsValid()) {
            return;
        }
        const std::uint64_t live_raw = live_entity.RawValue();

        auto prev_live_it = saved_to_live_.find(saved_raw);
        const bool had_prev_live = (prev_live_it != saved_to_live_.end());
        const Entity prev_live = had_prev_live ? prev_live_it->second : Entity::Null;

        auto prev_saved_it = live_to_saved_.find(live_raw);
        const bool had_prev_saved = (prev_saved_it != live_to_saved_.end());
        const std::uint64_t prev_saved = had_prev_saved ? prev_saved_it->second : 0;

        if (had_prev_live && prev_live == live_entity) {
            return;
        }

        // Pre-insert new entries before erasing stale links so exceptions
        // during allocation roll back cleanly without breaking bijection.
        saved_to_live_[saved_raw] = live_entity;
        try {
            live_to_saved_[live_raw] = saved_raw;
        } catch (...) {
            if (had_prev_live) {
                saved_to_live_[saved_raw] = prev_live;
            } else {
                saved_to_live_.erase(saved_raw);
            }
            throw;
        }

        if (had_prev_live && prev_live.RawValue() != live_raw) {
            live_to_saved_.erase(prev_live.RawValue());
        }
        if (had_prev_saved && prev_saved != saved_raw) {
            saved_to_live_.erase(prev_saved);
        }
    }

    void UnbindSaved(std::uint64_t saved_raw) {
        if (auto it = saved_to_live_.find(saved_raw); it != saved_to_live_.end()) {
            live_to_saved_.erase(it->second.RawValue());
            saved_to_live_.erase(it);
        }
    }

    void UnbindLive(Entity live_entity) {
        if (auto it = live_to_saved_.find(live_entity.RawValue()); it != live_to_saved_.end()) {
            saved_to_live_.erase(it->second);
            live_to_saved_.erase(it);
        }
    }

    Entity Remap(std::uint64_t saved_raw) const noexcept {
        if (saved_raw == 0) {
            return Entity::Null;
        }
        auto it = saved_to_live_.find(saved_raw);
        return (it != saved_to_live_.end()) ? it->second : Entity::Null;
    }

    Entity Remap(Entity saved_entity) const noexcept {
        return Remap(saved_entity.RawValue());
    }

    std::uint64_t ToSaved(Entity live_entity) const noexcept {
        if (!live_entity.IsValid()) {
            return 0;
        }
        auto it = live_to_saved_.find(live_entity.RawValue());
        return (it != live_to_saved_.end()) ? it->second : 0;
    }

    bool ContainsSaved(std::uint64_t saved_raw) const noexcept {
        return saved_to_live_.find(saved_raw) != saved_to_live_.end();
    }

    bool ContainsLive(Entity live_entity) const noexcept {
        return live_to_saved_.find(live_entity.RawValue()) != live_to_saved_.end();
    }

    std::size_t Size() const noexcept { return saved_to_live_.size(); }

    void Clear() noexcept {
        saved_to_live_.clear();
        live_to_saved_.clear();
    }

    const std::unordered_map<std::uint64_t, Entity>& Entries() const noexcept {
        return saved_to_live_;
    }

private:
    std::unordered_map<std::uint64_t, Entity> saved_to_live_;
    std::unordered_map<std::uint64_t, std::uint64_t> live_to_saved_;
};

// ---------------------------------------------------------------------------
// Pluggable ComponentSerializer<T> Trait
// ---------------------------------------------------------------------------

// Specialize ComponentSerializer<T> in `namespace ekit` for:
//   - Any non-trivially-copyable component (required; raw memcpy is forbidden)
//   - Any component needing schema version migration (v1 -> v2)
//   - Any component holding cross-entity Entity handles (provide optional Remap)
//
// Custom specialization contract:
//   template<>
//   struct ComponentSerializer<MyComponent> {
//       static void Serialize(BinaryWriter& writer, const MyComponent& value);
//       static void Deserialize(BinaryReader& reader, MyComponent& value, SchemaVersion version);
//       static void Remap(MyComponent& value, const SnapshotEntityMap& map); // optional
//   };
template<typename T, typename Enable = void>
struct ComponentSerializer {
    static void Serialize(BinaryWriter& writer, const T& value) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            writer.WritePod(value);
        } else {
            static_assert(detail::AlwaysFalse<T>::value,
                          "ekit: non-trivially-copyable component requires an explicit "
                          "ekit::ComponentSerializer<T> specialization with "
                          "Serialize(BinaryWriter&, const T&) and "
                          "Deserialize(BinaryReader&, T&, SchemaVersion).");
        }
    }

    static void Deserialize(BinaryReader& reader, T& value, SchemaVersion /*version*/) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            value = reader.ReadPod<T>();
        } else {
            static_assert(detail::AlwaysFalse<T>::value,
                          "ekit: non-trivially-copyable component requires an explicit "
                          "ekit::ComponentSerializer<T> specialization with "
                          "Serialize(BinaryWriter&, const T&) and "
                          "Deserialize(BinaryReader&, T&, SchemaVersion).");
        }
    }
};

namespace detail {

template<typename T, typename = void>
struct HasSerializerRemap : std::false_type {};

template<typename T>
struct HasSerializerRemap<
    T,
    std::void_t<decltype(ComponentSerializer<T>::Remap(
        std::declval<T&>(), std::declval<const SnapshotEntityMap&>()))>>
    : std::true_type {};

inline constexpr std::uint8_t kBlockFlagTag = 1u << 0;
inline constexpr std::uint8_t kBlockFlagEnableable = 1u << 1;
inline constexpr std::uint8_t kBlockFlagFullSync = 1u << 2;

} // namespace detail

// ---------------------------------------------------------------------------
// Snapshot Structures
// ---------------------------------------------------------------------------

inline constexpr std::array<char, 8> kSnapshotMagic = {'E', 'K', 'I', 'T', 'S', 'N', 'A', 'P'};
inline constexpr std::array<char, 8> kDeltaSnapshotMagic = {'E', 'K', 'I', 'T', 'D', 'L', 'T', 'A'};
inline constexpr std::uint32_t kSnapshotFormatVersion = 1;

struct SnapshotHeader {
    std::array<char, 8> magic = kSnapshotMagic;
    std::uint32_t format_version = kSnapshotFormatVersion;
    std::uint64_t entity_count = 0;
    std::uint32_t component_block_count = 0;
    ChangeVersion world_change_version = 0;
    std::uint64_t checksum = 0;
};

struct WorldSnapshot {
    SnapshotHeader header{};
    std::vector<std::byte> payload;

    bool Validate() const noexcept {
        if (header.magic != kSnapshotMagic) {
            return false;
        }
        if (header.format_version != kSnapshotFormatVersion) {
            return false;
        }
        return ComputeFnv1a64(payload) == header.checksum;
    }

    // Encodes header (48 bytes) + payload into a single self-contained little-endian byte buffer.
    std::vector<std::byte> ToBytes() const {
        BinaryWriter writer;
        writer.Reserve(48u + payload.size());
        writer.WriteBytes(header.magic.data(), header.magic.size());
        writer.WriteUInt32(header.format_version);
        writer.WriteUInt64(header.entity_count);
        writer.WriteUInt32(header.component_block_count);
        writer.WriteUInt64(header.world_change_version);
        writer.WriteUInt64(header.checksum);
        writer.WriteUInt64(static_cast<std::uint64_t>(payload.size()));
        writer.WriteBytes(payload);
        return writer.Data();
    }

    // Decodes a byte buffer produced by ToBytes() and validates its integrity.
    static WorldSnapshot FromBytes(std::span<const std::byte> bytes) {
        BinaryReader reader(bytes);
        WorldSnapshot snap;
        reader.ReadBytes(snap.header.magic.data(), snap.header.magic.size());
        snap.header.format_version = reader.ReadUInt32();
        snap.header.entity_count = reader.ReadUInt64();
        snap.header.component_block_count = reader.ReadUInt32();
        snap.header.world_change_version = reader.ReadUInt64();
        snap.header.checksum = reader.ReadUInt64();
        const std::uint64_t payload_size = reader.ReadUInt64();
        if (payload_size > reader.Remaining()) {
            throw EkitException("ekit: WorldSnapshot::FromBytes payload length exceeds buffer size.");
        }
        auto slice = reader.ReadSpan(static_cast<std::size_t>(payload_size));
        if (!reader.AtEnd()) {
            throw EkitException("ekit: WorldSnapshot::FromBytes encountered trailing bytes.");
        }
        snap.payload.assign(slice.begin(), slice.end());
        if (!snap.Validate()) {
            throw EkitException("ekit: WorldSnapshot::FromBytes failed integrity validation.");
        }
        return snap;
    }
};

struct DeltaSnapshot {
    std::array<char, 8> magic = kDeltaSnapshotMagic;
    std::uint32_t format_version = kSnapshotFormatVersion;
    ChangeVersion base_version = 0;
    ChangeVersion target_version = 0;
    std::uint64_t checksum = 0;
    std::vector<std::byte> payload;

    bool Validate() const noexcept {
        if (magic != kDeltaSnapshotMagic) {
            return false;
        }
        if (format_version != kSnapshotFormatVersion) {
            return false;
        }
        return ComputeFnv1a64(payload) == checksum;
    }

    // Encodes header (44 bytes) + payload into a single self-contained little-endian byte buffer.
    std::vector<std::byte> ToBytes() const {
        BinaryWriter writer;
        writer.Reserve(44u + payload.size());
        writer.WriteBytes(magic.data(), magic.size());
        writer.WriteUInt32(format_version);
        writer.WriteUInt64(base_version);
        writer.WriteUInt64(target_version);
        writer.WriteUInt64(checksum);
        writer.WriteUInt64(static_cast<std::uint64_t>(payload.size()));
        writer.WriteBytes(payload);
        return writer.Data();
    }

    // Decodes a byte buffer produced by ToBytes() and validates its integrity.
    static DeltaSnapshot FromBytes(std::span<const std::byte> bytes) {
        BinaryReader reader(bytes);
        DeltaSnapshot delta;
        reader.ReadBytes(delta.magic.data(), delta.magic.size());
        delta.format_version = reader.ReadUInt32();
        delta.base_version = reader.ReadUInt64();
        delta.target_version = reader.ReadUInt64();
        delta.checksum = reader.ReadUInt64();
        const std::uint64_t payload_size = reader.ReadUInt64();
        if (payload_size > reader.Remaining()) {
            throw EkitException("ekit: DeltaSnapshot::FromBytes payload length exceeds buffer size.");
        }
        auto slice = reader.ReadSpan(static_cast<std::size_t>(payload_size));
        if (!reader.AtEnd()) {
            throw EkitException("ekit: DeltaSnapshot::FromBytes encountered trailing bytes.");
        }
        delta.payload.assign(slice.begin(), slice.end());
        if (!delta.Validate()) {
            throw EkitException("ekit: DeltaSnapshot::FromBytes failed integrity validation.");
        }
        return delta;
    }
};

// ---------------------------------------------------------------------------
// SnapshotManager
// ---------------------------------------------------------------------------

class SnapshotManager {
public:
    SnapshotManager() = default;

    // Explicitly registers component or tag type T for serialization under an
    // explicit StableTypeId and SchemaVersion.
    // Throws std::logic_error if stable_id is zero or collides with another type.
    template<typename T>
    void RegisterSerializable(StableTypeId stable_id, SchemaVersion version = 1) {
        static_assert(IsComponent<std::remove_cvref_t<T>>::value || IsTag<std::remove_cvref_t<T>>::value,
                      "ekit: SnapshotManager::RegisterSerializable<T>() requires a component or tag "
                      "declared with EKIT_COMPONENT(T) or EKIT_TAG(T).");
        static_assert(std::is_same_v<T, std::remove_cvref_t<T>>,
                      "ekit: pass an unqualified component or tag type to RegisterSerializable<T>().");
        static_assert(IsTag<T>::value || std::is_default_constructible_v<T>,
                      "ekit: serializable non-tag components must be default-constructible for deserialization.");

        if (stable_id == kInvalidStableTypeId) {
            throw std::logic_error("ekit: StableTypeId cannot be zero (kInvalidStableTypeId).");
        }
        if (version == 0) {
            throw std::invalid_argument("ekit: SchemaVersion must be >= 1.");
        }

        const std::type_index tid(typeid(T));
        if (auto sit = stable_to_index_.find(stable_id); sit != stable_to_index_.end()) {
            if (entries_[sit->second].type_index != tid) {
                throw std::logic_error(
                    "ekit: SnapshotManager StableTypeId collision between '" +
                    std::string(ComponentNameOf<T>()) + "' and '" + entries_[sit->second].name +
                    "' (id=" + std::to_string(stable_id) + ").");
            }
            entries_[sit->second].schema_version = version;
            return;
        }

        if (auto tit = type_to_index_.find(tid); tit != type_to_index_.end()) {
            const std::size_t idx = tit->second;
            const StableTypeId old_id = entries_[idx].stable_id;
            stable_to_index_.emplace(stable_id, idx);
            stable_to_index_.erase(old_id);
            entries_[idx].stable_id = stable_id;
            entries_[idx].schema_version = version;
            return;
        }

        Entry entry;
        entry.stable_id = stable_id;
        entry.schema_version = version;
        entry.name = ComponentNameOf<T>();
        entry.is_tag = IsTag<T>::value;
        entry.is_enableable = IsEnableable<T>::value;
        entry.has_remap = detail::HasSerializerRemap<T>::value;
        entry.type_index = tid;

        entry.is_registered_in_world = [](const World& w) -> bool {
            return w.IsComponentRegistered<T>();
        };

        entry.validate_block = [](std::span<const std::byte> block_bytes,
                                  std::uint32_t entry_count,
                                  SchemaVersion schema_ver,
                                  std::uint8_t flags,
                                  const std::unordered_set<std::uint64_t>& valid_entities) {
            const bool block_has_enableable = (flags & detail::kBlockFlagEnableable) != 0;
            const std::size_t min_entry_bytes = 8u + (block_has_enableable ? 1u : 0u);
            if (static_cast<std::size_t>(entry_count) > block_bytes.size() / min_entry_bytes) {
                throw EkitException(
                    "ekit: component block entry_count exceeds remaining block bytes.");
            }
            BinaryReader reader(block_bytes);
            std::unordered_set<std::uint64_t> seen_in_block;
            seen_in_block.reserve(entry_count);

            for (std::uint32_t i = 0; i < entry_count; ++i) {
                const std::uint64_t saved_raw = reader.ReadUInt64();
                if (saved_raw == 0 || valid_entities.find(saved_raw) == valid_entities.end()) {
                    throw EkitException(
                        "ekit: component block references unknown entity ID.");
                }
                if (!seen_in_block.insert(saved_raw).second) {
                    throw EkitException(
                        "ekit: component block contains duplicate entity entry.");
                }
                if (block_has_enableable) {
                    (void)reader.ReadBool();
                }
                if constexpr (!IsTag<T>::value) {
                    // Dry-run deserialize into a local value so malformed inner payloads
                    // or throwing custom serializers fail in Phase 1 before mutating World.
                    T probe{};
                    ComponentSerializer<T>::Deserialize(reader, probe, schema_ver);
                } else {
                    (void)schema_ver;
                }
            }
            if (!reader.AtEnd()) {
                throw EkitException(
                    "ekit: component block has unexpected trailing bytes.");
            }
        };

        entry.capture_full = [](const World& w,
                                const std::vector<Entity>& alive_entities,
                                BinaryWriter& out_writer,
                                std::uint32_t& out_count) {
            out_count = 0;
            for (Entity e : alive_entities) {
                if constexpr (IsTag<T>::value) {
                    if (!w.HasTag<T>(e)) {
                        continue;
                    }
                    out_writer.WriteUInt64(e.RawValue());
                    if constexpr (IsEnableable<T>::value) {
                        out_writer.WriteBool(w.IsEnabled<T>(e));
                    }
                    ++out_count;
                } else {
                    const T* ptr = w.TryGet<T>(e);
                    if (!ptr) {
                        continue;
                    }
                    out_writer.WriteUInt64(e.RawValue());
                    if constexpr (IsEnableable<T>::value) {
                        out_writer.WriteBool(w.IsEnabled<T>(e));
                    }
                    ComponentSerializer<T>::Serialize(out_writer, *ptr);
                    ++out_count;
                }
            }
        };

        entry.restore_full = [](World& w,
                                std::span<const std::byte> block_bytes,
                                std::uint32_t entry_count,
                                SchemaVersion schema_ver,
                                std::uint8_t flags,
                                const SnapshotEntityMap& entity_map,
                                std::vector<Entity>& out_restored_entities) {
            const bool block_has_enableable = (flags & detail::kBlockFlagEnableable) != 0;
            const std::size_t min_entry_bytes = 8u + (block_has_enableable ? 1u : 0u);
            if (static_cast<std::size_t>(entry_count) > block_bytes.size() / min_entry_bytes) {
                throw EkitException(
                    "ekit: RestoreSnapshot component entry_count exceeds block byte size.");
            }
            BinaryReader reader(block_bytes);
            out_restored_entities.clear();
            out_restored_entities.reserve(entry_count);

            for (std::uint32_t i = 0; i < entry_count; ++i) {
                const std::uint64_t saved_raw = reader.ReadUInt64();
                const Entity live = entity_map.Remap(saved_raw);
                if (!live.IsValid()) {
                    throw EkitException(
                        "ekit: RestoreSnapshot component entry references unknown entity.");
                }
                bool enabled = true;
                if (block_has_enableable) {
                    enabled = reader.ReadBool();
                }

                if constexpr (IsTag<T>::value) {
                    (void)schema_ver;
                    w.AddTag<T>(live);
                } else {
                    T& comp = w.Add<T>(live);
                    ComponentSerializer<T>::Deserialize(reader, comp, schema_ver);
                }

                if constexpr (IsEnableable<T>::value) {
                    w.SetEnabled<T>(live, enabled);
                }
                out_restored_entities.push_back(live);
            }
            if (!reader.AtEnd()) {
                throw EkitException(
                    "ekit: RestoreSnapshot component block has unexpected trailing bytes.");
            }
        };

        entry.remap_entities = [](World& w,
                                  const std::vector<Entity>& entities,
                                  const SnapshotEntityMap& entity_map) {
            if constexpr (!IsTag<T>::value && detail::HasSerializerRemap<T>::value) {
                for (Entity live : entities) {
                    if (T* ptr = w.TryGet<T>(live)) {
                        ComponentSerializer<T>::Remap(*ptr, entity_map);
                    }
                }
            } else {
                (void)w;
                (void)entities;
                (void)entity_map;
            }
        };

        entry.capture_delta = [](const World& w,
                                 const std::vector<Entity>& alive_entities,
                                 ChangeVersion since_version,
                                 std::uint8_t& out_flags,
                                 std::vector<std::uint64_t>& out_removed,
                                 BinaryWriter& out_upserts,
                                 std::uint32_t& out_upsert_count) {
            out_flags = 0;
            if constexpr (IsTag<T>::value) {
                out_flags |= detail::kBlockFlagTag;
            }
            if constexpr (IsEnableable<T>::value) {
                out_flags |= detail::kBlockFlagEnableable;
            }
            out_removed.clear();
            out_upsert_count = 0;

            const bool tracked = w.IsChangeTrackingEnabled<T>();
            if (!tracked) {
                out_flags |= detail::kBlockFlagFullSync;
            }

            if (tracked) {
                std::unordered_set<std::uint64_t> seen_removed;
                for (Entity e : w.Removed<T>(since_version)) {
                    // Skip dead entities (handled by alive entity manifest) and
                    // entities that re-added T before CaptureDelta (handled by upserts).
                    if (!w.IsAlive(e)) {
                        continue;
                    }
                    bool currently_has = false;
                    if constexpr (IsTag<T>::value) {
                        currently_has = w.HasTag<T>(e);
                    } else {
                        currently_has = w.Has<T>(e);
                    }
                    if (currently_has) {
                        continue;
                    }
                    if (seen_removed.insert(e.RawValue()).second) {
                        out_removed.push_back(e.RawValue());
                    }
                }
            }

            for (Entity e : alive_entities) {
                if constexpr (IsTag<T>::value) {
                    if (!w.HasTag<T>(e)) {
                        continue;
                    }
                    if (tracked && !w.DidChange<T>(e, since_version)) {
                        continue;
                    }
                    out_upserts.WriteUInt64(e.RawValue());
                    if constexpr (IsEnableable<T>::value) {
                        out_upserts.WriteBool(w.IsEnabled<T>(e));
                    }
                    ++out_upsert_count;
                } else {
                    const T* ptr = w.TryGet<T>(e);
                    if (!ptr) {
                        continue;
                    }
                    if (tracked && !w.DidChange<T>(e, since_version)) {
                        continue;
                    }
                    out_upserts.WriteUInt64(e.RawValue());
                    if constexpr (IsEnableable<T>::value) {
                        out_upserts.WriteBool(w.IsEnabled<T>(e));
                    }
                    ComponentSerializer<T>::Serialize(out_upserts, *ptr);
                    ++out_upsert_count;
                }
            }
        };

        entry.apply_delta = [](World& w,
                               const std::vector<std::uint64_t>& removed_saved,
                               std::span<const std::byte> upsert_bytes,
                               std::uint32_t upsert_count,
                               SchemaVersion schema_ver,
                               std::uint8_t flags,
                               const SnapshotEntityMap& entity_map,
                               std::vector<Entity>& out_upserted_entities) {
            const bool block_has_enableable = (flags & detail::kBlockFlagEnableable) != 0;
            const bool is_full_sync = (flags & detail::kBlockFlagFullSync) != 0;
            const std::size_t min_entry_bytes = 8u + (block_has_enableable ? 1u : 0u);
            if (static_cast<std::size_t>(upsert_count) > upsert_bytes.size() / min_entry_bytes) {
                throw EkitException(
                    "ekit: ApplyDelta component upsert_count exceeds block byte size.");
            }

            for (std::uint64_t saved_raw : removed_saved) {
                const Entity live = entity_map.Remap(saved_raw);
                if (live.IsValid() && w.IsAlive(live)) {
                    if constexpr (IsTag<T>::value) {
                        w.RemoveTag<T>(live);
                    } else {
                        w.Remove<T>(live);
                    }
                }
            }

            BinaryReader reader(upsert_bytes);
            out_upserted_entities.clear();
            out_upserted_entities.reserve(upsert_count);
            std::unordered_set<std::uint64_t> full_sync_present;
            if (is_full_sync) {
                full_sync_present.reserve(upsert_count);
            }

            for (std::uint32_t i = 0; i < upsert_count; ++i) {
                const std::uint64_t saved_raw = reader.ReadUInt64();
                const Entity live = entity_map.Remap(saved_raw);
                if (!live.IsValid() || !w.IsAlive(live)) {
                    throw EkitException(
                        "ekit: ApplyDelta upsert references unknown or dead entity.");
                }
                if (is_full_sync) {
                    full_sync_present.insert(live.RawValue());
                }

                bool enabled = true;
                if (block_has_enableable) {
                    enabled = reader.ReadBool();
                }

                if constexpr (IsTag<T>::value) {
                    (void)schema_ver;
                    w.AddTag<T>(live);
                } else {
                    if (w.Has<T>(live)) {
                        // Use Patch in-place to preserve pointer stability for
                        // EKIT_STABLE_SPARSE_COMPONENT and fire OnUpdate<T> cleanly.
                        if constexpr (!StableSparse<T>::value &&
                                      std::is_move_assignable_v<T> &&
                                      std::is_move_constructible_v<T>) {
                            w.Patch<T>(live, [&](T& ref) {
                                T temp{};
                                ComponentSerializer<T>::Deserialize(reader, temp, schema_ver);
                                ref = std::move(temp);
                            });
                        } else {
                            w.Patch<T>(live, [&](T& ref) {
                                ComponentSerializer<T>::Deserialize(reader, ref, schema_ver);
                            });
                        }
                    } else {
                        T& ref = w.Add<T>(live);
                        ComponentSerializer<T>::Deserialize(reader, ref, schema_ver);
                    }
                }

                if constexpr (IsEnableable<T>::value) {
                    w.SetEnabled<T>(live, enabled);
                }
                out_upserted_entities.push_back(live);
            }
            if (!reader.AtEnd()) {
                throw EkitException(
                    "ekit: ApplyDelta component block has unexpected trailing bytes.");
            }

            // For non-change-tracked components, remove T from mapped entities
            // no longer holding T so exact state parity is preserved.
            if (is_full_sync) {
                for (const auto& [saved_raw, live] : entity_map.Entries()) {
                    (void)saved_raw;
                    if (!w.IsAlive(live)) {
                        continue;
                    }
                    if (full_sync_present.find(live.RawValue()) != full_sync_present.end()) {
                        continue;
                    }
                    if constexpr (IsTag<T>::value) {
                        if (w.HasTag<T>(live)) {
                            w.RemoveTag<T>(live);
                        }
                    } else {
                        if (w.Has<T>(live)) {
                            w.Remove<T>(live);
                        }
                    }
                }
            }
        };

        const std::size_t idx = entries_.size();
        entries_.push_back(std::move(entry));
        try {
            stable_to_index_.emplace(stable_id, idx);
            type_to_index_.emplace(tid, idx);
        } catch (...) {
            stable_to_index_.erase(stable_id);
            type_to_index_.erase(tid);
            entries_.pop_back();
            throw;
        }
    }

    // Registers T deriving StableTypeId from an explicit type name via FNV-1a.
    template<typename T>
    void RegisterSerializable(std::string_view explicit_name, SchemaVersion version = 1) {
        if (explicit_name.empty()) {
            throw std::invalid_argument(
                "ekit: RegisterSerializable explicit_name cannot be empty.");
        }
        RegisterSerializable<T>(HashStableTypeName(explicit_name), version);
    }

    // Registers T using the StableTypeId and SchemaVersion stored in ReflectionRegistry.
    template<typename T>
    void RegisterSerializable(const ReflectionRegistry& registry) {
        const ReflectedTypeInfo* info = registry.FindByType<T>();
        if (!info) {
            throw std::logic_error(
                "ekit: type '" + std::string(ComponentNameOf<T>()) +
                "' is not reflected in ReflectionRegistry. Call registry.Reflect<T>() first.");
        }
        RegisterSerializable<T>(info->stable_id, info->schema_version);
    }

    bool IsRegistered(StableTypeId stable_id) const noexcept {
        return stable_to_index_.find(stable_id) != stable_to_index_.end();
    }

    template<typename T>
    bool IsRegistered() const noexcept {
        return type_to_index_.find(std::type_index(typeid(std::remove_cvref_t<T>))) !=
               type_to_index_.end();
    }

    std::size_t RegisteredCount() const noexcept { return entries_.size(); }

    // Captures a complete, checksum-validated WorldSnapshot of all alive entities
    // and all registered serializable components/tags present in `world`.
    WorldSnapshot CaptureSnapshot(const World& world) const {
        std::vector<Entity> alive_entities;
        alive_entities.reserve(world.GetAliveEntityCount());
        world.ForEachEntity([&](Entity e) { alive_entities.push_back(e); });

        BinaryWriter payload_writer;
        payload_writer.WriteUInt64(static_cast<std::uint64_t>(alive_entities.size()));
        for (Entity e : alive_entities) {
            payload_writer.WriteUInt64(e.RawValue());
            payload_writer.WriteString(world.GetName(e));
        }

        // Collect active registered blocks first so we know exact block count.
        std::vector<std::size_t> active_entries;
        active_entries.reserve(entries_.size());
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].is_registered_in_world(world)) {
                active_entries.push_back(i);
            }
        }

        payload_writer.WriteUInt32(static_cast<std::uint32_t>(active_entries.size()));

        BinaryWriter block_writer;
        for (std::size_t idx : active_entries) {
            const Entry& entry = entries_[idx];
            block_writer.Clear();
            std::uint32_t entry_count = 0;
            entry.capture_full(world, alive_entities, block_writer, entry_count);

            std::uint8_t flags = 0;
            if (entry.is_tag) flags |= detail::kBlockFlagTag;
            if (entry.is_enableable) flags |= detail::kBlockFlagEnableable;

            if (block_writer.Size() > (std::numeric_limits<std::uint32_t>::max)()) {
                throw EkitException("ekit: component snapshot block exceeds uint32 byte limit.");
            }

            payload_writer.WriteUInt64(entry.stable_id);
            payload_writer.WriteUInt32(entry.schema_version);
            payload_writer.WriteUInt8(flags);
            payload_writer.WriteUInt32(entry_count);
            payload_writer.WriteUInt32(static_cast<std::uint32_t>(block_writer.Size()));
            payload_writer.WriteBytes(block_writer.Data());
        }

        WorldSnapshot snapshot;
        snapshot.header.magic = kSnapshotMagic;
        snapshot.header.format_version = kSnapshotFormatVersion;
        snapshot.header.entity_count = static_cast<std::uint64_t>(alive_entities.size());
        snapshot.header.component_block_count = static_cast<std::uint32_t>(active_entries.size());
        snapshot.header.world_change_version = world.GetChangeVersion();
        snapshot.payload = payload_writer.Data();
        snapshot.header.checksum = ComputeFnv1a64(snapshot.payload);
        return snapshot;
    }

    // Validates and restores `snapshot` into `world`, clearing existing entities.
    // Throws EkitException (std::runtime_error) on magic/version/checksum/schema/
    // payload/deserializer errors WITHOUT mutating `world`.
    SnapshotEntityMap RestoreSnapshot(World& world, const WorldSnapshot& snapshot) const {
        if (!snapshot.Validate()) {
            throw EkitException(
                "ekit: WorldSnapshot validation failed (invalid magic, format version, or checksum).");
        }

        // Phase 1: Parse, bounds-check, and dry-run deserialize the ENTIRE payload
        // before mutating `world`.
        BinaryReader reader(snapshot.payload);

        const std::uint64_t entity_count = reader.ReadUInt64();
        if (entity_count != snapshot.header.entity_count) {
            throw EkitException(
                "ekit: WorldSnapshot entity count mismatch between header and payload.");
        }
        if (entity_count > reader.Remaining() / 12u) {
            throw EkitException("ekit: WorldSnapshot entity_count exceeds remaining payload.");
        }

        struct ParsedEntity {
            std::uint64_t saved_raw = 0;
            std::string name;
        };
        std::vector<ParsedEntity> parsed_entities;
        parsed_entities.reserve(static_cast<std::size_t>(entity_count));
        std::unordered_set<std::uint64_t> seen_entity_ids;
        seen_entity_ids.reserve(static_cast<std::size_t>(entity_count));
        std::unordered_set<std::string> seen_entity_names;

        for (std::uint64_t i = 0; i < entity_count; ++i) {
            const std::uint64_t saved_raw = reader.ReadUInt64();
            std::string name = reader.ReadString();
            if (saved_raw == 0 || !seen_entity_ids.insert(saved_raw).second) {
                throw EkitException(
                    "ekit: WorldSnapshot contains invalid or duplicate entity ID.");
            }
            if (!name.empty() && !seen_entity_names.insert(name).second) {
                throw EkitException(
                    "ekit: WorldSnapshot contains duplicate entity name '" + name + "'.");
            }
            parsed_entities.push_back(ParsedEntity{saved_raw, std::move(name)});
        }

        const std::uint32_t block_count = reader.ReadUInt32();
        if (block_count != snapshot.header.component_block_count) {
            throw EkitException(
                "ekit: WorldSnapshot component block count mismatch between header and payload.");
        }
        if (static_cast<std::size_t>(block_count) > reader.Remaining() / 21u) {
            throw EkitException(
                "ekit: WorldSnapshot component_block_count exceeds remaining payload.");
        }

        struct ParsedBlock {
            std::size_t entry_index = 0;
            SchemaVersion schema_version = 1;
            std::uint8_t flags = 0;
            std::uint32_t entry_count = 0;
            std::span<const std::byte> data;
        };
        std::vector<ParsedBlock> parsed_blocks;
        parsed_blocks.reserve(block_count);
        std::unordered_set<StableTypeId> seen_block_ids;
        seen_block_ids.reserve(block_count);

        for (std::uint32_t b = 0; b < block_count; ++b) {
            const StableTypeId stable_id = reader.ReadUInt64();
            const SchemaVersion schema_ver = reader.ReadUInt32();
            const std::uint8_t flags = reader.ReadUInt8();
            const std::uint32_t entry_count = reader.ReadUInt32();
            const std::uint32_t byte_size = reader.ReadUInt32();
            const std::span<const std::byte> block_data = reader.ReadSpan(byte_size);

            if (schema_ver == 0) {
                throw EkitException("ekit: WorldSnapshot contains invalid schema_version 0.");
            }
            if (!seen_block_ids.insert(stable_id).second) {
                throw EkitException(
                    "ekit: WorldSnapshot contains duplicate component block for StableTypeId=" +
                    std::to_string(stable_id) + ".");
            }

            auto sit = stable_to_index_.find(stable_id);
            if (sit == stable_to_index_.end()) {
                throw EkitException(
                    "ekit: WorldSnapshot contains unregistered StableTypeId=" +
                    std::to_string(stable_id) + ".");
            }
            const Entry& entry = entries_[sit->second];
            if (!entry.is_registered_in_world(world)) {
                throw EkitException(
                    "ekit: target World does not have component '" + entry.name +
                    "' registered for snapshot restore.");
            }
            const bool block_is_tag = (flags & detail::kBlockFlagTag) != 0;
            if (block_is_tag != entry.is_tag) {
                throw EkitException(
                    "ekit: WorldSnapshot tag flag mismatch for component '" + entry.name + "'.");
            }

            // Full inner block & dry-run deserialization validation before mutating World.
            entry.validate_block(block_data, entry_count, schema_ver, flags, seen_entity_ids);

            parsed_blocks.push_back(
                ParsedBlock{sit->second, schema_ver, flags, entry_count, block_data});
        }

        if (!reader.AtEnd()) {
            throw EkitException(
                "ekit: WorldSnapshot payload has unexpected trailing bytes.");
        }

        // Phase 2: All structural & deserialization checks passed; populate target World.
        world.ClearAll();

        SnapshotEntityMap entity_map;
        for (const auto& pe : parsed_entities) {
            const Entity live = pe.name.empty() ? world.Create() : world.Create(pe.name);
            entity_map.Bind(pe.saved_raw, live);
        }

        std::vector<std::pair<std::size_t, std::vector<Entity>>> remap_targets;
        remap_targets.reserve(parsed_blocks.size());

        for (const auto& pb : parsed_blocks) {
            const Entry& entry = entries_[pb.entry_index];
            std::vector<Entity> restored_entities;
            entry.restore_full(world, pb.data, pb.entry_count, pb.schema_version, pb.flags,
                               entity_map, restored_entities);
            if (entry.has_remap && !restored_entities.empty()) {
                remap_targets.emplace_back(pb.entry_index, std::move(restored_entities));
            }
        }

        // Phase 3: Run cross-entity handle remap pass after all entities & components exist.
        for (const auto& [entry_idx, restored_entities] : remap_targets) {
            entries_[entry_idx].remap_entities(world, restored_entities, entity_map);
        }

        return entity_map;
    }

    // Captures an incremental DeltaSnapshot of all changes since `since_version`,
    // leveraging World::DidChange<T> and World::Removed<T> for change-tracked
    // components plus the current alive entity manifest for creations/destructions.
    DeltaSnapshot CaptureDelta(const World& world, ChangeVersion since_version) const {
        std::vector<Entity> alive_entities;
        alive_entities.reserve(world.GetAliveEntityCount());
        world.ForEachEntity([&](Entity e) { alive_entities.push_back(e); });

        BinaryWriter payload_writer;
        // 1. Alive entity manifest (enables exact creation, destruction, and recycle sync).
        payload_writer.WriteUInt64(static_cast<std::uint64_t>(alive_entities.size()));
        for (Entity e : alive_entities) {
            payload_writer.WriteUInt64(e.RawValue());
            payload_writer.WriteString(world.GetName(e));
        }

        // 2. Component delta blocks.
        std::vector<std::size_t> active_entries;
        active_entries.reserve(entries_.size());
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].is_registered_in_world(world)) {
                active_entries.push_back(i);
            }
        }

        payload_writer.WriteUInt32(static_cast<std::uint32_t>(active_entries.size()));

        std::vector<std::uint64_t> removed_ids;
        BinaryWriter upsert_writer;

        for (std::size_t idx : active_entries) {
            const Entry& entry = entries_[idx];
            removed_ids.clear();
            upsert_writer.Clear();
            std::uint8_t flags = 0;
            std::uint32_t upsert_count = 0;

            entry.capture_delta(world, alive_entities, since_version,
                                flags, removed_ids, upsert_writer, upsert_count);

            if (removed_ids.size() > (std::numeric_limits<std::uint32_t>::max)()) {
                throw EkitException("ekit: delta removed_ids count exceeds uint32 limit.");
            }
            if (upsert_writer.Size() > (std::numeric_limits<std::uint32_t>::max)()) {
                throw EkitException("ekit: delta upsert block exceeds uint32 byte limit.");
            }

            payload_writer.WriteUInt64(entry.stable_id);
            payload_writer.WriteUInt32(entry.schema_version);
            payload_writer.WriteUInt8(flags);
            payload_writer.WriteUInt32(static_cast<std::uint32_t>(removed_ids.size()));
            for (std::uint64_t rid : removed_ids) {
                payload_writer.WriteUInt64(rid);
            }
            payload_writer.WriteUInt32(upsert_count);
            payload_writer.WriteUInt32(static_cast<std::uint32_t>(upsert_writer.Size()));
            payload_writer.WriteBytes(upsert_writer.Data());
        }

        DeltaSnapshot delta;
        delta.magic = kDeltaSnapshotMagic;
        delta.format_version = kSnapshotFormatVersion;
        delta.base_version = since_version;
        delta.target_version = world.GetChangeVersion();
        delta.payload = payload_writer.Data();
        delta.checksum = ComputeFnv1a64(delta.payload);
        return delta;
    }

    // Validates and applies an incremental DeltaSnapshot to `world`, updating
    // `entity_map` for any newly created or destroyed entities.
    // Throws EkitException (std::runtime_error) on corruption or deserializer errors
    // WITHOUT mutating `world` or `entity_map`.
    void ApplyDelta(World& world, const DeltaSnapshot& delta, SnapshotEntityMap& entity_map) const {
        if (!delta.Validate()) {
            throw EkitException(
                "ekit: DeltaSnapshot validation failed (invalid magic, format version, or checksum).");
        }

        // Phase 1: Parse, bounds-check, and dry-run deserialize the ENTIRE delta
        // payload before mutating `world` or `entity_map`.
        BinaryReader reader(delta.payload);

        const std::uint64_t alive_count = reader.ReadUInt64();
        if (alive_count > reader.Remaining() / 12u) {
            throw EkitException("ekit: DeltaSnapshot alive_count exceeds remaining payload.");
        }

        struct ManifestEntity {
            std::uint64_t saved_raw = 0;
            std::string name;
        };
        std::vector<ManifestEntity> manifest;
        manifest.reserve(static_cast<std::size_t>(alive_count));
        std::unordered_set<std::uint64_t> manifest_ids;
        manifest_ids.reserve(static_cast<std::size_t>(alive_count));
        std::unordered_set<std::string> manifest_names;

        for (std::uint64_t i = 0; i < alive_count; ++i) {
            const std::uint64_t saved_raw = reader.ReadUInt64();
            std::string name = reader.ReadString();
            if (saved_raw == 0 || !manifest_ids.insert(saved_raw).second) {
                throw EkitException(
                    "ekit: DeltaSnapshot contains invalid or duplicate entity ID.");
            }
            if (!name.empty() && !manifest_names.insert(name).second) {
                throw EkitException(
                    "ekit: DeltaSnapshot contains duplicate entity name '" + name + "'.");
            }
            manifest.push_back(ManifestEntity{saved_raw, std::move(name)});
        }

        // Verify all surviving mapped entities are still alive in target `world`.
        for (const auto& [saved_raw, live] : entity_map.Entries()) {
            if (manifest_ids.find(saved_raw) != manifest_ids.end() && !world.IsAlive(live)) {
                throw EkitException(
                    "ekit: ApplyDelta entity_map references a dead entity in target World.");
            }
        }

        const std::uint32_t block_count = reader.ReadUInt32();
        if (static_cast<std::size_t>(block_count) > reader.Remaining() / 25u) {
            throw EkitException("ekit: DeltaSnapshot block_count exceeds remaining payload.");
        }

        struct ParsedDeltaBlock {
            std::size_t entry_index = 0;
            SchemaVersion schema_version = 1;
            std::uint8_t flags = 0;
            std::vector<std::uint64_t> removed_ids;
            std::uint32_t upsert_count = 0;
            std::span<const std::byte> upsert_bytes;
        };
        std::vector<ParsedDeltaBlock> parsed_blocks;
        parsed_blocks.reserve(block_count);
        std::unordered_set<StableTypeId> seen_block_ids;
        seen_block_ids.reserve(block_count);

        for (std::uint32_t b = 0; b < block_count; ++b) {
            const StableTypeId stable_id = reader.ReadUInt64();
            const SchemaVersion schema_ver = reader.ReadUInt32();
            const std::uint8_t flags = reader.ReadUInt8();
            const std::uint32_t removed_count = reader.ReadUInt32();
            if (static_cast<std::size_t>(removed_count) > reader.Remaining() / 8u) {
                throw EkitException("ekit: DeltaSnapshot removed_count exceeds remaining payload.");
            }
            std::vector<std::uint64_t> removed_ids;
            removed_ids.reserve(removed_count);
            for (std::uint32_t r = 0; r < removed_count; ++r) {
                removed_ids.push_back(reader.ReadUInt64());
            }
            const std::uint32_t upsert_count = reader.ReadUInt32();
            const std::uint32_t upsert_byte_size = reader.ReadUInt32();
            const std::span<const std::byte> upsert_bytes = reader.ReadSpan(upsert_byte_size);

            if (schema_ver == 0) {
                throw EkitException("ekit: DeltaSnapshot contains invalid schema_version 0.");
            }
            if (!seen_block_ids.insert(stable_id).second) {
                throw EkitException(
                    "ekit: DeltaSnapshot contains duplicate component block for StableTypeId=" +
                    std::to_string(stable_id) + ".");
            }

            auto sit = stable_to_index_.find(stable_id);
            if (sit == stable_to_index_.end()) {
                throw EkitException(
                    "ekit: DeltaSnapshot contains unregistered StableTypeId=" +
                    std::to_string(stable_id) + ".");
            }
            const Entry& entry = entries_[sit->second];
            if (!entry.is_registered_in_world(world)) {
                throw EkitException(
                    "ekit: target World does not have component '" + entry.name +
                    "' registered for delta apply.");
            }
            const bool block_is_tag = (flags & detail::kBlockFlagTag) != 0;
            if (block_is_tag != entry.is_tag) {
                throw EkitException(
                    "ekit: DeltaSnapshot tag flag mismatch for component '" + entry.name + "'.");
            }

            // Full inner block & dry-run deserialization validation before mutating World.
            entry.validate_block(upsert_bytes, upsert_count, schema_ver, flags, manifest_ids);

            parsed_blocks.push_back(ParsedDeltaBlock{
                sit->second, schema_ver, flags, std::move(removed_ids), upsert_count, upsert_bytes});
        }

        if (!reader.AtEnd()) {
            throw EkitException("ekit: DeltaSnapshot payload has unexpected trailing bytes.");
        }

        // Phase 2: Sync entity lifecycle (destroy absent entities first so names are freed).
        std::vector<std::uint64_t> to_destroy;
        for (const auto& [saved_raw, live] : entity_map.Entries()) {
            (void)live;
            if (manifest_ids.find(saved_raw) == manifest_ids.end()) {
                to_destroy.push_back(saved_raw);
            }
        }
        for (std::uint64_t saved_raw : to_destroy) {
            const Entity live = entity_map.Remap(saved_raw);
            if (live.IsValid() && world.IsAlive(live)) {
                world.Destroy(live);
            }
            entity_map.UnbindSaved(saved_raw);
        }

        for (const auto& me : manifest) {
            if (!entity_map.ContainsSaved(me.saved_raw)) {
                const Entity live = me.name.empty() ? world.Create() : world.Create(me.name);
                entity_map.Bind(me.saved_raw, live);
            } else {
                const Entity live = entity_map.Remap(me.saved_raw);
                if (me.name.empty()) {
                    world.ClearName(live);
                } else if (world.GetName(live) != me.name) {
                    world.SetName(live, me.name);
                }
            }
        }

        // Phase 3: Apply component removals & upserts.
        std::vector<std::pair<std::size_t, std::vector<Entity>>> remap_targets;
        remap_targets.reserve(parsed_blocks.size());

        for (const auto& pb : parsed_blocks) {
            const Entry& entry = entries_[pb.entry_index];
            std::vector<Entity> upserted;
            entry.apply_delta(world, pb.removed_ids, pb.upsert_bytes, pb.upsert_count,
                              pb.schema_version, pb.flags, entity_map, upserted);
            if (entry.has_remap && !upserted.empty()) {
                remap_targets.emplace_back(pb.entry_index, std::move(upserted));
            }
        }

        // Phase 4: Remap cross-entity handles in upserted components.
        for (const auto& [entry_idx, upserted] : remap_targets) {
            entries_[entry_idx].remap_entities(world, upserted, entity_map);
        }
    }

private:
    struct Entry {
        StableTypeId stable_id = kInvalidStableTypeId;
        SchemaVersion schema_version = 1;
        std::string name;
        bool is_tag = false;
        bool is_enableable = false;
        bool has_remap = false;
        std::type_index type_index = std::type_index(typeid(void));

        std::function<bool(const World&)> is_registered_in_world;

        std::function<void(std::span<const std::byte>,
                           std::uint32_t,
                           SchemaVersion,
                           std::uint8_t,
                           const std::unordered_set<std::uint64_t>&)>
            validate_block;

        std::function<void(const World&,
                           const std::vector<Entity>&,
                           BinaryWriter&,
                           std::uint32_t&)>
            capture_full;

        std::function<void(World&,
                           std::span<const std::byte>,
                           std::uint32_t,
                           SchemaVersion,
                           std::uint8_t,
                           const SnapshotEntityMap&,
                           std::vector<Entity>&)>
            restore_full;

        std::function<void(World&,
                           const std::vector<Entity>&,
                           const SnapshotEntityMap&)>
            remap_entities;

        std::function<void(const World&,
                           const std::vector<Entity>&,
                           ChangeVersion,
                           std::uint8_t&,
                           std::vector<std::uint64_t>&,
                           BinaryWriter&,
                           std::uint32_t&)>
            capture_delta;

        std::function<void(World&,
                           const std::vector<std::uint64_t>&,
                           std::span<const std::byte>,
                           std::uint32_t,
                           SchemaVersion,
                           std::uint8_t,
                           const SnapshotEntityMap&,
                           std::vector<Entity>&)>
            apply_delta;
    };

    std::vector<Entry> entries_;
    std::unordered_map<StableTypeId, std::size_t> stable_to_index_;
    std::unordered_map<std::type_index, std::size_t> type_to_index_;
};

} // namespace ekit
