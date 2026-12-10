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

    bool operator==(const D3D11QuadProfile& other) const;
  };

  struct D3D11QuadLiveProfiles {
    struct HiddenQuad {
      D3D11QuadPair shaders;
      Sha1Hash geometry;

      bool operator==(const HiddenQuad& other) const {
        return shaders == other.shaders && geometry == other.geometry;
      }
    };

    std::vector<D3D11QuadProfile> verified;
    std::vector<D3D11QuadPair> hidden;
    std::vector<HiddenQuad> hiddenQuads;

    bool operator==(const D3D11QuadLiveProfiles& other) const;
  };

  bool parseQuadPair(std::string_view text, D3D11QuadPair& pair);

  class D3D11QuadProfileDirectory {
  public:
    explicit D3D11QuadProfileDirectory(std::filesystem::path root);

    bool create(std::error_code& error) const;
    std::optional<D3D11QuadLiveProfiles> read(std::error_code& error, bool verifiedOnly = false) const;
    bool suggestPlane(const D3D11QuadPair& shaders, const D3D11QuadPlaneMeasurement& plane,
                      uint32_t slot, uint32_t byteOffset, std::error_code& error) const;

  private:
    std::filesystem::path m_root;
    bool writeSuggestion(const std::string& name, const std::string& contents, std::error_code& error) const;
  };

}
