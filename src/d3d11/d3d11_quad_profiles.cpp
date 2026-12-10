#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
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

    template<typename T>
    void addUnique(std::vector<T>& items, const T& item) {
      if (std::find(items.begin(), items.end(), item) == items.end())
        items.push_back(item);
    }

    void readProfileFile(const std::filesystem::path& path, Role role, D3D11QuadLiveProfiles& profiles) {
      std::ifstream stream(path, std::ios::binary);
      std::array<char, MaxFileBytes + 1> contents;
      stream.read(contents.data(), contents.size());
      if (stream.bad() || !stream.eof() || size_t(stream.gcount()) > MaxFileBytes)
        return;

      std::string_view lines(contents.data(), size_t(stream.gcount()));
      bool quadReport = false;
      std::optional<Sha1Hash> vs, ps, geometry;
      while (!lines.empty()) {
        auto line = take(lines, '\n');
        if (role == Role::Hidden && !line.empty() && line.front() == '#') {
          auto field = take(line, ':');
          auto readHash = [&] (std::optional<Sha1Hash>& value) {
            if (!parseDigest(trim(line), value.emplace()))
              value.reset();
          };
          if (field == "# Shape")
            quadReport = trim(line) == "Unity Quad";
          else if (field == "# VS SHA-1")
            readHash(vs);
          else if (field == "# PS SHA-1")
            readHash(ps);
          else if (field == "# Geometry SHA-1")
            readHash(geometry);
          continue;
        }
        auto key = take(line, '=');
        if (key != "d3d11.quadSubdivisionProfiles" && (role != Role::Hidden || key != "d3d11.quadSubdivisionHide"))
          continue;
        line = trim(line);
        if (line.size() >= 2 && line.front() == '"' && line.back() == '"') {
          line.remove_prefix(1);
          line.remove_suffix(1);
        }
        while (!line.empty()) {
          auto entry = take(line, ';');
          if (key == "d3d11.quadSubdivisionHide") {
            D3D11QuadPair pair;
            if (parseQuadPair(entry, pair))
              addUnique(profiles.hidden, pair);
          } else if (auto profile = parseQuadProfile(entry)) {
            if (role == Role::Verified) {
              auto existing = std::find_if(profiles.verified.begin(), profiles.verified.end(), [&] (const auto& old) {
                return old.shaders == profile->shaders;
              });
              if (existing == profiles.verified.end())
                profiles.verified.push_back(*profile);
            } else if (role == Role::Hidden) {
              addUnique(profiles.hidden, profile->shaders);
            } else if (role == Role::Untarget) {
              addUnique(profiles.untarget, profile->shaders);
            } else {
              addUnique(profiles.suggestions, profile->shaders);
            }
          }
        }
      }
      if (quadReport && vs && ps && geometry)
        addUnique(profiles.hiddenQuads, { { *vs, *ps }, *geometry });
    }

    bool isProfileDirectory(const std::filesystem::path& path) {
      std::error_code ignored;
      return std::filesystem::is_directory(std::filesystem::symlink_status(path, ignored));
    }

    bool readFolder(const std::filesystem::path& root, Folder folder, D3D11QuadLiveProfiles& result, std::error_code& error) {
      static const std::array reportPrefixes = {
        std::filesystem::path("plane-").native(),
        std::filesystem::path("unity-quad-").native(),
        std::filesystem::path("unity-plane-").native(),
      };
      bool reviewOnly = folder.role == Role::Suggestion || folder.role == Role::Untarget;
      std::vector<std::filesystem::path> files;
      auto entry = std::filesystem::directory_iterator(root / folder.name, error);
      while (!error && entry != std::filesystem::directory_iterator()) {
        auto name = entry->path().filename();
        bool report = reviewOnly && std::any_of(reportPrefixes.begin(), reportPrefixes.end(), [&] (const auto& prefix) {
          return name.native().compare(0, prefix.size(), prefix) == 0;
        });
        if (!report && name.extension() == ".conf") {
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
    return shaders == other.shaders && slot == other.slot && byteOffset == other.byteOffset
        && columnStorage == other.columnStorage && mappedBuffers == other.mappedBuffers;
  }

  bool D3D11QuadLiveProfiles::operator==(const D3D11QuadLiveProfiles& other) const {
    return verified == other.verified && hidden == other.hidden && hiddenQuads == other.hiddenQuads
        && suggestions == other.suggestions && untarget == other.untarget;
  }

  bool parseQuadPair(std::string_view text, D3D11QuadPair& pair) {
    auto vs = take(text, ',');
    return parseDigest(vs, pair[0]) && parseDigest(trim(text), pair[1]);
  }

  std::optional<D3D11QuadProfile> parseQuadProfile(std::string_view text) {
    D3D11QuadProfile profile;
    auto vs = take(text, ',');
    auto ps = take(text, ',');
    auto slot = take(text, ',');
    auto offset = take(text, ',');
    auto storage = take(text, ',');
    auto flags = trim(text);
    if (!parseDigest(vs, profile.shaders[0]) || !parseDigest(ps, profile.shaders[1])
     || !parseUint(slot, profile.slot) || profile.slot >= MaxConstantBuffers
     || !parseUint(offset, profile.byteOffset) || profile.byteOffset % 16
     || profile.byteOffset > MaxConstantBufferBytes - 64
     || (storage != "columns" && storage != "rows") || (!flags.empty() && flags != "mapped"))
      return { };

    profile.columnStorage = storage == "columns";
    profile.mappedBuffers = flags == "mapped";
    return profile;
  }

  D3D11QuadProfileDirectory::D3D11QuadProfileDirectory(std::filesystem::path root)
  : m_root(std::move(root)) { }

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
    if (!create(error))
      return { };

    D3D11QuadLiveProfiles result;
    for (auto folder : Folders) {
      if (verifiedOnly && folder.role != Role::Verified)
        continue;
      if (!readFolder(m_root, folder, result, error))
        return { };
    }
    if (isProfileDirectory(m_root / LegacyVerifiedFolder.name)) {
      D3D11QuadLiveProfiles legacy;
      if (!readFolder(m_root, LegacyVerifiedFolder, legacy, error))
        return { };
      for (const auto& profile : legacy.verified) {
        const auto& pair = profile.shaders;
        auto contains = [&] (const auto& pairs) { return std::find(pairs.begin(), pairs.end(), pair) != pairs.end(); };
        if (!contains(result.hidden) && !contains(result.suggestions) && !contains(result.untarget)
         && std::none_of(result.verified.begin(), result.verified.end(), [&] (const auto& current) { return current.shaders == pair; }))
          result.verified.push_back(profile);
      }
    }
    return result;
  }

  bool D3D11QuadProfileDirectory::suggest(const D3D11QuadProfile& profile, std::error_code& error) const {
    const auto vs = profile.shaders[0].toString();
    const auto ps = profile.shaders[1].toString();
    std::ostringstream contents;
    contents << "d3d11.quadSubdivisionProfiles = \"" << vs << ',' << ps << ',' << profile.slot << ','
             << profile.byteOffset << ',' << (profile.columnStorage ? "columns" : "rows")
             << (profile.mappedBuffers ? ",mapped" : "") << "\"\n";
    return writeSuggestion(vs + "-" + ps + ".conf", contents.str(), error);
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
    if (plane.worldMeasured) {
      contents << "# Model transform: b" << slot << ", byte offset " << byteOffset
               << "\n# Measured span (m): " << plane.span << "\n# Longest source edge (m): " << plane.longestEdge << '\n';
      if (primitive)
        contents << "# Longest primitive side (m): " << plane.longestSide << '\n';
    } else {
      contents << "# World size unavailable\n";
    }
    const char* prefix = plane.primitive == D3D11QuadPrimitive::Quad ? "unity-quad-"
                       : primitive ? "unity-plane-" : "plane-";
    return writeSuggestion(prefix + vs + "-" + ps + "-" + geometry + plane.reportSizeSuffix() + ".conf",
      contents.str(), error);
  }

  bool D3D11QuadProfileDirectory::writeSuggestion(
          const std::string& name, const std::string& contents, std::error_code& error) const {
    if (!create(error))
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
