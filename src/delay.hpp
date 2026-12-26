/*
 * Runs the update of on-screen objects one frame later.
 *
 * Normally a frame with a physics step also updates all objects on screen, while
 * the frame after it has almost nothing to do. Moving the object update to that
 * next frame spreads the work, so the slowest frames get faster.
 *
 * The rule that keeps the physics the same: a waiting update ALWAYS runs before
 * the next physics step. So the order stays step, update, step, update...
 *
 *              frame 1         frame 2     frame 3         frame 4
 *   normal     step + update   -           step + update   -
 *   delayed    step            update      step            update
 *
 * If every frame has a physics step, there is no quiet frame. The update then runs
 * at the start of the next frame, before its step, and nothing is gained.
 *
 * This file only keeps track of what is waiting. The parts that call the game are
 * in overlay.cpp, under "Delayed update" and "Hooks".
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace delay {

inline bool g_on = true;       // F6 switches it
inline bool g_waiting = false; // an object update still has to run
inline float g_dt = 0.f;       // the time step it has to run with
inline bool g_drawn = false;   // a picture was drawn since it started waiting

// Statistics
inline long long g_delayed = 0;
inline long long g_sameFrameAsStep = 0; // no quiet frame: no gain that time

// Call this instead of running the update.
inline void wait(float dt) {
    g_waiting = true;
    g_dt = dt;
    g_drawn = false;
    g_delayed++;
}

// Call this before anything that expects the objects to be up to date.
// `update` is any function that takes a float, like a function pointer in C.
template <class Update>
void runWaiting(Update update) {
    if (!g_waiting) return;
    g_waiting = false; // first, so that `update` itself doesn't end up here again
    update(g_dt);
}

// ---------------------------------------------------------------- Path check

// Remembers where the player was at every physics step of one attempt, and
// compares later attempts with it. The same path means the same physics. This only
// works if the same buttons are pressed at the same steps, or none at all. The result
// is written to the log and is only for testing.
struct Place {
    float x, y;
    double speed;
    bool operator==(Place const& other) const {
        return x == other.x && y == other.y && speed == other.speed;
    }
};
constexpr size_t MAX_STEPS = 240 * 60 * 6; // six minutes
constexpr size_t MIN_STEPS = 240 * 5;      // shorter attempts aren't kept

inline std::vector<Place> g_first; // the attempt we compare with
inline bool g_firstDone = false;
inline int g_firstMode = 0;  // bit 1: had steps without delay, bit 2: with delay
inline int g_mode = 0;       // the same for this attempt
inline size_t g_step = 0;
inline size_t g_same = 0;
inline size_t g_firstDifference = 0;
inline bool g_different = false;

inline void newLevel() {
    g_first.clear();
    g_first.reserve(MAX_STEPS); // all memory now, so adding never causes a hitch
    g_firstDone = false;
    g_firstMode = g_mode = 0;
    g_step = g_same = 0;
    g_different = false;
}

// Call this once per physics step.
inline void addStep(Place place) {
    g_mode |= g_on ? 2 : 1;
    if (!g_firstDone) {
        if (g_first.size() < MAX_STEPS) g_first.push_back(place);
    }
    else if (g_step < g_first.size()) {
        if (g_first[g_step] == place) g_same++;
        else if (!g_different) {
            g_different = true;
            g_firstDifference = g_step;
        }
    }
    g_step++;
}

struct Result {
    bool valid;
    size_t compared, same, firstDifference; // firstDifference is only set if some differ
    int firstMode, mode;
};

// Call this when an attempt ends.
inline Result endAttempt() {
    Result result{g_firstDone && g_step >= MIN_STEPS, std::min(g_step, g_first.size()),
        g_same, g_firstDifference, g_firstMode, g_mode};
    if (!g_firstDone) {
        g_firstDone = g_first.size() >= MIN_STEPS;
        if (g_firstDone) g_firstMode = g_mode;
        else g_first.clear();
    }
    g_mode = 0;
    g_step = g_same = 0;
    g_different = false;
    return result;
}

inline char const* modeName(int mode) {
    return mode == 1 ? "delay OFF" : mode == 2 ? "delay ON" : "delay switched halfway";
}

} // namespace delay
