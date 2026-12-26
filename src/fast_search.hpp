/*
 * Speeds up the game's search for objects on screen.
 *
 * Every step, preUpdateVisibility goes through every object near the screen.
 * Most are off screen AND already switched off, so nothing happens to them.
 * Several CPU cores find those first. They are then hidden from the game's
 * search, which runs as usual on the rest and still makes every decision.
 *
 * If there is any doubt, an object is not hidden. That is only slower, not wrong.
 *
 * The order in every step (see preUpdateVisibility in overlay.cpp):
 *   find()    lists the objects near the screen, and marks what can be hidden
 *   hide()    points the game's section lists at shorter lists, without those objects
 *             (the game now does its own search)
 *   unhide()  puts the original lists back
 *
 * Offsets used here (move_objects.hpp explains what an offset is):
 *
 *   In a game object                         In the layer (the level)
 *   0x28e  toggled off by a trigger          0x1a8          camera zoom
 *   0x305  switched on (being drawn)         0x324          camera angle
 *   0x374  link to other objects             0x50c, 0x510   camera position, x and y
 *   0x388  always counts as on screen        0x316c-0x3178  sections searched in the last
 *   0x3ee  should be switched off                           step: left, right, bottom, top
 *                                            0x317c         this is the editor
 *                                            0x3698         the lists of objects per section
 *                                            0x3740         how many are in each list
 */
#pragma once

#include "move_objects.hpp"
#include "workers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fast_search {

using fast_move::at;

struct Vector { char* first; char* last; char* end; }; // how std::vector looks in memory
struct Rect { float x, y, width, height; };
using GetRect = Rect* (*)(void* object);

// One section's list, and what is needed to put it back after hiding.
struct Section {
    Vector* objects; // vector of object pointers
    int* count;      // how many of them are in use
    unsigned start;  // where they are in g_objects
    // What was there before hiding:
    Vector oldObjects;
    int oldCount;
    bool changed;
};

inline std::vector<Section> g_sections;
inline std::vector<void*> g_objects;  // every object near the screen
inline std::vector<uint8_t> g_hide;   // one per object: 1 = hide it
inline std::vector<void*> g_kept;     // the ones the game still gets to see
inline long long g_searched = 0, g_hidden = 0; // statistics

// The function that gives an object's rectangle. Different types of objects can have
// different ones, so it's looked up in the object's own function table.
inline GetRect rectFunction(void* object) { return at<GetRect*>(object, 0)[0x4b0 / 8]; }

// If another mod changed the game's function, leave everything to the game. These are
// the first bytes of the original function, as machine code.
inline bool isNormalFunction(GetRect function) {
    constexpr uint8_t expected[] = {
        0x40, 0x57, 0x48, 0x83, 0xec, 0x20, 0x80, 0xb9, 0x50, 0x03, 0x00, 0x00, 0x00,
        0x48, 0x8b, 0xf9,
    };
    return std::memcmp(reinterpret_cast<void*>(function), expected, sizeof(expected)) == 0;
}

// What the helper threads need to know. The same for all objects in one search.
struct Search {
    GetRect getRect;
    float left, right, bottom, top; // slightly bigger than what the camera sees
    bool onlyLook;                  // check mode: don't change the objects
    int firstX, lastX, firstY, lastY; // sections the game will certainly search
};

