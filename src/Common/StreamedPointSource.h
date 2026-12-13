#pragma once

#include <ManiVaultStudio/StreamedPointData.h>
#include <PointData/storage/interface/PointDataAccess.h>

#include <cstddef>
#include <functional>
#include <vector>

namespace plugin_point_streaming
{
struct StreamedPointData
{
    using BlockLoader = std::function<void(std::size_t, std::size_t, float*)>;

    std::size_t numPoints = 0;
    std::size_t pcaDimensions = 50;
    std::vector<std::uint64_t> dimensions;
    BlockLoader loadBlock;
};
} // namespace plugin_point_streaming
