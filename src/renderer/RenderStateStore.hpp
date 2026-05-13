#pragma once

#include "renderer/CameraState.hpp"
#include "renderer/LightingState.hpp"
#include "world/WorldRenderData.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

namespace Meridian {

struct RenderTimingSnapshot {
    float updateDeltaMilliseconds{0.0F};
    float updateCpuMilliseconds{0.0F};
    float updatesPerSecond{0.0F};
    float renderDeltaMilliseconds{0.0F};
    float renderCpuMilliseconds{0.0F};
    float framesPerSecond{0.0F};
};

struct WorldRenderSnapshot {
    std::size_t residentChunkCount{0};
    std::size_t inFlightChunkCount{0};
    std::size_t pendingChunkCount{0};
    std::size_t uploadedOctreeNodeCount{0};
    std::uint64_t revision{0};
    std::vector<WorldChunkDebugData> chunkDebugData;
    std::vector<WorldChunkRenderData> chunks;
};

struct WorldRenderSettingsSnapshot {
    bool infiniteChunkStreamingEnabled{false};
    int fixedChunkGridSize{3};
    float chunkGenerationDistanceChunks{8.0F};
    std::uint64_t revision{0};
};

struct RenderStateSnapshot {
    RenderTimingSnapshot timing;
    WorldRenderSnapshot world;
    WorldRenderSettingsSnapshot worldRenderSettings;
    CameraRenderState camera;
    LightingRenderSnapshot lighting;
};

class RenderStateStore {
public:
    void updateUpdateTiming(float updateDeltaMilliseconds, float updateCpuMilliseconds)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.timing.updateDeltaMilliseconds = updateDeltaMilliseconds;
        m_snapshot.timing.updateCpuMilliseconds = updateCpuMilliseconds;
        m_snapshot.timing.updatesPerSecond =
            updateDeltaMilliseconds > 0.0F ? 1000.0F / updateDeltaMilliseconds : 0.0F;
    }

    void updateRenderStats(float renderDeltaMilliseconds, float renderCpuMilliseconds)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.timing.renderDeltaMilliseconds = renderDeltaMilliseconds;
        m_snapshot.timing.renderCpuMilliseconds = renderCpuMilliseconds;
        m_snapshot.timing.framesPerSecond =
            renderDeltaMilliseconds > 0.0F ? 1000.0F / renderDeltaMilliseconds : 0.0F;
    }

    void updateWorldStats(
        std::size_t residentChunkCount,
        std::size_t inFlightChunkCount,
        std::size_t pendingChunkCount,
        std::uint64_t revision)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.world.residentChunkCount = residentChunkCount;
        m_snapshot.world.inFlightChunkCount = inFlightChunkCount;
        m_snapshot.world.pendingChunkCount = pendingChunkCount;
        m_snapshot.world.revision = revision;
    }

    void updateWorldStats(
        std::size_t residentChunkCount,
        std::size_t inFlightChunkCount,
        std::size_t pendingChunkCount,
        std::uint64_t revision,
        std::vector<WorldChunkDebugData> chunkDebugData)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.world.residentChunkCount = residentChunkCount;
        m_snapshot.world.inFlightChunkCount = inFlightChunkCount;
        m_snapshot.world.pendingChunkCount = pendingChunkCount;
        m_snapshot.world.revision = revision;
        m_snapshot.world.chunkDebugData = std::move(chunkDebugData);
    }

    void updateWorldStats(
        std::size_t residentChunkCount,
        std::size_t inFlightChunkCount,
        std::size_t pendingChunkCount,
        std::uint64_t revision,
        std::vector<WorldChunkDebugData> chunkDebugData,
        std::vector<WorldChunkRenderData> chunks)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.world.residentChunkCount = residentChunkCount;
        m_snapshot.world.inFlightChunkCount = inFlightChunkCount;
        m_snapshot.world.pendingChunkCount = pendingChunkCount;
        m_snapshot.world.revision = revision;
        m_snapshot.world.chunkDebugData = std::move(chunkDebugData);
        m_snapshot.world.uploadedOctreeNodeCount = 0;
        for (const WorldChunkRenderData& chunk : chunks) {
            m_snapshot.world.uploadedOctreeNodeCount += chunk.octreeNodeCount();
        }
        m_snapshot.world.chunks = std::move(chunks);
    }

    void updateCameraState(const CameraRenderState& camera)
    {
        std::scoped_lock lock(m_mutex);
        m_snapshot.camera = camera;
    }

    void updateLightingState(LightingRenderSnapshot lighting)
    {
        std::scoped_lock lock(m_mutex);
        lighting.revision = m_snapshot.lighting.revision + 1;
        m_snapshot.lighting = std::move(lighting);
    }

    void setWorldChunkGenerationDistanceChunks(float generationDistanceChunks)
    {
        std::scoped_lock lock(m_mutex);
        const float clampedDistance = std::clamp(generationDistanceChunks, 1.0F, 32.0F);
        if (std::abs(
                m_snapshot.worldRenderSettings.chunkGenerationDistanceChunks - clampedDistance) <
            0.001F) {
            return;
        }

        m_snapshot.worldRenderSettings.chunkGenerationDistanceChunks = clampedDistance;
        ++m_snapshot.worldRenderSettings.revision;
    }

    void setInfiniteChunkStreamingEnabled(bool enabled)
    {
        std::scoped_lock lock(m_mutex);
        if (m_snapshot.worldRenderSettings.infiniteChunkStreamingEnabled == enabled) {
            return;
        }

        m_snapshot.worldRenderSettings.infiniteChunkStreamingEnabled = enabled;
        ++m_snapshot.worldRenderSettings.revision;
    }

    void setFixedChunkGridSize(int gridSize)
    {
        std::scoped_lock lock(m_mutex);
        int clampedGridSize = std::clamp(gridSize, 1, 65);
        if ((clampedGridSize % 2) == 0) {
            clampedGridSize = std::min(clampedGridSize + 1, 65);
        }

        if (m_snapshot.worldRenderSettings.fixedChunkGridSize == clampedGridSize) {
            return;
        }

        m_snapshot.worldRenderSettings.fixedChunkGridSize = clampedGridSize;
        ++m_snapshot.worldRenderSettings.revision;
    }

    [[nodiscard]] float worldChunkGenerationDistanceChunks() const
    {
        std::scoped_lock lock(m_mutex);
        return m_snapshot.worldRenderSettings.chunkGenerationDistanceChunks;
    }

    [[nodiscard]] bool infiniteChunkStreamingEnabled() const
    {
        std::scoped_lock lock(m_mutex);
        return m_snapshot.worldRenderSettings.infiniteChunkStreamingEnabled;
    }

    [[nodiscard]] int fixedChunkGridSize() const
    {
        std::scoped_lock lock(m_mutex);
        return m_snapshot.worldRenderSettings.fixedChunkGridSize;
    }

    [[nodiscard]] RenderStateSnapshot snapshot() const
    {
        std::scoped_lock lock(m_mutex);
        return m_snapshot;
    }

private:
    mutable std::mutex m_mutex;
    RenderStateSnapshot m_snapshot;
};

} // namespace Meridian