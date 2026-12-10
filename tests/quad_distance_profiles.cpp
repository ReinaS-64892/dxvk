#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>

#include "../src/d3d11/d3d11_quad_distance.h"
#include "../src/d3d11/d3d11_quad_profiles.h"

using namespace dxvk;
using Point = std::array<float, 3>;

static void testDistance() {
  const D3D11QuadDistanceView view = { { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }, { 0,0,0 } };
  const float projection[] = { 2,0,0,0, 0,3,0,0, 0.25f,0.5f,1,1, -86,-78,-9,-8 };
  const auto camera = readQuadDistanceView(view.model.data(), projection);
  assert((camera && camera->eye == D3D11QuadDistancePoint{ 40,24,8 }));
  assert(!readQuadDistanceView(view.model.data(), view.model.data()));
  for (const auto [origin, extent, limit] : { std::array{ 0.f, 700.f, 100.f },
       std::array{ 7000.f, 1300.f, 1000.f }, std::array{ 70000.f, 13000.f, 10000.f } }) {
    D3D11QuadDistanceGeometry geometry;
    geometry.positions = { Point{origin,0,0}, Point{origin + extent,0,0}, Point{origin,0,extent} };
    geometry.stride = sizeof(Point);
    geometry.fields = { { 0, sizeof(Point), true } };
    geometry.vertices.resize(3 * geometry.stride);
    std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());

    double longest = 0;
    auto generated = subdivideQuadByDistance(geometry, view, [&] (const D3D11QuadDistanceMesh& mesh) {
      for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        Point triangle[3];
        for (size_t j = 0; j < 3; j++)
          std::memcpy(&triangle[j], mesh.vertices.data() + size_t(mesh.indices[i+j]) * geometry.stride, sizeof(Point));
        for (size_t j = 0; j < 3; j++) {
          const auto& a = triangle[j];
          const auto& b = triangle[(j+1) % 3];
          longest = std::max(longest, std::hypot(double(a[0]) - b[0], double(a[2]) - b[2]));
        }
      }
      return true;
    });
    assert(generated && longest <= limit && longest > limit / 2);
  }
}

static void testSharedDiagonal() {
  const D3D11QuadDistanceView view = { { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }, { 0,0,0 } };
  const Point a = { 0,0,0 }, b = { 512,0,0 }, c = { 0,0,512 }, d = { 512,0,512 };
  D3D11QuadDistanceGeometry geometry;
  geometry.positions = { a, b, c, b, d, c };
  geometry.stride = sizeof(Point);
  geometry.fields = { { 0, sizeof(Point), true } };
  geometry.vertices.resize(geometry.positions.size() * geometry.stride);
  std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());

  std::map<std::array<Point, 2>, unsigned> diagonal;
  assert(subdivideQuadByDistance(geometry, view, [&] (const D3D11QuadDistanceMesh& mesh) {
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
      Point points[3];
      for (size_t j = 0; j < 3; j++) {
        size_t offset = size_t(mesh.indices[i+j]) * geometry.stride;
        assert(offset + sizeof(Point) <= mesh.vertices.size());
        std::memcpy(&points[j], mesh.vertices.data() + offset, sizeof(Point));
      }
      for (size_t j = 0; j < 3; j++) {
        const auto& p = points[j];
        const auto& q = points[(j+1) % 3];
        if (p[0] + p[2] == 512 && q[0] + q[2] == 512)
          ++diagonal[{ std::min(p, q), std::max(p, q) }];
      }
    }
    return true;
  }));
  assert(diagonal.size() > 1);
  for (const auto& edge : diagonal)
    assert(edge.second == 2);
}

static void testProfileMoves() {
  auto root = std::filesystem::temp_directory_path() /
    ("dxvk-quad-profiles-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  D3D11QuadProfileDirectory directory(root);
  std::error_code error;
  auto empty = directory.read(error);
  assert(empty && !error && empty->verified.empty() && empty->hidden.empty()
    && empty->suggestions.empty() && empty->untarget.empty());

  auto profile = parseQuadProfile("0123456789012345678901234567890123456789,9876543210987654321098765432109876543210,2,0,columns,mapped");
  assert(profile && directory.suggest(*profile, error));
  auto suggestion = directory.read(error);
  assert(suggestion && suggestion->suggestions == std::vector<D3D11QuadPair>{ profile->shaders });
  assert(suggestion->verified.empty() && suggestion->hidden.empty());

  auto file = std::filesystem::directory_iterator(root / "suggestion")->path();
  auto approved = root / "verified-target" / file.filename();
  auto excluded = root / "verified-untarget" / file.filename();
  auto hidden = root / "debug-hide" / file.filename();
  std::filesystem::rename(file, approved);
  assert(directory.suggest(*profile, error) && !std::filesystem::exists(file));
  auto verified = directory.read(error);
  assert(verified && verified->verified == std::vector<D3D11QuadProfile>{ *profile });
  assert(verified->hidden.empty() && verified->suggestions.empty());

  auto legacy = root / "verifid-target";
  std::filesystem::rename(approved.parent_path(), legacy);
  assert(directory.read(error) == verified);
  assert(std::filesystem::exists(approved) && !std::filesystem::exists(legacy));

  std::filesystem::create_directory(legacy);
  std::filesystem::rename(approved, legacy / file.filename());
  assert(directory.read(error) == verified && directory.suggest(*profile, error) && !std::filesystem::exists(file));
  std::filesystem::rename(legacy / file.filename(), hidden);
  auto debug = directory.read(error);
  assert(debug && debug->hidden == std::vector<D3D11QuadPair>{ profile->shaders });
  assert(debug->verified.empty() && debug->suggestions.empty());

  std::filesystem::rename(hidden, excluded);
  auto untarget = directory.read(error);
  assert(untarget && untarget->verified.empty() && untarget->hidden.empty() && untarget->suggestions.empty());
  assert(untarget->untarget == std::vector<D3D11QuadPair>{ profile->shaders });
  assert(directory.suggest(*profile, error) && !std::filesystem::exists(file));

  std::filesystem::copy_file(excluded, legacy / file.filename());
  assert(directory.read(error) == untarget);

  std::filesystem::rename(excluded, file);
  assert(directory.read(error) == suggestion);
  std::filesystem::remove_all(root);
}

int main() {
  testDistance();
  testSharedDiagonal();
  testProfileMoves();
}
