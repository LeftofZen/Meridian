#pragma once

#include "renderer/IRenderFeature.hpp"
#include "renderer/RenderStateStore.hpp"

#include <array>
#include <functional>
#include <unordered_map>

namespace Meridian {

class VulkanContext;

class WorldSceneRenderer final : public IRenderFeature {
public:
    WorldSceneRenderer() = default;

    [[nodiscard]] const char* name() const noexcept override { return "World Scene"; }

    void setRenderStateStore(RenderStateStore& renderStateStore) noexcept
    {
        m_renderStateStore = &renderStateStore;
    }

    void setRemoveVoxelCallback(std::function<void(std::array<int, 3>)> removeVoxel)
    {
        m_removeVoxel = std::move(removeVoxel);
    }

    void setPlaceVoxelCallback(std::function<void(std::array<int, 3>)> placeVoxel)
    {
        m_placeVoxel = std::move(placeVoxel);
    }

    bool init(VulkanContext& context) override;
    void shutdown() override;
    void handleEvent(const SDL_Event& event) override;
    void configureFrame(RenderFrameConfig& config) override;
    void beginFrame() override;

private:
    struct LightGizmoDragState {
        bool active{false};
        bool pointLight{true};
        std::size_t lightIndex{0};
        int axisIndex{0};
        std::array<float, 3> startPosition{};
        float startAxisParameter{0.0F};
    };

    struct LookedAtVoxelState {
        bool valid{false};
        bool hasPlacementTarget{false};
        ChunkCoord coord{};
        ChunkCoord placementCoord{};
        VoxelMaterialId material{VoxelMaterialId::Air};
    };

    void drawChunkWireframeOverlay();
    void rebuildFrameChunkLookup();
    void updateLookedAtVoxelState();
    void drawCenterReticle();
    void drawLookedAtVoxelOverlay();
    void drawLightGizmoOverlay();
    void clearActiveLightDrag() noexcept;
    [[nodiscard]] float residentChunkBlend() const noexcept;

    VulkanContext* m_context{nullptr};
    RenderStateStore* m_renderStateStore{nullptr};
    RenderStateSnapshot m_renderStateSnapshot;
    bool m_chunkWireframeEnabled{false};
    LightGizmoDragState m_activeLightDrag;
    LookedAtVoxelState m_lookedAtVoxel;
    std::unordered_map<ChunkKey, const WorldChunkRenderData*> m_frameChunkLookup;
    std::function<void(std::array<int, 3>)> m_removeVoxel;
    std::function<void(std::array<int, 3>)> m_placeVoxel;
};

} // namespace Meridian
