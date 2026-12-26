/*
 * moveObjects split across several CPU cores.
 *
 * Big groups are cut into parts. This thread and a few helper threads each take
 * parts until none are left. Helpers ONLY change the objects themselves. The
 * game's shared section lists are updated afterwards, by this thread, in the
 * original order.
 *
 * An object that is in a group twice could be changed by two cores at once, so
 * those groups are never split.
 *
 * One call to moveObjects goes like this:
 *   1. Is the group big enough, and safe to split? If not, use move_objects.hpp.
 *   2. All cores: move the objects, and mark the ones that are now in another section.
 *   3. This thread only: update the section lists for the marked objects.
 */
#pragma once

#include "move_objects.hpp"
#include "workers.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace parallel_move {

using fast_move::at;

constexpr unsigned MIN_GROUP = 256; // smaller groups aren't worth splitting

// ---------------------------------------------------------------- One job

// Everything the helpers need to know to move their part of a group.
struct Job {
    void* layer;
    void** objects;
    unsigned count;
    int step;
    double dx, dy;
};
inline std::vector<uint8_t> g_changedSection; // one per object: 1 if it changed

// The same calculation as the start of the game's updateObjectSection.
inline int sectionAt(double position, float scale) {
    double section;
    if (0.0 >= position) section = 0.0;
    else if (position >= 1e7) section = scale * 1e7f;
    else section = static_cast<double>(scale) * position;
    return _mm_cvttsd_si32(_mm_set_sd(section)); // like (int), but also defined for huge values
}

// Is the object now in a different section than the one it's listed in?
inline bool changedSection(void* layer, void* object) {
    int x = at<int>(object, 0x278);
    if (x < 0) return false; // not in any section
    return sectionAt(at<double>(object, 0x3b8), at<float>(layer, 0x37a0)) != x
        || sectionAt(at<double>(object, 0x3c0), at<float>(layer, 0x37a4)) != at<int>(object, 0x27c);
}

// Moves objects start to end-1. Runs on several cores at once, so it may only change
// the objects in its own part, and their own places in g_changedSection.
inline void movePart(void const* data, unsigned start, unsigned end) {
    auto const& job = *static_cast<Job const*>(data);
    for (unsigned i = start; i < end; i++) {
        if (i + fast_move::LOOK_AHEAD < job.count) {
            fast_move::prefetchObject(job.objects[i + fast_move::LOOK_AHEAD]);
        }
        void* object = job.objects[i];
        fast_move::moveOne(object, job.step, job.dx, job.dy);
        g_changedSection[i] = changedSection(job.layer, object);
    }
}

// ---------------------------------------------------------------- Is it safe to split?

// If another mod changed the game's section function, or this isn't a normal
// level, don't skip calls to it. The numbers are the first bytes of the game's
// function as machine code: if they are still there, nobody replaced it.
inline bool usesNormalSections(void* layer) {
    constexpr uint8_t expected[] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xf9,
        0x48, 0x8b, 0xda, 0x8b, 0x8a, 0x78, 0x02, 0x00, 0x00, 0x85, 0xc9,
    };
    return std::memcmp(reinterpret_cast<void*>(fast_move::sectionFunction(layer)),
        expected, sizeof(expected)) == 0;
}

// The answer for each group is remembered, together with a fingerprint: one number
// calculated from all its object pointers. The same fingerprint means the same group,
// so the slow check doesn't have to run again.
struct Checked { uint64_t fingerprint; unsigned count; bool canSplit; };
inline std::unordered_map<void*, Checked> g_checked; // by group
inline int g_lastCheckStep = -1;

// Changes if any object in the group changes.
inline uint64_t fingerprint(void** objects, unsigned count) {
    // K is a large odd number that mixes the bits well. Four separate results, combined
    // at the end, let the CPU work on several objects at the same time.
    constexpr uint64_t K = 0x9e3779b97f4a7c15ull;
    uint64_t h[4] = {1, 2, 3, 4};
    for (unsigned i = 0; i < count; i++) {
        uint64_t& lane = h[i % 4];
        lane = (lane ^ reinterpret_cast<uint64_t>(objects[i])) * K;
        lane ^= lane >> 32;
    }
    return ((h[0] * K ^ h[1]) * K ^ h[2]) * K ^ h[3];
}

// True if the group has no repeats and no null pointers.
inline bool canSplit(void* array, void** objects, unsigned count, int step) {
    uint64_t print = fingerprint(objects, count);
    auto it = g_checked.find(array);
    if (it != g_checked.end() && it->second.fingerprint == print && it->second.count == count) {
        return it->second.canSplit;
    }
    // New or changed group. The full check is slower, so do one per step at
    // most. Until it's checked, a group just isn't split.
    if (step == g_lastCheckStep) return false;
    g_lastCheckStep = step;
    static std::vector<void*> sorted; // static: keeps its memory between calls
    sorted.assign(objects, objects + count);
    std::sort(sorted.begin(), sorted.end());
    // After sorting, null pointers come first and repeats are next to each other.
    bool ok = sorted[0] != nullptr
        && std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();
    g_checked[array] = {print, count, ok};
    return ok;
}

// ---------------------------------------------------------------- moveObjects

inline long long g_splitObjects = 0; // statistics

// The complete replacement for moveObjects. `array` is a CCArray.
inline void moveObjects(void* layer, void* array, double dx, double dy) {
    if (!array) return;
    void* data = at<void*>(array, 0x38);
    unsigned count = at<unsigned>(data, 0);
    void** objects = at<void**>(data, 0x10);
    int step = at<int>(layer, 0x3e0);

    if (count < MIN_GROUP || workers::g_helpers == 0 || !usesNormalSections(layer)
        || !canSplit(array, objects, count, step)) {
        fast_move::moveObjects(layer, array, dx, dy);
        return;
    }

    at<int>(layer, 0x3824) += count;
    if (g_changedSection.size() < count) g_changedSection.resize(count);
    Job job{layer, objects, count, step, dx, dy};
    workers::run(movePart, &job, count);
    g_splitObjects += count;

    // Only about 1 in 100 objects gets here.
    auto updateSection = fast_move::sectionFunction(layer);
    for (unsigned i = 0; i < count; i++) {
        if (g_changedSection[i]) updateSection(layer, objects[i]);
    }

    using AfterMove = void (*)(void* layer, void* array);
    at<AfterMove*>(layer, 0)[0x4c8 / 8](layer, array);
}

} // namespace parallel_move
