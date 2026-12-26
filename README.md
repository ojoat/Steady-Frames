# Steady Frames

A [Geode](https://geode-sdk.org/) mod for Geometry Dash that reduces slow frames in levels with lots of objects.

**Windows only.** It's made for Geometry Dash 2.2091 and Geode 6.1.0. It relies on details of the Windows version of the game, so it can't be built for Mac, iOS or Android as it is.

## What it does

In a level with hundreds of thousands of objects, the game has a lot of work to do every time it updates the level's movement (a "physics step"). When all that work lands in one frame, that frame is slow. The mod does the same work faster, or spreads it out:

- **Fast moves:** move triggers can move thousands of objects at once. The mod splits big groups across several CPU cores, and asks for each object's data early, so the CPU waits less for memory.
- **Fast search:** in every physics step, the game goes through all objects near the screen to find the visible ones. Several CPU cores first pick out the ones that are certainly off screen, so the game can skip them.
- **Delayed update:** normally one frame does both the physics and the update of the objects on screen, and the next frame has little to do. The mod moves the object update to that next frame. The downside is that moving objects and colors can appear one frame late.
- **Fast colors:** passes colors on to sprites faster. It's off by default, because it made no clear difference in the game.

It also has a performance overlay, and it can write a performance summary to the log when you leave a level. The log stays on your PC: the mod doesn't send anything anywhere.

If the game's code isn't what the mod expects, for example because another mod changed it, fast search and fast colors turn themselves off, and fast moves stops using several cores.

## Keys

| Key | What it switches | At the start |
| --- | --- | --- |
| F4 | Fast moves | On |
| F5 | Fast search (needs fast moves) | On |
| F6 | Delayed update | On |
| F7 | Fast colors (needs fast moves) | Off |
| F8 | Performance overlay | Hidden |
| F9 | Performance logs | Off |

You can change the keys in the mod's settings. The switches go back to the values above when you restart the game.

The settings also have **Check the fast search**, which is only for testing and makes the game slower.

## Testing

The mod was tested in the game on one PC, on 24 and 25 December 2026. The performance summaries cover 82 recorded runs in 9 levels, with 78,954 to 312,339 objects. Most levels were played with features on and off to compare them.

Two built-in checks look for mistakes:

- **Does fast search ever hide something it shouldn't?** In check mode, the game does its own full search and the mod compares the answers. In 2 levels, with about 157 million comparisons, there were 0 differences.
- **Does the delayed update change the physics?** The mod compares the player's position and vertical speed in every physics step with an earlier attempt without the delay. In 6 of 8 comparisons, every step was exactly the same. The other 2 were both in the level Orbit. There, attempts without the delay also differed from each other, so that level can't show whether the delay matters.

## Results

These are single runs on one PC, with an FPS limit of 940 and V-Sync off. They were measured during development, shortly before the final 1.0.0 build. "Off" means F4 and F6 were both off, and "on" means the default switches. "1% low" is the frame rate during the slowest 1% of frames.

| Level | Objects | Average FPS, off → on | 1% low, off → on | Frames under 480 FPS, off → on |
| --- | --- | --- | --- | --- |
| andromeda (1st run on) | 180,185 | 518 → 654 | 192 → 277 | 43.2% → 15.4% |
| andromeda (2nd run on) | 180,185 | 518 → 636 | 192 → 258 | 43.2% → 17.5% |
| Spectre | 300,247 | 711 → 787 | 242 → 296 | 23.0% → 6.4% |
| Thinking Space II | 140,210 | 569 → 616 | **192 → 105 (worse)** | 35.4% → 11.4% |

So it doesn't help everywhere: in Thinking Space II the average got better, but the very slowest frames got slower. Results on other PCs and levels will differ.

The laptop used has an Intel Core Ultra 7 255H (16 cores, 16 threads), an NVIDIA GeForce RTX 5070 Laptop GPU (8 GB) and 32 GB of DDR5 memory (5600 MT/s).

## How to build it

You need:

- Windows, with Geometry Dash 2.2091 and Geode installed
- Visual Studio or its Build Tools, with "Desktop development with C++"
- [CMake](https://cmake.org/) 3.21 or newer
- [Git](https://git-scm.com/)
- the [Geode CLI and Geode SDK](https://docs.geode-sdk.org/getting-started/) (SDK version 6.1.0)

Close Geometry Dash first, because building also installs the mod into the game. Then run this in PowerShell, from the project folder, with your own path to the Geode SDK:

```powershell
$env:GEODE_SDK = 'C:\path\to\geode-sdk'
cmake -B build -A x64
cmake --build build --config Release
```

The finished mod is `build\ojoat.steady-frames.geode`. The download on the Releases page is the same kind of file with a shorter name.

## Credits

The code was written by Claude (Anthropic) Opus 5.6.

The mod is made with the [Geode SDK](https://github.com/geode-sdk/geode), and the project setup is based on [Geode's mod template](https://github.com/geode-sdk/template-mods) (Boost Software License 1.0).

This is an unofficial fan project. It isn't made or approved by RobTop Games or the Geode team.

## License

[MIT](LICENSE): you can use, change and share this, as long as you keep the copyright notice.
