// The platform hooks (platform/hooks.h) on the Nintendo Switch.

#ifdef __SWITCH__

#include "platform/hooks.h"

#include "base/log.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include <atomic>
#include <cstdio>

#include <netinet/in.h> // (struct in_addr: nxlink's host)
#include <switch.h>
#include <sys/stat.h>
#include <unistd.h>

// The deko3d driver's time spent waiting for the GPU since the last call (switch/sdl-deko3d). Weak: an SDL3
// without that driver links too (the function is then null, and the dynamic resolution counts the present only).
extern "C" Uint64 SDL_DK3D_TakeGpuWaitNs(void) __attribute__((weak));

namespace gt3r::platform {

static int g_nxlink_fd = -1; // nxlinkStdio's socket (a start over nxlink)
// The start's notes: on_start runs before the log file opens (App::init), so they are logged with the first frame.
static bool g_sockets = false, g_lock_failed = false, g_noted = false;

// SDL's log lines back to nxlink's sender too.
static void switch_log(void*, int category, SDL_LogPriority priority, const char* message) {
    std::printf("[SDL %d:%d] %s\n", category, priority, message);
    std::fflush(stdout);
}

// The GPU boost at a race's start (on_race_start): the clock to go back to (0: not boosted), and when.
namespace {

constexpr u32 battery_hz = 460'800'000; // (the most without the charger, below)

u32 g_restore_hz = 0, g_boost_hz = 0;
AppletOperationMode g_mode = AppletOperationMode_Handheld; // the boost's
Uint64 g_until_ns = 0, g_charger_ns = 0;                   // the boost's end, and the next look at the charger

// The GPU's clock through clkrst (as sys-clk sets it): read it into `get`, set it to `set` (0: leave it).
bool gpu_rate(u32* get, u32 set) {
    if (R_FAILED(clkrstInitialize())) return false;
    ClkrstSession s;
    bool ok = R_SUCCEEDED(clkrstOpenSession(&s, PcvModuleId_GPU, 3));
    if (ok) {
        if (get) ok = R_SUCCEEDED(clkrstGetClockRate(&s, get));
        if (ok && set) ok = R_SUCCEEDED(clkrstSetClockRate(&s, set));
        clkrstCloseSession(&s);
    }
    clkrstExit();
    return ok;
}

// Docked or taken out while boosted: the system has set the clocks of the new mode, and the one saved belongs to the
// old one. Nothing to write back.
void forget_if_mode_changed() {
    if (!g_restore_hz || appletGetOperationMode() == g_mode) return;
    LOG_INFO("GPU boost: docked or undocked, the system's clock stays");
    g_restore_hz = 0;
}

void restore() {
    forget_if_mode_changed();
    if (!g_restore_hz) return;
    gpu_rate(nullptr, g_restore_hz);
    LOG_INFO("GPU boost: back to %.1f MHz", g_restore_hz / 1e6);
    g_restore_hz = 0;
}

bool charging() {
    bool on = false;
    if (R_SUCCEEDED(psmInitialize())) {
        PsmChargerType type = PsmChargerType_Unconnected;
        on = R_SUCCEEDED(psmGetChargerType(&type)) && type != PsmChargerType_Unconnected;
        psmExit();
    }
    return on;
}

// Every frame while boosted: its end, a mode change, and (once a second) the charger pulled out above the battery's most.
void boost_tick() {
    forget_if_mode_changed();
    if (!g_restore_hz) return;
    const Uint64 now = SDL_GetTicksNS();
    if (now >= g_until_ns) {
        restore();
    } else if (g_boost_hz > battery_hz && now >= g_charger_ns) {
        g_charger_ns = now + 1'000'000'000;
        if (charging()) return;
        if (g_restore_hz >= battery_hz) {
            restore();
        } else if (gpu_rate(nullptr, battery_hz)) {
            g_boost_hz = battery_hz;
            LOG_INFO("GPU boost: charger gone, down to %.1f MHz", battery_hz / 1e6);
        }
    }
}

} // namespace

void on_start() {
    // The log is sdmc:/switch/gt3r/gt3r.log, the log file's (base/log_file.h; the user data folder). No console:
    // stdout goes nowhere, or, when started over the network by nxlink (development: `nxlink -s`), back to the
    // sender with every log line. (stdout into gt3r.log as well had two writers on one file, and the log file
    // renames the last session's away while it opens.)
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/gt3r", 0777);
    // The network always (online races, the geoip lookup): before, only a start over nxlink had it, and the Homebrew
    // Menu's starts had none.
    g_sockets = R_SUCCEEDED(socketInitializeDefault());
    if (g_sockets && __nxlink_host.s_addr != 0) g_nxlink_fd = nxlinkStdio();
    if (g_nxlink_fd >= 0) {
        static char log_buffer[64 * 1024];
        std::setvbuf(stdout, log_buffer, _IOLBF, sizeof(log_buffer));
        std::printf("=== GT3 Revisited on Nintendo Switch ===\n"); // (the test tools wait for it)
        SDL_SetLogOutputFunction(switch_log, nullptr);
    }
    // Closed from HOME, the system waits for us: its exit request becomes SDL's quit event (SDL's Switch video,
    // appletMainLoop), and the game writes its settings and saves before it ends (on_quit lets the system go on).
    // Without it the system ended us wherever we were, half way through writing a file too.
    g_lock_failed = R_FAILED(appletLockExit());
}

void on_app_created(App&) {}

void on_quit() {
    restore(); // (the program ends while boosted)
    std::fflush(stdout);
    if (g_nxlink_fd >= 0) {
        // nxlinkStdio put the socket on stdout and stderr too: close them while the socket device is there. Left
        // open, the program's end closed them after socketExit had removed that device (a null device table: a data
        // abort in _close_r, and the system's "an error has occurred" on every quit of a start over nxlink).
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        close(g_nxlink_fd), g_nxlink_fd = -1;
    }
    socketExit();
    appletUnlockExit();
}

void background_thread() {
    // Allowed on cores 1 and 2 (an application has cores 0 to 2; the main thread is on 0), preferring them in turn
    // (the race's builders start together).
    static std::atomic<unsigned> started{0};
    const int core = 1 + int(started.fetch_add(1) & 1u);
    const Result rc = svcSetThreadCoreMask(threadGetCurHandle(), core, (1u << 1) | (1u << 2));
    if (R_FAILED(rc)) LOG_WARN("Worker thread: could not move it off core 0 (0x%x)", unsigned(rc));
}

// The application's cores: 0 (the main thread) to 2. (libnx's std::thread::hardware_concurrency() gives 0.)
unsigned worker_cores() { return 3; }

double gpu_wait_ms(double present_ms, double, double) {
    if (!g_noted) { // the first frame: the log file is open
        g_noted = true;
        LOG_INFO("Network: %s%s", g_sockets ? "up" : "not available", g_nxlink_fd >= 0 ? " (log over nxlink)" : "");
        if (g_lock_failed) LOG_WARN("appletLockExit failed: closing from HOME ends the game without saving");
    }
    if (g_restore_hz) boost_tick(); // (the race start's boost)
    // deko3d (switch/sdl-deko3d): a GPU that cannot keep up makes the driver's submissions wait (its limit
    // of command buffers in flight), not the present: count those waits too, or the scale never went down
    // (a race start at 47-54 fps with the GPU at 94-100% stayed at 100%). Taken every frame: the waits while the
    // dynamic resolution is off do not count once it is on.
    return present_ms + (SDL_DK3D_TakeGpuWaitNs ? double(SDL_DK3D_TakeGpuWaitNs()) / 1e6 : 0.0);
}

// Measured on Smokey Mountain's start (Impreza WRC prototype, 1280 x 720 MSAA 2x at a fixed 100 % scale, 2026-11-18):
// its heaviest second took 29.0 ms a frame at 307.2 MHz (34 fps), 21.0 at 460.8, 18.2 at 614.4, 17.4 at 691.2 and
// 16.7 at 768 (60 fps): only 768 keeps 60 fps there.
// On battery 460.8 MHz at most, the official handheld ceiling: the first Switch (Erista) is said to lose power above it
// without the charger (sys-clk caps there too unless told otherwise).
void on_race_start() {
    u64 used = 0, total = 0;
    if (R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)))
        LOG_INFO("Memory: %.1f of %.1f MiB used", double(used) / 1048576.0, double(total) / 1048576.0);
    if (!hosversionAtLeast(8, 0, 0)) return;
    constexpr double seconds = 15.0;
    u32 want = 768'000'000;
    if (!charging()) {
        LOG_INFO("GPU boost: on battery, 460.8 MHz at most");
        want = battery_hz;
    }
    forget_if_mode_changed();
    if (!g_restore_hz) {
        u32 now = 0;
        if (!gpu_rate(&now, 0)) {
            LOG_WARN("GPU boost: cannot read the GPU clock (clkrst)");
            return;
        }
        if (now >= want) return; // (docked, or already as fast)
        if (!gpu_rate(nullptr, want)) {
            LOG_WARN("GPU boost: clkrst refused %.1f MHz", want / 1e6);
            return;
        }
        g_restore_hz = now;
        g_mode = appletGetOperationMode();
    } else if (want <= g_restore_hz) { // a race again while boosted, now on battery: nothing left to raise
        restore();
        return;
    } else if (want != g_boost_hz && !gpu_rate(nullptr, want)) { // (up or down: the charger came or went)
        LOG_WARN("GPU boost: clkrst refused %.1f MHz", want / 1e6);
        return;
    }
    g_boost_hz = want;
    g_until_ns = SDL_GetTicksNS() + Uint64(seconds * 1e9);
    LOG_INFO("GPU boost: %.1f -> %.1f MHz for %.0f s", g_restore_hz / 1e6, want / 1e6, seconds);
}

} // namespace gt3r::platform

#endif