// Works out what the camera sees, rounded to the safe side.
inline bool findView(void* layer, float windowWidth, float windowHeight, Search& search) {
    float zoom = at<float>(layer, 0x1a8);
    if (at<bool>(layer, 0x317c) || !(zoom > 0.f)) return false; // the editor works differently
    float width = windowWidth / zoom, height = windowHeight / zoom;
    float x = at<float>(layer, 0x50c) + width / 2, y = at<float>(layer, 0x510) + height / 2;
    float halfWidth = width / 2, halfHeight = height / 2;
    if (float angle = at<float>(layer, 0x324); angle != 0.f) {
        // Tilted camera: the game uses the upright rectangle around the tilted one.
        float c = std::abs(std::cos(angle * 0.01745329f)), s = std::abs(std::sin(angle * 0.01745329f));
        float w = halfWidth, h = halfHeight;
        halfWidth = w * c + h * s;
        halfHeight = w * s + h * c;
    }
    constexpr float MARGIN = 5.f; // a block is 30
    search.left = x - halfWidth - MARGIN;
    search.right = x + halfWidth + MARGIN;
    search.bottom = y - halfHeight - MARGIN;
    search.top = y + halfHeight + MARGIN;

    // Asking for a rectangle has side effects, so never ask in a section that
    // the game won't search itself. Here, the safe side is inwards.
    auto section = [](float position, float scale) {
        return std::clamp(position, -1e6f, 1e6f) * scale;
    };
    float scaleX = at<float>(layer, 0x37a0), scaleY = at<float>(layer, 0x37a4);
    search.firstX = static_cast<int>(std::floor(section(search.left + 2 * MARGIN, scaleX))) - 1;
    search.lastX = static_cast<int>(std::ceil(section(search.right - 2 * MARGIN, scaleX))) + 1;
    search.firstY = static_cast<int>(std::floor(section(search.bottom + 2 * MARGIN, scaleY))) - 1;
    search.lastY = static_cast<int>(std::ceil(section(search.top - 2 * MARGIN, scaleY))) + 1;
    return true;
}

// The decision for one object. True only if the game's search would certainly do
// nothing with it: it's already off, and it's toggled off or outside the view.
inline bool canHide(void* object, Search const& search) {
    if (at<bool>(object, 0x305)) return false;   // switched on: the game may switch it off
    if (at<int>(object, 0x374) > 0) return false; // linked to other objects
    if (at<bool>(object, 0x28e)) return true;    // toggled off by a trigger
    if (at<bool>(object, 0x388)) return false;   // always counts as on screen
    if (at<bool>(object, 0x4c4)) return false;   // its rectangle isn't safe to calculate here
    if (rectFunction(object) != search.getRect) return false;
    // The game would ask for this too. The answer is kept inside the object.
    Rect const& r = *search.getRect(object);
    return r.x > search.right || r.x + r.width < search.left
        || r.y > search.top || r.y + r.height < search.bottom;
}

// Decides for objects start to end-1. Runs on several cores at once.
inline void searchPart(void const* data, unsigned start, unsigned end) {
    auto const& search = *static_cast<Search const*>(data);
    for (unsigned i = start; i < end; i++) {
        // Ask for the memory of a later object now, so it's there when we need it.
        if (i + 8 < g_objects.size()) {
            auto next = static_cast<char const*>(g_objects[i + 8]);
            for (int offset : {0x0, 0x28e, 0x305, 0x340, 0x374, 0x3b8, 0x3ee, 0x488, 0x4c4}) {
                _mm_prefetch(next + offset, _MM_HINT_T0);
            }
        }
        g_hide[i] = canHide(g_objects[i], search);
        // The game marks every object it doesn't list, so do the same.
        if (g_hide[i] && !search.onlyLook) at<bool>(g_objects[i], 0x3ee) = true;
    }
}

