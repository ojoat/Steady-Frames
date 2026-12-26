/*
 * Finds hot spots inside the game's own functions.
 *
 * A second thread looks at the game thread about 2000 times per second and
 * notes which instruction it is on. Slow code shows up in more samples.
 * Nothing in the game is changed, but sampling itself costs a little speed.
 *
 * It's a developer tool, and it's off: it only runs if DEEP_PROFILE in overlay.cpp is
 * set to true before building. The results go to profile-<number>.txt in the folder
 * where Geode keeps this mod's saved data.
 */
#pragma once

#include <string>
#include <vector>

namespace sampler {
    // Call from the game thread. `job` is the number of the job being timed.
    void start(int const* job);
    // Finish a frame. speed: 0 fast, 1 slow, 2 very slow, IGNORE to discard it.
    constexpr int IGNORE_FRAME = 255;
    void endFrame(int speed);
    // Stop and write the results. Returns the file's path, or "" if there are none.
    std::string stopAndSave(std::string const& level, std::vector<std::string> const& jobNames);
}
