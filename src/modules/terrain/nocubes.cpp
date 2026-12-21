#include "nocubes.hpp"
#include "smooth.hpp"

#include "core/TerrainBuild.hpp"
#include "core/memory/Hooks.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/render/ChunkMesh.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>
#include <bedrocktools/sdk/client/ClientInstance.hpp>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {

using bedrocktools::sdk::field;
using Vec3Raw = bedrocktools::sdk::Vec3;
using BlockPosRaw = bedrocktools::sdk::BlockPos;

enum Group : std::uint8_t { kOther = 0, kStone, kSoil, kSand, kNether, kWood, kIce, kAir, kPartial, kSnowLayer };

using FaceFn = void (*)(void*, void*, const void*, const Vec3Raw*, const void*);
using BlockSourceGetBlockFn = const void* (*)(void*, const BlockPosRaw*, std::int32_t);
using BlockSourceIsSolidBlockingBlockFn = bool (*)(void*, const BlockPosRaw*);
using PipelineFn = bool (*)(const void*, bool);
using BlockGraphicsFn = const void* (*)(const void*);

using BiomeFn = void* (*)(void*, const void*);
using BiomeTempFn = float (*)(void*, void*, const void*);
using TextureFn = const void* (*)(const void*, const BlockPosRaw*, std::size_t, std::uint32_t);
using SetDirtyFn = void (*)(bedrocktools::sdk::RenderChunkCoordinator*, const BlockPosRaw*, const BlockPosRaw*, bool, bool, bool);
using ActorListFn = std::vector<void*> (*)(const void*);

std::atomic_bool g_enabled{false};   // whole module on
std::atomic_bool g_smooth{true};     // terrain smoothing on
std::atomic_bool g_snow{true};       // snow layer on
std::atomic_bool g_trail{true};      // footprints / trails on
std::atomic<float> g_snowScale{1.0f};
std::atomic<float> g_trailSpeed{0.5f};
BiomeFn g_getBiome = nullptr;
BiomeTempFn g_biomeTemp = nullptr;
TextureFn g_getTexture = nullptr;
SetDirtyFn g_setDirty = nullptr;
ActorListFn g_actorList = nullptr;
std::atomic<const void*> g_snowBlock{nullptr};       // minecraft:snow, once the game has shown us one
std::atomic<const void*> g_snowLayerBlock{nullptr};  // minecraft:snow_layer, fallback
std::atomic<const void*> g_snowTexture{nullptr};
std::atomic_bool g_rebuildPending{false};
std::atomic_bool g_group[7] = {{false}, {true}, {true}, {true}, {true}, {true}, {true}};  // indexed by Group
std::atomic<float> g_strength{1.0f};

BlockSourceGetBlockFn g_getBlock = nullptr;
BlockSourceIsSolidBlockingBlockFn g_isSolidBlocking = nullptr;
BlockGraphicsFn g_blockGraphics = nullptr;
PipelineFn g_pipelineOriginal = nullptr;
bedrocktools::hooks::Handle g_pipelineHook = nullptr;

struct FaceHook {
    bedrocktools::hooks::Handle handle = nullptr;
    FaceFn original = nullptr;
};
FaceHook g_faceHooks[6] = {};

