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

struct Trample {
    float depth = 0.0f;
    int y = 0;
    int bucket = 0;
};

std::mutex g_trampleMutex;
std::unordered_map<std::uint64_t, Trample> g_trample;

float trampleDepthAt(int x, int z) {
    std::scoped_lock lock(g_trampleMutex);
    const auto found = g_trample.find(cornerKey(x, 0, z));
    return found == g_trample.end() ? 0.0f : found->second.depth;
}

// A corner touches four cells; it takes the deepest, so the path is about a block wide with soft edges.
float cornerDepth(int cx, int cz) { return trampleDepthAt(cx, cz); }

float cornerNoise(int x, int z) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(z) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return static_cast<float>(h & 0xFFFFu) / 65535.0f;
}

float cornerHeight(int cx, int cz) {
    // The game's own snow_layer block (about 0.125 high) is still drawn underneath and cannot be hidden from
    // here, so our snow sits just above it. Only the part above that is pressed down by footsteps.
    constexpr float kRealLayer = 0.135f;
    const float scale = std::clamp(g_snowScale.load(std::memory_order_relaxed), 0.1f, 5.0f);
    const float extra = 0.2f * scale * (0.6f + 0.8f * cornerNoise(cx, cz));
    const float depth = std::clamp(cornerDepth(cx, cz), 0.0f, 1.0f);
    return kRealLayer + extra * (1.0f - depth);
}

