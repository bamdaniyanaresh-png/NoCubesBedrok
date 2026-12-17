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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {

using bedrocktools::sdk::field;
using Vec3Raw = bedrocktools::sdk::Vec3;
using BlockPosRaw = bedrocktools::sdk::BlockPos;

enum Group : std::uint8_t { kOther = 0, kStone, kSoil, kSand, kNether, kWood, kAir, kPartial };

using FaceFn = void (*)(void*, void*, const void*, const Vec3Raw*, const void*);
using BlockSourceGetBlockFn = const void* (*)(void*, const BlockPosRaw*, std::int32_t);
using BlockSourceIsSolidBlockingBlockFn = bool (*)(void*, const BlockPosRaw*);
using PipelineFn = bool (*)(const void*, bool);
using BlockGraphicsFn = const void* (*)(const void*);

std::atomic_bool g_enabled{false};
std::atomic_bool g_rebuildPending{false};
std::atomic_bool g_group[6] = {{false}, {true}, {true}, {true}, {true}, {true}};  // indexed by Group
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
    std::scoped_lock lock(mutex);
    if (written++ > 400) return;
    if (FILE* f = std::fopen("/sdcard/games/NoCubesLite/debug.txt", written == 1 ? "w" : "a")) {
        std::fputs(line.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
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
    cache.emplace(block, group);
    return group;
}

bool smoothable(Group group) {
    return group >= kStone && group <= kWood && g_group[group].load(std::memory_order_relaxed);
}

nocubes::Cell cellAt(void* region, int x, int y, int z) {
    const BlockPosRaw pos = {x, y, z};
    const void* block = g_getBlock(region, &pos, 0);
    if (!block) return nocubes::Cell::Unknown;
    const Group group = classify(block);
    if (smoothable(group)) return nocubes::Cell::Smooth;
    if (group == kAir) return nocubes::Cell::Air;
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

void relaxNewVertices(void* blockTessellator, const bedrocktools::core::terrain::Build& build,
                      bedrocktools::sdk::MeshData& mesh, std::size_t first) {
    auto positions = mesh.mutablePositions();
    if (first >= positions.size()) return;
    void* region = field<void*>(blockTessellator, bedrocktools::sdk::offsets::BlockTessellator::mRegion);
    if (!region) return;

    const BlockPosRaw chunk = build.geometry->position();
    const float strength = std::clamp(g_strength.load(std::memory_order_relaxed), 0.0f, 1.0f);

    // Corners are shared by many faces, so each is worked out once per chunk build.
    thread_local std::uint64_t cacheSerial = 0;
    thread_local std::unordered_map<std::uint64_t, Corner> cache;
    if (cacheSerial != build.serial) {
        cache.clear();
        cacheSerial = build.serial;
    }

    for (std::size_t index = first; index < positions.size(); ++index) {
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

        const auto key = cornerKey(x, y, z);
        auto found = cache.find(key);
        if (found == cache.end()) {
            Corner corner;
            corner.moved = nocubes::relaxCorner(
                x, y, z, [&](int bx, int by, int bz) { return cellAt(region, bx, by, bz); }, strength, corner.position);
            found = cache.emplace(key, corner).first;
        }
        if (!found->second.moved) continue;
        vertex.x = found->second.position.x - static_cast<float>(chunk.x);
        vertex.y = found->second.position.y - static_cast<float>(chunk.y);
        vertex.z = found->second.position.z - static_cast<float>(chunk.z);
    }
}

void renderFace(FaceFn original, void* tessellator, void* meshTessellator, const void* block,
                const Vec3Raw* position, const void* texture) {
    if (!original) return;
    const auto* build = bedrocktools::core::terrain::current();
    if (!g_enabled.load(std::memory_order_relaxed) || !tessellator || !meshTessellator || !block || !position
        || !g_getBlock || !g_isSolidBlocking || !build || !build->builder || !build->geometry
        || !smoothable(classify(block))) {
        original(tessellator, meshTessellator, block, position, texture);
        return;
    }

    auto& mesh = static_cast<bedrocktools::sdk::Tessellator*>(meshTessellator)->meshData();
    const std::size_t first = mesh.positions().size();
    original(tessellator, meshTessellator, block, position, texture);
    relaxNewVertices(tessellator, *build, mesh, first);

    // Diagnostics: a short line every 50000 smoothed faces, so the log shows the hook is alive.
    static std::atomic<std::uint64_t> faces{0};
    const auto count = faces.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count == 1 || count % 50000 == 0) {
        dbg("faces smoothed: " + std::to_string(count) + " ownTess=" + std::to_string(build->builder->tessellator() == meshTessellator));
    }
}

template <int Face>
void faceTrampoline(void* a0, void* a1, const void* a2, const Vec3Raw* a3, const void* a4) {
    renderFace(g_faceHooks[Face].original, a0, a1, a2, a3, a4);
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
    if (!smoothable(classify(block))) return native;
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
    : Module("NoCubes", "Smooth, rounded terrain instead of cubes. Visual only.") {}

NoCubesModule::~NoCubesModule() {
    g_enabled.store(false, std::memory_order_relaxed);
}

void NoCubesModule::applySettings() {
    g_group[kStone].store(m_smoothStone, std::memory_order_relaxed);
    g_group[kSoil].store(m_smoothSoil, std::memory_order_relaxed);
    g_group[kSand].store(m_smoothSand, std::memory_order_relaxed);
    g_group[kNether].store(m_smoothNether, std::memory_order_relaxed);
    g_group[kWood].store(m_smoothWood, std::memory_order_relaxed);
    m_strength = std::clamp(m_strength, 0.05f, 1.0f);
    g_strength.store(m_strength, std::memory_order_relaxed);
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
        [](auto& event) { rebuildPendingMeshes(event.clientInstance); });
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
    j["m_strength"] = m_strength;
}
