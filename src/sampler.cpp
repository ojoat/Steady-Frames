#include "sampler.hpp"

#include <Geode/Geode.hpp>
#include <Psapi.h>

#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

using namespace geode::prelude;

namespace {

// One look at the game thread.
struct Sample {
    uint64_t address; // the instruction it was on
    uint32_t frame;   // the number of the frame
    int job;          // the bucket being timed, see overlay.cpp
};

constexpr size_t MAX_SAMPLES = 1'000'000;

// The two threads share these. A mutex is like pthread_mutex_t; an atomic is a
// variable that is safe to read in one thread while another one writes it.
std::mutex g_mutex;
std::vector<Sample> g_samples;
std::atomic<uint32_t> g_frame = 0;
std::atomic<bool> g_active = false;
int const volatile* g_job = nullptr;

std::vector<uint8_t> g_frameSpeeds; // only used by the game thread
HANDLE g_gameThread = nullptr;

// Stops the game thread for a moment, notes where it is, and lets it continue.
void takeSample() {
    std::lock_guard lock(g_mutex); // unlocks by itself when the function ends
    if (!g_active || g_samples.size() >= MAX_SAMPLES) return;

    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(g_gameThread) == static_cast<DWORD>(-1)) return;
    // The game is frozen here for a few microseconds. Don't allocate memory or
    // wait for anything: the game thread might be holding that lock.
    bool ok = GetThreadContext(g_gameThread, &context);
    int job = *g_job;
    uint32_t frame = g_frame;
    ResumeThread(g_gameThread);

    // The space was reserved in start(), so this never has to allocate.
    if (ok) g_samples.push_back({context.Rip, frame, job});
}

// What the second thread does, forever: about 2000 samples per second while active.
void samplerThread() {
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    while (true) {
        if (!g_active || !timer) {
            Sleep(20);
            continue;
        }
        LARGE_INTEGER wait;
        wait.QuadPart = -5000; // 0.5 ms, in units of 100 ns
        SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 100);
        takeSample();
    }
}

} // namespace

void sampler::start(int const* job) {
    if (!g_gameThread) {
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                &g_gameThread, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0)) {
            g_gameThread = nullptr;
            log::warn("Sampler could not open the game thread");
            return;
        }
        std::thread(samplerThread).detach();
    }
    std::lock_guard lock(g_mutex);
    g_job = job;
    g_samples.clear();
    g_samples.reserve(MAX_SAMPLES);
    g_frameSpeeds.clear();
    g_frame = 0;
    g_active = true;
}

void sampler::endFrame(int speed) {
    if (!g_active) return;
    g_frameSpeeds.push_back(static_cast<uint8_t>(speed));
    g_frame++;
}

std::string sampler::stopAndSave(std::string const& level, std::vector<std::string> const& jobNames) {
    if (!g_active) return "";
    g_active = false;
    std::lock_guard lock(g_mutex); // waits for a sample in progress

    // Count identical samples. std::map is a sorted key -> value table.
    std::map<std::tuple<int, int, uint64_t>, int> counts;
    for (auto const& s : g_samples) {
        if (s.frame >= g_frameSpeeds.size() || g_frameSpeeds[s.frame] == IGNORE_FRAME) continue;
        counts[{s.job, g_frameSpeeds[s.frame], s.address}]++;
    }
    if (counts.empty()) return "";

    static int number = 0;
    auto path = std::filesystem::path(Mod::get()->getSaveDir().string())
        / fmt::format("profile-{}.txt", ++number);
    std::ofstream file(path);
    file << "level\t" << level << "\n";

    // An address only means something if you know where the game and each DLL were
    // loaded, so write that down too.
    HMODULE modules[512];
    DWORD bytes = 0;
    K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes);
    for (DWORD i = 0; i < std::min<DWORD>(bytes / sizeof(HMODULE), 512); i++) {
        MODULEINFO info{};
        wchar_t name[MAX_PATH]{};
        K32GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info));
        K32GetModuleBaseNameW(GetCurrentProcess(), modules[i], name, MAX_PATH);
        file << fmt::format("module\t{:x}\t{:x}\t{}\n",
            reinterpret_cast<uint64_t>(info.lpBaseOfDll), info.SizeOfImage,
            std::filesystem::path(name).string());
    }
    for (size_t i = 0; i < jobNames.size(); i++) file << "job\t" << i << "\t" << jobNames[i] << "\n";
    for (auto const& [key, count] : counts) {
        auto const& [job, speed, address] = key;
        file << fmt::format("sample\t{}\t{}\t{:x}\t{}\n", job, speed, address, count);
    }
    return file.good() ? path.string() : "";
}
