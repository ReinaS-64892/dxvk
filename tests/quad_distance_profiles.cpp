#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>

#include "../src/d3d11/d3d11_quad_distance.h"
#include "../src/d3d11/d3d11_quad_plane_probe.h"
#include "../src/d3d11/d3d11_quad_profiles.h"

using namespace dxvk;
using Point = std::array<float, 3>;
using Component = D3D11QuadDistanceGeometry::Component;

static void testDistance() {
  for (const auto [origin, extent, multiplier, limit] : { std::array{ 0.f, 64.f, 1.f, 10.f },
       std::array{ 0.f, 64.f, 5.f, 2.f }, std::array{ 550.f, 256.f, 1.f, 100.f },
       std::array{ 550.f, 256.f, 5.f, 20.f }, std::array{ 550.f, 256.f, 10.f, 10.f },
       std::array{ 550.f, 256.f, 0.5f, 200.f },
       std::array{ 7000.f, 1300.f, 1.f, 1000.f }, std::array{ 70000.f, 13000.f, 1.f, 10000.f } }) {
    D3D11QuadDistanceGeometry geometry;
    const D3D11QuadDistanceSpace space = { std::array<float, 16> {
      1,0,0,0, 0,1,0,0, 0,0,1,0, origin,0,0,1,
    }, false, multiplier };
    geometry.positions = { Point{0,0,0}, Point{extent,0,0}, Point{0,0,extent} };
    geometry.stride = sizeof(Point);
    geometry.fields = { { 0, sizeof(Point), Component::Float32 } };
    geometry.vertices.resize(3 * geometry.stride);
    std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());

    double longest = 0;
    auto generated = subdivideQuadByDistance(geometry, space, [&] (const D3D11QuadDistanceMesh& mesh) {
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
  const D3D11QuadDistanceSpace space = { std::array<float, 16> {
    1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1,
  } };
  const Point a = { 0,0,0 }, b = { 512,0,0 }, c = { 0,0,512 }, d = { 512,0,512 };
  D3D11QuadDistanceGeometry geometry;
  geometry.positions = { a, b, c, b, d, c };
  geometry.stride = sizeof(Point);
  geometry.fields = { { 0, sizeof(Point), Component::Float32 } };
  geometry.vertices.resize(geometry.positions.size() * geometry.stride);
  std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());

  std::map<std::array<Point, 2>, unsigned> diagonal;
  assert(subdivideQuadByDistance(geometry, space, [&] (const D3D11QuadDistanceMesh& mesh) {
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

static void testLocalOriginAndManualSize() {
  auto triangleCount = [] (float offset, double worldSize) {
    D3D11QuadDistanceGeometry geometry;
    geometry.positions = { Point{offset,0,0}, Point{offset + 2,0,0}, Point{offset,0,2} };
    geometry.stride = sizeof(Point);
    geometry.fields = { { 0, sizeof(Point), Component::Float32 } };
    geometry.vertices.resize(geometry.positions.size() * sizeof(Point));
    std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());
    geometry.manualWorldSize = worldSize;

    size_t count = 0;
    subdivideQuadByDistance(geometry, { }, [&] (const D3D11QuadDistanceMesh& mesh) {
      count += mesh.indices.size() / 3;
      return true;
    });
    return count;
  };

  assert(triangleCount(0, 0) > 1);
  assert(triangleCount(200, 0) == 0);
  assert(triangleCount(0, 200) > triangleCount(0, 100));
  assert(triangleCount(0, 1000) > 1);
  assert(triangleCount(40, 1000) == 0);
}


static void testManualModelOriginWithKnownWorldTransform() {
  D3D11QuadDistanceGeometry geometry;
  geometry.positions = { Point{0,0,0}, Point{2,0,0}, Point{0,0,2} };
  geometry.stride = sizeof(Point);
  geometry.vertices.resize(geometry.positions.size() * sizeof(Point));
  std::memcpy(geometry.vertices.data(), geometry.positions.data(), geometry.vertices.size());

  D3D11QuadDistanceSpace space = { std::array<float, 16> {
    64,0,0,0, 0,64,0,0, 0,0,64,0, 20000,0,0,1,
  } };
  auto count = [&] {
    size_t result = 0;
    subdivideQuadByDistance(geometry, space, [&] (const D3D11QuadDistanceMesh& mesh) {
      result += mesh.indices.size() / 3;
      return true;
    });
    return result;
  };

  assert(count() == 0);
  space.forceModelOrigin = true;
  auto actualScale = count();
  assert(actualScale > 1);
  (*space.model)[12] = -20000;
  assert(count() == actualScale);

  geometry.manualWorldSize = 40;
  auto manualScale = count();
  assert(manualScale > 1 && manualScale < actualScale);
  space.model.reset();
  assert(count() == manualScale);
}


static void testPackedVertexAttributes() {
  struct Vertex {
    Point position;
    uint32_t packed;
    uint16_t halfUv[2];
    uint8_t normalizedUv;
    int16_t signedUv;
  };

  const std::array<Vertex, 3> source = {
    Vertex { { 0,0,0 }, 0x11223344u, { 0x0000, 0xbc00 }, 0, -32768 },
    Vertex { { 64,0,0 }, 0x55667788u, { 0x3c00, 0x3c00 }, 255, 32767 },
    Vertex { { 0,0,64 }, 0x99aabbccu, { 0x0000, 0x3c00 }, 0, 0 },
  };
  const D3D11QuadDistanceSpace space = { std::array<float, 16> {
    1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1,
  } };
  D3D11QuadDistanceGeometry geometry;
  geometry.stride = sizeof(Vertex);
  geometry.fields = {
    { 0, sizeof(Point), Component::Float32 },
    { offsetof(Vertex, packed), sizeof(uint32_t), Component::Copy },
    { offsetof(Vertex, halfUv), sizeof(Vertex::halfUv), Component::Float16 },
    { offsetof(Vertex, normalizedUv), sizeof(uint8_t), Component::UNorm8 },
    { offsetof(Vertex, signedUv), sizeof(int16_t), Component::SNorm16 },
  };
  for (const auto& vertex : source)
    geometry.positions.push_back(vertex.position);
  geometry.vertices.resize(sizeof(source));
  std::memcpy(geometry.vertices.data(), source.data(), sizeof(source));

  bool foundMidpoint = false;
  assert(subdivideQuadByDistance(geometry, space, [&] (const D3D11QuadDistanceMesh& mesh) {
    for (uint32_t index : mesh.indices) {
      Vertex vertex;
      std::memcpy(&vertex, mesh.vertices.data() + index * sizeof(Vertex), sizeof(Vertex));
      assert(std::any_of(source.begin(), source.end(), [&] (const Vertex& original) { return original.packed == vertex.packed; }));
      if (vertex.position == Point { 32, 0, 0 }) {
        foundMidpoint = true;
        assert(vertex.packed == source[0].packed);
        assert(vertex.halfUv[0] == 0x3800 && vertex.halfUv[1] == 0);
        assert(vertex.normalizedUv == 128);
        assert(vertex.signedUv == 0);
      }
    }
    return true;
  }));
  assert(foundMidpoint);
}

static void testProfileMoves() {
  auto root = std::filesystem::temp_directory_path() /
    ("dxvk-quad-profiles-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  D3D11QuadProfileDirectory directory(root);
  std::error_code error;
  auto empty = directory.read(error);
  assert(empty && !error && empty->verified.empty() && empty->hidden.empty());

  D3D11QuadPlaneMeasurement plane;
  plane.primitive = D3D11QuadPrimitive::Quad;
  plane.worldMeasured = true;
  plane.triangles = plane.drawTriangles = 2;
  plane.geometry = Sha1Hash::compute(3u);
  D3D11QuadProfile profile = { { Sha1Hash::compute(1u), Sha1Hash::compute(2u) }, plane.geometry, 2, 0, 2, true, 2, true };
  auto write = [&] { return directory.suggestPlane(profile.shaders, plane, profile.slot, profile.byteOffset, error); };
  assert(write());
  assert(directory.read(error) == empty);

  auto file = std::filesystem::directory_iterator(root / "suggestion")->path();
  auto approved = root / "verified-target" / file.filename();
  auto excluded = root / "verified-untarget" / file.filename();
  auto hidden = root / "debug-hide" / file.filename();
  std::filesystem::rename(file, approved);
  assert(write() && !std::filesystem::exists(file));
  auto verified = directory.read(error);
  assert(verified && verified->verified == std::vector<D3D11QuadProfile>{ profile });
  assert(verified->hidden.empty() && verified->hiddenPlanes.empty());

  auto legacy = root / "verifid-target";
  std::filesystem::rename(approved.parent_path(), legacy);
  assert(directory.read(error) == verified);
  assert(std::filesystem::exists(approved) && !std::filesystem::exists(legacy));

  std::filesystem::create_directory(legacy);
  std::filesystem::rename(approved, legacy / file.filename());
  assert(directory.read(error) == verified && write() && !std::filesystem::exists(file));
  std::filesystem::rename(legacy / file.filename(), hidden);
  auto debug = directory.read(error);
  assert(debug && debug->hiddenPlanes.size() == 1 && debug->hiddenPlanes[0].shaders == profile.shaders
    && debug->hiddenPlanes[0].geometry == profile.geometry && debug->verified.empty());

  std::filesystem::rename(hidden, excluded);
  auto untarget = directory.read(error);
  assert(untarget == empty);
  assert(write() && !std::filesystem::exists(file));

  std::filesystem::rename(excluded, file);
  assert(directory.read(error) == empty);

  D3D11QuadProfileDirectory managed(root, true);
  std::ifstream stream(file, std::ios::binary);
  std::string original(std::istreambuf_iterator<char>{stream}, {});
  std::ofstream(root / "profiles", std::ios::binary)
    << "D100\x1eV" << original << "\n# Subdivision detail multiplier: 5\n\x1e"
    << "V" << original << "\n# Subdivision detail multiplier: 0\n\x1e";
  auto detailed = managed.read(error, true);
  auto multiplied = profile;
  multiplied.detailMultiplier = 5.0;
  assert(detailed && (detailed->verified == std::vector<D3D11QuadProfile>{ multiplied, profile }));
  std::filesystem::remove_all(root);
}

int main() {
  testDistance();
  testSharedDiagonal();
  testLocalOriginAndManualSize();
  testManualModelOriginWithKnownWorldTransform();
  testPackedVertexAttributes();
  testProfileMoves();
}
