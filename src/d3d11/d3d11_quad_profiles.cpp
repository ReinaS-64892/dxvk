#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <string>
#include <sstream>

#include "d3d11_quad_profiles.h"
#include "d3d11_quad_plane_probe.h"

namespace dxvk {

  namespace {

    enum class Role { Verified, Hidden, Suggestion, Untarget };

    struct Folder {
      const char* name;
      Role role;
    };

    constexpr Folder VerifiedFolder = { "verified-target", Role::Verified };
    constexpr Folder SuggestionFolder = { "suggestion", Role::Suggestion };
    constexpr Folder LegacyVerifiedFolder = { "verifid-target", Role::Verified };
    constexpr std::array Folders = {
      VerifiedFolder, Folder{ "debug-hide", Role::Hidden }, SuggestionFolder, Folder{ "verified-untarget", Role::Untarget }
    };
    constexpr size_t MaxFileBytes = 16u << 10;
    constexpr uint32_t MaxConstantBuffers = 14;
    constexpr uint32_t MaxConstantBufferBytes = 65536;

    std::string_view trim(std::string_view text) {
      auto first = text.find_first_not_of(" \t\r");
      if (first == text.npos)
        return { };
      return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
    }

    std::string_view take(std::string_view& text, char delimiter) {
      auto separator = text.find(delimiter);
      auto field = text.substr(0, separator);
      text = separator == text.npos ? std::string_view() : text.substr(separator + 1);
      return trim(field);
    }

    bool parseDigest(std::string_view text, Sha1Hash& hash) {
      Sha1Digest bytes;
      if (text.size() != bytes.size() * 2)
        return false;

      for (size_t i = 0; i < bytes.size(); i++) {
        const char* start = text.data() + i * 2;
        auto result = std::from_chars(start, start + 2, bytes[i], 16);
        if (result.ec != std::errc() || result.ptr != start + 2)
          return false;
      }

      hash = Sha1Hash(bytes);
      return true;
    }

    bool parseUint(std::string_view text, uint32_t& value) {
      if (text.empty())
        return false;
      auto result = std::from_chars(text.data(), text.data() + text.size(), value);
      return result.ec == std::errc() && result.ptr == text.data() + text.size();
    }

    double parseSize(std::string_view text) {
      text = trim(text);
      if (text.empty())
        return 0.0;
      double value = 0.0;
      auto result = std::from_chars(text.data(), text.data() + text.size(), value);
      return result.ec == std::errc() && result.ptr == text.data() + text.size()
          && std::isfinite(value) && value > 0.0 ? value : 0.0;
    }

    template<typename T>
    void addUnique(std::vector<T>& items, const T& item) {
      if (std::find(items.begin(), items.end(), item) == items.end())
        items.push_back(item);
    }

    void readProfileContents(std::string_view lines, Role role, D3D11QuadLiveProfiles& profiles) {
      auto contents = lines;
      bool report = take(lines, '\n') == "# Plane analysis report";
      if (!report && role != Role::Hidden)
        return;
      if (!report)
        lines = contents;

      std::string_view shape;
      uint32_t triangles = 0;
      uint32_t planarTriangles = 0;
      uint32_t topologyTag = 0;
      double manualWorldSize = 0;
      bool forceModelOrigin = false;
      double detailMultiplier = 1.0;
      std::optional<Sha1Hash> vs, ps, geometry;
      std::optional<std::pair<uint32_t, uint32_t>> model;
      while (!lines.empty()) {
        auto line = take(lines, '\n');
        if (!report) {
          if (take(line, '=') != "d3d11.quadSubdivisionHide")
            continue;
          line = trim(line);
          if (line.size() >= 2 && line.front() == '"' && line.back() == '"')
            line = line.substr(1, line.size() - 2);
          while (!line.empty()) {
            D3D11QuadPair shaders;
            if (parseQuadPair(take(line, ';'), shaders))
              addUnique(profiles.hidden, shaders);
          }
          continue;
        }

        auto field = take(line, ':');
        auto readHash = [&] (std::optional<Sha1Hash>& value) {
          if (!parseDigest(trim(line), value.emplace()))
            value.reset();
        };
        if (field == "# Shape")
          shape = trim(line);
        else if (field == "# VS SHA-1")
          readHash(vs);
        else if (field == "# PS SHA-1")
          readHash(ps);
        else if (field == "# Geometry SHA-1")
          readHash(geometry);
        else if (field == "# Manual world size (m)")
          manualWorldSize = parseSize(line);
        else if (field == "# Use model origin")
          forceModelOrigin = trim(line) == "true";
        else if (field == "# Subdivision detail multiplier") {
          double value = parseSize(line);
          detailMultiplier = value >= 0.01 && value <= 100.0 ? value : 1.0;
        }
        else if (field == "# Input topology tag") {
          if (!parseUint(trim(line), topologyTag) || topologyTag > 98)
            return;
        }
        else if (field == "# Planar triangles") {
          uint32_t planar, total;
          auto first = take(line, '/');
          if (parseUint(first, planar) && parseUint(trim(line), total) && planar && planar <= total
           && total <= D3D11QuadPlaneDraw::MaxElements) {
            triangles = total;
            planarTriangles = planar;
          }
        } else if (field == "# Model transform") {
          auto binding = take(line, ',');
          auto offset = trim(line);
          constexpr std::string_view OffsetPrefix = "byte offset ";
          uint32_t slot, byteOffset;
          model.reset();
          if (!binding.empty() && binding.front() == 'b' && parseUint(binding.substr(1), slot)
           && slot < MaxConstantBuffers && offset.substr(0, OffsetPrefix.size()) == OffsetPrefix
           && parseUint(offset.substr(OffsetPrefix.size()), byteOffset) && !(byteOffset % 16)
           && byteOffset <= MaxConstantBufferBytes - 64)
            model.emplace(slot, byteOffset);
        }
      }

      if (!vs || !ps || !geometry)
        return;
      bool quad = shape == "Unity Quad";
      if (!quad && !shape.empty() && shape != "Unity Plane" && shape != "generic plane")
        return;
      if (role == Role::Hidden && (triangles || quad))
        addUnique(profiles.hiddenPlanes, { { *vs, *ps }, *geometry, triangles ? triangles : 2u, quad, uint8_t(topologyTag) });
      else if (role == Role::Verified && triangles)
        addUnique(profiles.verified, { { *vs, *ps }, *geometry, model ? model->first : 0u, model ? model->second : 0u,
          triangles, quad, planarTriangles, bool(model), manualWorldSize, uint8_t(topologyTag), forceModelOrigin, detailMultiplier });
    }

