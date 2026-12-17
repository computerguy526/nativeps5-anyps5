// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <type_traits>

namespace KeelPad {
inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KEEL_PAD");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

// Writers serialize on `writing` (Store); readers are lock-free. A sequence check alone cannot make concurrent plain struct
// copies legal C++. Even discarded copies here only access atomic words.
template <class T> class Snapshot {
    using Word = std::uint64_t;
    static_assert(std::is_trivially_copyable_v<T> && std::atomic<Word>::is_always_lock_free);
    static constexpr auto N = (sizeof(T) + sizeof(Word) - 1) / sizeof(Word);
    std::atomic<Word> sequence{0};
    std::atomic<Word> words[N]{};

  public:
    Snapshot() { Store(T{}); }

    // Writers are serialized (two stores at once would publish an even sequence over mixed words).
    void Store(const T& value) {
        for (int spins = 0; writing.test_and_set(std::memory_order_acquire); ++spins)
            if (spins >= 64) std::this_thread::yield();
        StoreLocked(value);
        writing.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag writing;
    void StoreLocked(const T& value) {
        Word copy[N]{};
        std::memcpy(copy, &value, sizeof(T));
        const auto start = sequence.load(std::memory_order_relaxed);
        sequence.store(start + 1, std::memory_order_relaxed);
        // Any observed new payload word pairs these fences, forcing the
        // validation load to see at least the odd sequence.
        std::atomic_thread_fence(std::memory_order_release);
        for (std::size_t i = 0; i < N; ++i) words[i].store(copy[i], std::memory_order_relaxed);
        sequence.store(start + 2, std::memory_order_release);
    }

  public:
    T Load() const {
        Word copy[N];
        for (;;) {
            const auto start = sequence.load(std::memory_order_acquire);
            if (start & 1) continue;
            for (std::size_t i = 0; i < N; ++i) copy[i] = words[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (sequence.load(std::memory_order_relaxed) == start) break;
        }
        T result;
        std::memcpy(&result, copy, sizeof(T));
        return result;
    }
};
}  // namespace KeelPad
