#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace dxvk {

  using D3D11QuadDistancePoint = std::array<double, 3>;

  struct D3D11QuadDistanceSpace {
    std::optional<std::array<float, 16>> model;
    bool forceModelOrigin = false;
    double detailMultiplier = 1.0;

    bool local() const {
      return !model;
    }

    bool usesModelOrigin() const {
      return !model || forceModelOrigin;
    }

    bool operator==(const D3D11QuadDistanceSpace& other) const {
      return model == other.model && forceModelOrigin == other.forceModelOrigin
          && detailMultiplier == other.detailMultiplier;
    }
  };

  struct D3D11QuadDistanceGeometry {
    enum class Component : uint8_t { Copy, Float32, Float16, UNorm8, SNorm8, UNorm16, SNorm16 };

    struct Field {
      uint32_t offset;
      uint32_t size;
      Component component;

      bool operator==(const Field& other) const {
        return offset == other.offset && size == other.size && component == other.component;
      }
    };

    // Three positions and three packed vertices per source triangle.
    std::vector<std::array<float, 3>> positions;
    std::vector<uint8_t> vertices;
    std::vector<Field> fields;
    std::vector<uint8_t> selectedTriangles;
    double manualWorldSize = 0.0;
    uint32_t stride = 0;
  };

  struct D3D11QuadDistanceMesh {
    std::vector<uint8_t> vertices;
    std::vector<uint32_t> indices;
  };

  bool subdivideQuadByDistance(
    const D3D11QuadDistanceGeometry& geometry, const D3D11QuadDistanceSpace& space,
    const std::function<bool(const D3D11QuadDistanceMesh&)>& upload);

}