    void readProfileFile(const std::filesystem::path& path, Role role, D3D11QuadLiveProfiles& profiles) {
      std::ifstream stream(path, std::ios::binary);
      std::array<char, MaxFileBytes + 1> contents;
      stream.read(contents.data(), contents.size());
      if (stream.bad() || !stream.eof() || size_t(stream.gcount()) > MaxFileBytes)
        return;

      readProfileContents(std::string_view(contents.data(), size_t(stream.gcount())), role, profiles);
    }

    bool isProfileDirectory(const std::filesystem::path& path) {
      std::error_code ignored;
      return std::filesystem::is_directory(std::filesystem::symlink_status(path, ignored));
    }

    bool readFolder(const std::filesystem::path& root, Folder folder, D3D11QuadLiveProfiles& result, std::error_code& error) {
      std::vector<std::filesystem::path> files;
      auto entry = std::filesystem::directory_iterator(root / folder.name, error);
      while (!error && entry != std::filesystem::directory_iterator()) {
        if (entry->path().extension() == ".conf") {
          std::error_code statusError;
          if (std::filesystem::is_regular_file(entry->symlink_status(statusError)))
            files.push_back(entry->path());
        }
        entry.increment(error);
      }
      if (error)
        return false;

      std::sort(files.begin(), files.end());
      for (const auto& file : files)
        readProfileFile(file, folder.role, result);
      return true;
    }

  }

  bool D3D11QuadProfile::operator==(const D3D11QuadProfile& other) const {
    return shaders == other.shaders && geometry == other.geometry
        && slot == other.slot && byteOffset == other.byteOffset
        && triangles == other.triangles && quad == other.quad
        && planarTriangles == other.planarTriangles && hasModel == other.hasModel
        && manualWorldSize == other.manualWorldSize && forceModelOrigin == other.forceModelOrigin
        && topologyTag == other.topologyTag && detailMultiplier == other.detailMultiplier;
  }

  bool D3D11QuadLiveProfiles::operator==(const D3D11QuadLiveProfiles& other) const {
    return verified == other.verified && hidden == other.hidden && hiddenPlanes == other.hiddenPlanes;
  }

  bool parseQuadPair(std::string_view text, D3D11QuadPair& pair) {
    auto vs = take(text, ',');
    return parseDigest(vs, pair[0]) && parseDigest(trim(text), pair[1]);
  }

  D3D11QuadProfileDirectory::D3D11QuadProfileDirectory(std::filesystem::path root, bool managed)
  : m_root(std::move(root)), m_managed(managed) { }

  bool D3D11QuadProfileDirectory::create(std::error_code& error) const {
    auto verified = m_root / VerifiedFolder.name;
    auto legacy = m_root / LegacyVerifiedFolder.name;
    if (!std::filesystem::exists(verified, error) && !error && isProfileDirectory(legacy)) {
      // The legacy directory remains readable if the destination already
      // exists or the file system cannot rename the directory.
      std::error_code migrationError;
      std::filesystem::rename(legacy, verified, migrationError);
    }
    if (error)
      return false;

    for (auto folder : Folders) {
      auto directory = m_root / folder.name;
      std::filesystem::create_directories(directory, error);
      if (error)
        return false;
      if (std::filesystem::is_symlink(std::filesystem::symlink_status(directory, error)))
        error = std::make_error_code(std::errc::too_many_symbolic_link_levels);
      if (error)
        return false;
    }
    return true;
  }

