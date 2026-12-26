/*
 * Counts work the game does that nobody would notice if it was skipped.
 * It only reads the game's data, and never changes it.
 *
 * About twice a second it looks closely at one physics step. That is slow, so
 * those frames are left out of the timings.
 *
 * The results are only written to the log. They show which work is worth speeding up,
 * and nothing in the mod depends on them. The offsets are explained at the top of
 * move_objects.hpp and fast_search.hpp.
 */
#pragma once

#include "move_objects.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace waste {

using fast_move::at;

inline int g_stepNumber = 0;
inline bool g_look = false; // look closely at this step?

// Call at the start of every physics step. Returns true if it's a closer look.
inline bool startStep(bool playing) {
    g_look = playing && ++g_stepNumber % 100 == 0;
    return g_look;
}

// ---------------------------------------------------------------- Moved decoration

// Added up over all the steps that were looked at.
struct Moves {
    long long steps = 0, objects = 0;
    long long decoration = 0;     // only there to look nice
    long long decorationOff = 0;  // decoration that is toggled off
    long long decorationOut = 0;  // decoration outside the area the game draws
    long long decorationFar = 0;  // ... and at least FAR_SECTIONS away from it
    long long canWait = 0;        // far away or toggled off
    long long inWaitingGroups = 0; // in groups where EVERY object can wait
};
inline Moves g_moves;

constexpr int FAR_SECTIONS = 5; // a section is about 100 units, or 3 blocks

// How many sections away from the drawn area the object is. 0 = inside it.
inline int sectionsAway(void* layer, void* object) {
    int x = at<int>(object, 0x278), y = at<int>(object, 0x27c);
    int away = std::max(at<int>(layer, 0x316c) - x, x - at<int>(layer, 0x3170));
    away = std::max(away, std::max(at<int>(layer, 0x3174) - y, y - at<int>(layer, 0x3178)));
    return std::max(away, 0);
}

// Call before a group moves. isDecoration is a function: (object) -> bool.
template <class IsDecoration>
void countMove(void* layer, void** objects, unsigned count, IsDecoration isDecoration) {
    long long total = 0, waiting = 0;
    for (unsigned i = 0; i < count && objects[i]; i++) {
        void* object = objects[i];
        total++;
        if (!isDecoration(object)) continue;
        bool off = at<bool>(object, 0x28e);
        int away = sectionsAway(layer, object);
        g_moves.decoration++;
        g_moves.decorationOff += off;
        g_moves.decorationOut += away > 0;
        g_moves.decorationFar += away >= FAR_SECTIONS;
        waiting += off || away >= FAR_SECTIONS;
    }
    g_moves.objects += total;
    g_moves.canWait += waiting;
    if (waiting == total) g_moves.inWaitingGroups += total;
}

// ---------------------------------------------------------------- Visibility

// What the game's visibility work did, and how much of it changed nothing.
struct Visibility {
    long long steps = 0;
    long long checked = 0;  // objects in the sections around the screen
    long long handled = 0;  // objects that visibility then updated
    long long turnedOn = 0; // that just came on screen
    long long sameColor = 0, sameOpacity = 0, samePlace = 0;
    long long sameLook = 0;  // all three
    long long sameBytes = 0; // not one byte of the object changed
};
inline Visibility g_visibility;

// Objects in the sections that visibility searches.
inline long long objectsInSections(void* layer) {
    // Each level is a std::vector, which starts with pointers to its first
    // element and to just past its last one.
    struct Vector { char* first; char* last; char* end; };
    auto& columns = at<Vector>(layer, 0x3740); // vector of (pointer to vector of int)
    long long total = 0;
    long long columnCount = (columns.last - columns.first) / 8;
    for (long long x = std::max(at<int>(layer, 0x316c), 0); x <= at<int>(layer, 0x3170) && x < columnCount; x++) {
        auto sizes = reinterpret_cast<Vector**>(columns.first)[x];
        if (!sizes) continue;
        long long rowCount = (sizes->last - sizes->first) / 4;
        for (long long y = std::max(at<int>(layer, 0x3174), 0); y <= at<int>(layer, 0x3178) && y < rowCount; y++) {
            total += reinterpret_cast<int*>(sizes->first)[y];
        }
    }
    return total;
}

// A copy of the start of every object, to see if anything at all changed.
constexpr size_t OBJECT_BYTES = 0x548;
inline std::vector<char> g_copies;

inline void copyObjects(void** objects, int count) {
    g_copies.resize(count * OBJECT_BYTES);
    for (int i = 0; i < count; i++) std::memcpy(&g_copies[i * OBJECT_BYTES], objects[i], OBJECT_BYTES);
}
inline bool sameBytes(void* object, int i) {
    return std::memcmp(&g_copies[i * OBJECT_BYTES], object, OBJECT_BYTES) == 0;
}

} // namespace waste