// Diagnostics go to /sdcard/games/NoCubesLite/debug.txt so they can be read without any log viewer.
void dbg(const std::string& line) {
    static std::mutex mutex;
    static int written = 0;
    static std::string appFile;  // fallback inside the game's own folder, which it can always write to
    std::scoped_lock lock(mutex);
    if (written++ > 400) return;
    if (written == 1) {
        std::error_code ec;
        std::filesystem::create_directories("/sdcard/games/NoCubesLite", ec);
        if (FILE* cmd = std::fopen("/proc/self/cmdline", "r")) {
            char name[256] = {};
            std::fread(name, 1, sizeof(name) - 1, cmd);
            std::fclose(cmd);
            if (name[0]) appFile = std::string("/sdcard/Android/data/") + name + "/files/NoCubesLite_debug.txt";
        }
    }
    const char* mode = written == 1 ? "w" : "a";
    bool saved = false;
    if (FILE* f = std::fopen("/sdcard/games/NoCubesLite/debug.txt", mode)) {
        std::fputs(line.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
        saved = true;
    }
    if (!appFile.empty()) {
        if (FILE* f = std::fopen(appFile.c_str(), mode)) {
            std::fputs(line.c_str(), f);
            std::fputc('\n', f);
            std::fclose(f);
            saved = true;
        }
    }
    (void)saved;
}

// ---------------------------------------------------------------------------------------------
// What kind of block is this?

bool contains(const std::unordered_set<std::string_view>& set, std::string_view name) {
    return set.find(name) != set.end();
}

Group classifyName(std::string_view name) {
    constexpr std::string_view prefix = "minecraft:";
    if (!name.starts_with(prefix)) return kOther;
    name.remove_prefix(prefix.size());

    static const std::unordered_set<std::string_view> stone = {
        "stone", "andesite", "diorite", "granite", "deepslate", "tuff", "calcite", "dripstone_block",
    };
    static const std::unordered_set<std::string_view> soil = {
        "grass_block", "dirt", "coarse_dirt", "rooted_dirt", "dirt_with_roots", "podzol", "mycelium",
        "mud", "clay", "gravel", "snow",
    };
    static const std::unordered_set<std::string_view> sand = {
        "sand", "red_sand", "sandstone", "red_sandstone", "hardened_clay", "terracotta",
    };
    static const std::unordered_set<std::string_view> nether = {
        "netherrack", "soul_sand", "soul_soil", "end_stone", "crimson_nylium", "warped_nylium",
        "basalt", "blackstone",
    };

    static const std::unordered_set<std::string_view> wood = {
        "planks", "log", "log2", "wood", "bamboo_block", "stripped_bamboo_block", "bamboo_mosaic",
    };

    if (name == "air") return kAir;
    if (name == "snow_layer") return kSnowLayer;
    if (name == "ice" || name == "packed_ice" || name == "blue_ice" || name == "frosted_ice") return kIce;
    if (contains(wood, name) || name.ends_with("_planks") || name.ends_with("_log") || name.ends_with("_wood")
        || name.ends_with("_stem") || name.ends_with("_hyphae")) return kWood;
    if (contains(stone, name) || name.ends_with("_ore")) return kStone;
    if (contains(soil, name)) return kSoil;
    if (contains(sand, name) || name.ends_with("_terracotta")) return kSand;
    if (contains(nether, name)) return kNether;

    // Blocks that are not full cubes (or not solid) but still touch the terrain. They must hold the
    // corners they share with smooth blocks in place, otherwise gaps open up next to them.
    static const std::unordered_set<std::string_view> partial = {
        "glass", "leaves", "leaves2", "bed", "chest", "trapped_chest", "ender_chest", "ladder", "scaffolding",
        "glass_pane", "iron_bars", "chain", "lantern", "soul_lantern", "campfire", "soul_campfire", "hopper",
        "cauldron", "composter", "lectern", "bell", "grindstone", "stonecutter_block", "anvil", "enchanting_table",
        "brewing_stand", "flower_pot", "lightning_rod", "end_rod", "torch", "cake", "conduit", "sea_pickle",
    };
    if (contains(partial, name) || name.ends_with("_stairs") || name.ends_with("_slab") || name.ends_with("_door")
        || name.ends_with("_trapdoor") || name.ends_with("_fence") || name.ends_with("_fence_gate")
        || name.ends_with("_wall") || name.ends_with("_glass") || name.ends_with("_glass_pane")
        || name.ends_with("_leaves") || name.ends_with("_bed") || name.ends_with("_pane")
        || name.ends_with("_shulker_box") || name.ends_with("_sign") || name.ends_with("_button")
        || name.ends_with("_pressure_plate") || name.ends_with("_head") || name.ends_with("_candle")
        || name.ends_with("_banner") || name.ends_with("_wall_sign") || name.ends_with("_hanging_sign"))
        return kPartial;
    return kOther;
}

Group classify(const void* block) {
    thread_local std::unordered_map<const void*, Group> cache;
    const auto found = cache.find(block);
    if (found != cache.end()) return found->second;
    const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
    const Group group = (name.empty() || name.size() > 256) ? kOther : classifyName(name);
    if (name == "minecraft:snow") g_snowBlock.store(block, std::memory_order_release);
    else if (name == "minecraft:snow_layer") g_snowLayerBlock.store(block, std::memory_order_release);
    cache.emplace(block, group);
    return group;
}

bool smoothable(Group group) {
    return group >= kStone && group <= kIce && g_group[group].load(std::memory_order_relaxed);
}

nocubes::Cell cellAt(void* region, int x, int y, int z) {
    const BlockPosRaw pos = {x, y, z};
    const void* block = g_getBlock(region, &pos, 0);
    if (!block) return nocubes::Cell::Unknown;
    const Group group = classify(block);
    if (smoothable(group)) return nocubes::Cell::Smooth;
    if (group == kAir) return nocubes::Cell::Air;
    if (group == kSnowLayer) return nocubes::Cell::Air;  // the ground under it is smoothed like any other
    if (group == kPartial) return nocubes::Cell::Hard;
    // Anything else that is a full solid cube stays a cube; everything see-through counts as air.
    return g_isSolidBlocking(region, &pos) ? nocubes::Cell::Hard : nocubes::Cell::Air;
}

// ---------------------------------------------------------------------------------------------
// Moving the corners of the faces the game has just written.

struct Corner {
    bool moved = false;
    nocubes::Vec3 position{};
};

std::uint64_t cornerKey(int x, int y, int z) {
    constexpr std::uint64_t bias = 1u << 20;  // 21 bits per axis covers +-1,000,000 blocks
    constexpr std::uint64_t mask = (1u << 21) - 1;
    return ((static_cast<std::uint64_t>(x + bias) & mask) << 42) | ((static_cast<std::uint64_t>(y + bias) & mask) << 21)
         | (static_cast<std::uint64_t>(z + bias) & mask);
}

// One relaxed (smoothed) lattice corner, worked out once per chunk build and shared by every face.
const Corner& relaxedCornerAt(void* region, std::uint64_t serial, int x, int y, int z) {
    thread_local std::uint64_t cacheSerial = 0;
    thread_local std::unordered_map<std::uint64_t, Corner> cache;
    if (cacheSerial != serial) {
        cache.clear();
        cacheSerial = serial;
    }
    const auto key = cornerKey(x, y, z);
    auto found = cache.find(key);
    if (found == cache.end()) {
        Corner corner;
        const float strength = std::clamp(g_strength.load(std::memory_order_relaxed), 0.0f, 1.0f);
        corner.moved = nocubes::relaxCorner(
            x, y, z, [&](int bx, int by, int bz) { return cellAt(region, bx, by, bz); }, strength, corner.position);
        found = cache.emplace(key, corner).first;
    }
    return found->second;
}

void relaxNewVertices(void* blockTessellator, const bedrocktools::core::terrain::Build& build,
                      bedrocktools::sdk::MeshData& mesh, std::size_t first,
                      std::size_t last = std::numeric_limits<std::size_t>::max()) {
    auto positions = mesh.mutablePositions();
    if (first >= positions.size()) return;
    last = std::min(last, positions.size());
    void* region = field<void*>(blockTessellator, bedrocktools::sdk::offsets::BlockTessellator::mRegion);
    if (!region) return;

    const BlockPosRaw chunk = build.geometry->position();

    for (std::size_t index = first; index < last; ++index) {
        Vec3Raw& vertex = positions[index];
        const float worldX = vertex.x + static_cast<float>(chunk.x);
        const float worldY = vertex.y + static_cast<float>(chunk.y);
        const float worldZ = vertex.z + static_cast<float>(chunk.z);
        const int x = static_cast<int>(std::lround(worldX));
        const int y = static_cast<int>(std::lround(worldY));
        const int z = static_cast<int>(std::lround(worldZ));
        // Only corners that sit on the block grid. Inset or partial faces are left alone.
        constexpr float tolerance = 1.0e-3f;
        if (std::abs(worldX - static_cast<float>(x)) > tolerance || std::abs(worldY - static_cast<float>(y)) > tolerance
            || std::abs(worldZ - static_cast<float>(z)) > tolerance) continue;

        const Corner& corner = relaxedCornerAt(region, build.serial, x, y, z);
        if (!corner.moved) continue;
        vertex.x = corner.position.x - static_cast<float>(chunk.x);
        vertex.y = corner.position.y - static_cast<float>(chunk.y);
        vertex.z = corner.position.z - static_cast<float>(chunk.z);
    }
}


// ---------------------------------------------------------------------------------------------
// Snow layer: a thin, bumpy snow surface over the tops of blocks in cold biomes, with walls where the
// ground steps down, and a trampled path where players and mobs walk.

constexpr int kFaceUp = 1;

// A footprint is a stamp at a real position (not snapped to the block grid). Its dent is a round bowl,
// worked out per point on the snow, so the shape is round whatever the block grid looks like.
struct Stamp {
    float x = 0.0f;
    float z = 0.0f;
    int y = 0;
    float amount = 0.0f;
    int bucket = 0;
};

constexpr float kBowlRadius = 1.1f;
constexpr int kSub = 4;  // every snow face is cut into kSub x kSub pieces so bumps and dents can be round

std::mutex g_trampleMutex;
std::vector<Stamp> g_stamps;

// A copy of the stamps for the chunk build in progress, so a build never takes the lock per vertex.
const std::vector<Stamp>& stampSnapshot(std::uint64_t serial) {
    thread_local std::uint64_t snapshotSerial = 0;
    thread_local bool valid = false;
    thread_local std::vector<Stamp> snapshot;
    if (!valid || snapshotSerial != serial) {
        std::scoped_lock lock(g_trampleMutex);
        snapshot = g_stamps;
        snapshotSerial = serial;
        valid = true;
    }
    return snapshot;
}

float cornerNoise(int x, int z) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(z) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return static_cast<float>(h & 0xFFFFu) / 65535.0f;
}