  std::optional<D3D11QuadLiveProfiles> D3D11QuadProfileDirectory::read(std::error_code& error, bool verifiedOnly) const {
    D3D11QuadLiveProfiles result;
    if (m_managed) {
      constexpr size_t MaxPacket = 1u << 20;
      std::ifstream stream(m_root / "profiles", std::ios::binary);
      std::string packet(MaxPacket + 1, '\0');
      stream.read(packet.data(), packet.size());
      if (stream.bad() || !stream.eof() || size_t(stream.gcount()) > MaxPacket) {
        error = std::make_error_code(std::errc::io_error);
        return { };
      }
      std::string_view records(packet.data(), size_t(stream.gcount()));
      while (!records.empty()) {
        auto record = take(records, '\x1e');
        if (record.size() < 2 || record.size() > MaxFileBytes + 1)
          continue;
        if (record.front() == 'V')
          readProfileContents(record.substr(1), Role::Verified, result);
        else if (record.front() == 'H' && !verifiedOnly)
          readProfileContents(record.substr(1), Role::Hidden, result);
      }
      return result;
    }
    if (!create(error))
      return { };
    for (auto folder : Folders) {
      if (folder.role != Role::Verified && (verifiedOnly || folder.role != Role::Hidden))
        continue;
      if (!readFolder(m_root, folder, result, error))
        return { };
    }
    if (isProfileDirectory(m_root / LegacyVerifiedFolder.name)) {
      D3D11QuadLiveProfiles legacy;
      if (!readFolder(m_root, LegacyVerifiedFolder, legacy, error))
        return { };
      for (const auto& profile : legacy.verified) {
        if (std::none_of(result.verified.begin(), result.verified.end(), [&] (const auto& current) {
              return current.shaders == profile.shaders && current.geometry == profile.geometry;
            }))
          result.verified.push_back(profile);
      }
    }
    return result;
  }

  bool D3D11QuadProfileDirectory::suggestPlane(
          const D3D11QuadPair& shaders, const D3D11QuadPlaneMeasurement& plane,
          uint32_t slot, uint32_t byteOffset, std::error_code& error) const {
    auto vs = shaders[0].toString();
    auto ps = shaders[1].toString();
    auto geometry = plane.geometry.toString();
    std::ostringstream contents;
    auto primitive = plane.primitive != D3D11QuadPrimitive::None;
    contents << "# Plane analysis report\n"
             << "# Shape: " << quadPrimitiveName(plane.primitive)
             << "\n# VS SHA-1: " << vs << "\n# PS SHA-1: " << ps << "\n# Geometry SHA-1: " << geometry
             << "\n# Planar triangles: " << plane.triangles << " / " << plane.drawTriangles << '\n';
    uint8_t topology = plane.topologyTag & 63;
    if (plane.topologyTag)
      contents << "# Input topology tag: " << uint32_t(plane.topologyTag) << '\n';
    if (plane.topologyTag & 64)
      contents << "# Geometry shader: input mesh\n";
    if (topology && topology <= 32)
      contents << "# Tessellation: patch control mesh, " << uint32_t(topology) << " control points per patch\n";
    if (topology > 32)
      contents << "# Adjacency: primary triangles\n";
    if (plane.worldMeasured) {
      contents << "# Model transform: b" << slot << ", byte offset " << byteOffset
               << "\n# Measured span (m): " << plane.span << "\n# Longest source edge (m): " << plane.longestEdge << '\n';
      if (primitive)
        contents << "# Longest primitive side (m): " << plane.longestSide << '\n';
    } else {
      contents << "# World size unavailable\n";
      if (!primitive)
        contents << "# Measured span (local units): " << plane.span << '\n';
      contents << "# Manual world size (m):\n";
    }
    const char* prefix = plane.primitive == D3D11QuadPrimitive::Quad ? "unity-quad-"
                       : primitive ? "unity-plane-" : "plane-";
    return writeSuggestion(prefix + vs + "-" + ps + "-" + geometry + plane.reportSizeSuffix() + ".conf",
      contents.str(), error);
  }

  bool D3D11QuadProfileDirectory::writeSuggestion(
          const std::string& name, const std::string& contents, std::error_code& error) const {
    if (!m_managed && !create(error))
      return false;

    for (auto folder : Folders) {
      if (std::filesystem::exists(m_root / folder.name / name, error) || error)
        return !error;
    }
    auto legacy = m_root / LegacyVerifiedFolder.name;
    if (isProfileDirectory(legacy) && (std::filesystem::exists(legacy / name, error) || error))
      return !error;

    auto target = m_root / SuggestionFolder.name / name;
    auto temporary = target;
    static std::atomic<uint64_t> sequence = { 0 };
    temporary += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
               + "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    std::ofstream stream(temporary, std::ios::trunc);
    stream << contents;
    stream.close();
    if (stream)
      std::filesystem::rename(temporary, target, error);
    else
      error = std::make_error_code(std::errc::io_error);

    if (error) {
      std::error_code cleanupError;
      std::filesystem::remove(temporary, cleanupError);
    }
    return !error;
  }

}
