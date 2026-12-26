/*
 * A faster copy of GJBaseGameLayer::moveObjects, the loop behind move triggers.
 *
 * It does the same math in the same order as the game. The only addition is
 * prefetching: asking for the memory of upcoming objects early, so the CPU
 * doesn't have to stop and wait for RAM at every object.
 *
 * The offsets are for GD 2.2091 on Windows ONLY. They were read from the game's
 * machine code, and mod.json only allows the mod to load on that version.
 *
 * An offset is a number of bytes from the start of an object, like a field of a C
 * struct without its name. These are used in this file and others:
 *
 *   In a game object                        In the layer (the level)
 *   0x278, 0x27c  its section, x and y      0x3e0         number of the physics step
 *   0x2c8         don't move it sideways    0x37a0, 0x37a4  position -> section, x and y
 *   0x351, 0x352  its position changed      0x3824        counter of moved objects
 *   0x368, 0x369  its rectangle is out of date
 *   0x3b8, 0x3c0  its position, x and y     In a CCArray (the game's list type)
 *   0x4d0, 0x4d4  position before the step  0x38          pointer to the inner struct, with
 *   0x4dc         last step it moved in                   the count at 0 and the list at 0x10
 *   0x512         it's only decoration
 */
#pragma once

#include <cstdint>
#include <xmmintrin.h>

namespace fast_move {

// How many objects to look ahead.
constexpr unsigned LOOK_AHEAD = 8; // 6 to 24 all measured about the same

// The value of type T stored `offset` bytes into an object.
// In C: *(T*)((char*)object + offset)
// For example, at<double>(object, 0x3b8) is the object's x position.
template <class T>
T& at(void* object, int offset) {
    return *reinterpret_cast<T*>(static_cast<char*>(object) + offset);
}

// Memory arrives in blocks of 64 bytes. These offsets touch every block that
// the loop and the game's updateObjectSection use.
inline void prefetchObject(void* object) {
    auto p = static_cast<char const*>(object);
    for (int offset : {0x278, 0x2c8, 0x351, 0x3b8, 0x3c0, 0x4d0, 0x4dc, 0x512}) {
        _mm_prefetch(p + offset, _MM_HINT_T0); // only a hint: can't crash or change data
    }
}

// Moves one object, without updating which map section it's in.
inline void moveOne(void* object, int step, double dx, double dy) {
    // The first time an object moves in a step, remember where it was.
    if (!at<bool>(object, 0x512) && at<int>(object, 0x4dc) != step) {
        at<float>(object, 0x4d0) = static_cast<float>(at<double>(object, 0x3b8));
        at<float>(object, 0x4d4) = static_cast<float>(at<double>(object, 0x3c0));
        at<int>(object, 0x4dc) = step;
        at<uint16_t>(object, 0x368) = 0x101; // two bools, both set to true
    }
    if (dx != 0.0 && !at<bool>(object, 0x2c8)) at<double>(object, 0x3b8) += dx;
    if (dy != 0.0) at<double>(object, 0x3c0) += dy;
    at<uint16_t>(object, 0x351) = 0x101; // position changed: two more bools
}

// Virtual functions are called through a table of function pointers, which the
// first 8 bytes of the layer point to. Each pointer is 8 bytes, so the function at
// offset 0x4c0 of the table is number 0x4c0 / 8. This one is updateObjectSection: it
// moves an object to another section's list if it left its old section.
using UpdateSection = void (*)(void* layer, void* object);
inline UpdateSection sectionFunction(void* layer) {
    return at<UpdateSection*>(layer, 0)[0x4c0 / 8];
}

// Everything in moveObjects' loop. `objects` may end early with a null pointer.
inline void moveLoop(void* layer, void** objects, unsigned count, double dx, double dy) {
    // Get the first few on their way before starting.
    for (unsigned i = 0; i < count && i < LOOK_AHEAD; i++) prefetchObject(objects[i]);

    for (unsigned i = 0; i < count; i++) {
        if (i + LOOK_AHEAD < count) prefetchObject(objects[i + LOOK_AHEAD]);
        if (!objects[i]) break;
        moveOne(objects[i], at<int>(layer, 0x3e0), dx, dy);
        sectionFunction(layer)(layer, objects[i]);
    }
}

// The complete replacement for moveObjects. `array` is a CCArray.
inline void moveObjects(void* layer, void* array, double dx, double dy) {
    if (!array) return;
    void* data = at<void*>(array, 0x38);      // the CCArray's inner ccArray struct
    unsigned count = at<unsigned>(data, 0);
    at<int>(layer, 0x3824) += count;          // the game's own moved-objects counter
    if (count > 0) moveLoop(layer, at<void**>(data, 0x10), count, dx, dy);

    // The game calls this function from the same table when a group is done.
    using AfterMove = void (*)(void* layer, void* array);
    at<AfterMove*>(layer, 0)[0x4c8 / 8](layer, array);
}

} // namespace fast_move
