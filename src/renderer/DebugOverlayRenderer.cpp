#include "renderer/DebugOverlayRenderer.hpp"
#include "renderer/VulkanContext.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <unordered_map>

namespace Meridian {

namespace {

enum class TerrainHeightmapPreviewChannel : int {
    Height = 0,
    RidgeMap = 1,
    Erosion = 2,
    TreeCoverage = 3,
};

struct TerrainChannelRange {
    float minimum{0.0F};
    float maximum{1.0F};
    bool hasSamples{false};
};

[[nodiscard]] std::array<float, 3> normalizeDirection(std::array<float, 3> direction) noexcept
{
    const float lengthSquared =
        direction[0] * direction[0] +
        direction[1] * direction[1] +
        direction[2] * direction[2];
    if (lengthSquared <= 0.0001F) {
        return {0.0F, 1.0F, 0.0F};
    }

    const float inverseLength = 1.0F / std::sqrt(lengthSquared);
    return {
        direction[0] * inverseLength,
        direction[1] * inverseLength,
        direction[2] * inverseLength,
    };
}

void sanitizeLightingState(LightingRenderSnapshot& lighting) noexcept
{
    lighting.sun.direction = normalizeDirection(lighting.sun.direction);
    lighting.sun.intensity = std::max(0.0F, lighting.sun.intensity);

    if (lighting.pointLights.size() > kMaxPointLights) {
        lighting.pointLights.resize(kMaxPointLights);
    }
    for (PointLightRenderState& light : lighting.pointLights) {
        light.intensity = std::max(0.0F, light.intensity);
        light.rangeMeters = std::max(0.1F, light.rangeMeters);
    }

    if (lighting.areaLights.size() > kMaxAreaLights) {
        lighting.areaLights.resize(kMaxAreaLights);
    }
    for (AreaLightRenderState& light : lighting.areaLights) {
        light.intensity = std::max(0.0F, light.intensity);
    }
}

[[nodiscard]] PointLightRenderState makePointLight(const CameraRenderState& camera) noexcept
{
    return PointLightRenderState{
        .positionMeters = {
            camera.position[0] + camera.forward[0] * 8.0F,
            camera.position[1] + camera.forward[1] * 8.0F,
            camera.position[2] + camera.forward[2] * 8.0F,
        },
        .color = {1.0F, 0.85F, 0.65F},
        .intensity = 1800.0F,
        .rangeMeters = 24.0F,
    };
}

[[nodiscard]] AreaLightRenderState makeAreaLight(const CameraRenderState& camera) noexcept
{
    return AreaLightRenderState{
        .centerMeters = {
            camera.position[0] + camera.forward[0] * 10.0F,
            camera.position[1] + camera.forward[1] * 10.0F + 2.0F,
            camera.position[2] + camera.forward[2] * 10.0F,
        },
        .rightExtentMeters = {4.0F, 0.0F, 0.0F},
        .upExtentMeters = {0.0F, 0.0F, 2.5F},
        .color = {1.0F, 0.96F, 0.88F},
        .intensity = 6.0F,
        .doubleSided = false,
    };
}

[[nodiscard]] ImU32 makeTerrainPreviewColor(float normalizedHeight) noexcept
{
    const float value = std::clamp(normalizedHeight, 0.0F, 1.0F);
    const std::uint8_t channel = static_cast<std::uint8_t>(value * 255.0F);
    return IM_COL32(channel, channel, channel, 255);
}

[[nodiscard]] TerrainHeightmapPreviewChannel terrainPreviewChannelFromIndex(int index) noexcept
{
    switch (index) {
    case 1:
        return TerrainHeightmapPreviewChannel::RidgeMap;
    case 2:
        return TerrainHeightmapPreviewChannel::Erosion;
    case 3:
        return TerrainHeightmapPreviewChannel::TreeCoverage;
    default:
        return TerrainHeightmapPreviewChannel::Height;
    }
}

[[nodiscard]] const char* terrainPreviewChannelLabel(
    TerrainHeightmapPreviewChannel channel) noexcept
{
    switch (channel) {
    case TerrainHeightmapPreviewChannel::Height:
        return "Height";
    case TerrainHeightmapPreviewChannel::RidgeMap:
        return "Ridge";
    case TerrainHeightmapPreviewChannel::Erosion:
        return "Erosion";
    case TerrainHeightmapPreviewChannel::TreeCoverage:
        return "Tree Coverage";
    }

    return "Height";
}

[[nodiscard]] const char* terrainPreviewChannelUnits(
    TerrainHeightmapPreviewChannel channel) noexcept
{
    return channel == TerrainHeightmapPreviewChannel::Height ? "m" : "normalized";
}

[[nodiscard]] const std::vector<float>* terrainPreviewSamples(
    const TerrainHeightmapTile& tile,
    TerrainHeightmapPreviewChannel channel) noexcept
{
    switch (channel) {
    case TerrainHeightmapPreviewChannel::Height:
        return &tile.grayscale;
    case TerrainHeightmapPreviewChannel::RidgeMap:
        return &tile.ridgeMap;
    case TerrainHeightmapPreviewChannel::Erosion:
        return &tile.erosion;
    case TerrainHeightmapPreviewChannel::TreeCoverage:
        return &tile.treeCoverage;
    }

    return &tile.grayscale;
}

[[nodiscard]] ImU32 makeTerrainPreviewColor(
    float normalizedValue,
    TerrainHeightmapPreviewChannel channel) noexcept
{
    const float value = std::clamp(normalizedValue, 0.0F, 1.0F);

    switch (channel) {
    case TerrainHeightmapPreviewChannel::Height: {
        const std::uint8_t grayscale = static_cast<std::uint8_t>(value * 255.0F);
        return IM_COL32(grayscale, grayscale, grayscale, 255);
    }
    case TerrainHeightmapPreviewChannel::RidgeMap:
        return IM_COL32(
            static_cast<std::uint8_t>(48.0F + value * 207.0F),
            static_cast<std::uint8_t>(24.0F + value * 168.0F),
            static_cast<std::uint8_t>(16.0F + value * 96.0F),
            255);
    case TerrainHeightmapPreviewChannel::Erosion:
        return IM_COL32(
            static_cast<std::uint8_t>(16.0F + value * 64.0F),
            static_cast<std::uint8_t>(48.0F + value * 144.0F),
            static_cast<std::uint8_t>(88.0F + value * 167.0F),
            255);
    case TerrainHeightmapPreviewChannel::TreeCoverage:
        return IM_COL32(
            static_cast<std::uint8_t>(18.0F + value * 66.0F),
            static_cast<std::uint8_t>(36.0F + value * 186.0F),
            static_cast<std::uint8_t>(18.0F + value * 66.0F),
            255);
    }

    return makeTerrainPreviewColor(value);
}

[[nodiscard]] TerrainChannelRange computeTerrainChannelRange(
    const std::vector<std::shared_ptr<const TerrainHeightmapTile>>& tiles,
    TerrainHeightmapPreviewChannel channel) noexcept
{
    TerrainChannelRange range{};

    for (const std::shared_ptr<const TerrainHeightmapTile>& tile : tiles) {
        if (!tile) {
            continue;
        }

        const std::vector<float>* samples = terrainPreviewSamples(*tile, channel);
        if (samples == nullptr || samples->empty()) {
            continue;
        }

        const auto [minimumIt, maximumIt] = std::minmax_element(samples->begin(), samples->end());
        if (!range.hasSamples) {
            range.minimum = *minimumIt;
            range.maximum = *maximumIt;
            range.hasSamples = true;
            continue;
        }

        range.minimum = std::min(range.minimum, *minimumIt);
        range.maximum = std::max(range.maximum, *maximumIt);
    }

    if (!range.hasSamples) {
        range.minimum = 0.0F;
        range.maximum = 1.0F;
    }

    return range;
}

[[nodiscard]] const char* chunkDebugStateLabel(const WorldChunkDebugData& chunk) noexcept
{
    switch (chunk.state) {
    case WorldChunkDebugState::Requested:
        return "Queued";
    case WorldChunkDebugState::LoadingFromDatabase:
        return "Loading Cache";
    case WorldChunkDebugState::Generating:
        return "Generating";
    case WorldChunkDebugState::Resident:
        return chunk.hasRenderableContent ? "Generated" : "Generated Empty";
    }

    return "Unknown";
}

[[nodiscard]] bool chunkDebugStateVisible(
    const WorldChunkDebugData& chunk,
    bool showQueued,
    bool showLoading,
    bool showGenerating,
    bool showGenerated) noexcept
{
    switch (chunk.state) {
    case WorldChunkDebugState::Requested:
        return showQueued;
    case WorldChunkDebugState::LoadingFromDatabase:
        return showLoading;
    case WorldChunkDebugState::Generating:
        return showGenerating;
    case WorldChunkDebugState::Resident:
        return showGenerated;
    }

    return false;
}

void drawTerrainMosaic(
    const std::vector<std::shared_ptr<const TerrainHeightmapTile>>& tiles,
    const std::vector<WorldChunkDebugData>& chunkDebugData,
    int selectedChunkSliceY,
    bool showQueued,
    bool showLoading,
    bool showGenerating,
    bool showGenerated,
    TerrainHeightmapPreviewChannel channel,
    const TerrainChannelRange& range,
    const CameraRenderState& camera)
{
    constexpr float kViewerHeight = 420.0F;
    constexpr float kCanvasPadding = 12.0F;
    constexpr float kPreferredChunkExtent = 96.0F;
    constexpr float kMinimumChunkExtent = 24.0F;
    constexpr float kCameraMarkerRadius = 5.0F;
    constexpr float kLegendWidth = 184.0F;
    constexpr float kLegendHeight = 136.0F;
    const bool showHeightmapSamples = selectedChunkSliceY == 0;

    std::unordered_map<ChunkKey, WorldChunkDebugData> sliceChunkLookup;
    sliceChunkLookup.reserve(chunkDebugData.size());
    std::unordered_map<ChunkKey, WorldChunkDebugData> visibleChunkLookup;
    visibleChunkLookup.reserve(chunkDebugData.size());

    for (const WorldChunkDebugData& chunk : chunkDebugData) {
        if (chunk.coord.y != selectedChunkSliceY) {
            continue;
        }

        const ChunkKey key = makeChunkKey(chunk.coord);
        sliceChunkLookup.insert_or_assign(key, chunk);
        if (chunkDebugStateVisible(
                chunk,
                showQueued,
                showLoading,
                showGenerating,
                showGenerated)) {
            visibleChunkLookup.insert_or_assign(key, chunk);
        }
    }

    int minimumChunkX = std::numeric_limits<int>::max();
    int maximumChunkX = std::numeric_limits<int>::min();
    int minimumChunkZ = std::numeric_limits<int>::max();
    int maximumChunkZ = std::numeric_limits<int>::min();
    bool hasSliceChunk = false;

    for (const auto& [key, chunk] : sliceChunkLookup) {
        (void)key;

        minimumChunkX = std::min(minimumChunkX, chunk.coord.x);
        maximumChunkX = std::max(maximumChunkX, chunk.coord.x);
        minimumChunkZ = std::min(minimumChunkZ, chunk.coord.z);
        maximumChunkZ = std::max(maximumChunkZ, chunk.coord.z);
        hasSliceChunk = true;
    }

    if (!hasSliceChunk) {
        ImGui::TextDisabled("No chunk activity is available on slice Y=%d.", selectedChunkSliceY);
        return;
    }

    if (visibleChunkLookup.empty()) {
        ImGui::TextDisabled("No visible chunk activity for the selected filters on slice Y=%d.", selectedChunkSliceY);
        return;
    }

    ImGui::BeginChild(
        "TerrainHeightmapViewer",
        ImVec2(0.0F, kViewerHeight),
        true,
        ImGuiWindowFlags_HorizontalScrollbar);

    const int chunkSpanX = maximumChunkX - minimumChunkX + 1;
    const int chunkSpanZ = maximumChunkZ - minimumChunkZ + 1;
    const float availableWidth = std::max(ImGui::GetContentRegionAvail().x, 1.0F);
    const float chunkExtent = std::clamp(
        (availableWidth - kCanvasPadding * 2.0F) / static_cast<float>(chunkSpanX),
        kMinimumChunkExtent,
        kPreferredChunkExtent);
    const ImVec2 canvasSize(
        kCanvasPadding * 2.0F + chunkExtent * static_cast<float>(chunkSpanX),
        kCanvasPadding * 2.0F + chunkExtent * static_cast<float>(chunkSpanZ));

    ImGui::InvisibleButton("##terrain_heightmap_mosaic", canvasSize);
    const ImVec2 canvasMin = ImGui::GetItemRectMin();
    const ImVec2 canvasMax = ImGui::GetItemRectMax();
    const ImVec2 mosaicMin(canvasMin.x + kCanvasPadding, canvasMin.y + kCanvasPadding);
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(canvasMin, canvasMax, IM_COL32(14, 16, 20, 255));

    std::unordered_map<ChunkKey, const TerrainHeightmapTile*> tileLookup;
    if (showHeightmapSamples) {
        tileLookup.reserve(tiles.size());
        for (const std::shared_ptr<const TerrainHeightmapTile>& tile : tiles) {
            if (!tile || tile->resolution == 0) {
                continue;
            }

            const std::vector<float>* samples = terrainPreviewSamples(*tile, channel);
            if (samples == nullptr || samples->size() !=
                                          static_cast<std::size_t>(tile->resolution) * tile->resolution) {
                continue;
            }

            const ChunkKey tileKey = makeChunkKey(ChunkCoord{.x = tile->coord.x, .y = 0, .z = tile->coord.z});
            if (visibleChunkLookup.find(tileKey) == visibleChunkLookup.end()) {
                continue;
            }

            tileLookup.insert_or_assign(
                tileKey,
                tile.get());
        }
    }

    const auto tileMinForCoord = [&](ChunkCoord coord) {
        return ImVec2(
            mosaicMin.x + static_cast<float>(coord.x - minimumChunkX) * chunkExtent,
            mosaicMin.y + static_cast<float>(coord.z - minimumChunkZ) * chunkExtent);
    };

    const auto tileMaxForCoord = [&](ChunkCoord coord) {
        const ImVec2 tileMin = tileMinForCoord(coord);
        return ImVec2(tileMin.x + chunkExtent, tileMin.y + chunkExtent);
    };

    const auto chunkStatusColor = [](const WorldChunkDebugData& chunk) {
        switch (chunk.state) {
        case WorldChunkDebugState::Requested:
            return IM_COL32(232, 76, 61, 255);
        case WorldChunkDebugState::LoadingFromDatabase:
            return IM_COL32(72, 152, 255, 255);
        case WorldChunkDebugState::Generating:
            return IM_COL32(246, 198, 66, 255);
        case WorldChunkDebugState::Resident:
            return chunk.hasRenderableContent
                ? IM_COL32(84, 196, 98, 255)
                : IM_COL32(156, 164, 176, 255);
        default:
            return IM_COL32(255, 255, 255, 255);
        }
    };

    const auto drawLegendEntry = [&](ImVec2 position, ImU32 color, const char* label, int count) {
        drawList->AddCircleFilled(ImVec2(position.x + 6.0F, position.y + 8.0F), 5.0F, color);
        drawList->AddCircle(ImVec2(position.x + 6.0F, position.y + 8.0F), 6.0F, IM_COL32(16, 18, 20, 255));

        char entryText[64]{};
        std::snprintf(entryText, sizeof(entryText), "%s: %d", label, count);
        drawList->AddText(
            ImVec2(position.x + 18.0F, position.y),
            IM_COL32(240, 240, 240, 224),
            entryText);
    };

    for (int gridX = 0; gridX <= chunkSpanX; ++gridX) {
        const float x = mosaicMin.x + static_cast<float>(gridX) * chunkExtent;
        drawList->AddLine(
            ImVec2(x, mosaicMin.y),
            ImVec2(x, mosaicMin.y + chunkExtent * static_cast<float>(chunkSpanZ)),
            IM_COL32(255, 255, 255, 24));
    }
    for (int gridZ = 0; gridZ <= chunkSpanZ; ++gridZ) {
        const float y = mosaicMin.y + static_cast<float>(gridZ) * chunkExtent;
        drawList->AddLine(
            ImVec2(mosaicMin.x, y),
            ImVec2(mosaicMin.x + chunkExtent * static_cast<float>(chunkSpanX), y),
            IM_COL32(255, 255, 255, 24));
    }

    const float valueRange = std::max(range.maximum - range.minimum, 0.0001F);
    if (showHeightmapSamples) {
        for (const auto& [key, tile] : tileLookup) {
            (void)key;
            if (tile == nullptr || tile->resolution == 0) {
                continue;
            }

            const std::vector<float>* samples = terrainPreviewSamples(*tile, channel);
            if (samples == nullptr || samples->size() !=
                                          static_cast<std::size_t>(tile->resolution) * tile->resolution) {
                continue;
            }

            const ImVec2 tileMin = tileMinForCoord(tile->coord);
            const ImVec2 tileMax = tileMaxForCoord(tile->coord);
            const float tileOriginX = tileMin.x;
            const float tileOriginY = tileMin.y;
            const float sampleWidth = chunkExtent / static_cast<float>(tile->resolution);
            const float sampleHeight = chunkExtent / static_cast<float>(tile->resolution);

            for (std::uint32_t row = 0; row < tile->resolution; ++row) {
                for (std::uint32_t column = 0; column < tile->resolution; ++column) {
                    const std::size_t sampleIndex =
                        static_cast<std::size_t>(row) * tile->resolution + column;
                    const float normalizedValue = ((*samples)[sampleIndex] - range.minimum) / valueRange;
                    const ImVec2 sampleMin(
                        tileOriginX + static_cast<float>(column) * sampleWidth,
                        tileOriginY + static_cast<float>(row) * sampleHeight);
                    const ImVec2 sampleMax(sampleMin.x + sampleWidth, sampleMin.y + sampleHeight);
                    drawList->AddRectFilled(
                        sampleMin,
                        sampleMax,
                        makeTerrainPreviewColor(normalizedValue, channel));
                }
            }

            drawList->AddRect(tileMin, tileMax, IM_COL32(255, 255, 255, 72));

            char label[32]{};
            std::snprintf(label, sizeof(label), "(%d, %d)", tile->coord.x, tile->coord.z);
            drawList->AddText(
                ImVec2(tileMin.x + 16.0F, tileMin.y + 4.0F),
                IM_COL32(255, 255, 255, 196),
                label);
        }
    }

    for (const auto& [key, chunk] : visibleChunkLookup) {
        (void)key;
        const ImVec2 tileMin = tileMinForCoord(chunk.coord);
        const ImVec2 badgeCenter(tileMin.x + 8.0F, tileMin.y + 8.0F);
        drawList->AddCircleFilled(badgeCenter, 4.5F, chunkStatusColor(chunk));
        drawList->AddCircle(badgeCenter, 5.5F, IM_COL32(18, 20, 24, 255), 0, 1.25F);
    }

    int queuedCount = 0;
    int loadingCount = 0;
    int generatingCount = 0;
    int generatedCount = 0;
    int generatedEmptyCount = 0;
    for (const auto& [key, chunk] : visibleChunkLookup) {
        (void)key;
        switch (chunk.state) {
        case WorldChunkDebugState::Requested:
            ++queuedCount;
            break;
        case WorldChunkDebugState::LoadingFromDatabase:
            ++loadingCount;
            break;
        case WorldChunkDebugState::Generating:
            ++generatingCount;
            break;
        case WorldChunkDebugState::Resident:
            if (chunk.hasRenderableContent) {
                ++generatedCount;
            } else {
                ++generatedEmptyCount;
            }
            break;
        }
    }
    const int totalVisibleCells = chunkSpanX * chunkSpanZ;
    const int notGeneratedCount = std::max(
        0,
        totalVisibleCells - static_cast<int>(sliceChunkLookup.size()));

    const ImVec2 legendMin(canvasMax.x - kLegendWidth - 10.0F, canvasMin.y + 10.0F);
    const ImVec2 legendMax(legendMin.x + kLegendWidth, legendMin.y + kLegendHeight);
    drawList->AddRectFilled(legendMin, legendMax, IM_COL32(10, 12, 16, 232), 8.0F);
    drawList->AddRect(legendMin, legendMax, IM_COL32(255, 255, 255, 40), 8.0F);
    drawList->AddText(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 8.0F),
        IM_COL32(255, 255, 255, 224),
        "Chunk States");
    drawLegendEntry(ImVec2(legendMin.x + 10.0F, legendMin.y + 28.0F), IM_COL32(20, 20, 20, 255), "Not Generated", notGeneratedCount);
    drawLegendEntry(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 46.0F),
        chunkStatusColor(WorldChunkDebugData{.state = WorldChunkDebugState::Requested}),
        "Queued",
        queuedCount);
    drawLegendEntry(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 64.0F),
        chunkStatusColor(WorldChunkDebugData{.state = WorldChunkDebugState::LoadingFromDatabase}),
        "Loading",
        loadingCount);
    drawLegendEntry(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 82.0F),
        chunkStatusColor(WorldChunkDebugData{.state = WorldChunkDebugState::Generating}),
        "Generating",
        generatingCount);
    drawLegendEntry(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 100.0F),
        chunkStatusColor(WorldChunkDebugData{.state = WorldChunkDebugState::Resident, .hasRenderableContent = true}),
        "Generated",
        generatedCount);
    drawLegendEntry(
        ImVec2(legendMin.x + 10.0F, legendMin.y + 118.0F),
        chunkStatusColor(WorldChunkDebugData{.state = WorldChunkDebugState::Resident, .hasRenderableContent = false}),
        "Generated Empty",
        generatedEmptyCount);

    const float cameraChunkX = camera.position[0] / static_cast<float>(kWorldChunkSize);
    const float cameraChunkZ = camera.position[2] / static_cast<float>(kWorldChunkSize);
    const ImVec2 cameraMarker(
        mosaicMin.x + (cameraChunkX - static_cast<float>(minimumChunkX)) * chunkExtent,
        mosaicMin.y + (cameraChunkZ - static_cast<float>(minimumChunkZ)) * chunkExtent);
    const bool cameraInsideMosaic =
        cameraMarker.x >= mosaicMin.x &&
        cameraMarker.x <= mosaicMin.x + chunkExtent * static_cast<float>(chunkSpanX) &&
        cameraMarker.y >= mosaicMin.y &&
        cameraMarker.y <= mosaicMin.y + chunkExtent * static_cast<float>(chunkSpanZ);
    if (cameraInsideMosaic) {
        drawList->AddCircleFilled(cameraMarker, kCameraMarkerRadius, IM_COL32(255, 96, 96, 255));
        drawList->AddCircle(cameraMarker, kCameraMarkerRadius + 2.0F, IM_COL32(255, 255, 255, 192));
        drawList->AddText(
            ImVec2(cameraMarker.x + 8.0F, cameraMarker.y - 18.0F),
            IM_COL32(255, 220, 220, 255),
            "Camera");
    }

    const ImVec2 mousePosition = ImGui::GetIO().MousePos;
    const bool mouseInsideMosaic =
        mousePosition.x >= mosaicMin.x &&
        mousePosition.x < mosaicMin.x + chunkExtent * static_cast<float>(chunkSpanX) &&
        mousePosition.y >= mosaicMin.y &&
        mousePosition.y < mosaicMin.y + chunkExtent * static_cast<float>(chunkSpanZ);
    if (ImGui::IsItemHovered() && mouseInsideMosaic) {
        const int hoverColumn = std::clamp(
            static_cast<int>((mousePosition.x - mosaicMin.x) / chunkExtent),
            0,
            chunkSpanX - 1);
        const int hoverRow = std::clamp(
            static_cast<int>((mousePosition.y - mosaicMin.y) / chunkExtent),
            0,
            chunkSpanZ - 1);
        const ChunkCoord hoveredCoord{
            .x = minimumChunkX + hoverColumn,
            .y = selectedChunkSliceY,
            .z = minimumChunkZ + hoverRow,
        };
        const ChunkKey hoveredKey = makeChunkKey(hoveredCoord);
        const auto chunkStateIt = sliceChunkLookup.find(hoveredKey);
        const bool isFilteredOut =
            chunkStateIt != sliceChunkLookup.end() &&
            visibleChunkLookup.find(hoveredKey) == visibleChunkLookup.end();
        const bool hasHeightmapTile =
            tileLookup.find(makeChunkKey(ChunkCoord{
                .x = hoveredCoord.x,
                .y = 0,
                .z = hoveredCoord.z,
            })) != tileLookup.end();

        ImGui::BeginTooltip();
        ImGui::Text("Chunk (%d, %d, %d)", hoveredCoord.x, hoveredCoord.y, hoveredCoord.z);
        ImGui::Text(
            "State: %s",
            chunkStateIt != sliceChunkLookup.end()
                ? chunkDebugStateLabel(chunkStateIt->second)
                : "Not Generated");
        if (isFilteredOut) {
            ImGui::TextUnformatted("Filtered out by current state filter");
        }
        if (showHeightmapSamples) {
            ImGui::Text("Heightmap: %s", hasHeightmapTile ? "Cached" : "Unavailable");
        } else {
            ImGui::TextUnformatted("Heightmap: Surface-only preview");
        }
        ImGui::EndTooltip();
    }

    drawList->AddRect(canvasMin, canvasMax, IM_COL32(255, 255, 255, 48));
    ImGui::EndChild();
}

} // namespace

