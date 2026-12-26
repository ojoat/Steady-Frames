/*
 * Speeds up passing an object's detail color on to its sprites.
 *
 * The game does this for every object on screen, every step, even if the color
 * is the same. Most of that time is spent waiting for memory, so this version:
 *  - asks for the next objects' sprites early, while still working on this one
 *  - remembers which types are sprites, instead of a slow check for every child
 *  - doesn't call setColor on a sprite that already has the color
 *
 * An object can have a separate sprite for its detail color, and that sprite can have
 * more sprites inside it, its children. All of them have to get the color.
 *
 * Offsets used here (move_objects.hpp explains what an offset is):
 *
 *   In a game object                      In a sprite
 *   0x37a  what kind of color it had      0xd0         list of its children (a CCArray)
 *   0x380  its detail color sprite        0x140        the part that handles colors
 *                                         0x14d-0x14f  its color: red, green, blue
 *                                         0x17a        it has children
 */
#pragma once

#include "move_objects.hpp"

#include <cstdint>
#include <cstring>

namespace fast_color {

using fast_move::at;
using SetColor = void (*)(void* colorPart, uint8_t const* color);
using SetChildColor = void (*)(void* sprite, uint8_t const* color);
using ToSprite = void* (*)(void* child); // dynamic_cast<CCSprite*>: null if it isn't one

// Set once, at the start.
inline ToSprite g_toSprite = nullptr;
inline SetColor g_setColor = nullptr;           // CCSprite::setColor
inline SetChildColor g_setChildColor = nullptr; // CCSprite::setChildColor

// The objects the game is about to go through, in order.
inline void** g_list = nullptr;
inline int g_count = 0;
inline int g_position = 0;

inline void startList(void** objects, int count) {
    g_list = objects;
    g_count = count;
    g_position = 0;
}

// ---------------------------------------------------------------- Asking for memory early

inline void prefetch(void const* pointer, int offset) {
    _mm_prefetch(static_cast<char const*>(pointer) + offset, _MM_HINT_T0);
}

// Finding a child takes several pointers in a row, and each can only be followed
// once the one before it has arrived. So every step is done for a different
// object: the further away the object, the earlier the step. For one object, it goes:
// object (16 ahead) -> sprite (12) -> list of children (9, 7, 5) -> children (3).
inline void lookAhead(int i) {
    auto spriteOf = [](int index) -> void* {
        return index < g_count ? at<void*>(g_list[index], 0x380) : nullptr;
    };
    auto arrayOf = [&](int index) -> void* {
        void* sprite = spriteOf(index);
        return sprite && at<bool>(sprite, 0x17a) ? at<void*>(sprite, 0xd0) : nullptr;
    };
    if (i + 16 < g_count) {
        for (int offset : {0x0, 0x140, 0x290, 0x2f0, 0x370, 0x3f8, 0x410, 0x450, 0x4b8, 0x530}) {
            prefetch(g_list[i + 16], offset);
        }
    }
    if (void* sprite = spriteOf(i + 12)) {
        for (int offset : {0x0, 0xd0, 0x140, 0x179}) prefetch(sprite, offset);
    }
    if (void* array = arrayOf(i + 9)) prefetch(array, 0x38);
    if (void* array = arrayOf(i + 7)) prefetch(at<void*>(array, 0x38), 0);
    if (void* array = arrayOf(i + 5)) {
        void* data = at<void*>(array, 0x38);
        if (at<unsigned>(data, 0) > 0) prefetch(at<void*>(data, 0x10), 0);
    }
    if (void* array = arrayOf(i + 3)) {
        void* data = at<void*>(array, 0x38);
        unsigned count = at<unsigned>(data, 0);
        void** children = at<void**>(data, 0x10);
        for (unsigned k = 0; k < count && k < 8 && children[k]; k++) {
            for (int offset : {0x0, 0xd0, 0x140, 0x179}) prefetch(children[k], offset);
        }
    }
}

// ---------------------------------------------------------------- Is it a sprite?

// The answer only depends on the type, and every object starts with a pointer
// to its type's function table. So one real check per type is enough.
inline void* toSprite(void* child) {
    struct Known { void* type; intptr_t offset; bool isSprite; };
    static Known known[64]{};
    void* type = at<void*>(child, 0);
    Known& k = known[(reinterpret_cast<uintptr_t>(type) >> 4) % 64];
    if (k.type != type) {
        char* sprite = static_cast<char*>(g_toSprite(child));
        k = {type, sprite ? sprite - static_cast<char*>(child) : 0, sprite != nullptr};
    }
    return k.isSprite ? static_cast<char*>(child) + k.offset : nullptr;
}

// ---------------------------------------------------------------- The replacements

// Does the same as the game's setChildColor. `template <bool LOOK_AHEAD>` makes a
// separate copy of the function for true and for false, so the choice costs no time.
template <bool LOOK_AHEAD>
void setChildColorImpl(void* object, uint8_t const* color) {
    if constexpr (LOOK_AHEAD) {
        // Usually it's the next object. Some objects are never passed to us.
        for (int i = g_position; i < g_count && i < g_position + 64; i++) {
            if (g_list[i] != object) continue;
            for (int k = g_position; k <= i; k++) lookAhead(k);
            g_position = i + 1;
            break;
        }
    }

    void* sprite = at<void*>(object, 0x380);
    if (!sprite) return;
    // Black is remembered in a special way: 1 the first time, then 2, 1, 2...
    // Any other color is 0. This is the game's own rule, copied exactly.
    bool black = !color[0] && !color[1] && !color[2];
    auto& state = at<uint16_t>(object, 0x37a);
    state = black ? (state == 1 ? 2 : 1) : 0;
    at<SetColor*>(sprite, 0x140)[0](static_cast<char*>(sprite) + 0x140, color);

    sprite = at<void*>(object, 0x380);
    auto setChildren = at<SetChildColor*>(sprite, 0)[0x3b0 / 8];
    // This type of sprite has its own way to color its children, so use that.
    if (setChildren != g_setChildColor) return setChildren(sprite, color);

    if (!at<bool>(sprite, 0x17a)) return; // has no children
    void* array = at<void*>(sprite, 0xd0);
    if (!array) return;
    void* data = at<void*>(array, 0x38);
    unsigned count = at<unsigned>(data, 0);
    void** children = at<void**>(data, 0x10);
    for (unsigned i = 0; i < count && children[i]; i++) {
        void* child = toSprite(children[i]);
        if (!child) continue;
        auto setColor = at<SetColor*>(child, 0x140)[0];
        if (setColor == g_setColor && at<uint8_t>(child, 0x14d) == color[0]
            && at<uint8_t>(child, 0x14e) == color[1] && at<uint8_t>(child, 0x14f) == color[2]) {
            continue; // CCSprite::setColor does nothing in this case
        }
        setColor(static_cast<char*>(child) + 0x140, color);
    }
}

// The complete replacement for GameObject::setChildColor.
inline void setChildColor(void* object, uint8_t const* color) { setChildColorImpl<true>(object, color); }

// ---------------------------------------------------------------- Is it safe?

// If the game was updated or another mod changed these functions, leave them alone.
// The numbers are the first bytes of each original function, as machine code.
inline bool isNormal(void const* gameSetChildColor) {
    constexpr uint8_t game[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xf9, 0x48, 0x8b, 0xda};
    constexpr uint8_t setColor[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x0f, 0xb6, 0x02, 0x48, 0x8b, 0xd9, 0x38, 0x41, 0x0d};
    constexpr uint8_t setChildren[] = {0x40, 0x56, 0x48, 0x83, 0xec, 0x30, 0x80, 0xb9, 0x7a, 0x01, 0x00, 0x00, 0x00};
    return std::memcmp(gameSetChildColor, game, sizeof(game)) == 0
        && std::memcmp(reinterpret_cast<void*>(g_setColor), setColor, sizeof(setColor)) == 0
        && std::memcmp(reinterpret_cast<void*>(g_setChildColor), setChildren, sizeof(setChildren)) == 0;
}

} // namespace fast_color
