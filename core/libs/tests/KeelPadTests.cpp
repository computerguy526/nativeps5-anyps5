// SPDX-License-Identifier: GPL-2.0-only
// Build and run with run_keel_pad.py. The only stub is the process clock.
#include "../prx/libScePad/src/KeelInput.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

static std::uint64_t clockUs = 1000;
extern "C" std::uint64_t APS5_VABI sceKernelGetProcessTime() { return clockUs; }

#define CHECK(expr)                                                                                                                                            \
    do {                                                                                                                                                       \
        if (!(expr)) {                                                                                                                                         \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                                                                            \
            std::exit(1);                                                                                                                                      \
        }                                                                                                                                                      \
    } while (0)

static PadInputState Pattern(unsigned n) {
    PadInputState s{};
    s.buttons = n ^ 0x5a5a;
    for (unsigned i = 0; i < 4; ++i) s.sticks[i] = (n >> (i * 4)) & 255;
    s.analogButtonsL2 = n % 251;
    s.analogButtonsR2 = 255 - s.analogButtonsL2;
    s.touchLeft = n & 1;
    s.touchRight = n & 2;
    s.hasMotion = true;
    s.accel = {float(n), -float(n), float(n + 1)};
    s.gyro = {-float(n + 1), float(n * 2), 1.0f};
    for (unsigned i = 0; i < 2; ++i) {
        auto& t = s.touch[i];
        t.active = (n + i) & 1;
        t.x = n % 1920;
        t.y = (n + i) % 1080;
        t.id = (n + i) & 127;
    }
    s.deviceKind = n % 5;
    s.intercepted = n % 7 == 0;
    return s;
}

static void Stress() {
    constexpr unsigned updates = 1'000'000;
    KeelPad::Input port;
    std::atomic<bool> started{false};
    std::thread writer([&] {
        port.Publish(Pattern(1), 1);
        while (!started.load()) std::this_thread::yield();
        for (unsigned i = 2; i <= updates; ++i) port.Publish(Pattern(i), i);
    });
    unsigned reads = 0, last = 0;
    while (last != updates) {
        const auto s = port.Latest(true).sample;
        if (s.ticket == 0) continue;
        CHECK(s.ticket >= last && s.ticket <= updates);
        CHECK(s.timestamp == s.ticket);
        last = static_cast<unsigned>(s.ticket);
        CHECK(KeelPad::Same(s.input, Pattern(last)));
        ++reads;
        started = true;
    }
    writer.join();
    std::printf("%u writes, %u consistent snapshots\n", updates, reads);
}

// Two producers on one port (window publish + virtual-pad script): every publish gets its own ticket and the
// newest cell stays readable (rc-review 12-15; without the publish lock tickets are lost or Latest spins).
static void Writers() {
    constexpr unsigned per = 200'000;
    KeelPad::Input port;
    std::atomic<int> ready{0};
    auto write = [&](unsigned parity) {
        ++ready;
        while (ready.load() < 2) {
        }
        for (unsigned i = 0; i < per; ++i) port.Publish(Pattern(2 * i + parity + 2), i + 1);
    };
    std::thread a(write, 0u), b(write, 1u);
    a.join();
    b.join();
    const auto s = port.Latest(false).sample;
    CHECK(s.ticket == 2 * per);
    std::printf("2 writers, %u publishes, ticket %llu\n", 2 * per, static_cast<unsigned long long>(s.ticket));
}

// A producer whose clock read lost the race to the lock publishes an older time: a tap the guest has not read
// stays latched (rc-review 12-15 second pass).
static void LateClock() {
    KeelPad::Input port;
    PadInputState a{}, b{};
    a.buttons = 0x1;
    b.buttons = 0x1 | 0x2;
    port.Publish(a, 1200);
    port.Publish(b, 1000);  // read its clock before the first producer, published after it
    CHECK((port.Latest(false).pressed & 0x3u) == 0x3u);
}

static void Publish(const PadInputState& state) {
    clockUs += 1000;
    PadPublishInput_nid_postfix(state);
}

