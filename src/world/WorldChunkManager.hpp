#pragma once

#include "renderer/CameraState.hpp"
#include "world/ChunkGenerationVisibility.hpp"
#include "world/WorldData.hpp"
#include "world/TerrainHeightmapGenerator.hpp"
#include "world/WorldRenderData.hpp"
#include "world/WorldSpatialHashGrid.hpp"

#include <atomic>
#include <array>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Meridian {

class TaskSystem;
class WorldChunkDatabase;

class WorldChunkManager final {
public:
    struct VoxelEditRequest {
        std::array<int, 3> voxelCoord{};
        VoxelMaterialId material{VoxelMaterialId::Air};
    };

    WorldChunkManager(TaskSystem& taskSystem, TerrainHeightmapGenerator* heightmapGenerator) noexcept;
    ~WorldChunkManager() = default;

    WorldChunkManager(const WorldChunkManager&) = delete;
    WorldChunkManager& operator=(const WorldChunkManager&) = delete;
    WorldChunkManager(WorldChunkManager&&) = delete;
    WorldChunkManager& operator=(WorldChunkManager&&) = delete;

    [[nodiscard]] bool init();
    void shutdown();
    void update(float deltaTimeSeconds);

    [[nodiscard]] std::size_t getResidentChunkCount() const noexcept;
    [[nodiscard]] std::size_t getInFlightChunkCount() const noexcept;
    [[nodiscard]] std::size_t getPendingChunkCount() const noexcept;
    [[nodiscard]] std::uint64_t renderRevision() const noexcept;
    [[nodiscard]] std::vector<WorldChunkDebugData> buildChunkDebugData() const;
    [[nodiscard]] std::vector<WorldChunkRenderData> buildRenderData() const;

    void setInfiniteChunkStreamingEnabled(bool enabled) noexcept;
    void setFixedChunkGridSize(int gridSize) noexcept;
    void setStreamingCamera(const CameraRenderState& cameraState) noexcept;
    void setChunkGenerationDistanceChunks(float generationDistanceChunks) noexcept;
    void rebuildActiveTerrain();
    void requestPlaceVoxel(std::array<int, 3> voxelCoord, VoxelMaterialId material);
    void requestRemoveVoxel(std::array<int, 3> voxelCoord);

private:
    enum class ChunkStatus {
        Requested,
        LoadingFromDatabase,
        Generating,
        DeferredGeneration,
        Resident,
    };

    struct ChunkRecord {
        ChunkCoord coord;
        ChunkKey key{0};
        ChunkStatus status{ChunkStatus::Requested};
    };

    struct ChunkJobResult {
        WorldChunkStorage chunkStorage;
        bool loadedFromDatabase{false};
    };

    struct ChunkJob {
        ChunkCoord coord;
        ChunkKey key{0};
        std::shared_ptr<std::atomic<ChunkStatus>> status;
        std::future<std::optional<ChunkJobResult>> future;
    };

    struct Snapshot {
        std::size_t residentChunkCount{0};
        std::size_t inFlightChunkCount{0};
        std::size_t pendingChunkCount{0};
        std::uint64_t renderRevision{0};
        std::vector<WorldChunkDebugData> chunkDebugData;
        std::vector<WorldChunkRenderData> renderData;
    };

    void workerMain(std::promise<bool> initResult);
    void updateWorker();
    void setInfiniteChunkStreamingEnabledWorker(bool enabled) noexcept;
    void setFixedChunkGridSizeWorker(int gridSize) noexcept;
    void setStreamingCameraWorker(const CameraRenderState& cameraState) noexcept;
    void setChunkGenerationDistanceChunksWorker(float generationDistanceChunks) noexcept;
    void rebuildActiveTerrainWorker();
    void placeVoxelWorker(std::array<int, 3> voxelCoord, VoxelMaterialId material);
    void removeVoxelWorker(std::array<int, 3> voxelCoord);
    void publishSnapshot();

