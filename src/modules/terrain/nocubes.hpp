#pragma once

#include "../Module.hpp"

// Smooth terrain, in the spirit of the Java mod NoCubes.
//
// Minecraft still builds the normal cube mesh (so textures, lighting and ambient occlusion stay
// exactly as the game made them); this module then moves the corners of that mesh to the positions a
// Surface Nets mesher would give them. See smooth.hpp for why that is enough.
//
// Visual only: collisions are still cubes, because on Bedrock the server decides those.
class NoCubesModule : public Module {
public:
    NoCubesModule();
    ~NoCubesModule() override;

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

private:
    void applySettings();
    void installHooks();

    bool m_hooked = false;

    // Config.
    bool m_smoothStone = true;   // stone, andesite, diorite, granite, deepslate, tuff, ores
    bool m_smoothSoil = true;    // grass, dirt, podzol, mycelium, mud, clay, gravel, snow
    bool m_smoothSand = true;    // sand, sandstone, terracotta
    bool m_smoothNether = true;  // netherrack, soul sand, end stone, basalt, blackstone
    bool m_smoothIce = true;     // ice, packed ice, blue ice
    bool m_smoothWood = true;    // planks, logs, wood, stems, bamboo blocks
    bool m_smoothTerrain = true; // master switch for the smoothing above
    bool m_snow = true;          // snow layer on top of blocks in cold biomes
    bool m_snowTrail = true;     // players and mobs leave a path in the snow
    float m_snowScale = 1.0f;    // thickness of the snow layer
    float m_trailSpeed = 0.5f;   // how fast paths fill back in
    float m_strength = 1.0f;     // 1 = full smoothing, lower values keep some of the cube shape
};