// Soft value noise: random values on a grid, blended with a smooth curve.
float valueNoise(float x, float z) {
    const float fx = std::floor(x);
    const float fz = std::floor(z);
    const int ix = static_cast<int>(fx);
    const int iz = static_cast<int>(fz);
    float u = x - fx;
    float v = z - fz;
    u = u * u * (3.0f - 2.0f * u);
    v = v * v * (3.0f - 2.0f * v);
    const float a = cornerNoise(ix, iz) * (1.0f - u) + cornerNoise(ix + 1, iz) * u;
    const float b = cornerNoise(ix, iz + 1) * (1.0f - u) + cornerNoise(ix + 1, iz + 1) * u;
    return a * (1.0f - v) + b * v;
}

float trampleAt(const std::vector<Stamp>& stamps, float x, float z) {
    float depth = 0.0f;
    for (const Stamp& s : stamps) {
        const float dx = x - s.x;
        const float dz = z - s.z;
        if (std::abs(dx) >= kBowlRadius || std::abs(dz) >= kBowlRadius) continue;
        const float d = std::sqrt(dx * dx + dz * dz);
        const float t = std::clamp((kBowlRadius - d) / (kBowlRadius * 0.6f), 0.0f, 1.0f);
        depth = std::max(depth, s.amount * t * t * (3.0f - 2.0f * t));
    }
    return std::clamp(depth, 0.0f, 1.0f);
}

// The snow height at any point. It depends only on the point, never on which block asks, so
// neighbouring blocks always agree and no cracks can open between them.
float snowHeightAt(const std::vector<Stamp>& stamps, float x, float z, float* depthOut = nullptr,
                   float* hillOut = nullptr) {
    const float scale = std::clamp(g_snowScale.load(std::memory_order_relaxed), 0.1f, 5.0f);
    const float hill = valueNoise(x * 0.25f, z * 0.25f);
    const float noise = 0.85f * hill + 0.15f * valueNoise(x * 0.9f + 11.0f, z * 0.9f + 5.0f);
    const float height = (0.22f + 0.42f * noise) * scale;
    const float depth = trampleAt(stamps, x, z);
    if (depthOut) *depthOut = depth;
    if (hillOut) *hillOut = hill;
    return std::max(0.015f, height * (1.0f - 0.95f * depth));
}

