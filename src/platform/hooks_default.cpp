// The platform hooks (platform/hooks.h) on the platforms without their own (platform/web/, platform/switch/): nothing.
// background_thread also in a browser (the tests link it, without the web hooks' App).

#if !defined(__SWITCH__)

#include "platform/hooks.h"

#include <thread>

namespace gt3r::platform {

void background_thread() {}
unsigned worker_cores() { return std::thread::hardware_concurrency(); }

#if !defined(__EMSCRIPTEN__)
void on_start() {}
void on_app_created(App&) {}
void on_quit() {}

double gpu_wait_ms(double present_ms, double, double) { return present_ms; }

void on_race_start() {}
#endif

} // namespace gt3r::platform

#endif
