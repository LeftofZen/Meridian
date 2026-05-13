#include "world/World.hpp"

#include "core/Logger.hpp"
#include "world/WorldChunkManager.hpp"

#include "tasks/TaskSystem.hpp"

#include <future>
#include <tracy/Tracy.hpp>

namespace Meridian {

World::~World()
{
    shutdown();
}

bool World::init()
{
    if (m_tasks == nullptr) {
        MRD_ERROR("World init failed: TaskSystem dependency was not configured");
        return false;
    }

    if (m_vulkanContext == nullptr) {
        MRD_ERROR("World init failed: VulkanContext dependency was not configured");
        return false;
    }

    if (!m_tasks->isInitialised()) {
        MRD_ERROR("World init failed: TaskSystem is not initialised");
        return false;
    }

    m_heightmapGenerator = std::make_unique<TerrainHeightmapGenerator>();
    if (!m_heightmapGenerator->init(*m_vulkanContext)) {
        MRD_ERROR("World init failed: TerrainHeightmapGenerator init failed");
        m_heightmapGenerator.reset();
        return false;
    }

    m_chunkManager = std::make_unique<WorldChunkManager>(*m_tasks, m_heightmapGenerator.get());
    if (!m_chunkManager->init()) {
        MRD_ERROR("World init failed: WorldChunkManager init failed");
        m_chunkManager.reset();
        m_heightmapGenerator.reset();
        return false;
    }

    std::promise<void> readyPromise;
    std::future<void> readyFuture = readyPromise.get_future();
    try {
        m_workerThread = std::thread(&World::workerMain, this, std::move(readyPromise));
    } catch (const std::system_error& error) {
        MRD_ERROR("World init failed: could not start world worker thread: {}", error.what());
        m_chunkManager->shutdown();
        m_chunkManager.reset();
        m_heightmapGenerator->shutdown();
        m_heightmapGenerator.reset();
        return false;
    }

    readyFuture.get();

    m_initialised = true;
    MRD_INFO("World system initialized");
    return true;
}

void World::shutdown()
{
    if (m_initialised) {
        {
            std::scoped_lock lock(m_commandMutex);
            m_stopWorker = true;
            m_tickRequested = true;
        }
        m_commandCondition.notify_one();
        if (m_workerThread.joinable()) {
            m_workerThread.join();
        }
        if (m_chunkManager) {
            m_chunkManager->shutdown();
            m_chunkManager.reset();
        }
        if (m_heightmapGenerator) {
            m_heightmapGenerator->shutdown();
            m_heightmapGenerator.reset();
        }
        m_initialised = false;
        MRD_INFO("World system shutting down");
    }
}

void World::update(float deltaTimeSeconds)
{
    (void)deltaTimeSeconds;

    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_tickRequested = true;
    }
    m_commandCondition.notify_one();
}

std::size_t World::getResidentChunkCount() const noexcept
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.residentChunkCount;
}

std::size_t World::getInFlightChunkCount() const noexcept
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.inFlightChunkCount;
}

std::size_t World::getPendingChunkCount() const noexcept
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.pendingChunkCount;
}

std::uint64_t World::getRenderRevision() const noexcept
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.renderRevision;
}

std::vector<WorldChunkRenderData> World::buildRenderData() const
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.renderData;
}

std::vector<WorldChunkDebugData> World::buildChunkDebugData() const
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.chunkDebugData;
}

void World::setStreamingCamera(const CameraRenderState& cameraState) noexcept
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingStreamingCamera = cameraState;
    }
    m_commandCondition.notify_one();
}

void World::setInfiniteChunkStreamingEnabled(bool enabled) noexcept
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingInfiniteChunkStreamingEnabled = enabled;
    }
    m_commandCondition.notify_one();
}

void World::setFixedChunkGridSize(int gridSize) noexcept
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingFixedChunkGridSize = gridSize;
    }
    m_commandCondition.notify_one();
}

void World::setChunkGenerationDistanceChunks(float generationDistanceChunks) noexcept
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingGenerationDistanceChunks = generationDistanceChunks;
    }
    m_commandCondition.notify_one();
}

TerrainHeightmapSettings World::terrainSettings() const
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.terrainSettings;
}

std::vector<std::shared_ptr<const TerrainHeightmapTile>> World::terrainHeightmapTiles() const
{
    std::scoped_lock lock(m_snapshotMutex);
    return m_snapshot.terrainHeightmapTiles;
}

void World::requestTerrainSettings(TerrainHeightmapSettings settings)
{
    settings.clamp();
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingTerrainSettings = settings;
    }
    m_commandCondition.notify_one();
}

void World::requestRemoveVoxel(std::array<int, 3> voxelCoord)
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingVoxelRemovals.push_back(voxelCoord);
    }
    m_commandCondition.notify_one();
}

void World::requestPlaceVoxel(std::array<int, 3> voxelCoord, VoxelMaterialId material)
{
    if (!m_initialised) {
        return;
    }

    {
        std::scoped_lock lock(m_commandMutex);
        m_pendingVoxelPlacements.push_back(WorldChunkManager::VoxelEditRequest{
            .voxelCoord = voxelCoord,
            .material = material,
        });
    }
    m_commandCondition.notify_one();
}

