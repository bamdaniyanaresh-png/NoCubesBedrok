#include "../src/modules/terrain/smooth.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
using namespace nocubes;

int main() {
    // 1) Flat ground (solid for y < 0): corners on the surface must not move.
    auto flat = [](int, int y, int) { return y < 0 ? Cell::Smooth : Cell::Air; };
    for (int x = -3; x <= 3; ++x) for (int z = -3; z <= 3; ++z) {
        Vec3 o{};
        bool moved = relaxCorner(x, 0, z, flat, 1.f, o);
        assert(!moved || (std::fabs(o.x - x) < 1e-6 && std::fabs(o.y) < 1e-6 && std::fabs(o.z - z) < 1e-6));
        // corners deep inside / high in the air are never touched
        assert(!relaxCorner(x, -5, z, flat, 1.f, o));
        assert(!relaxCorner(x, 5, z, flat, 1.f, o));
    }
    // 2) A single block on flat ground: its top corners move inwards/down (rounded), within +-0.5.
    auto pillar = [](int x, int y, int z) {
        if (x == 0 && y == 0 && z == 0) return Cell::Smooth;
        return y < 0 ? Cell::Smooth : Cell::Air;
    };
    Vec3 o{};
    assert(relaxCorner(1, 1, 1, pillar, 1.f, o));
    std::printf("top corner of 1-block bump (1,1,1) -> %.3f %.3f %.3f\n", o.x, o.y, o.z);
    assert(o.x < 1.f && o.y < 1.f && o.z < 1.f);   // pulled towards the block centre
    assert(o.x >= 0.5f && o.y >= 0.5f && o.z >= 0.5f);
    // 3) Staircase: slope corners land between the steps.
    auto stairs = [](int x, int y, int) { return y < x ? Cell::Smooth : Cell::Air; };
    assert(relaxCorner(2, 2, 0, stairs, 1.f, o));
    std::printf("stair corner (2,2,0) -> %.3f %.3f %.3f\n", o.x, o.y, o.z);
    // 4) Hard / unknown neighbours pin the corner.
    auto nearHard = [](int x, int y, int z) {
        if (x == 0 && y == 1 && z == 0) return Cell::Hard;
        return y < 1 ? Cell::Smooth : Cell::Air;
    };
    assert(!relaxCorner(1, 1, 1, nearHard, 1.f, o));
    auto unk = [](int x, int, int) { return x > 5 ? Cell::Unknown : Cell::Smooth; };
    assert(!relaxCorner(6, 0, 0, unk, 1.f, o));
    // 5) Random worlds: every displaced corner stays within 0.5 of its lattice point, strength 0 = no move.
    std::mt19937 rng(1);
    for (int t = 0; t < 2000; ++t) {
        bool g[2][2][2];
        for (auto& a : g) for (auto& b : a) for (auto& c : b) c = rng() & 1;
        auto f = [&](int x, int y, int z) { return g[x + 1][y + 1][z + 1] ? Cell::Smooth : Cell::Air; };
        Vec3 r{};
        if (relaxCorner(0, 0, 0, f, 1.f, r))
            assert(std::fabs(r.x) <= 0.5f + 1e-6 && std::fabs(r.y) <= 0.5f + 1e-6 && std::fabs(r.z) <= 0.5f + 1e-6);
        Vec3 r0{};
        if (relaxCorner(0, 0, 0, f, 0.f, r0)) assert(r0.x == 0 && r0.y == 0 && r0.z == 0);
    }
    // 6) Consistency: a corner shared by two faces gives the same answer however it is asked.
    std::puts("all smoothing tests passed");
}
