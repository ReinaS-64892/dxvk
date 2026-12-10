#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace dxvk {

  struct D3D11QuadTransform {
    struct Binding {
      uint32_t slot;
      uint32_t firstRegister;

      bool operator==(const Binding& other) const {
        return slot == other.slot && firstRegister == other.firstRegister;
      }
    };

    Binding model;
    Binding projection;
    uint32_t positionRegister;
    bool usesPositionW;

    bool operator==(const D3D11QuadTransform& other) const {
      return model == other.model && projection == other.projection
          && positionRegister == other.positionRegister && usesPositionW == other.usesPositionW;
    }
  };

  std::optional<D3D11QuadTransform> findQuadTransform(const void* bytecode, size_t size, bool* affine = nullptr);

}