// The game draws a real snow layer through the same face functions as every other block. Here we take
// that one flat face, ask the game for kSub x kSub copies of it, and bend every copy: the ground corners
// are blended across the face, soft hills are added, and footprints press round dents in.
// Because it is the real block, breaking the snow removes it, and nothing is drawn where there is none.
void emitSnowFace(int face, FaceFn original, void* tessellator, void* meshTessellator, const void* block,
                  const Vec3Raw* position, const void* texture, const bedrocktools::core::terrain::Build& build,
                  bool followGround) {
    auto& mesh = static_cast<bedrocktools::sdk::Tessellator*>(meshTessellator)->meshData();
    const std::size_t first = mesh.positions().size();
    original(tessellator, meshTessellator, block, position, texture);
    if (face == 0) return;  // the underside stays as it is
    if (mesh.positions().size() != first + 4) return;

    const BlockPosRaw chunk = build.geometry->position();
    const float cx0 = static_cast<float>(chunk.x);
    const float cy0 = static_cast<float>(chunk.y);
    const float cz0 = static_cast<float>(chunk.z);
    constexpr float tolerance = 1.0e-3f;

    Vec3Raw quad[4];
    std::uint32_t quadColor[4] = {};
    bedrocktools::sdk::Vec2 quadUv[4] = {};
    {
        auto positions = mesh.positions();
        auto colors = mesh.colors();
        auto uvs = mesh.textureUVs();
        if (colors.size() < first + 4 || uvs.size() < first + 4) return;
        for (int k = 0; k < 4; ++k) {
            quad[k] = positions[first + k];
            quadColor[k] = colors[first + k];
            quadUv[k] = uvs[first + k];
        }
    }

    float minX = quad[0].x, maxX = quad[0].x, minY = quad[0].y, maxY = quad[0].y, minZ = quad[0].z, maxZ = quad[0].z;
    for (int k = 1; k < 4; ++k) {
        minX = std::min(minX, quad[k].x); maxX = std::max(maxX, quad[k].x);
        minY = std::min(minY, quad[k].y); maxY = std::max(maxY, quad[k].y);
        minZ = std::min(minZ, quad[k].z); maxZ = std::max(maxZ, quad[k].z);
    }
    const bool up = face == kFaceUp;
    const bool spanX = maxX - minX > 0.5f;
    const bool spanZ = maxZ - minZ > 0.5f;
    if (up ? !(spanX && spanZ) : (spanX == spanZ)) return;

    const float worldMinY = minY + cy0;
    const float worldMaxY = maxY + cy0;
    const float cellY = up ? std::floor(worldMaxY - tolerance) : std::floor(worldMinY + tolerance);
    const float realHeight = worldMaxY - cellY;
    if (realHeight <= tolerance || realHeight > 1.0f + tolerance) return;
    const int floorY = static_cast<int>(cellY);

    const float fx = minX + cx0;
    const float fz = minZ + cz0;
    const int x0 = static_cast<int>(std::lround(fx));
    const int z0 = static_cast<int>(std::lround(fz));
    if (std::abs(fx - static_cast<float>(x0)) > tolerance || std::abs(fz - static_cast<float>(z0)) > tolerance) return;

    // Which of the four original corners is each vertex: a along the face, b across it (or up the wall).
    int ka[4], kb[4];
    int slot[2][2] = {{-1, -1}, {-1, -1}};
    const float midX = 0.5f * (minX + maxX), midY = 0.5f * (minY + maxY), midZ = 0.5f * (minZ + maxZ);
    for (int k = 0; k < 4; ++k) {
        if (up) {
            ka[k] = quad[k].x > midX ? 1 : 0;
            kb[k] = quad[k].z > midZ ? 1 : 0;
        } else {
            ka[k] = (spanX ? quad[k].x > midX : quad[k].z > midZ) ? 1 : 0;
            kb[k] = quad[k].y > midY ? 1 : 0;
        }
        if (slot[ka[k]][kb[k]] != -1) return;
        slot[ka[k]][kb[k]] = k;
    }

    const int na = kSub;
    const int nb = up ? kSub : 1;
    const int pieces = na * nb;
    for (int i = 1; i < pieces; ++i) original(tessellator, meshTessellator, block, position, texture);
    if (mesh.positions().size() != first + 4 * static_cast<std::size_t>(pieces)) return;

    void* region = field<void*>(tessellator, bedrocktools::sdk::offsets::BlockTessellator::mRegion);
    const auto& stamps = stampSnapshot(build.serial);

    // The ground corner under a lattice point of this face: smoothed if the ground is smoothed.
    auto ground = [&](int ix, int iz) {
        const int lx = x0 + (spanX ? ix : 0);
        const int lz = z0 + (spanZ ? iz : 0);
        Vec3Raw p{static_cast<float>(lx), cellY, static_cast<float>(lz)};
        if (followGround && region) {
            const Corner& corner = relaxedCornerAt(region, build.serial, lx, floorY, lz);
            if (corner.moved) p = {corner.position.x, corner.position.y, corner.position.z};
        }
        return p;
    };
    const Vec3Raw g00 = ground(0, 0), g10 = ground(1, 0), g01 = ground(0, 1), g11 = ground(1, 1);
    // The same corners one block higher. A snow surface at height h sits on the line between the two, so
    // where the ground beside it leans (a smoothed wall), the snow leans with it and touches it.
    auto lean = [&](int ix, int iz, const Vec3Raw& low) {
        const int lx = x0 + (spanX ? ix : 0);
        const int lz = z0 + (spanZ ? iz : 0);
        Vec3Raw p{0.0f, 0.0f, 0.0f};
        if (followGround && region) {
            const Corner& corner = relaxedCornerAt(region, build.serial, lx, floorY + 1, lz);
            if (corner.moved) p = {corner.position.x - static_cast<float>(lx), 0.0f, corner.position.z - static_cast<float>(lz)};
        }
        p.x -= low.x - static_cast<float>(lx);
        p.z -= low.z - static_cast<float>(lz);
        return p;  // sideways shift per block of height
    };
    const Vec3Raw l00 = lean(0, 0, g00), l10 = lean(1, 0, g10), l01 = lean(0, 1, g01), l11 = lean(1, 1, g11);
    const float scale = std::clamp(g_snowScale.load(std::memory_order_relaxed), 0.1f, 5.0f);

    auto positions = mesh.mutablePositions();
    auto colors = mesh.colors();
    auto uvs = mesh.textureUVs();
    for (int ib = 0; ib < nb; ++ib) {
        for (int ia = 0; ia < na; ++ia) {
            const std::size_t base = first + 4 * static_cast<std::size_t>(ib * na + ia);
            for (int k = 0; k < 4; ++k) {
                const float fa = (static_cast<float>(ia) + static_cast<float>(ka[k])) / static_cast<float>(na);
                const float fb = (static_cast<float>(ib) + static_cast<float>(kb[k])) / static_cast<float>(nb);

                // Where this point lies in block-grid units, and the two ground corners it is blended from.
                float u, v;  // blend across x and z
                float gx, gz;
                if (up) {
                    u = fa; v = fb;
                } else if (spanX) {
                    u = fa; v = 0.0f;
                } else {
                    u = 0.0f; v = fa;
                }
                gx = static_cast<float>(x0) + (spanX ? u : 0.0f);
                gz = static_cast<float>(z0) + (spanZ ? v : 0.0f);
                const float w00 = (1.0f - u) * (1.0f - v), w10 = u * (1.0f - v), w01 = (1.0f - u) * v, w11 = u * v;
                float px = w00 * g00.x + w10 * g10.x + w01 * g01.x + w11 * g11.x;
                float py = w00 * g00.y + w10 * g10.y + w01 * g01.y + w11 * g11.y;
                float pz = w00 * g00.z + w10 * g10.z + w01 * g01.z + w11 * g11.z;

                const bool isTop = up || kb[k] == 1;
                float depth = 0.0f, hill = 0.0f;
                const float top = snowHeightAt(stamps, gx, gz, &depth, &hill);
                if (isTop) {
                    const float lx = w00 * l00.x + w10 * l10.x + w01 * l01.x + w11 * l11.x;
                    const float lz = w00 * l00.z + w10 * l10.z + w01 * l01.z + w11 * l11.z;
                    px += lx * std::min(top, 1.0f);
                    pz += lz * std::min(top, 1.0f);
                    py += top;
                }
                else py -= 0.07f;  // the foot of a wall sinks a little into the ground so no slit can show

                positions[base + k] = {px - cx0, py - cy0, pz - cz0};

                // Colour and texture are blended from the original corners.
                const float tu = fa, tv = fb;
                const auto& a = quadUv[slot[0][0]];
                const auto& b = quadUv[slot[1][0]];
                const auto& c = quadUv[slot[0][1]];
                const auto& d = quadUv[slot[1][1]];
                uvs[base + k] = {(1 - tu) * (1 - tv) * a.x + tu * (1 - tv) * b.x + (1 - tu) * tv * c.x + tu * tv * d.x,
                                 (1 - tu) * (1 - tv) * a.y + tu * (1 - tv) * b.y + (1 - tu) * tv * c.y + tu * tv * d.y};
                const std::uint32_t colour = quadColor[slot[fa > 0.5f ? 1 : 0][fb > 0.5f ? 1 : 0]];
                std::uint32_t result = colour;
                if (isTop) {
                    // Seen from above a pit and a hill are lit the same, so darken the low points a little:
                    // pressed snow shows up as a shaded dent, and the hills get a gentle light and shade.
                    // Only dents and big hills change the colour, smoothly, so no little squares show.
                    (void)scale;
                    const float shade = 1.0f - 0.34f * depth - 0.07f * (1.0f - hill);
                    auto channel = [&](std::uint32_t shift) {
                        return static_cast<std::uint32_t>(std::min(255.0f, static_cast<float>((colour >> shift) & 0xFFu) * shade));
                    };
                    result = (colour & 0xFF000000u) | (channel(16) << 16) | (channel(8) << 8) | channel(0);
                }
                colors[base + k] = result;
            }
        }
    }
}

