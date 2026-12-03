// nps5: unit test of the C boundary of core/libs/nps5/KytyHost.cpp with stand-ins for the libraries behind it (no
// window, no real queues): no C++ exception leaves an exported function, the pad script is started once and owned
// by its thread, and the interface version / pad state size are reported. Target kyty_host_unit_tests.
#include <cmath>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
#include "SceTypes.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libkernel/Equeue/Equeue.hpp"
#include "prx/libScePad/include/PadInputTypes.hpp"
#include "prx/libScePad/include/PadState.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static std::atomic<bool> g_throw{false};
static std::atomic<int> g_published{0}, g_added{0}, g_triggered{0}, g_exit{-1};
static void maybeThrow() { if (g_throw.load()) throw std::runtime_error("stand-in failure"); }

extern "C" {
KernelEqueueRef EqueuePin_nid_postfix(KernelEqueue eq) {
    maybeThrow();
    // Non-null for queue 5 only; the object is never touched by the code under test.
    return eq == 5 ? KernelEqueueRef(std::shared_ptr<void>(), reinterpret_cast<KernelEqueuePrivate*>(std::uintptr_t{0x1000})) : nullptr;
}
int APS5_VABI EqueueAddEvent_nid_postfix(KernelEqueue, const KernelEqueueEvent&) { ++g_added; return EQUEUE_OK; }
int APS5_VABI EqueueTriggerEvent_nid_postfix(KernelEqueue, uintptr_t, int16_t, void*) { maybeThrow(); ++g_triggered; return EQUEUE_OK; }
int APS5_VABI EqueueDeleteEvent_nid_postfix(KernelEqueue, uintptr_t, int16_t) { maybeThrow(); return EQUEUE_OK; }
PadInputState g_lastInput;
int g_lastPort = -1;
std::mutex g_lastMutex;
std::vector<PadTouchPoint> g_touchLog;  // finger 0 of every published state
void PadPublishInputForPort_nid_postfix(int port, const PadInputState& in) {
    maybeThrow();
    ++g_published;
    std::lock_guard lock(g_lastMutex);
    g_lastInput = in;
    g_lastPort = port;
    g_touchLog.push_back(in.touch[0]);
}
void LibcRequestExit_nid_postfix(int code) { maybeThrow(); g_exit = code; }

int Nps5KytyHostAddGpuEvent(std::int64_t equeue, std::uint32_t kind, std::int64_t ident, void* udata);
int Nps5KytyHostDeleteGpuEvent(std::int64_t equeue, std::uint32_t kind, std::int64_t ident);
void Nps5KytyHostDeliverEvent(std::uint32_t kind, std::int64_t ident, std::uint64_t data);
void Nps5KytyHostPublishPad(int port, const void* state);
void Nps5KytyHostPublishPadMotion(int port, const float* motion);
std::uint32_t Nps5KytyHostAbi(std::uint32_t* padStateBytes);
int Nps5KytyHostStartPadScript(void);
void Nps5KytyHostRequestExit(int code);
}

