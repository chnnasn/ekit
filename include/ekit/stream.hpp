#pragma once
// ekit - stream.hpp
//
// ScratchSoa<Ts...> is an aligned, growable structure-of-arrays staging buffer
// for the "collect then batch" (stream processing) pattern:
//
//   Phase 1 (collect, scalar): gather scattered / randomly-accessed data and
//            append one record at a time into contiguous SoA columns.
//   Phase 2 (batch, SIMD):     consume the collected rows with ForEachBatch,
//            which hands out raw, aligned column pointers for vectorization.
//
// This turns N repeated random gathers into one collect pass plus N cheap
// batch passes over contiguous memory.

#include "core.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <cstddef>
#include <tuple>
#include <type_traits>
#include <vector>

namespace ekit {

template<typename... Ts>
class ScratchSoa {
    static_assert(sizeof...(Ts) > 0, "ekit::ScratchSoa requires at least one column type.");
    static_assert((std::is_trivially_copyable_v<Ts> && ...),
                  "ekit::ScratchSoa columns must be trivially copyable.");

public:
    ScratchSoa() = default;

    // Number of collected records.
    std::size_t Size() const {
        return size_;
    }

    bool Empty() const { return size_ == 0; }

    // Drops all records but keeps the allocated capacity.
    void Clear() {
        size_ = 0;
        ClearImpl(std::index_sequence_for<Ts...>{});
    }

    // Reserves storage for at least `rows` records.
    void Reserve(std::size_t rows) {
        ReserveImpl(rows, std::index_sequence_for<Ts...>{});
    }

    // Appends one record (one value per column). The argument count must match
    // the number of columns, and each argument must be convertible to its
    // column type.
    template<typename... Args>
    void Append(const Args&... values) {
        static_assert(sizeof...(Args) == sizeof...(Ts),
                      "ekit::ScratchSoa::Append argument count must match the number of columns.");
        try {
            AppendImpl(std::index_sequence_for<Ts...>{}, std::tie(values...));
        } catch (...) {
            std::apply([&](auto&... cols) {
                auto rollback = [&](auto& col) { if (col.size() > size_) col.pop_back(); };
                (rollback(cols), ...);
            }, columns_);
            throw;
        }
        ++size_;
    }

    // Batch-consume all collected rows with raw SoA column pointers + count:
    //   fn(Ts*..., std::size_t count)
    template<typename F>
    void ForEachBatch(F&& fn) {
        if (size_) std::apply([&](auto&... cols) { fn(cols.data()..., size_); }, columns_);
    }

    template<typename F>
    void ForEachBatch(F&& fn) const {
        if (size_) std::apply([&](const auto&... cols) { fn(cols.data()..., size_); }, columns_);
    }

    // Parallel batch consumption: collected rows are processed in fixed
    // batches across the supplied thread pool.
    template<typename F>
    void ForEachBatchParallel(ThreadPool& pool, F&& fn, std::size_t batch_size = 256) {
        BatchParallel(*this, pool, fn, batch_size);
    }

    template<typename F>
    void ForEachBatchParallel(ThreadPool& pool, F&& fn, std::size_t batch_size = 256) const {
        BatchParallel(*this, pool, fn, batch_size);
    }

private:
    template<typename Self, typename F>
    static void BatchParallel(Self& self, ThreadPool& pool, F& fn, std::size_t batch_size) {
        detail::CheckBatchSize(batch_size);
        const std::size_t n = self.size_;
        if (!n) return;
        const std::size_t batches = 1 + (n - 1) / batch_size;
        std::apply([&](auto&... cols) {
            detail::ParallelFor(pool, batches, [&](std::size_t begin, std::size_t end) {
                for (auto i = begin; i < end; ++i) {
                    const auto base = i * batch_size;
                    fn((cols.data() + base)..., (std::min)(batch_size, n - base));
                }
            });
        }, self.columns_);
    }

    template<std::size_t... I>
    void ClearImpl(std::index_sequence<I...>) {
        (std::get<I>(columns_).clear(), ...);
    }

    template<std::size_t... I>
    void ReserveImpl(std::size_t rows, std::index_sequence<I...>) {
        ((void)std::get<I>(columns_).reserve(rows), ...);
    }

    template<std::size_t... I, typename Tuple>
    void AppendImpl(std::index_sequence<I...>, Tuple tup) {
        ((Write<I>(std::get<I>(tup))), ...);
    }

    template<std::size_t I, typename A>
    void Write(const A& value) {
        using T = std::tuple_element_t<I, std::tuple<Ts...>>;
        auto& col = std::get<I>(columns_);
        col.push_back(static_cast<T>(value));
    }

    std::tuple<std::vector<Ts>...> columns_;
    std::size_t size_ = 0;
};

} // namespace ekit