// Called every frame: leaves footprints where creatures stand, lets old ones fill back in, and asks the
// renderer to rebuild only the few chunk pieces that changed.
void updateTrail(bedrocktools::sdk::ClientInstance* client) {
    if (!g_enabled.load(std::memory_order_relaxed) || !g_snow.load(std::memory_order_relaxed)
        || !g_trail.load(std::memory_order_relaxed) || !g_setDirty || !client) return;
    auto* player = client->localPlayer();
    if (!player) return;

    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.25f);
    last = now;

    // Only creatures standing on something leave a footprint: one in the air, or in a jump, does not.
    struct Motion { float y = 0.0f; float groundY = -1.0e9f; float stable = 0.0f; bool seen = false; };
    static std::unordered_map<const void*, Motion> motion;
    for (auto& entry : motion) entry.second.seen = false;
    auto grounded = [&](const void* who, float y) {
        Motion& m = motion[who];
        const bool fresh = !m.seen && m.groundY < -1.0e8f;
        const float speed = dt > 0.0f ? std::abs(y - m.y) / dt : 0.0f;
        m.y = y;
        m.seen = true;
        if (fresh) { m.groundY = y; m.stable = 0.0f; return true; }
        m.stable = speed < 0.25f ? m.stable + dt : 0.0f;
        if (speed < 0.25f && (y <= m.groundY + 0.01f || m.stable > 0.5f)) { m.groundY = y; return true; }
        if (y < m.groundY - 0.01f && speed < 0.25f) { m.groundY = y; return true; }
        return false;
    };

    struct Walker { float x, y, z; };
    std::vector<Walker> walkers;
    const auto playerPos = player->position();
    if (grounded(player, playerPos.y)) walkers.push_back({playerPos.x, playerPos.y, playerPos.z});
    if (g_actorList) {
        if (const auto* level = player->level()) {
            const auto actors = g_actorList(level);
            std::size_t checked = 0;
            for (void* raw : actors) {
                if (!raw || raw == player || ++checked > 96) continue;
                const auto* actor = static_cast<const bedrocktools::sdk::Actor*>(raw);
                const auto box = actor->bounds();
                const float width = box.max.x - box.min.x;
                const float height = box.max.y - box.min.y;
                if (width < 0.3f || height < 0.8f || width > 4.0f) continue;  // skips items, arrows, orbs
                const auto pos = actor->position();
                const float dx = pos.x - playerPos.x;
                const float dz = pos.z - playerPos.z;
                if (dx * dx + dz * dz > 48.0f * 48.0f) continue;
                if (grounded(raw, pos.y)) walkers.push_back({pos.x, pos.y, pos.z});
            }
        }
    }
    for (auto it = motion.begin(); it != motion.end();) it = it->second.seen ? std::next(it) : motion.erase(it);

    struct Dirty { int x, y, z; };
    static std::vector<Dirty> pending;
    {
        std::scoped_lock lock(g_trampleMutex);
        for (const Walker& walker : walkers) {
            bool found = false;
            for (Stamp& s : g_stamps) {
                const float dx = s.x - walker.x;
                const float dz = s.z - walker.z;
                if (dx * dx + dz * dz < 0.3f * 0.3f && std::abs(s.y - static_cast<int>(std::floor(walker.y))) < 3) {
                    s.amount = 1.0f;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (g_stamps.size() >= 700) g_stamps.erase(g_stamps.begin(), g_stamps.begin() + 100);
                g_stamps.push_back({walker.x, walker.z, static_cast<int>(std::floor(walker.y)), 1.0f, 0});
            }
        }
        const float recover = dt * 0.04f * std::clamp(g_trailSpeed.load(std::memory_order_relaxed), 0.05f, 1.0f);
        for (auto it = g_stamps.begin(); it != g_stamps.end();) {
            it->amount -= recover;
            const int bucket = it->amount <= 0.0f ? 0 : 1 + static_cast<int>(it->amount * 6.0f);
            if (bucket != it->bucket) {
                it->bucket = bucket;
                pending.push_back({static_cast<int>(std::floor(it->x)), it->y, static_cast<int>(std::floor(it->z))});
            }
            if (it->amount <= 0.0f) it = g_stamps.erase(it);
            else ++it;
        }
    }
    if (pending.empty()) return;
    if (pending.size() > 3000) pending.erase(pending.begin(), pending.end() - 1000);
    static std::atomic<int> trailLogs{0};
    if (trailLogs.fetch_add(1) < 5) dbg("trail: " + std::to_string(pending.size()) + " cells changed, player at " + std::to_string(playerPos.x) + "," + std::to_string(playerPos.y) + "," + std::to_string(playerPos.z));

    auto* renderer = client->levelRenderer();
    if (!renderer) return;
    int budget = 24;  // chunk pieces rebuilt per frame; the rest waits for the next frames
    while (budget-- > 0 && !pending.empty()) {
        const Dirty d = pending.back();
        pending.pop_back();
        const BlockPosRaw lo = {d.x - 2, d.y - 5, d.z - 2};
        const BlockPosRaw hi = {d.x + 2, d.y + 4, d.z + 2};
        renderer->forEachChunkCoordinator([&](auto& coordinator) { g_setDirty(&coordinator, &lo, &hi, true, false, false); });
    }
}

