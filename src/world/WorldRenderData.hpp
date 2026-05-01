#pragma once

#include "world/WorldData.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace Meridian {

enum class WorldChunkDebugState : std::uint8_t {
    Requested = 0,
    LoadingFromDatabase = 1,
    Generating = 2,
    Resident = 3,
};

struct WorldChunkDebugData {
    ChunkCoord coord;
    WorldChunkDebugState state{WorldChunkDebugState::Requested};
    bool hasRenderableContent{false};
};

struct WorldChunkRenderData {
    ChunkCoord coord;
    std::uint32_t voxelResolution{0};
    std::shared_ptr<const std::vector<std::uint32_t>> packedOctreeNodes;

    [[nodiscard]] std::size_t octreeNodeCount() const noexcept
    {
        return packedOctreeNodes != nullptr ? packedOctreeNodes->size() / 9U : 0U;
    }
};

} // namespace Meridian