int main() {
    const int errorBadQueue = static_cast<int>(0x80020009u), errorInternal = static_cast<int>(0x80020016u);
    std::uint32_t padBytes = 0;
    CHECK(Nps5KytyHostAbi(&padBytes) == 2 && padBytes == 28);
    CHECK(Nps5KytyHostAbi(nullptr) == 2);

    // Arguments from the other side.
    CHECK(Nps5KytyHostAddGpuEvent(0, 1, 7, nullptr) == errorBadQueue);
    CHECK(Nps5KytyHostAddGpuEvent(9, 1, 7, nullptr) == errorBadQueue);   // not a queue
    CHECK(Nps5KytyHostAddGpuEvent(5, 99, 7, nullptr) == errorBadQueue);  // not an event kind
    CHECK(Nps5KytyHostAddGpuEvent(5, 1, 7, nullptr) == 0 && g_added == 1);
    CHECK(Nps5KytyHostAddGpuEvent(5, 2, 0, nullptr) == 0);
    Nps5KytyHostDeliverEvent(1, 7, 0);
    Nps5KytyHostDeliverEvent(1, 8, 0);  // other ident: nobody
    Nps5KytyHostDeliverEvent(2, 0, 0);
    CHECK(g_triggered == 2);
    Nps5KytyHostPublishPad(0, nullptr);
    CHECK(g_published == 0);
    unsigned char pad[28] = {};
    Nps5KytyHostPublishPad(0, pad);
    CHECK(g_published == 1);

    // Motion: SDL-normalised sensors (the same axes for a DualSense, a Switch Pro Controller, a DualShock 4 or a Joy-Con;
    // only the values differ) merge into the next pad state; nothing before a sample, nothing for a bad one.
    CHECK(!g_lastInput.hasMotion);
    // DualSense mock: flat on the table (gravity on +y), still.
    const float dualsense[6] = {0.02f, 9.81f, -0.03f, 0.001f, -0.002f, 0.0f};
    // Switch Pro mock: tilted, turning at 2 rad/s about y, raw values from a different noise floor.
    const float switchPro[6] = {4.9f, 8.5f, 0.4f, 0.05f, 2.0f, -0.07f};
    Nps5KytyHostPublishPadMotion(0, dualsense);
    Nps5KytyHostPublishPad(0, pad);
    CHECK(g_lastPort == 0 && g_lastInput.hasMotion && g_lastInput.accel[1] == 9.81f && g_lastInput.gyro[0] == 0.001f);
    Nps5KytyHostPublishPadMotion(0, switchPro);
    Nps5KytyHostPublishPad(0, pad);
    CHECK(g_lastInput.hasMotion && g_lastInput.accel[0] == 4.9f && g_lastInput.gyro[1] == 2.0f && g_lastInput.gyro[2] == -0.07f);
    const float bad[6] = {0, 1, 0, std::nanf(""), 0, 0};
    Nps5KytyHostPublishPadMotion(0, bad);
    Nps5KytyHostPublishPadMotion(0, nullptr);
    Nps5KytyHostPublishPadMotion(-1, switchPro);
    Nps5KytyHostPublishPadMotion(99, switchPro);
    Nps5KytyHostPublishPad(0, pad);
    CHECK(g_lastInput.accel[0] == 4.9f);  // the rejected samples changed nothing
    Nps5KytyHostPublishPad(1, pad);       // another port: no motion
    CHECK(g_lastPort == 1 && !g_lastInput.hasMotion);
    usleep(300 * 1000);                   // a stale sample is dropped: the game gets its resting pose
    Nps5KytyHostPublishPad(0, pad);
    CHECK(!g_lastInput.hasMotion);
    // Sensor publisher against pad publishers on two other threads (TSan-clean: the slot is under its own lock).
    {
        std::atomic<bool> stop{false};
        std::thread motionWriter([&] {
            float m[6] = {0, 9.8f, 0, 0, 0, 0};
            while (!stop.load()) { m[0] += 0.01f; Nps5KytyHostPublishPadMotion(0, m); }
        });
        std::vector<std::thread> padWriters;
        for (int i = 0; i < 2; ++i) padWriters.emplace_back([&] { for (int n = 0; n < 5000; ++n) Nps5KytyHostPublishPad(2 + n % 2, pad); });
        for (auto& t : padWriters) t.join();
        stop = true;
        motionWriter.join();
    }
    // Touch through the pad state (ABI 1.2 KytyGpuPadState.touch): both fingers with their positions and active flags.
    {
        unsigned char touched[28] = {};
        const auto put16 = [&](int at, std::uint16_t v) {
            touched[at] = static_cast<unsigned char>(v);
            touched[at + 1] = static_cast<unsigned char>(v >> 8);
        };
        put16(12, 1900);
        put16(14, 1070);
        touched[16] = 7;
        touched[17] = 1;  // touch[0]: x, y, id, active
        put16(20, 10);
        put16(22, 20);
        touched[24] = 8;
        touched[25] = 0;  // touch[1]: inactive
        Nps5KytyHostPublishPad(0, touched);
        CHECK(g_lastInput.touch[0].active && g_lastInput.touch[0].x == 1900 && g_lastInput.touch[0].y == 1070 && g_lastInput.touch[0].id == 7);
        CHECK(!g_lastInput.touch[1].active);
    }

    // Scripted swipe (before any RequestExit in this process: it stops script threads for good): finger 0 touches down at the start point, moves monotonically to the end point (at most about one
    // sample per 16 ms), then lifts; no touch-pad click.
    std::fflush(nullptr);
    pid_t child = fork();
    if (child == 0) {
        {
            std::lock_guard lock(g_lastMutex);
            g_touchLog.clear();
        }
        setenv("NPS5_VPAD_SCRIPT", "10:swipe=300,540->1600,500/200", 1);
        const bool started = Nps5KytyHostStartPadScript() == 1;
        usleep(600 * 1000);
        std::vector<PadTouchPoint> log;
        std::uint32_t buttons = 0;
        {
            std::lock_guard lock(g_lastMutex);
            log = g_touchLog;
            buttons = g_lastInput.buttons;
        }
        int first = -1, last = -1, lifted = -1;
        bool monotonic = true;
        for (int i = 0; i < static_cast<int>(log.size()); ++i) {
            if (log[i].active) {
                if (first < 0) first = i;
                if (last >= 0 && log[i].x < log[last].x) monotonic = false;
                last = i;
            } else if (first >= 0 && lifted < 0) {
                lifted = i;
            }
        }
        const int moving = last - first + 1;
        const bool ok = started && first >= 0 && log[first].x == 300 && log[first].y == 540 && log[last].x == 1600 && log[last].y == 500 && monotonic &&
                        lifted == last + 1 && moving >= 5 && moving <= 20 && buttons == 0 && !g_lastInput.touch[0].active;
        if (!ok) std::fprintf(stderr, "swipe: started=%d first=%d last=%d lifted=%d moving=%d monotonic=%d\n", started, first, last, lifted, moving, monotonic);
        Nps5KytyHostRequestExit(5);
        _exit(ok ? 0 : 1);
    }
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    g_published = 1;

    // A failure behind the boundary stays behind it.
    g_throw = true;
    CHECK(Nps5KytyHostAddGpuEvent(5, 1, 9, nullptr) == errorInternal);
    CHECK(Nps5KytyHostDeleteGpuEvent(5, 1, 7) == errorInternal);
    Nps5KytyHostDeliverEvent(2, 0, 0);
    Nps5KytyHostPublishPad(0, pad);
    Nps5KytyHostRequestExit(3);
    CHECK(g_exit == -1 && g_published == 1);
    g_throw = false;

    // Pad script: nothing without the variable, a rejected script stays rejected, a good one starts once for
    // every concurrent caller (separate processes: the result is fixed for the life of a process).
    unsetenv("NPS5_VPAD_SCRIPT");
    CHECK(Nps5KytyHostStartPadScript() == 0);
    std::fflush(nullptr);
    child = fork();
    if (child == 0) {
        setenv("NPS5_VPAD_SCRIPT", "this is not a script", 1);
        const bool ok = Nps5KytyHostStartPadScript() == -1 && Nps5KytyHostStartPadScript() == -1;
        _exit(ok ? 0 : 1);
    }
    status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    child = fork();
    if (child == 0) {
        setenv("NPS5_VPAD_SCRIPT", "20:+cross;2000:-cross", 1);
        std::atomic<int> bad{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) threads.emplace_back([&] { if (Nps5KytyHostStartPadScript() != 1) ++bad; });
        for (auto& t : threads) t.join();
        usleep(150 * 1000);
        const int published = g_published.load();
        // The script thread meets a failing pad library: the process goes on.
        g_throw = true;
        usleep(150 * 1000);
        g_throw = false;
        Nps5KytyHostRequestExit(4);
        _exit(bad == 0 && published >= 2 && g_exit == 4 ? 0 : 1);
    }
    status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    if (failures == 0) std::puts("kyty host unit tests passed");
    return failures == 0 ? 0 : 1;
}