void renderFace(int face, FaceFn original, void* tessellator, void* meshTessellator, const void* block,
                const Vec3Raw* position, const void* texture) {
    if (!original) return;
    const auto* build = bedrocktools::core::terrain::current();
    if (!g_enabled.load(std::memory_order_relaxed) || !tessellator || !meshTessellator || !block || !position
        || !g_getBlock || !g_isSolidBlocking || !build || !build->builder || !build->geometry) {
        original(tessellator, meshTessellator, block, position, texture);
        return;
    }

    const Group group = classify(block);
    if (group == kSnowLayer) {
        static std::atomic<int> faceLogs{0};
        if (faceLogs.fetch_add(1) < 6) dbg("snow_layer drawn through face function " + std::to_string(face));
    }
    if (group == kSnowLayer && g_snow.load(std::memory_order_relaxed)) {
        emitSnowFace(face, original, tessellator, meshTessellator, block, position, texture, *build,
                     g_smooth.load(std::memory_order_relaxed));
        return;
    }
    const bool smooth = g_smooth.load(std::memory_order_relaxed) && smoothable(group);
    if (!smooth) {
        original(tessellator, meshTessellator, block, position, texture);
        return;
    }

    auto& mesh = static_cast<bedrocktools::sdk::Tessellator*>(meshTessellator)->meshData();
    const std::size_t first = mesh.positions().size();
    original(tessellator, meshTessellator, block, position, texture);
    relaxNewVertices(tessellator, *build, mesh, first, mesh.positions().size());

    // Diagnostics: a short line every 50000 smoothed faces, so the log shows the hook is alive.
    static std::atomic<std::uint64_t> faces{0};
    const auto count = faces.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count == 1 || count % 200000 == 0) {
        dbg("faces: " + std::to_string(count));
    }
}