bool DebugOverlayRenderer::init(VulkanContext& context)
{
    m_context = &context;
    return true;
}

void DebugOverlayRenderer::shutdown()
{
    m_context = nullptr;
}

void DebugOverlayRenderer::beginFrame()
{
    if (m_context == nullptr || m_renderStateStore == nullptr) {
        return;
    }

    m_renderStateSnapshot = m_renderStateStore->snapshot();
    buildRenderingWindow();
    buildTerrainWindow();
    buildLightingWindow();
}

void DebugOverlayRenderer::buildRenderingWindow()
{
    if (m_context == nullptr || m_renderStateStore == nullptr) {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(540.0F, 0.0F), ImGuiCond_FirstUseEver);
    ImGui::Begin("Rendering & Path Tracing");
    ImGui::Text(
        "Update delta: %.3f ms (%.1f UPS)",
        m_renderStateSnapshot.timing.updateDeltaMilliseconds,
        m_renderStateSnapshot.timing.updatesPerSecond);
    ImGui::Text("Update CPU: %.3f ms", m_renderStateSnapshot.timing.updateCpuMilliseconds);
    ImGui::Text(
        "Render delta: %.3f ms (%.1f FPS)",
        m_renderStateSnapshot.timing.renderDeltaMilliseconds,
        m_renderStateSnapshot.timing.framesPerSecond);
    ImGui::Text("Render CPU: %.3f ms", m_renderStateSnapshot.timing.renderCpuMilliseconds);
    const VkExtent2D renderTargetExtent = m_context->getSwapchainExtent();
    ImGui::Text(
        "Render target: %u x %u",
        renderTargetExtent.width,
        renderTargetExtent.height);
    ImGui::Text(
        "Camera: (%.1f, %.1f, %.1f)",
        m_renderStateSnapshot.camera.position[0],
        m_renderStateSnapshot.camera.position[1],
        m_renderStateSnapshot.camera.position[2]);

    if (m_getUpdateRateLimit && m_setUpdateRateLimit) {
        float updateRateLimit = m_getUpdateRateLimit();
        if (ImGui::SliderFloat("UPS Limit", &updateRateLimit, 30.0F, 1000.0F, "%.0f")) {
            m_setUpdateRateLimit(updateRateLimit);
        }
    }

    bool vsyncEnabled = m_context->isVSyncEnabled();
    if (ImGui::Checkbox("VSync", &vsyncEnabled)) {
        m_context->setVSyncEnabled(vsyncEnabled);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", m_context->getPresentModeName());

    if (m_context->supportsFragmentShadingRate()) {
        const std::span<const std::uint32_t> supportedRates =
            m_context->supportedFragmentShadingRates();
        if (!supportedRates.empty()) {
            std::size_t selectedRateIndex = 0;
            const auto selectedRate = std::find(
                supportedRates.begin(),
                supportedRates.end(),
                m_context->fragmentShadingRateTexelSize());
            if (selectedRate != supportedRates.end()) {
                selectedRateIndex = static_cast<std::size_t>(
                    std::distance(supportedRates.begin(), selectedRate));
            }

            int shadingRateIndex = static_cast<int>(selectedRateIndex);
            if (ImGui::SliderInt(
                    "Fragment Shading Rate",
                    &shadingRateIndex,
                    0,
                    static_cast<int>(supportedRates.size()) - 1,
                    "%d")) {
                m_context->setFragmentShadingRateTexelSize(
                    supportedRates[static_cast<std::size_t>(shadingRateIndex)]);
            }
            ImGui::SameLine();
            ImGui::Text(
                "%ux%u",
                supportedRates[static_cast<std::size_t>(shadingRateIndex)],
                supportedRates[static_cast<std::size_t>(shadingRateIndex)]);
        }
    } else {
        ImGui::TextDisabled("Fragment Shading Rate: unsupported");
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Detailed profiling is emitted to Tracy.");

    if (m_pathTracerSettings != nullptr) {
        ImGui::Separator();
        ImGui::TextUnformatted("Path Tracer");

        int maxBounces = m_pathTracerSettings->maxBounces;
        if (ImGui::SliderInt("Bounces", &maxBounces, 1, 8)) {
            m_pathTracerSettings->maxBounces = maxBounces;
            m_pathTracerSettings->clamp();
        }

        int samplesPerPixel = m_pathTracerSettings->samplesPerPixel;
        if (ImGui::SliderInt("Samples / pixel", &samplesPerPixel, 1, 16)) {
            m_pathTracerSettings->samplesPerPixel = samplesPerPixel;
            m_pathTracerSettings->clamp();
        }

        int maxDdaSteps = m_pathTracerSettings->maxDdaSteps;
        if (ImGui::SliderInt(
            "Max DDA Steps",
            &maxDdaSteps,
            16,
            4096,
            "%d",
            ImGuiSliderFlags_Logarithmic)) {
            m_pathTracerSettings->maxDdaSteps = maxDdaSteps;
            m_pathTracerSettings->clamp();
        }

        float lodFactor = m_pathTracerSettings->lodFactor;
        if (ImGui::SliderFloat(
                "LOD Factor",
                &lodFactor,
                0.0F,
                0.2F,
                "%.4f")) {
            m_pathTracerSettings->lodFactor = lodFactor;
            m_pathTracerSettings->clamp();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Coarsens octree traversal with distance.\n"
                "Distance is measured from the camera to the center of the current\n"
                "SVO node in voxel units.\n"
                "Once a ray reaches occupied world data, the LOD factor limits\n"
                "how many additional child levels get traversed based on that\n"
                "node-to-camera distance. If descending further would exceed the\n"
                "detail budget, the current\n"
                "occupied node is shaded as a coarse hit instead of recursing deeper.\n"
                "0 = off (full resolution).");
        }

        if (ImGui::Button(
                m_pathTracerSettings->denoiserEnabled
                    ? "Denoiser: On"
                    : "Denoiser: Off")) {
            m_pathTracerSettings->denoiserEnabled = !m_pathTracerSettings->denoiserEnabled;
        }
        ImGui::SameLine();
        ImGui::TextDisabled(
            "%s",
            m_pathTracerSettings->denoiserEnabled
                ? "Filtering active"
                : "Showing raw path traced output");

        int denoiserAtrousIterations = m_pathTracerSettings->denoiserAtrousIterations;
        if (ImGui::SliderInt("SVGF Iterations", &denoiserAtrousIterations, 0, 6)) {
            m_pathTracerSettings->denoiserAtrousIterations = denoiserAtrousIterations;
            m_pathTracerSettings->clamp();
        }

        float denoiserTemporalResponse = m_pathTracerSettings->denoiserTemporalResponse;
        if (ImGui::SliderFloat(
                "SVGF Temporal Response",
                &denoiserTemporalResponse,
                0.01F,
                1.0F,
                "%.2f")) {
            m_pathTracerSettings->denoiserTemporalResponse = denoiserTemporalResponse;
            m_pathTracerSettings->clamp();
        }

        float denoiserColorPhi = m_pathTracerSettings->denoiserColorPhi;
        if (ImGui::SliderFloat("SVGF Color Phi", &denoiserColorPhi, 0.1F, 24.0F, "%.2f")) {
            m_pathTracerSettings->denoiserColorPhi = denoiserColorPhi;
            m_pathTracerSettings->clamp();
        }

        float denoiserNormalPhi = m_pathTracerSettings->denoiserNormalPhi;
        if (ImGui::SliderFloat("SVGF Normal Phi", &denoiserNormalPhi, 1.0F, 64.0F, "%.1f")) {
            m_pathTracerSettings->denoiserNormalPhi = denoiserNormalPhi;
            m_pathTracerSettings->clamp();
        }

        float denoiserDepthPhi = m_pathTracerSettings->denoiserDepthPhi;
        if (ImGui::SliderFloat("SVGF Depth Phi", &denoiserDepthPhi, 0.05F, 8.0F, "%.2f")) {
            m_pathTracerSettings->denoiserDepthPhi = denoiserDepthPhi;
            m_pathTracerSettings->clamp();
        }

        float denoiserDifferenceGain = m_pathTracerSettings->denoiserDifferenceGain;
        if (ImGui::SliderFloat(
                "SVGF Difference Gain",
                &denoiserDifferenceGain,
                1.0F,
                32.0F,
                "%.1f")) {
            m_pathTracerSettings->denoiserDifferenceGain = denoiserDifferenceGain;
            m_pathTracerSettings->clamp();
        }

        static constexpr const char* kDenoiserDebugViewLabels[] = {
            "Filtered",
            "Raw",
            "Difference",
            "Split Screen",
        };
        int denoiserDebugView = m_pathTracerSettings->denoiserDebugView;
        if (ImGui::SliderInt(
                "Denoise Debug View",
                &denoiserDebugView,
                PathTracerSettings::kDenoiserDebugViewFiltered,
                PathTracerSettings::kDenoiserDebugViewSplitScreen,
                kDenoiserDebugViewLabels[denoiserDebugView])) {
            m_pathTracerSettings->denoiserDebugView = denoiserDebugView;
            m_pathTracerSettings->clamp();
        }

        ImGui::Spacing();
        if (ImGui::CollapsingHeader("Water", ImGuiTreeNodeFlags_DefaultOpen)) {
            const PathTracerSettings defaultPathTracerSettings{};
            if (ImGui::Button("Reset Water Defaults")) {
                m_pathTracerSettings->waterSurfaceRoughness =
                    defaultPathTracerSettings.waterSurfaceRoughness;
                m_pathTracerSettings->waterDiffuseWeight =
                    defaultPathTracerSettings.waterDiffuseWeight;
                m_pathTracerSettings->waterRefractiveIndex =
                    defaultPathTracerSettings.waterRefractiveIndex;
                m_pathTracerSettings->waterAbsorptionScale =
                    defaultPathTracerSettings.waterAbsorptionScale;
                m_pathTracerSettings->waterMaxSpecularEvents =
                    defaultPathTracerSettings.waterMaxSpecularEvents;
                m_pathTracerSettings->waterAbsorptionCoefficients =
                    defaultPathTracerSettings.waterAbsorptionCoefficients;
                m_pathTracerSettings->waterReflectionTint =
                    defaultPathTracerSettings.waterReflectionTint;
                m_pathTracerSettings->waterTransmissionTint =
                    defaultPathTracerSettings.waterTransmissionTint;
                m_pathTracerSettings->waterUnderwaterLightBoost =
                    defaultPathTracerSettings.waterUnderwaterLightBoost;
                m_pathTracerSettings->waterCausticStrength =
                    defaultPathTracerSettings.waterCausticStrength;
                m_pathTracerSettings->waterCausticScale =
                    defaultPathTracerSettings.waterCausticScale;
                m_pathTracerSettings->waterCausticSharpness =
                    defaultPathTracerSettings.waterCausticSharpness;
                m_pathTracerSettings->clamp();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Restore the built-in water tuning baseline");

            if (ImGui::TreeNodeEx("Surface", ImGuiTreeNodeFlags_DefaultOpen)) {
                int waterMaxSpecularEvents = m_pathTracerSettings->waterMaxSpecularEvents;
                if (ImGui::SliderInt("Interface Events", &waterMaxSpecularEvents, 1, 2)) {
                    m_pathTracerSettings->waterMaxSpecularEvents = waterMaxSpecularEvents;
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::SliderFloat(
                        "Roughness",
                        &m_pathTracerSettings->waterSurfaceRoughness,
                        0.0F,
                        1.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::SliderFloat(
                        "Diffuse Weight",
                        &m_pathTracerSettings->waterDiffuseWeight,
                        0.0F,
                        1.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                ImGui::TreePop();
            }

            if (ImGui::TreeNodeEx("Lighting", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::SliderFloat(
                        "Underwater Sun Boost",
                        &m_pathTracerSettings->waterUnderwaterLightBoost,
                        0.0F,
                        8.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::SliderFloat(
                        "Caustic Strength",
                        &m_pathTracerSettings->waterCausticStrength,
                        0.0F,
                        4.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::SliderFloat(
                        "Caustic Scale",
                        &m_pathTracerSettings->waterCausticScale,
                        0.0F,
                        2.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::SliderFloat(
                        "Caustic Sharpness",
                        &m_pathTracerSettings->waterCausticSharpness,
                        1.0F,
                        32.0F,
                        "%.2f")) {
                    m_pathTracerSettings->clamp();
                }

                ImGui::TreePop();
            }

            if (ImGui::TreeNodeEx("Transmission", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::SliderFloat(
                        "Refractive Index",
                        &m_pathTracerSettings->waterRefractiveIndex,
                        1.0F,
                        2.5F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::DragFloat3(
                        "Reflection Tint",
                        m_pathTracerSettings->waterReflectionTint.data(),
                        0.01F,
                        0.0F,
                        4.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::DragFloat3(
                        "Transmission Tint",
                        m_pathTracerSettings->waterTransmissionTint.data(),
                        0.01F,
                        0.0F,
                        4.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                ImGui::TreePop();
            }

            if (ImGui::TreeNodeEx("Absorption", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::SliderFloat(
                        "Strength",
                        &m_pathTracerSettings->waterAbsorptionScale,
                        0.0F,
                        4.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                if (ImGui::DragFloat3(
                        "Coefficients",
                        m_pathTracerSettings->waterAbsorptionCoefficients.data(),
                        0.005F,
                        0.0F,
                        4.0F,
                        "%.3f")) {
                    m_pathTracerSettings->clamp();
                }

                ImGui::TreePop();
            }
        }

        ImGui::Spacing();
        if (ImGui::CollapsingHeader("Atmosphere", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::Button(
                    m_pathTracerSettings->atmosphereEnabled
                        ? "Atmosphere: On"
                        : "Atmosphere: Off")) {
                m_pathTracerSettings->atmosphereEnabled = !m_pathTracerSettings->atmosphereEnabled;
                m_pathTracerSettings->clamp();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Single scattering on sky and primary aerial perspective");

            int atmosphereViewSampleCount = m_pathTracerSettings->atmosphereViewSampleCount;
            if (ImGui::SliderInt("Atmosphere View Steps", &atmosphereViewSampleCount, 4, 64)) {
                m_pathTracerSettings->atmosphereViewSampleCount = atmosphereViewSampleCount;
                m_pathTracerSettings->clamp();
            }

            int atmosphereLightSampleCount = m_pathTracerSettings->atmosphereLightSampleCount;
            if (ImGui::SliderInt("Atmosphere Light Steps", &atmosphereLightSampleCount, 1, 16)) {
                m_pathTracerSettings->atmosphereLightSampleCount = atmosphereLightSampleCount;
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Earth Radius (m)",
                    &m_pathTracerSettings->atmosphereEarthRadiusMeters,
                    100000.0F,
                    10000000.0F,
                    "%.0f",
                    ImGuiSliderFlags_Logarithmic)) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Atmosphere Thickness (m)",
                    &m_pathTracerSettings->atmosphereThicknessMeters,
                    1000.0F,
                    200000.0F,
                    "%.0f",
                    ImGuiSliderFlags_Logarithmic)) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Rayleigh Scale (m)",
                    &m_pathTracerSettings->atmosphereRayleighScaleMeters,
                    100.0F,
                    100000.0F,
                    "%.0f",
                    ImGuiSliderFlags_Logarithmic)) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Mie Scale (m)",
                    &m_pathTracerSettings->atmosphereMieScaleMeters,
                    100.0F,
                    20000.0F,
                    "%.0f",
                    ImGuiSliderFlags_Logarithmic)) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Rayleigh Coefficient",
                    &m_pathTracerSettings->atmosphereRayleighCoefficient,
                    0.0F,
                    8.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Mie Coefficient",
                    &m_pathTracerSettings->atmosphereMieCoefficient,
                    0.0F,
                    8.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Ozone Coefficient",
                    &m_pathTracerSettings->atmosphereOzoneCoefficient,
                    0.0F,
                    8.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::DragFloat3(
                    "Rayleigh Beta",
                    m_pathTracerSettings->atmosphereBetaRayleigh.data(),
                    1.0e-7F,
                    0.0F,
                    0.0001F,
                    "%.7f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::DragFloat3(
                    "Mie Beta",
                    m_pathTracerSettings->atmosphereBetaMie.data(),
                    1.0e-7F,
                    0.0F,
                    0.0001F,
                    "%.7f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::DragFloat3(
                    "Ozone Beta",
                    m_pathTracerSettings->atmosphereBetaOzone.data(),
                    1.0e-7F,
                    0.0F,
                    0.0001F,
                    "%.7f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Density Scale",
                    &m_pathTracerSettings->atmosphereDensityScale,
                    0.0F,
                    8.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Light Exposure",
                    &m_pathTracerSettings->atmosphereLightExposure,
                    0.0F,
                    64.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Mie Anisotropy",
                    &m_pathTracerSettings->atmosphereMieAnisotropy,
                    0.0F,
                    0.9381F,
                    "%.3f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Ozone Center Altitude (m)",
                    &m_pathTracerSettings->atmosphereOzoneCenterAltitudeMeters,
                    0.0F,
                    60000.0F,
                    "%.0f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Ozone Half Width (m)",
                    &m_pathTracerSettings->atmosphereOzoneHalfWidthMeters,
                    1000.0F,
                    30000.0F,
                    "%.0f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Sun Disc Angular Size",
                    &m_pathTracerSettings->atmosphereSunDiscAngularSize,
                    0.001F,
                    0.2F,
                    "%.4f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Sun Disc Softness",
                    &m_pathTracerSettings->atmosphereSunDiscSoftness,
                    0.0F,
                    1.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }

            if (ImGui::SliderFloat(
                    "Sun Disc Brightness",
                    &m_pathTracerSettings->atmosphereSunDiscBrightness,
                    0.0F,
                    64.0F,
                    "%.2f")) {
                m_pathTracerSettings->clamp();
            }
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Camera Controls");
        ImGui::TextUnformatted("Move: W A S D");
        ImGui::TextUnformatted("Vertical: Space / Left Ctrl");
        ImGui::TextUnformatted("Look: Hold Right Mouse / Arrow Keys");
        ImGui::TextUnformatted("Boost: Left Shift");
    }

    ImGui::End();
}

void DebugOverlayRenderer::buildTerrainWindow()
{
    const bool hasTerrainControls = m_getTerrainSettings && m_requestTerrainSettings;
    const bool hasTerrainPreview = static_cast<bool>(m_getTerrainHeightmapTiles);
    if (!hasTerrainControls && !hasTerrainPreview) {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(620.0F, 0.0F), ImGuiCond_FirstUseEver);
    ImGui::Begin("Terrain Generation");

    if (hasTerrainControls) {
        ImGui::TextUnformatted("Terrain Erosion");

        TerrainHeightmapSettings terrainSettings = m_getTerrainSettings();
        bool changed = false;

        int octaveCount = static_cast<int>(terrainSettings.octaveCount);
        changed |= ImGui::SliderInt("Terrain Octaves", &octaveCount, 1, 8);
        terrainSettings.octaveCount = static_cast<std::uint32_t>(octaveCount);

        int heightOctaveCount = static_cast<int>(terrainSettings.heightOctaveCount);
        changed |= ImGui::SliderInt("Height Octaves", &heightOctaveCount, 1, 8);
        terrainSettings.heightOctaveCount = static_cast<std::uint32_t>(heightOctaveCount);

        changed |= ImGui::SliderFloat(
            "World Scale",
            &terrainSettings.baseFrequency,
            0.001F,
            0.05F,
            "%.4f");
        changed |= ImGui::SliderFloat(
            "Height Frequency",
            &terrainSettings.heightFrequency,
            0.25F,
            8.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Height Amplitude",
            &terrainSettings.heightAmplitude,
            0.01F,
            0.35F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Height Lacunarity",
            &terrainSettings.heightLacunarity,
            1.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Height Gain",
            &terrainSettings.heightGain,
            0.01F,
            0.8F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Erosion Scale",
            &terrainSettings.erosionFrequency,
            0.01F,
            0.5F,
            "%.4f");
        changed |= ImGui::SliderFloat(
            "Erosion Strength",
            &terrainSettings.erosionStrength,
            0.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Gully Weight",
            &terrainSettings.gullyWeight,
            0.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Erosion Gain",
            &terrainSettings.octaveGain,
            0.1F,
            0.95F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Erosion Lacunarity",
            &terrainSettings.lacunarity,
            1.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Cell Scale",
            &terrainSettings.cellSizeMultiplier,
            0.25F,
            2.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Assumed Slope",
            &terrainSettings.slopeScale,
            0.05F,
            2.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Assumed Slope Blend",
            &terrainSettings.straightSteeringStrength,
            0.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Erosion Detail",
            &terrainSettings.stackedDetail,
            0.25F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Normalization",
            &terrainSettings.normalizationFactor,
            0.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Ridge Rounding",
            &terrainSettings.ridgeRounding,
            0.0F,
            2.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Crease Rounding",
            &terrainSettings.creaseRounding,
            0.0F,
            2.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Input Rounding Mult",
            &terrainSettings.inputRoundingMultiplier,
            0.0F,
            2.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Octave Rounding Mult",
            &terrainSettings.octaveRoundingMultiplier,
            0.25F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Onset Initial",
            &terrainSettings.onsetInitial,
            0.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Onset Octave",
            &terrainSettings.onsetOctave,
            0.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "RidgeMap Onset Initial",
            &terrainSettings.ridgeMapOnsetInitial,
            0.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "RidgeMap Onset Octave",
            &terrainSettings.ridgeMapOnsetOctave,
            0.1F,
            4.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Height Offset Base",
            &terrainSettings.heightOffsetBase,
            -1.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Height Offset Fade",
            &terrainSettings.heightOffsetFadeInfluence,
            0.0F,
            1.0F,
            "%.3f");
        changed |= ImGui::SliderFloat(
            "Min Height",
            &terrainSettings.minWorldHeight,
            -512.0F,
            0.0F,
            "%.1f");
        changed |= ImGui::SliderFloat(
            "Max Height",
            &terrainSettings.maxWorldHeight,
            1.0F,
            512.0F,
            "%.1f");

        if (changed) {
            terrainSettings.clamp();
            m_requestTerrainSettings(terrainSettings);
        }
    } else {
        ImGui::TextDisabled("Terrain settings are unavailable.");
    }

    if (hasTerrainPreview) {
        ImGui::Separator();
        buildTerrainHeightmapViewer();
    }

    ImGui::End();
}

void DebugOverlayRenderer::buildLightingWindow()
{
    if (m_renderStateStore == nullptr) {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(460.0F, 0.0F), ImGuiCond_FirstUseEver);
    ImGui::Begin("Lighting");
    buildLightingControls();
    ImGui::End();
}

void DebugOverlayRenderer::buildTerrainHeightmapViewer()
{
    if (!ImGui::CollapsingHeader("Terrain Heightmaps", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    std::vector<std::shared_ptr<const TerrainHeightmapTile>> tiles;
    if (m_getTerrainHeightmapTiles) {
        tiles = m_getTerrainHeightmapTiles();
    } else {
        ImGui::TextDisabled("Heightmap debug feed unavailable; showing chunk state only.");
    }

    const std::vector<WorldChunkDebugData>& chunkDebugData = m_renderStateSnapshot.world.chunkDebugData;
    if (tiles.empty() && chunkDebugData.empty()) {
        ImGui::TextDisabled("No cached terrain heightmaps or chunk activity available yet.");
        return;
    }

    int minimumSliceY = 0;
    int maximumSliceY = 0;
    for (const WorldChunkDebugData& chunk : chunkDebugData) {
        minimumSliceY = std::min(minimumSliceY, chunk.coord.y);
        maximumSliceY = std::max(maximumSliceY, chunk.coord.y);
    }

    const int cameraChunkY = static_cast<int>(std::floor(
        m_renderStateSnapshot.camera.position[1] / static_cast<float>(kWorldChunkSize)));
    minimumSliceY = std::min(minimumSliceY, cameraChunkY);
    maximumSliceY = std::max(maximumSliceY, cameraChunkY);

    int selectedSliceY = m_terrainChunkSliceY;
    if (ImGui::SliderInt("Chunk Slice Y", &selectedSliceY, minimumSliceY, maximumSliceY, "%d")) {
        m_terrainChunkSliceY = selectedSliceY;
    }
    ImGui::SameLine();
    if (ImGui::Button("Camera Slice")) {
        m_terrainChunkSliceY = cameraChunkY;
    }
    ImGui::SameLine();
    if (ImGui::Button("Surface")) {
        m_terrainChunkSliceY = 0;
    }

    ImGui::TextDisabled("Active chunk slices: %d .. %d", minimumSliceY, maximumSliceY);
    if (m_terrainChunkSliceY == 0) {
        ImGui::TextDisabled("Showing cached pre-voxelization chunk tiles stitched in chunk-space.");
    } else {
        ImGui::TextDisabled("Non-surface slices show chunk states only; missing cells remain black.");
    }
    ImGui::TextDisabled(
        "Badges: red queued, yellow generating, blue loading cache, green generated, gray generated-empty.");

    if (ImGui::Button("All States")) {
        m_showQueuedChunks = true;
        m_showLoadingChunks = true;
        m_showGeneratingChunks = true;
        m_showGeneratedChunks = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Active Only")) {
        m_showQueuedChunks = true;
        m_showLoadingChunks = true;
        m_showGeneratingChunks = true;
        m_showGeneratedChunks = false;
    }

    ImGui::Checkbox("Queued", &m_showQueuedChunks);
    ImGui::SameLine();
    ImGui::Checkbox("Loading", &m_showLoadingChunks);
    ImGui::SameLine();
    ImGui::Checkbox("Generating", &m_showGeneratingChunks);
    ImGui::SameLine();
    ImGui::Checkbox("Generated", &m_showGeneratedChunks);

    if (!m_showQueuedChunks && !m_showLoadingChunks && !m_showGeneratingChunks && !m_showGeneratedChunks) {
        ImGui::TextDisabled("Enable at least one state filter to show chunk activity.");
    }

    int selectedChannelIndex = m_terrainHeightmapPreviewChannel;
    if (ImGui::RadioButton("Height", &selectedChannelIndex, 0)) {
        m_terrainHeightmapPreviewChannel = selectedChannelIndex;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Ridge", &selectedChannelIndex, 1)) {
        m_terrainHeightmapPreviewChannel = selectedChannelIndex;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Erosion", &selectedChannelIndex, 2)) {
        m_terrainHeightmapPreviewChannel = selectedChannelIndex;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Tree Coverage", &selectedChannelIndex, 3)) {
        m_terrainHeightmapPreviewChannel = selectedChannelIndex;
    }

    const TerrainHeightmapPreviewChannel channel =
        terrainPreviewChannelFromIndex(m_terrainHeightmapPreviewChannel);
    const TerrainChannelRange channelRange = computeTerrainChannelRange(tiles, channel);

    drawTerrainMosaic(
        tiles,
        chunkDebugData,
        m_terrainChunkSliceY,
        m_showQueuedChunks,
        m_showLoadingChunks,
        m_showGeneratingChunks,
        m_showGeneratedChunks,
        channel,
        channelRange,
        m_renderStateSnapshot.camera);
    if (m_terrainChunkSliceY == 0 && channelRange.hasSamples) {
        ImGui::Text(
            "%s range: %.3f .. %.3f %s",
            terrainPreviewChannelLabel(channel),
            channelRange.minimum,
            channelRange.maximum,
            terrainPreviewChannelUnits(channel));
    }
}

void DebugOverlayRenderer::buildLightingControls()
{
    if (m_renderStateStore == nullptr) {
        return;
    }

    LightingRenderSnapshot lighting = m_renderStateSnapshot.lighting;
    bool lightingChanged = false;

    if (ImGui::TreeNode("Sun")) {
        lightingChanged |= ImGui::DragFloat3(
            "Direction",
            lighting.sun.direction.data(),
            0.01F,
            -1.0F,
            1.0F,
            "%.2f");
        lightingChanged |= ImGui::ColorEdit3("Color", lighting.sun.color.data());
        lightingChanged |= ImGui::SliderFloat(
            "Intensity",
            &lighting.sun.intensity,
            0.0F,
            16.0F,
            "%.2f");
        ImGui::TreePop();
    }

    ImGui::Spacing();
    ImGui::Text("Point Lights (%zu / %zu)", lighting.pointLights.size(), kMaxPointLights);
    if (lighting.pointLights.size() < kMaxPointLights && ImGui::Button("Add Point Light")) {
        lighting.pointLights.push_back(makePointLight(m_renderStateSnapshot.camera));
        lightingChanged = true;
    }

    for (std::size_t index = 0; index < lighting.pointLights.size();) {
        bool removedLight = false;
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::TreeNode("Point Light")) {
            PointLightRenderState& light = lighting.pointLights[index];
            ImGui::Text("Index %zu", index);
            lightingChanged |= ImGui::DragFloat3(
                "Position (m)",
                light.positionMeters.data(),
                0.25F,
                -2048.0F,
                2048.0F,
                "%.1f");
            lightingChanged |= ImGui::ColorEdit3("Color", light.color.data());
            lightingChanged |= ImGui::SliderFloat(
                "Intensity",
                &light.intensity,
                1.0F,
                10000.0F,
                "%.1f",
                ImGuiSliderFlags_Logarithmic);
            lightingChanged |= ImGui::SliderFloat(
                "Range (m)",
                &light.rangeMeters,
                0.5F,
                128.0F,
                "%.1f");
            if (ImGui::Button("Remove")) {
                lighting.pointLights.erase(lighting.pointLights.begin() + static_cast<std::ptrdiff_t>(index));
                lightingChanged = true;
                removedLight = true;
            }
            ImGui::TreePop();
        }
        ImGui::PopID();

        if (!removedLight) {
            ++index;
        }
    }

    ImGui::Spacing();
    ImGui::Text("Area Lights (%zu / %zu)", lighting.areaLights.size(), kMaxAreaLights);
    if (lighting.areaLights.size() < kMaxAreaLights && ImGui::Button("Add Area Light")) {
        lighting.areaLights.push_back(makeAreaLight(m_renderStateSnapshot.camera));
        lightingChanged = true;
    }

    for (std::size_t index = 0; index < lighting.areaLights.size();) {
        bool removedLight = false;
        ImGui::PushID(static_cast<int>(index + kMaxPointLights));
        if (ImGui::TreeNode("Area Light")) {
            AreaLightRenderState& light = lighting.areaLights[index];
            ImGui::Text("Index %zu", index);
            lightingChanged |= ImGui::DragFloat3(
                "Center (m)",
                light.centerMeters.data(),
                0.25F,
                -2048.0F,
                2048.0F,
                "%.1f");
            lightingChanged |= ImGui::DragFloat3(
                "Right Extent (m)",
                light.rightExtentMeters.data(),
                0.1F,
                -64.0F,
                64.0F,
                "%.2f");
            lightingChanged |= ImGui::DragFloat3(
                "Up Extent (m)",
                light.upExtentMeters.data(),
                0.1F,
                -64.0F,
                64.0F,
                "%.2f");
            lightingChanged |= ImGui::ColorEdit3("Color", light.color.data());
            lightingChanged |= ImGui::SliderFloat(
                "Intensity",
                &light.intensity,
                0.0F,
                24.0F,
                "%.2f");
            lightingChanged |= ImGui::Checkbox("Double Sided", &light.doubleSided);
            if (ImGui::Button("Remove")) {
                lighting.areaLights.erase(lighting.areaLights.begin() + static_cast<std::ptrdiff_t>(index));
                lightingChanged = true;
                removedLight = true;
            }
            ImGui::TreePop();
        }
        ImGui::PopID();

        if (!removedLight) {
            ++index;
        }
    }

    if (!lightingChanged) {
        return;
    }

    sanitizeLightingState(lighting);
    m_renderStateStore->updateLightingState(lighting);
    m_renderStateSnapshot.lighting = std::move(lighting);
}
} // namespace Meridian
