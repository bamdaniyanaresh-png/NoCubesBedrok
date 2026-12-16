#pragma once

#include <cstdint>

// Surface Nets, expressed as "move the corners of the cube mesh".
//
// Every corner of a block lies at the centre of a "dual cell": the 2x2x2 group of blocks that touch
// that corner. Surface Nets puts one mesh vertex in each dual cell, at the average of the points
// where the surface crosses the cell's edges. The faces Minecraft already emits between a solid and a
// non-solid block are exactly the quads Surface Nets would build around those same crossings.
// So moving each corner to its Surface Nets position turns the blocky mesh into the smooth mesh,
// and because the new position only depends on the corner itself, neighbouring faces, blocks and
// chunks always agree on it: no cracks, and the game keeps its own textures and lighting.
namespace nocubes {

enum class Cell : std::uint8_t {
    Air,      // nothing the terrain would be made of (air, water, plants, leaves, glass, ...)
    Smooth,   // a block that should be smoothed
    Hard,     // a solid block that must stay a cube (planks, stone bricks, ...)
    Unknown,  // not loaded yet
};

struct Vec3 {
    float x, y, z;
};

// Where the block corner at (x, y, z) should go. `cellAt(bx, by, bz)` tells what the block at those
// coordinates is. Returns false when the corner should stay where it is.
template <class CellAt>
bool relaxCorner(int x, int y, int z, CellAt&& cellAt, float strength, Vec3& out) {
    bool solid[2][2][2];
    int count = 0;
    for (int dx = 0; dx < 2; ++dx) {
        for (int dy = 0; dy < 2; ++dy) {
            for (int dz = 0; dz < 2; ++dz) {
                const Cell cell = cellAt(x - 1 + dx, y - 1 + dy, z - 1 + dz);
                // Next to a block that has to stay a cube (or one we cannot see yet), the corner is
                // shared with that block's faces, so it must not move.
                if (cell == Cell::Hard || cell == Cell::Unknown) return false;
                solid[dx][dy][dz] = cell == Cell::Smooth;
                if (solid[dx][dy][dz]) ++count;
            }
        }
    }
    // Completely inside the ground or completely in the air: no surface passes through here.
    if (count == 0 || count == 8) return false;

    float sum[3] = {0.f, 0.f, 0.f};
    int crossings = 0;
    // Block centres sit at +-0.5 from the corner. An edge between two centres whose blocks differ is
    // crossed by the surface at its midpoint.
    for (int axis = 0; axis < 3; ++axis) {
        const int other1 = (axis + 1) % 3;
        const int other2 = (axis + 2) % 3;
        for (int u = 0; u < 2; ++u) {
            for (int v = 0; v < 2; ++v) {
                int from[3], to[3];
                from[axis] = 0; to[axis] = 1;
                from[other1] = to[other1] = u;
                from[other2] = to[other2] = v;
                if (solid[from[0]][from[1]][from[2]] == solid[to[0]][to[1]][to[2]]) continue;
                sum[other1] += u ? 0.5f : -0.5f;
                sum[other2] += v ? 0.5f : -0.5f;
                ++crossings;
            }
        }
    }
    if (crossings == 0) return false;

    const float scale = strength / static_cast<float>(crossings);
    out = {static_cast<float>(x) + sum[0] * scale, static_cast<float>(y) + sum[1] * scale,
           static_cast<float>(z) + sum[2] * scale};
    return true;
}

}  // namespace nocubes
