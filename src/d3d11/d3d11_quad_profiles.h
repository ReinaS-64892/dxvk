#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "../util/sha1/sha1_util.h"

namespace dxvk {

  struct D3D11QuadPlaneMeasurement;

  using D3D11QuadPair = std::array<Sha1Hash, 2>;

  struct D3D11QuadProfile {
    D3D11QuadPair shaders;
    Sha1Hash geometry;
    uint32_t slot = 0;
    uint32_t byteOffset = 0;
    uint32_t triangles = 0;
    bool quad = false;
    uint32_t planarTriangles = 0;
    bool hasModel = true;
    double manualWorldSize = 0.0;
    uint8_t topologyTag = 0;
    bool forceModelOrigin = false;

    bool operator==(const D3D11QuadProfile& other) const;
  };

  struct D3D11QuadLiveProfiles {
    struct HiddenPlane {
      D3D11QuadPair shaders;
      Sha1Hash geometry;
      uint32_t triangles;
      bool quad;
      uint8_t topologyTag;

      bool operator==(const HiddenPlane& other) const {
        return shaders == other.shaders && geometry == other.geometry
            && triangles == other.triangles && quad == other.quad && topologyTag == other.topologyTag;
      }
    };

    std::vector<D3D11QuadProfile> verified;
    std::vector<D3D11QuadPair> hidden;
    std::vector<HiddenPlane> hiddenPlanes;
    double detailMultiplier = 1.0;

    bool operator==(const D3D11QuadLiveProfiles& other) const;
  };

  bool parseQuadPair(std::string_view text, D3D11QuadPair& pair);

  class D3D11QuadProfileDirectory {
  public:
    explicit D3D11QuadProfileDirectory(std::filesystem::path root, bool managed = false);

    bool create(std::error_code& error) const;
    std::optional<D3D11QuadLiveProfiles> read(std::error_code& error, bool verifiedOnly = false) const;
    bool suggestPlane(const D3D11QuadPair& shaders, const D3D11QuadPlaneMeasurement& plane,
                      uint32_t slot, uint32_t byteOffset, std::error_code& error) const;

  private:
    std::filesystem::path m_root;
    bool m_managed;
    bool writeSuggestion(const std::string& name, const std::string& contents, std::error_code& error) const;
  };

}