    void queueChunksAroundFocus();
    void requestChunk(ChunkCoord coord);
    void dispatchChunkJobs();
    void collectCompletedJobs();
    void drainInFlightJobs();
    void refreshInFlightChunkStatuses() noexcept;
    void pruneChunksOutsideRetention();
    void persistResidentChunks();
    void persistResidentChunk(const WorldChunkStorage& chunkStorage);
    void cacheResidentChunkRenderData(const WorldChunkStorage& chunkStorage);
    [[nodiscard]] bool shouldKeepChunk(ChunkCoord coord) const noexcept;
    [[nodiscard]] bool shouldRequestChunk(ChunkCoord coord) const noexcept;
    [[nodiscard]] bool shouldGenerateChunk(ChunkCoord coord) const noexcept;
    [[nodiscard]] bool usesFixedChunkGrid() const noexcept;
    [[nodiscard]] int fixedChunkGridRadiusXZ() const noexcept;
    [[nodiscard]] int generationRadiusXZ() const noexcept;
    [[nodiscard]] int retentionRadiusXZ() const noexcept;
    [[nodiscard]] static WorldChunkRenderData createRenderData(const WorldChunkStorage& chunkStorage);

    [[nodiscard]] static ChunkJobResult generateChunk(
        ChunkCoord coord,
        std::shared_ptr<const TerrainHeightmapTile> heightmapTile,
        TerrainHeightmapSettings heightmapSettings);
    [[nodiscard]] static std::vector<VoxelSample> generateHeightmapChunkVoxels(
        ChunkCoord coord,
        const TerrainHeightmapTile& heightmapTile,
        const TerrainHeightmapSettings& heightmapSettings);
    [[nodiscard]] static std::vector<VoxelSample> generateDefaultChunkVoxels(ChunkCoord coord);

    static constexpr std::size_t kMaxConcurrentJobs{2};
    static constexpr int kStreamChunksBelowFocus{3};
    static constexpr int kStreamChunksAboveFocus{1};
    static constexpr int kRetentionChunksBelowFocus{4};
    static constexpr int kRetentionChunksAboveFocus{2};
    static constexpr float kDefaultGenerationDistanceChunks{8.0F};
    static constexpr bool kDefaultInfiniteChunkStreamingEnabled{false};
    static constexpr int kDefaultFixedChunkGridSize{3};
    static constexpr int kMaxFixedChunkGridSize{65};
    static constexpr float kRetentionPaddingChunks{1.0F};

    TaskSystem& m_tasks;
    TerrainHeightmapGenerator* m_heightmapGenerator{nullptr};
    mutable std::mutex m_snapshotMutex;
    Snapshot m_snapshot;
    std::mutex m_commandMutex;
    std::condition_variable m_commandCondition;
    std::thread m_workerThread;
    bool m_pendingInfiniteChunkStreamingEnabled{kDefaultInfiniteChunkStreamingEnabled};
    int m_pendingFixedChunkGridSize{kDefaultFixedChunkGridSize};
    CameraRenderState m_pendingStreamingCameraState{};
    float m_pendingGenerationDistanceChunks{kDefaultGenerationDistanceChunks};
    std::vector<VoxelEditRequest> m_pendingVoxelPlacements;
    std::vector<std::array<int, 3>> m_pendingVoxelRemovals;
    bool m_stopWorker{false};
    bool m_updateRequested{false};
    bool m_rebuildRequested{false};
    bool m_hasPendingInfiniteChunkStreamingEnabled{false};
    bool m_hasPendingFixedChunkGridSize{false};
    bool m_hasPendingStreamingCamera{false};
    bool m_hasPendingGenerationDistance{false};
    std::shared_ptr<WorldChunkDatabase> m_chunkDatabase;
    bool m_initialised{false};
    bool m_infiniteChunkStreamingEnabled{kDefaultInfiniteChunkStreamingEnabled};
    int m_fixedChunkGridSize{kDefaultFixedChunkGridSize};
    bool m_hasStreamingCamera{false};
    bool m_hasFixedStreamingFocus{false};
    ChunkCoord m_streamingFocusChunk{};
    CameraRenderState m_streamingCameraState{};
    ChunkGenerationVisibility m_chunkGenerationVisibility;
    float m_generationDistanceChunks{kDefaultGenerationDistanceChunks};
    std::deque<ChunkCoord> m_pendingRequests;
    std::vector<ChunkJob> m_inFlightJobs;
    std::unordered_map<ChunkKey, ChunkRecord> m_chunkRecords;
    std::unordered_map<ChunkKey, WorldChunkRenderData> m_renderChunkData;
    std::unordered_set<ChunkKey> m_solidOccluderKeys;
    WorldSpatialHashGrid m_residentChunks;
    std::uint64_t m_renderRevision{0};
};

} // namespace Meridian