// Puts all objects near the screen in one list, g_objects, so they're easy to split.
// The game keeps them as columns of sections: sections[x][y] is a list of objects.
inline void collectSections(void* layer, Search const& search) {
    // Only sections that were searched in the last step AND will be in this one:
    // those are the ones the game fully updates. It gets the others untouched.
    auto& columns = at<Vector>(layer, 0x3698);
    auto& columnSizes = at<Vector>(layer, 0x3740);
    g_sections.clear();
    g_objects.clear();
    long long columnCount = std::min(columns.last - columns.first, columnSizes.last - columnSizes.first) / 8;
    int firstX = std::max({at<int>(layer, 0x316c), search.firstX, 0});
    int lastX = std::min(at<int>(layer, 0x3170), search.lastX);
    int firstY = std::max({at<int>(layer, 0x3174), search.firstY, 0});
    int lastY = std::min(at<int>(layer, 0x3178), search.lastY);
    for (long long x = firstX; x <= lastX && x < columnCount; x++) {
        auto rows = reinterpret_cast<Vector**>(columns.first)[x];
        auto sizes = reinterpret_cast<Vector**>(columnSizes.first)[x];
        if (!rows || !sizes) continue;
        long long rowCount = std::min((rows->last - rows->first) / 8, (sizes->last - sizes->first) / 4);
        for (long long y = firstY; y <= lastY && y < rowCount; y++) {
            auto section = reinterpret_cast<Vector**>(rows->first)[y];
            int* count = reinterpret_cast<int*>(sizes->first) + y;
            if (!section || *count <= 0) continue;
            auto objects = reinterpret_cast<void**>(section->first);
            g_sections.push_back({section, count, static_cast<unsigned>(g_objects.size())});
            g_objects.insert(g_objects.end(), objects, objects + *count);
        }
    }
}

// Finds what can be hidden. Returns false if everything should be left to the game.
inline bool find(void* layer, float windowWidth, float windowHeight, bool onlyLook) {
    if (workers::g_helpers == 0) return false;
    Search search{};
    if (!findView(layer, windowWidth, windowHeight, search)) return false;
    collectSections(layer, search);
    if (g_objects.size() < 512) return false; // not worth it
    search.getRect = rectFunction(g_objects[0]);
    search.onlyLook = onlyLook;
    if (!isNormalFunction(search.getRect)) return false;
    if (g_hide.size() < g_objects.size()) g_hide.resize(g_objects.size());
    workers::run(searchPart, &search, static_cast<unsigned>(g_objects.size()));
    if (!onlyLook) g_searched += g_objects.size();
    return true;
}

// Points each section at a shorter list, without the hidden objects. The game's own
// lists aren't changed, only which list it looks at.
inline void hide() {
    if (g_kept.size() < g_objects.size()) g_kept.resize(g_objects.size());
    void** next = g_kept.data();
    for (auto& s : g_sections) {
        void** first = next;
        for (unsigned i = s.start; i < s.start + *s.count; i++) {
            *next = g_objects[i];
            next += !g_hide[i]; // only move on if this one stays
        }
        int kept = static_cast<int>(next - first);
        s.changed = kept != *s.count;
        if (!s.changed) continue;
        g_hidden += *s.count - kept;
        s.oldObjects = *s.objects;
        s.oldCount = *s.count;
        *s.objects = {reinterpret_cast<char*>(first), reinterpret_cast<char*>(next), reinterpret_cast<char*>(next)};
        *s.count = kept;
    }
}

inline void unhide() {
    for (auto& s : g_sections) {
        if (!s.changed) continue;
        *s.objects = s.oldObjects;
        *s.count = s.oldCount;
        s.changed = false;
    }
}

// ---------------------------------------------------------------- Check mode

inline long long g_checkedSteps = 0, g_checkedObjects = 0, g_differences = 0;

// After the game's own, complete search: did it agree about every object that
// would have been hidden? Calls report(object) for each one it didn't.
template <class Report>
void compare(void** listed, int listedCount, void** interface_, int interfaceCount, Report report) {
    static std::vector<void*> sorted;
    sorted.assign(listed, listed + listedCount);
    std::sort(sorted.begin(), sorted.end());
    g_checkedSteps++;
    for (size_t i = 0; i < g_objects.size(); i++) {
        if (!g_hide[i]) continue;
        g_checkedObjects++;
        void* object = g_objects[i];
        bool wasListed = std::binary_search(sorted.begin(), sorted.end(), object);
        // Interface objects are also listed from somewhere else, even if hidden here.
        if (wasListed && std::find(interface_, interface_ + interfaceCount, object) != interface_ + interfaceCount) continue;
        if (wasListed || at<bool>(object, 0x305) || !at<bool>(object, 0x3ee)) {
            g_differences++;
            report(object);
        }
    }
}

} // namespace fast_search
