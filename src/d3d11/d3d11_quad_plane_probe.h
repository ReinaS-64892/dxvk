#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "../util/sha1/sha1_util.h"

namespace dxvk {

  struct D3D11QuadPlaneDraw {
    static constexpr uint32_t MaxElements = 1u << 18;
    static constexpr uint32_t UnityQuadElements = 6;
    static constexpr uint32_t UnityPlaneElements = 600;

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
    bool primitivesOnly = false;
    bool adjacency = false;
    bool geometryStage = false;
    uint8_t patchPoints = 0;

    uint8_t topologyTag() const {
      return (geometryStage ? 64 : 0) | (patchPoints ? patchPoints : adjacency ? (strip ? 34 : 33) : 0);
    }

    uint32_t elementCount() const {
      uint32_t group = patchPoints ? patchPoints : adjacency ? 6u : 3u;
      return strip ? count : count - count % group;
    }

    uint32_t maxTriangleCount() const {
      if (patchPoints)
        return (count / patchPoints) * (patchPoints - 2);
      uint32_t vertices = adjacency ? (count + uint32_t(strip)) / 2 : count;
      return strip ? (vertices >= 3 ? vertices - 2 : 0) : vertices / 3;
    }
  };

  // Use the same triangle order for reports, hiding and replacement.
  template<typename Visit>
  bool visitPlaneVertices(const D3D11QuadPlaneDraw& draw, const uint8_t* indices, Visit visit) {
    uint32_t count = draw.elementCount();
    uint32_t restart = draw.indexSize == 2 ? 0xffffu : 0xffffffffu;
    std::array<uint32_t, 2> previous;
    uint32_t stripLength = 0;
    uint32_t adjacencyIndex = 0;
    for (uint32_t i = 0; i < count; i++) {
      int64_t vertex = int64_t(draw.first) + i;
      if (indices) {
        uint32_t index = 0;
        std::memcpy(&index, indices + i * draw.indexSize, draw.indexSize);
        if (draw.strip && index == restart) {
          stripLength = 0;
          adjacencyIndex = 0;
          continue;
        }
        vertex = int64_t(index) + draw.baseVertex;
      }
      if (draw.adjacency && (adjacencyIndex++ % 2))
        continue;
      if (vertex < 0 || vertex > UINT32_MAX)
        return false;
      if (draw.patchPoints) {
        // A triangle fan measures the input control points before tessellation.
        uint32_t controlPoint = i % draw.patchPoints;
        if (!controlPoint)
          previous[0] = uint32_t(vertex);
        if (controlPoint >= 2 && (!visit(previous[0]) || !visit(previous[1]) || !visit(uint32_t(vertex))))
          return false;
        previous[1] = uint32_t(vertex);
      } else if (draw.strip) {
        if (stripLength >= 2 && (!visit(previous[0]) || !visit(previous[1]) || !visit(uint32_t(vertex))))
          return false;
        previous[stripLength++ % 2] = uint32_t(vertex);
      } else if (!visit(uint32_t(vertex))) {
        return false;
      }
    }
    return true;
  }

  inline std::optional<std::pair<uint32_t, uint32_t>>
  quadPlaneVertexRange(const D3D11QuadPlaneDraw& draw, const uint8_t* indices) {
    if (draw.indexSize && !indices)
      return std::nullopt;

    uint32_t first = UINT32_MAX;
    uint32_t last = 0;
    if (!visitPlaneVertices(draw, indices, [&] (uint32_t vertex) {
          first = std::min(first, vertex);
          last = std::max(last, vertex);
          return true;
        }) || first > last)
      return std::nullopt;
    return std::make_pair(first, last);
  }

  enum class D3D11QuadPrimitive { None, Quad, Plane };

  const char* quadPrimitiveName(D3D11QuadPrimitive primitive);

  struct D3D11QuadPlaneMeasurement {
    Sha1Hash geometry;
    double span = 0;
    double longestEdge = 0;
    double longestSide = 0;
    uint32_t triangles = 0;
    uint32_t drawTriangles = 0;
    D3D11QuadPrimitive primitive = D3D11QuadPrimitive::None;
    bool worldMeasured = false;
    uint8_t topologyTag = 0;

    const char* reportSizeSuffix() const {
      if (!worldMeasured)
        return "-local";
      if (primitive == D3D11QuadPrimitive::None)
        return "";
      if (longestEdge >= 100)
        return "-large-edge";
      return span >= 100 ? "-wide" : "";
    }
  };

  std::optional<D3D11QuadPlaneMeasurement> probeQuadPlane(const D3D11QuadPlaneDraw& draw, const float* model);
  Sha1Hash hashQuadPlanePositions(const std::vector<std::array<float, 3>>& positions, uint8_t topologyTag);
  std::vector<uint8_t> selectQuadPlaneTriangles(const std::vector<std::array<float, 3>>& positions, const float* model);

}