void World::workerMain(std::promise<void> readySignal)
{
    tracy::SetThreadName("World API Worker");
    publishSnapshot();
    readySignal.set_value();

    for (;;) {
        bool stopWorker = false;
        bool tickRequested = false;
        std::optional<TerrainHeightmapSettings> pendingTerrainSettings;
        std::optional<bool> pendingInfiniteChunkStreamingEnabled;
        std::optional<int> pendingFixedChunkGridSize;
        std::optional<CameraRenderState> pendingStreamingCamera;
        std::optional<float> pendingGenerationDistanceChunks;
        std::vector<WorldChunkManager::VoxelEditRequest> pendingVoxelPlacements;
        std::vector<std::array<int, 3>> pendingVoxelRemovals;

        {
            std::unique_lock lock(m_commandMutex);
            m_commandCondition.wait_for(lock, std::chrono::milliseconds(16), [this]() {
                return m_stopWorker ||
                    m_tickRequested ||
                    m_pendingTerrainSettings.has_value() ||
                    m_pendingInfiniteChunkStreamingEnabled.has_value() ||
                    m_pendingFixedChunkGridSize.has_value() ||
                    m_pendingStreamingCamera.has_value() ||
                    m_pendingGenerationDistanceChunks.has_value() ||
                        !m_pendingVoxelPlacements.empty() ||
                    !m_pendingVoxelRemovals.empty();
            });

            stopWorker = m_stopWorker;
            tickRequested = m_tickRequested;
            m_tickRequested = false;
            pendingTerrainSettings = m_pendingTerrainSettings;
            m_pendingTerrainSettings.reset();
            pendingInfiniteChunkStreamingEnabled = m_pendingInfiniteChunkStreamingEnabled;
            m_pendingInfiniteChunkStreamingEnabled.reset();
            pendingFixedChunkGridSize = m_pendingFixedChunkGridSize;
            m_pendingFixedChunkGridSize.reset();
            pendingStreamingCamera = m_pendingStreamingCamera;
            m_pendingStreamingCamera.reset();
            pendingGenerationDistanceChunks = m_pendingGenerationDistanceChunks;
            m_pendingGenerationDistanceChunks.reset();
            pendingVoxelPlacements = std::move(m_pendingVoxelPlacements);
            m_pendingVoxelPlacements.clear();
            pendingVoxelRemovals = std::move(m_pendingVoxelRemovals);
            m_pendingVoxelRemovals.clear();
        }

        if (pendingInfiniteChunkStreamingEnabled.has_value() && m_chunkManager) {
            m_chunkManager->setInfiniteChunkStreamingEnabled(*pendingInfiniteChunkStreamingEnabled);
        }
        if (pendingFixedChunkGridSize.has_value() && m_chunkManager) {
            m_chunkManager->setFixedChunkGridSize(*pendingFixedChunkGridSize);
        }
        if (pendingGenerationDistanceChunks.has_value() && m_chunkManager) {
            m_chunkManager->setChunkGenerationDistanceChunks(*pendingGenerationDistanceChunks);
        }
        if (pendingStreamingCamera.has_value() && m_chunkManager) {
            m_chunkManager->setStreamingCamera(*pendingStreamingCamera);
        }
        if (pendingTerrainSettings.has_value()) {
            if (m_heightmapGenerator) {
                m_heightmapGenerator->setSettings(*pendingTerrainSettings);
            }
            if (m_chunkManager) {
                m_chunkManager->rebuildActiveTerrain();
            }
        }
        if (m_chunkManager) {
            for (const WorldChunkManager::VoxelEditRequest& placement : pendingVoxelPlacements) {
                m_chunkManager->requestPlaceVoxel(placement.voxelCoord, placement.material);
            }
            for (const std::array<int, 3>& voxelCoord : pendingVoxelRemovals) {
                m_chunkManager->requestRemoveVoxel(voxelCoord);
            }
        }
        if ((tickRequested || pendingTerrainSettings.has_value()) && m_chunkManager) {
            m_chunkManager->update(0.0F);
        }

        publishSnapshot();

        if (stopWorker) {
            return;
        }
    }
}

void World::publishSnapshot()
{
    Snapshot snapshot{};
    if (m_chunkManager) {
        snapshot.residentChunkCount = m_chunkManager->getResidentChunkCount();
        snapshot.inFlightChunkCount = m_chunkManager->getInFlightChunkCount();
        snapshot.pendingChunkCount = m_chunkManager->getPendingChunkCount();
        snapshot.renderRevision = m_chunkManager->renderRevision();
        snapshot.chunkDebugData = m_chunkManager->buildChunkDebugData();
        snapshot.renderData = m_chunkManager->buildRenderData();
    }
    if (m_heightmapGenerator) {
        snapshot.terrainSettings = m_heightmapGenerator->settings();
        snapshot.terrainHeightmapTiles = m_heightmapGenerator->cachedTiles();
    }

    std::scoped_lock lock(m_snapshotMutex);
    m_snapshot = std::move(snapshot);
}

} // namespace Meridian
