#pragma once
#include <algorithm>
#include <array>
#include <cstring>
#include <type_traits>
#include <cstddef>
#include <deque>
#include <memory>

// Access remains protected by the endpoint's existing data_mutex. The IN
// producer already stops at 32. OUT producers can exceed that limit, so
// preserve FIFO ordering and the previous unbounded behavior for overflow.
template<class Transfer>
class TransferQueue {
public:
    static constexpr size_t capacity = 32;

    size_t size() const { return count_ + overflow_.size(); }
    bool empty() const { return !count_ && overflow_.empty(); }

    void push_back(const Transfer& input) {
        if (count_ == capacity || !overflow_.empty()) {
            overflow_.push_back(input);
            return;
        }
        auto& slot = slots_[(head_ + count_) % capacity];
        if (!slot) slot = std::make_unique<Transfer>();
        copy_report(*slot, input);
        ++count_;
    }

    const Transfer& front() const {
        return count_ ? *slots_[head_] : overflow_.front();
    }

    void pop_into(Transfer& output) {
        copy_report(output, front());
        if (!count_) {
            overflow_.pop_front();
            return;
        }
        // When drained, reuse the first slot even on a long-lived endpoint.
        --count_;
        head_ = count_ ? (head_ + 1) % capacity : 0;
    }

private:
    // The kernel header precedes data. All userspace metadata follows it.
    // The unused bytes beyond inner.length are never part of a transfer.
    static void copy_report(Transfer& dst, const Transfer& src) {
        static_assert(std::is_trivially_copyable_v<Transfer> && std::is_standard_layout_v<Transfer>);
        constexpr size_t payload = offsetof(Transfer, data);
        constexpr size_t metadata = payload + sizeof(src.data);
        auto* out = reinterpret_cast<unsigned char*>(&dst);
        const auto* in = reinterpret_cast<const unsigned char*>(&src);
        const size_t length = std::min<size_t>(src.inner.length, sizeof(src.data));
        std::memcpy(out, in, payload + length);
        std::memcpy(out + metadata, in + metadata, sizeof(Transfer) - metadata);
    }

    std::array<std::unique_ptr<Transfer>, capacity> slots_{};
    size_t head_ = 0, count_ = 0;
    std::deque<Transfer> overflow_;
};