template <int Face>
void faceTrampoline(void* a0, void* a1, const void* a2, const Vec3Raw* a3, const void* a4) {
    renderFace(Face, g_faceHooks[Face].original, a0, a1, a2, a3, a4);
}

constexpr std::array<bedrocktools::memory::SignatureId, 6> kFaceSignatures = {
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceDown,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceUp,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceNorth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceSouth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceWest,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceEast,
};

constexpr std::array<FaceFn, 6> kFaceTrampolines = {
    &faceTrampoline<0>, &faceTrampoline<1>, &faceTrampoline<2>,
    &faceTrampoline<3>, &faceTrampoline<4>, &faceTrampoline<5>,
};

// The game has a faster "new tessellation" path for plain cubes that never calls the per-face
// functions above. For the blocks we smooth we ask for the old path, like Connected Glass does.
bool pipelineDetour(const void* block, bool onlyNew) {
    const bool native = g_pipelineOriginal(block, onlyNew);
    if (!native || !block || !g_enabled.load(std::memory_order_relaxed) || !bedrocktools::core::terrain::current())
        return native;
    const Group group = classify(block);
    if (group == kSnowLayer) {
        // Diagnostics: how does the game draw a real snow layer?
        static std::atomic<int> logged{0};
        const void* graphics = g_blockGraphics ? g_blockGraphics(block) : nullptr;
        if (logged.fetch_add(1) < 3)
            dbg("snow_layer: native=" + std::to_string(native) + " onlyNew=" + std::to_string(onlyNew) + " shape="
                + std::to_string(graphics ? field<std::uint32_t>(graphics, bedrocktools::sdk::offsets::BlockGraphics::mBlockShape) : 9999u));
    }
    const bool wanted = g_smooth.load(std::memory_order_relaxed) && smoothable(group);
    if (!wanted) return native;
    const void* graphics = g_blockGraphics ? g_blockGraphics(block) : nullptr;
    if (!graphics) return native;
    const auto shape = field<std::uint32_t>(graphics, bedrocktools::sdk::offsets::BlockGraphics::mBlockShape);
    // Diagnostics: say once per block type what shape it has.
    thread_local std::unordered_set<const void*> seen;
    if (seen.insert(block).second) {
        const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
        dbg("smooth block " + std::string(name) + " shape=" + std::to_string(shape) + " onlyNew=" + std::to_string(onlyNew));
    }
    return shape != 0;  // shape 0 is a plain cube: use the old path
}

template <typename Fn>
bedrocktools::hooks::Handle installHook(bedrocktools::memory::SignatureId id, void* detour, Fn* original) {
    const std::uintptr_t address = bedrocktools::memory::resolve(id);
    if (!address) return nullptr;
    return bedrocktools::hooks::install(reinterpret_cast<void*>(address), detour, reinterpret_cast<void**>(original));
}

void rebuildPendingMeshes(bedrocktools::sdk::ClientInstance* client) {
    if (!g_rebuildPending.exchange(false, std::memory_order_acq_rel)) return;
    if (!bedrocktools::core::terrain::invalidateAll(client)) g_rebuildPending.store(true, std::memory_order_release);
}

}  // namespace

NoCubesModule::NoCubesModule()
    : Module("NoCubes", "Smooth, rounded terrain and a realistic snow layer with footpaths. Visual only.") {}

NoCubesModule::~NoCubesModule() {
    g_enabled.store(false, std::memory_order_relaxed);
}

void NoCubesModule::applySettings() {
    g_group[kStone].store(m_smoothStone, std::memory_order_relaxed);
    g_group[kSoil].store(m_smoothSoil, std::memory_order_relaxed);
    g_group[kSand].store(m_smoothSand, std::memory_order_relaxed);
    g_group[kNether].store(m_smoothNether, std::memory_order_relaxed);
    g_group[kWood].store(m_smoothWood, std::memory_order_relaxed);
    g_group[kIce].store(m_smoothIce, std::memory_order_relaxed);
    m_strength = std::clamp(m_strength, 0.05f, 1.0f);
    g_strength.store(m_strength, std::memory_order_relaxed);
    g_smooth.store(m_smoothTerrain, std::memory_order_relaxed);
    g_snow.store(m_snow, std::memory_order_relaxed);
    g_trail.store(m_snowTrail, std::memory_order_relaxed);
    m_snowScale = std::clamp(m_snowScale, 0.1f, 5.0f);
    g_snowScale.store(m_snowScale, std::memory_order_relaxed);
    m_trailSpeed = std::clamp(m_trailSpeed, 0.05f, 1.0f);
    g_trailSpeed.store(m_trailSpeed, std::memory_order_relaxed);
}

