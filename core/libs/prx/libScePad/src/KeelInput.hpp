// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "KeelSnapshot.hpp"
#include "prx/libScePad/include/PadState.hpp"
#include <algorithm>
#include <thread>

namespace KeelPad {
using std::uint32_t;
using std::uint64_t;

inline bool Same(const PadInputState& a, const PadInputState& b) {
    return a.buttons == b.buttons && a.sticks == b.sticks &&
        a.analogButtonsL2 == b.analogButtonsL2 && a.analogButtonsR2 == b.analogButtonsR2 &&
        a.touchLeft == b.touchLeft && a.touchRight == b.touchRight &&
        a.hasMotion == b.hasMotion && a.accel == b.accel && a.gyro == b.gyro &&
        a.touch == b.touch && a.deviceKind == b.deviceKind && a.intercepted == b.intercepted;
}

struct Sample {
    PadInputState input;
    uint64_t timestamp = 0;
    uint64_t ticket = 0;
    uint64_t first = 1; // oldest sample allowed after capture or overflow
    uint64_t pressedAt = 0;
    std::uint8_t l2 = 0, r2 = 0;
};

struct Reading {
    Sample sample;
    uint32_t pressed = 0;
};

// The newest cell doubles as the multi-reader snapshot. The low 32 bits of
// head are the sticky buttons, the high 32 identify the published cell.
// Committing both together prevents a concurrent clear from consuming an
// edge belonging to a later sample. Full 64-bit tickets track ring overruns.
class alignas(64) Input {
public:
    static constexpr uint64_t Capacity = 64;
    std::atomic<uint64_t> expiry{100000};

    // Producers are serialized here: the window's per-frame publish and a virtual-pad script thread both
    // publish port 0 (rc-review 12-15). Readers stay lock-free.
    uint32_t Publish(const PadInputState& input, uint64_t now) {
        for (int spins = 0; publishing.test_and_set(std::memory_order_acquire); ++spins)
            if (spins >= 64) std::this_thread::yield();  // a preempted holder: do not burn the core
        // Clocks are read before the lock: never let time step back (an unsigned now - pressedAt would wrap and
        // clear an unread tap).
        if (now < current.timestamp) now = current.timestamp;
        const auto pressed = PublishLocked(input, now);
        publishing.clear(std::memory_order_release);
        return pressed;
    }

private:
    uint32_t PublishLocked(const PadInputState& input, uint64_t now) {
        if (Same(current.input, input)) return 0;
        const auto pressed = input.buttons & ~current.input.buttons;
        const bool clear = input.intercepted || (pressed && now - current.pressedAt > expiry.load());
        ++current.ticket;
        if (input.intercepted && !current.input.intercepted) current.first = current.ticket;
        if (current.ticket > Capacity) current.first = std::max(current.first, current.ticket - Capacity + 1);
        current.input = input;
        current.timestamp = now;
        if (pressed) {
            current.pressedAt = now;
            if (pressed & 0x100u) current.l2 = input.analogButtonsL2;
            if (pressed & 0x200u) current.r2 = input.analogButtonsR2;
        }
        ring[current.ticket % Capacity].Store(current);
        auto old = head.load(std::memory_order_relaxed);
        for (;;) {
            const auto sticky = (clear ? 0u : static_cast<uint32_t>(old)) | pressed;
            if (head.compare_exchange_strong(old, (current.ticket << 32) | sticky,
                                             std::memory_order_release, std::memory_order_relaxed)) break;
            // Only a reader clearing the previous mask can race this commit.
        }
        return pressed;
    }

public:
    Reading Latest(bool consume) {
        for (;;) {
            auto h = head.load(std::memory_order_acquire);
            const auto ticket = h >> 32;
            Reading r{ring[ticket % Capacity].Load(), static_cast<uint32_t>(h)};
            if (static_cast<uint32_t>(r.sample.ticket) != ticket) continue;
            if (!consume || !r.pressed || head.compare_exchange_strong(h, ticket << 32)) return r;
        }
    }

    // One FIFO consumer. ReadState never advances this cursor. An overwrite
    // invalidates a batch before it reaches BuildData (which mutates fusion).
    void DiscardThrough(uint64_t ticket) { next = ticket + 1; }

    int Drain(Sample* out, int limit, bool thin, Sample& latest) {
        for (;;) {
            const auto first = std::max(next, latest.first);
            const auto end = latest.ticket + 1;
            auto i = first;
            int n = 0;
            for (; i < end && (thin || n < limit); ++i) {
                if (discarded[i % Capacity] == i) continue;
                auto entry = ring[i % Capacity].Load();
                if (entry.ticket != i) break;
                out[n++] = entry;
            }
            if (i < end && (thin || n < limit)) {
                latest = Latest(true).sample;
                continue;
            }
            if (thin && n > limit) {
                int kept = 0;
                for (int j = 0; j < n; ++j) {
                    if (kept + n - j > limit && j + 1 < n &&
                        out[j].input.buttons == out[j+1].input.buttons &&
                        out[j].input.intercepted == out[j+1].input.intercepted) {
                        discarded[out[j].ticket % Capacity] = out[j].ticket;
                    } else {
                        out[kept++] = out[j];
                    }
                }
                n = std::min(kept, limit);
            }
            next = n ? out[n-1].ticket + 1 : end;
            return n;
        }
    }

private:
    std::atomic_flag publishing;
    Sample current;
    std::atomic<uint64_t> head{0};
    Snapshot<Sample> ring[Capacity];
    alignas(64) uint64_t next = 1;
    uint64_t discarded[Capacity]{};
};
} // namespace KeelPad
