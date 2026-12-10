#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include "../util/sha1/sha1_util.h"

namespace dxvk {

  struct D3D11QuadPlaneDraw {
    static constexpr uint32_t MaxElements = 1u << 18;

    struct Snapshot {
      std::shared_ptr<const uint8_t[]> bytes;
      uint32_t begin = 0;
      uint32_t end = 0;
      uint32_t storageOffset = 0;

      const uint8_t* range(uint64_t offset, size_t size) const {
        return bytes && offset >= begin && offset < end && size <= end - offset
          ? bytes.get() + (offset - storageOffset) : nullptr;
      }
    };

    Snapshot vertices;
    Snapshot indices;
    uint32_t count = 0;
    uint32_t first = 0;
    int32_t baseVertex = 0;
    uint32_t vertexOffset = 0;
    uint32_t stride = 0;
    uint32_t indexOffset = 0;
    uint32_t indexSize = 0;
    bool strip = false;
  };

  struct D3D11QuadPlaneMeasurement {
    Sha1Hash geometry;
    double span = 0;
    double longestEdge = 0;
    uint32_t triangles = 0;
    uint32_t drawTriangles = 0;
  };

  std::optional<D3D11QuadPlaneMeasurement> probeQuadPlane(const D3D11QuadPlaneDraw& draw, const float* model);

}
