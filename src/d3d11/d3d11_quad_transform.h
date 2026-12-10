#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace dxvk {

  struct D3D11QuadModel {
    struct Binding {
      uint32_t slot;
      uint32_t firstRegister;

      bool operator==(const Binding& other) const {
        return slot == other.slot && firstRegister == other.firstRegister;
      }
    };

    Binding model;
    uint32_t positionRegister;
    bool usesPositionW;

    bool operator==(const D3D11QuadModel& other) const {
      return model == other.model && positionRegister == other.positionRegister
          && usesPositionW == other.usesPositionW;
    }
  };

  struct D3D11QuadTransform : D3D11QuadModel {
    Binding projection;

    bool operator==(const D3D11QuadTransform& other) const {
      return D3D11QuadModel::operator==(other) && projection == other.projection;
    }
  };

  std::optional<D3D11QuadTransform> findQuadTransform(const void* bytecode, size_t size,
    bool* affine = nullptr, std::optional<D3D11QuadModel>* planeModel = nullptr);
  bool isQuadModelInversePair(const float* model);

}
