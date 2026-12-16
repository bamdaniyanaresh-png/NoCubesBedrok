#pragma once

#include <bedrocktools/sdk/client/ClientInstance.hpp>
#include <cstdint>

namespace bedrocktools::core::terrain {

struct Build {
    sdk::RenderChunkBuilder* builder;
    const sdk::RenderChunkGeometry* geometry;
    std::uint64_t serial; // unique per chunk build, so per-build caches can be reset
};

bool install();
const Build* current();
bool invalidateAll(sdk::ClientInstance* client);

}
