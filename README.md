# NoCubesLite

Smooth, rounded terrain for **Minecraft Bedrock on Android**, as a native mod for
[LeviLauncher](https://github.com/LiteLDev/LeviLauncher-Android). Inspired by the Java mod
[NoCubes](https://github.com/Cadiboo/NoCubes) by Cadiboo. It is a fresh C++ implementation, not a
port: no NoCubes code is used.

> **Status: first prototype. It has never been run in the game yet.** Expect to iterate. See
> "If something looks wrong" below.

## What it does

Hills, cliffs, caves and shorelines lose their cube shape. Grass, dirt, stone, sand, ores, netherrack
and similar natural blocks are rounded off. Everything else (planks, bricks, glass, leaves, plants,
water, your buildings) stays exactly as it is.

**Visual only.** You still collide with the original cubes, so on a slope you may sink into the ground
or hover slightly. On Bedrock the server decides collisions, so a client mod cannot change them.

## How it works

NoCubes replaces the game's chunk mesh with a Surface Nets mesh. This mod gets the same result more
cheaply: Minecraft builds its normal cube mesh, and then the mod moves each corner of that mesh to
where Surface Nets would put it (the average of the points where the surface crosses the 2x2x2 blocks
around the corner). Because a corner only depends on its own surroundings, neighbouring faces and
chunks always agree, so there are no cracks, and the game keeps its textures, lighting and ambient
occlusion. `src/modules/terrain/smooth.hpp` has the math (with tests described below),
`src/modules/terrain/nocubes.cpp` has the game hooks.

Corners that touch a solid block that must stay a cube (planks, bricks, ...) are not moved, so
terrain meets your buildings flush instead of leaving gaps.

## Requirements

- Android 9+, arm64
- [LeviLauncher](https://github.com/LiteLDev/LeviLauncher-Android) and a legitimate copy of Minecraft Bedrock
- A Minecraft version that matches `src/sdk/memory/Signatures.cpp` and the offsets in
  `include/bedrocktools/sdk/offsets/` (see `minecraft_versions` in `levimod.json`)

It does not work without LeviLauncher.

## Build on GitHub

1. Create a GitHub repository and push this folder to it.
2. Open the **Actions** tab. The **Build** workflow starts by itself (the first run is slow).
3. When it is green, download the artifact **NoCubesLite-levipack** and unzip it.
4. In LeviLauncher import `NoCubesLite.levipack`, enable it, and start Minecraft through LeviLauncher.

Push a tag such as `v0.1.0` to also get a Release page with the files attached.

## Settings (LeviLauncher mod menu)

| Setting | Meaning |
| --- | --- |
| Smooth Stone | stone, andesite, diorite, granite, deepslate, tuff, calcite, ores |
| Smooth Soil | grass, dirt, podzol, mycelium, mud, clay, gravel, snow |
| Smooth Sand | sand, sandstone, terracotta |
| Smooth Nether | netherrack, soul sand/soil, end stone, nylium, basalt, blackstone |
| Strength | 1 = fully smooth, lower keeps some of the cube shape |

Changing a setting rebuilds the loaded chunks, which can stutter for a moment.

## If something looks wrong

This is hooked into the game's chunk builder, so please report what you see. Useful details: the
Minecraft version, a screenshot, and whether the game crashed (and the LeviLauncher log if so).

- **Nothing changes:** hooks did not install. The signatures probably do not match your Minecraft version.
- **Some blocks stay cubic (for example grass):** the game uses a different tessellation path for them;
  that needs a fix in `pipelineDetour` in `nocubes.cpp`.
- **Holes or flickering:** the mesh was edited in a way the game did not expect; tell me where it happens.
- **Lag while loading chunks:** try turning off groups you do not need.
- **Crash:** turn the mod off in the LeviLauncher mod list, then send the log.

## Not included yet

Smooth collisions (not possible client-side), other meshers (Marching Cubes, chamfer), a block list
you can edit, smoothing of leaves and ice, and a level-of-detail option.

## Tests

The smoothing math has a standalone test (flat ground stays flat, a single block rounds off, corners
never move more than half a block, blocks that must stay cubes pin their corners). Run: `g++ -std=c++20 tests/smooth_test.cpp -o t && ./t`. It builds with any
C++20 compiler and does not need the game.

## Credits and license

MIT. The runtime and SDK are derived from [BedrockTools](https://github.com/QYCottage/BedrockTools)
(MIT, RadiantByte / MrPokeG). Idea from NoCubes by Cadiboo (LGPL-3.0); none of its code is used.
Not affiliated with Mojang, Microsoft or the projects above.
