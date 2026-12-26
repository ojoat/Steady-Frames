/*
 * Helper threads that share work with the game's main thread.
 *
 * run() cuts a job into parts. The main thread and the helpers each take parts
 * until none are left, so nothing else in the game runs at the same time.
 *
 * How one job goes:
 *   1. run() writes the job in g_job, then opens it by putting its number in g_openJob.
 *   2. Every thread takes the next free part with takeParts(), until there are none.
 *   3. run() closes the job, and waits until g_working is 0. Then all parts are done,
 *      and no helper is still looking at g_job.
 */
#pragma once

#include <windows.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace workers {

constexpr unsigned PART = 64; // items handed out at a time

struct Job {
    void (*work)(void const* data, unsigned start, unsigned end); // function pointer, as in C
    void const* data;
    unsigned count;
    unsigned floatMode; // rounding settings, so helpers get the same results
};

// std::atomic is a variable that several threads can safely use at once.
// alignas(64) keeps each on its own block of memory, so they don't slow each
// other down.
inline Job g_job;
alignas(64) inline std::atomic<unsigned> g_openJob = 0;  // job number, 0 = none open
alignas(64) inline std::atomic<unsigned> g_nextPart = 0; // the first part nobody took yet
alignas(64) inline std::atomic<int> g_working = 0;       // helpers that may be using g_job
alignas(64) inline std::atomic<int> g_sleeping = 0;      // helpers that are (almost) asleep
alignas(64) inline std::atomic<unsigned> g_wakeUp = 0;   // changing it wakes them up
inline int g_helpers = 0; // how many helper threads there are
inline unsigned g_jobNumber = 0;

// Used by the helpers and the main thread alike.
inline void takeParts() {
    for (;;) {
        // fetch_add returns the old value, so no two threads get the same part.
        unsigned start = g_nextPart.fetch_add(1) * PART;
        if (start >= g_job.count) return;
        g_job.work(g_job.data, start, std::min(start + PART, g_job.count));
    }
}

// What each helper thread does, forever: wait for a job, help with it, wait again.
inline void helperLoop() {
    using Clock = std::chrono::steady_clock;
    unsigned lastJob = 0;
    auto lastWork = Clock::now();
    for (;;) {
        unsigned job = g_openJob.load();
        if (job != 0 && job != lastJob) {
            // Announce first, THEN check that the job is still open. The main
            // thread closes the job first, then waits for g_working to be 0.
            // So it never changes g_job while a helper is reading it.
            g_working.fetch_add(1);
            job = g_openJob.load();
            if (job != 0) {
                _mm_setcsr(g_job.floatMode);
                takeParts();
                lastJob = job;
            }
            g_working.fetch_sub(1);
            lastWork = Clock::now();
            continue;
        }
        // Groups come right after each other, so stay awake for a moment.
        // Then sleep until the next physics step, to not waste power.
        for (int i = 0; i < 16; i++) _mm_pause();
        if (Clock::now() - lastWork < std::chrono::microseconds(100)) continue;
        // The order matters here. A job that opens before our last check is seen by that
        // check. One that opens after it finds g_sleeping above 0, so run() changes
        // g_wakeUp and wait() returns. Either way, no job is slept through.
        g_sleeping.fetch_add(1);
        unsigned wakeUp = g_wakeUp.load();
        job = g_openJob.load();
        if (job == 0 || job == lastJob) g_wakeUp.wait(wakeUp); // sleeps until it changes
        g_sleeping.fetch_sub(1);
        lastWork = Clock::now();
    }
}

// Some CPUs mix fast and power-saving cores. Returns the fast ones. On a CPU where
// all cores are the same, that is all of them.
inline std::vector<ULONG> fastCores() {
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<char> data(size);
    auto first = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(data.data());
    if (size == 0 || !GetSystemCpuSetInformation(first, size, &size, GetCurrentProcess(), 0)) return {};
    std::vector<ULONG> ids;
    int best = -1;
    for (ULONG offset = 0; offset < size;) {
        auto info = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(data.data() + offset);
        offset += info->Size;
        int speed = info->CpuSet.EfficiencyClass; // higher is faster
        if (speed > best) { best = speed; ids.clear(); }
        if (speed == best) ids.push_back(info->CpuSet.Id);
    }
    return ids;
}

// Starts the helpers once. They live until the game closes. With only one fast core
// there are no helpers, and the fixes that need them leave the work to one thread.
inline void start(int wanted = 3) {
    if (g_helpers > 0) return;
    auto cores = fastCores();
    g_helpers = std::min(wanted, static_cast<int>(cores.size()) - 1); // leave one for the game
    for (int i = 0; i < g_helpers; i++) {
        std::thread([cores] {
            SetThreadDescription(GetCurrentThread(), L"Steady Frames helper");
            SetThreadSelectedCpuSets(GetCurrentThread(), cores.data(), static_cast<ULONG>(cores.size()));
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            helperLoop();
        }).detach(); // detach: nobody waits for this thread to finish
    }
}

// Splits items 0 to count-1 across the cores, and returns when all are done.
// `work` is called many times, each time with a different range.
inline void run(void (*work)(void const*, unsigned, unsigned), void const* data, unsigned count) {
    g_job = {work, data, count, _mm_getcsr()};
    g_nextPart = 0;
    if (++g_jobNumber == 0) g_jobNumber = 1;
    g_openJob = g_jobNumber; // helpers can start
    if (g_sleeping > 0) {
        g_wakeUp.fetch_add(1);
        g_wakeUp.notify_all();
    }
    takeParts(); // helpers may be late: this thread could even do it all
    g_openJob = 0;
    while (g_working > 0) _mm_pause();
}

} // namespace workers