// The game draws a real snow layer through the same face functions as every other block. Here we reshape
// those real faces: the top corners get a soft bump, and walking presses them down toward the ground.
// Because it is the real block, breaking the snow removes it, and nothing is drawn where there is none.
float smoothNoise(int cx, int cz) {
    // Big, soft hills: blend random values on a coarse grid (one value every 3 blocks).
    const float x = static_cast<float>(cx) / 4.0f;
    const float z = static_cast<float>(cz) / 4.0f;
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

// The height depends only on the corner, never on how many layers the game put in a block, so
// neighbouring blocks always agree and no cracks can open between them.
float snowTop(int cx, int cz) {
    const float scale = std::clamp(g_snowScale.load(std::memory_order_relaxed), 0.1f, 5.0f);
    const float noise = 0.7f * smoothNoise(cx, cz) + 0.3f * cornerNoise(cx, cz);
    const float height = (0.22f + 0.42f * noise) * scale;
    const float depth = std::clamp(cornerDepth(cx, cz), 0.0f, 1.0f);
    return std::max(0.015f, height * (1.0f - 0.95f * depth));
}

void reshapeSnowLayer(int face, const bedrocktools::core::terrain::Build& build, bedrocktools::sdk::MeshData& mesh,
                      std::size_t first, void* region, bool followGround) {
    if (face == 0) return;  // the underside stays as it is
    auto positions = mesh.mutablePositions();
    if (first >= positions.size()) return;
    auto colors = mesh.colors();
    const BlockPosRaw chunk = build.geometry->position();
    constexpr float tolerance = 1.0e-3f;

    float minY = std::numeric_limits<float>::max();
    float maxY = std::numeric_limits<float>::lowest();
    for (std::size_t i = first; i < positions.size(); ++i) {
        minY = std::min(minY, positions[i].y);
        maxY = std::max(maxY, positions[i].y);
    }
    const float worldMin = minY + static_cast<float>(chunk.y);
    const float worldMax = maxY + static_cast<float>(chunk.y);
    // Up face: all corners are at the top. Side faces: the lower edge sits on the block floor.
    const float cellY = face == kFaceUp ? std::floor(worldMax - tolerance) : std::round(worldMin);
    const float realHeight = worldMax - cellY;
    if (realHeight <= tolerance || realHeight > 1.0f + tolerance) return;
    const int floorY = static_cast<int>(cellY);

    for (std::size_t i = first; i < positions.size(); ++i) {
        const float worldX = positions[i].x + static_cast<float>(chunk.x);
        const float worldZ = positions[i].z + static_cast<float>(chunk.z);
        const int cx = static_cast<int>(std::lround(worldX));
        const int cz = static_cast<int>(std::lround(worldZ));
        if (std::abs(worldX - static_cast<float>(cx)) > tolerance || std::abs(worldZ - static_cast<float>(cz)) > tolerance)
            continue;
        const bool isTop = face == kFaceUp || positions[i].y + static_cast<float>(chunk.y) > cellY + 0.5f * realHeight;

        // Start from the ground corner under this vertex: where smoothing has moved it, the snow follows.
        float baseX = static_cast<float>(cx);
        float baseY = cellY;
        float baseZ = static_cast<float>(cz);
        if (followGround && region) {
            const Corner& corner = relaxedCornerAt(region, build.serial, cx, floorY, cz);
            if (corner.moved) {
                baseX = corner.position.x;
                baseY = corner.position.y;
                baseZ = corner.position.z;
            }
        }
        const float top = isTop ? snowTop(cx, cz) : 0.0f;
        positions[i].x = baseX - static_cast<float>(chunk.x);
        positions[i].y = baseY + top - static_cast<float>(chunk.y);
        positions[i].z = baseZ - static_cast<float>(chunk.z);

        // Seen from above a pit and a hill are lit the same, so darken the low corners a little: pressed
        // snow shows up as a shaded dent, and the soft hills get a gentle light-and-shade too.
        if (isTop && i < colors.size()) {
            const float scale = std::clamp(g_snowScale.load(std::memory_order_relaxed), 0.1f, 5.0f);
            const float level = std::clamp(top / (0.6f * scale), 0.0f, 1.0f);
            const float shade = 0.62f + 0.38f * level;
            const std::uint32_t c = colors[i];
            auto channel = [&](std::uint32_t shift) {
                return static_cast<std::uint32_t>(std::min(255.0f, static_cast<float>((c >> shift) & 0xFFu) * shade));
            };
            colors[i] = (c & 0xFF000000u) | (channel(16) << 16) | (channel(8) << 8) | channel(0);
        }
    }
}

// Called every frame: stamps footprints where creatures stand, lets old ones fill back in, and asks the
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

    struct Walker { float x, y, z; };
    std::vector<Walker> walkers;
    const auto playerPos = player->position();
    walkers.push_back({playerPos.x, playerPos.y, playerPos.z});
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
                walkers.push_back({pos.x, pos.y, pos.z});
            }
        }
    }

    struct Dirty { int x, y, z; };
    std::vector<Dirty> dirty;
    {
        std::scoped_lock lock(g_trampleMutex);
        for (const Walker& walker : walkers) {
            const int cx = static_cast<int>(std::floor(walker.x));
            const int cz = static_cast<int>(std::floor(walker.z));
            for (int x = cx - 1; x <= cx + 2; ++x) {
                for (int z = cz - 1; z <= cz + 2; ++z) {
                    const float dx = static_cast<float>(x) - walker.x;
                    const float dz = static_cast<float>(z) - walker.z;
                    const float t = std::clamp((1.25f - std::sqrt(dx * dx + dz * dz)) / 0.7f, 0.0f, 1.0f);
                    const float depth = t * t * (3.0f - 2.0f * t);  // a round, soft-edged bowl
                    if (depth <= 0.0f) continue;
                    Trample& cell = g_trample[cornerKey(x, 0, z)];
                    if (depth > cell.depth) {
                        cell.depth = depth;
                        cell.y = static_cast<int>(std::floor(walker.y));
                    }
                }
            }
        }
        const float recover = dt * 0.04f * std::clamp(g_trailSpeed.load(std::memory_order_relaxed), 0.05f, 1.0f);
        if (g_trample.size() > 30000) g_trample.clear();
        for (auto it = g_trample.begin(); it != g_trample.end();) {
            Trample& cell = it->second;
            cell.depth -= recover;
            const int bucket = cell.depth <= 0.0f ? 0 : 1 + static_cast<int>(cell.depth * 6.0f);
            if (bucket != cell.bucket) {
                cell.bucket = bucket;
                constexpr std::uint64_t bias = 1u << 20;
                constexpr std::uint64_t mask = (1u << 21) - 1;
                const int x = static_cast<int>(((it->first >> 42) & mask) - bias);
                const int z = static_cast<int>((it->first & mask) - bias);
                dirty.push_back({x, cell.y, z});
            }
            if (cell.depth <= 0.0f) it = g_trample.erase(it);
            else ++it;
        }
    }
    if (dirty.empty()) return;
    static std::atomic<int> trailLogs{0};
    if (trailLogs.fetch_add(1) < 5) dbg("trail: " + std::to_string(dirty.size()) + " cells changed, player at " + std::to_string(playerPos.x) + "," + std::to_string(playerPos.y) + "," + std::to_string(playerPos.z));
    if (dirty.size() > 48) dirty.resize(48);  // the rest follows on the next frames

    auto* renderer = client->levelRenderer();
    if (!renderer) return;
    for (const Dirty& d : dirty) {
        const BlockPosRaw lo = {d.x - 1, d.y - 5, d.z - 1};
        const BlockPosRaw hi = {d.x + 1, d.y + 4, d.z + 1};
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
        auto& snowMesh = static_cast<bedrocktools::sdk::Tessellator*>(meshTessellator)->meshData();
        const std::size_t snowFirst = snowMesh.positions().size();
        original(tessellator, meshTessellator, block, position, texture);
        void* region = field<void*>(tessellator, bedrocktools::sdk::offsets::BlockTessellator::mRegion);
        reshapeSnowLayer(face, *build, snowMesh, snowFirst, region, g_smooth.load(std::memory_order_relaxed));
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