static void Tap() {
    PadInputState down{};
    down.buttons = 0x4300;
    down.analogButtonsL2 = 82;
    down.analogButtonsR2 = 121;
    CHECK(Pad::ReadState().buttons == 0);
    Publish(down);
    Publish({});
    CHECK(Pad::ReadState(1).buttons == 0);
    const auto tap = Pad::ReadState();
    CHECK(tap.buttons == down.buttons);
    CHECK(tap.analog_buttons_l2 == 82 && tap.analog_buttons_r2 == 121);
    CHECK(Pad::ReadState().buttons == 0);
    Publish(down);
    Publish({});
    clockUs += 100001;
    CHECK(Pad::ReadState().buttons == 0);
    clockUs += 200000;
    Pad::ReadState();
    Publish(down);
    Publish({});
    clockUs += 150000;
    CHECK(Pad::ReadState().buttons == down.buttons);
    Publish(down);
    Publish({});
    for (int i = 0; i < 70; ++i) {
        PadInputState move{};
        move.sticks[0] = i;
        Publish(move);
    }
    CHECK(Pad::ReadState().buttons == down.buttons);
}

static void Ring() {
    PadData batch[64]{};
    for (unsigned i = 1; i <= 70; ++i) {
        PadInputState move{};
        move.sticks[0] = i;
        Publish(move);
        PadPublishInput_nid_postfix(move);  // unchanged input is not queued
    }
    CHECK(Pad::ReadState().left_stick_x == 70);
    CHECK(Pad::Read(batch, 5) == 5);
    CHECK(Pad::Read(batch + 5, 64 - 5) == 59);
    for (int i = 0; i < 64; ++i) {
        CHECK(batch[i].left_stick_x == i + 7);
        CHECK(batch[i].timestamp == (i + 8) * 1000u);
    }
    CHECK(Pad::Read(batch, 64) == 1 && batch[0].left_stick_x == 70);
    PadInputState down{};
    down.buttons = 0x4000;
    Publish(down);
    Publish({});
    CHECK(Pad::Read(batch, 2) == 2 && batch[0].buttons == 0x4000 && !batch[1].buttons);
    CHECK(Pad::ReadState().buttons == 0);
}

static void Emit(const PadData& data) {
    // The guest ABI has implicit padding after connected and at the end.
    // Ignore only those bytes. The deterministic clock makes timestamps comparable.
    auto bytes = reinterpret_cast<const unsigned char*>(&data);
    for (std::size_t i = 0; i < sizeof(data); ++i) {
        if (i > offsetof(PadData, connected) && i < offsetof(PadData, timestamp)) continue;
        if (i >= offsetof(PadData, device_unique_data) + sizeof(data.device_unique_data)) break;
        std::printf("%02x", bytes[i]);
    }
    std::puts("");
}

static void Parity() {
    PadData batch[64]{};
    Pad::SetConnected(1, true);
    for (unsigned i = 1; i <= 180; ++i) {
        auto s = Pattern(i);
        s.buttons &= 0x7f00;
        s.accel = {0.5f, 9.80665f, -0.5f};
        s.gyro = {0.01f, i * 0.01f, -0.3f};
        s.intercepted = i % 47 == 0;
        if (s.intercepted) s.buttons = 0;
        if (i % 11 == 0) Pad::ResetOrientation();
        if (i % 13 == 0) Pad::SetMotionEnabled(i % 2 == 0);
        if (i % 17 == 0) Pad::SetTiltCorrection(i % 2 == 0);
        if (i % 19 == 0) Pad::SetAngularVelocityDeadband(i % 2 == 0);
        if (i == 54 || i == 60) Pad::SetConnected(0, i == 60);
        Publish(s);
        if (i % 3 == 0) Emit(Pad::ReadState());
        if (i % 5 == 0) {
            const int count = Pad::Read(batch, i % 9 + 1);
            std::printf("batch %d\n", count);
            for (int j = 0; j < count; ++j) Emit(batch[j]);
        }
    }
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    Pad::Initialize();
    if (!std::strcmp(argv[1], "tap")) Tap();
    else if (!std::strcmp(argv[1], "ring")) Ring();
    else if (!std::strcmp(argv[1], "stress")) Stress();
    else if (!std::strcmp(argv[1], "writers")) Writers();
    else if (!std::strcmp(argv[1], "lateclock")) LateClock();
    else if (!std::strcmp(argv[1], "parity")) Parity();
    else return 2;
}
