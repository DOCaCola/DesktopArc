// SPDX-License-Identifier: MPL-2.0
// A game or a renderer can keep the CPU and the GPU busy. At a normal priority
// that delays capture, encoding and input. All functions throw if Windows
// refuses, and the agent can go on without them.
#pragma once
#include <d3d11.h>

namespace arc::console {
void raise_process();
// Windows ignores the timer resolution of a process without a visible window
// unless the process asks for it.
void keep_timer_resolution();
// The realtime class goes before all other work. With hardware-accelerated GPU
// scheduling it froze the desktop with some drivers, so the high class is the
// limit there.
enum class GpuClass { High = 4, Realtime = 5 };
GpuClass choose_gpu_class();
void raise_gpu_process(GpuClass);
// Takes a THREAD_PRIORITY value for the calling thread.
void raise_thread(int priority);
void raise_gpu_thread(ID3D11Device &);

// Timed waits are exact to 1 ms while this exists.
class TimerResolution {
  public:
    TimerResolution();
    ~TimerResolution();
    TimerResolution(const TimerResolution &) = delete;
    TimerResolution &operator=(const TimerResolution &) = delete;
};
} // namespace arc::console