void NoCubesModule::installHooks() {
    if (m_hooked) return;

    g_getBlock = reinterpret_cast<BlockSourceGetBlockFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockSourceGetBlockForTessellation));
    g_isSolidBlocking = reinterpret_cast<BlockSourceIsSolidBlockingBlockFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockSourceIsSolidBlockingBlock));
    g_blockGraphics = reinterpret_cast<BlockGraphicsFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockGraphicsForBlock));
    if (!g_getBlock || !g_isSolidBlocking || !g_blockGraphics || !bedrocktools::core::terrain::install()) return;

    // Snow needs a few more functions; if any is missing only snow is off, smoothing still works.
    g_getBiome = reinterpret_cast<BiomeFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockSourceGetBiome));
    g_biomeTemp = reinterpret_cast<BiomeTempFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BiomeGetTemperature));
    g_getTexture = reinterpret_cast<TextureFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockGraphicsGetTexture));
    g_setDirty = reinterpret_cast<SetDirtyFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::RenderChunkCoordinatorSetDirty));
    g_actorList = reinterpret_cast<ActorListFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::LevelGetRuntimeActorList));
    dbg("snow fns: biome=" + std::to_string(g_getBiome != nullptr) + " temp=" + std::to_string(g_biomeTemp != nullptr)
        + " texture=" + std::to_string(g_getTexture != nullptr) + " dirty=" + std::to_string(g_setDirty != nullptr)
        + " actors=" + std::to_string(g_actorList != nullptr));

    if (!g_pipelineHook) {
        g_pipelineHook = installHook(bedrocktools::memory::SignatureId::BlockTessellatorPipelineUseNewTessellation,
                                     reinterpret_cast<void*>(pipelineDetour), &g_pipelineOriginal);
    }
    for (std::size_t i = 0; i < 6; ++i) {
        if (!g_faceHooks[i].handle) {
            g_faceHooks[i].handle = installHook(kFaceSignatures[i], reinterpret_cast<void*>(kFaceTrampolines[i]),
                                                &g_faceHooks[i].original);
        }
    }

    m_hooked = g_pipelineHook != nullptr;
    for (const auto& hook : g_faceHooks) m_hooked = m_hooked && hook.handle;
    dbg("hooks: pipeline=" + std::to_string(g_pipelineHook != nullptr) + " faces=" + std::to_string(g_faceHooks[0].handle != nullptr)
        + std::to_string(g_faceHooks[1].handle != nullptr) + std::to_string(g_faceHooks[2].handle != nullptr)
        + std::to_string(g_faceHooks[3].handle != nullptr) + std::to_string(g_faceHooks[4].handle != nullptr)
        + std::to_string(g_faceHooks[5].handle != nullptr) + " hooked=" + std::to_string(m_hooked));
}

void NoCubesModule::onInit() {
    dbg("onInit");
    // On by default; config.json (loaded after this) overrides it if the player turned it off.
    setMasterEnabled(true);
    applySettings();
    bedrocktools::events::bus().subscribe<bedrocktools::events::ClientInstanceUpdateEvent>(
        [](auto& event) {
            rebuildPendingMeshes(event.clientInstance);
            updateTrail(event.clientInstance);
        });
}

void NoCubesModule::onEnable() {
    dbg("onEnable called");
    applySettings();
    if (!m_hooked) installHooks();
    g_enabled.store(m_hooked, std::memory_order_release);
    dbg("enabled=" + std::to_string(m_hooked) + " getBlock=" + std::to_string(g_getBlock != nullptr) + " solid=" + std::to_string(g_isSolidBlocking != nullptr));
    if (m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void NoCubesModule::onDisable() {
    g_enabled.store(false, std::memory_order_release);
    if (m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void NoCubesModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    if (j.contains("m_smoothStone")) m_smoothStone = j["m_smoothStone"].get<bool>();
    if (j.contains("m_smoothSoil")) m_smoothSoil = j["m_smoothSoil"].get<bool>();
    if (j.contains("m_smoothSand")) m_smoothSand = j["m_smoothSand"].get<bool>();
    if (j.contains("m_smoothNether")) m_smoothNether = j["m_smoothNether"].get<bool>();
    if (j.contains("m_smoothWood")) m_smoothWood = j["m_smoothWood"].get<bool>();
    if (j.contains("m_smoothIce")) m_smoothIce = j["m_smoothIce"].get<bool>();
    if (j.contains("m_smoothTerrain")) m_smoothTerrain = j["m_smoothTerrain"].get<bool>();
    if (j.contains("m_snow")) m_snow = j["m_snow"].get<bool>();
    if (j.contains("m_snowTrail")) m_snowTrail = j["m_snowTrail"].get<bool>();
    if (j.contains("m_snowScale")) m_snowScale = j["m_snowScale"].get<float>();
    if (j.contains("m_trailSpeed")) m_trailSpeed = j["m_trailSpeed"].get<float>();
    if (j.contains("m_strength")) m_strength = j["m_strength"].get<float>();
    applySettings();
    // Changed settings only show up once the chunks are built again.
    if (enabled && m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void NoCubesModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["m_smoothStone"] = m_smoothStone;
    j["m_smoothSoil"] = m_smoothSoil;
    j["m_smoothSand"] = m_smoothSand;
    j["m_smoothNether"] = m_smoothNether;
    j["m_smoothWood"] = m_smoothWood;
    j["m_smoothIce"] = m_smoothIce;
    j["m_smoothTerrain"] = m_smoothTerrain;
    j["m_snow"] = m_snow;
    j["m_snowTrail"] = m_snowTrail;
    j["m_snowScale"] = m_snowScale;
    j["m_trailSpeed"] = m_trailSpeed;
    j["m_strength"] = m_strength;
}
