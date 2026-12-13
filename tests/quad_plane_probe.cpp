#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <fstream>
#include <vector>

#include "../src/d3d11/d3d11_quad_plane_probe.h"
#include "../src/d3d11/d3d11_quad_profiles.h"

using namespace dxvk;
using Point = std::array<float, 3>;

static constexpr float Identity[] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };

template<typename T>
static auto snapshot(const std::vector<T>& values) {
  uint32_t bytes = uint32_t(values.size() * sizeof(T));
  auto storage = std::shared_ptr<uint8_t[]>(new uint8_t[bytes]);
  std::memcpy(storage.get(), values.data(), bytes);
  return D3D11QuadPlaneDraw::Snapshot { std::move(storage), 0, bytes, 0 };
}

static auto checkTiledPlane() {
  std::vector<Point> vertices;
  for (unsigned i = 0; i < 16; i++) {
    float left = float(i * 20), right = left + 20;
    // Adjacent triangles with opposite winding still belong to one plane.
    vertices.insert(vertices.end(), { Point{left,0,0}, Point{right,0,0}, Point{left,0,20},
                                    Point{right,0,0}, Point{left,0,20}, Point{right,0,20} });
  }
  vertices.insert(vertices.end(), { Point{0,10,0}, Point{1,11,0}, Point{0,10,1} });

  D3D11QuadPlaneDraw draw;
  draw.vertices = snapshot(vertices);
  draw.count = uint32_t(vertices.size());
  draw.stride = sizeof(Point);
  auto measurement = probeQuadPlane(draw, Identity);
  assert(measurement && measurement->span >= 320 && measurement->longestEdge < 30);
  assert(measurement->triangles == 32 && measurement->drawTriangles == 33);

  const float smaller[] = { .1f,0,0,0, 0,1,0,0, 0,0,.1f,0, 0,0,0,1 };
  auto small = probeQuadPlane(draw, smaller);
  assert(small && small->span < 100);
  auto local = probeQuadPlane(draw, nullptr);
  assert(local && !local->worldMeasured && local->geometry == measurement->geometry);
  assert(local->triangles == 32 && local->drawTriangles == 33);
  return *measurement;
}

static void checkStrip() {
  D3D11QuadPlaneDraw draw;
  draw.vertices = snapshot(std::vector<Point>{ {0,0,0}, {250,0,0}, {0,0,250}, {250,0,250} });
  draw.indices = snapshot(std::vector<uint16_t>{ 0,2,3,4,5,0xffff,2,3,4 });
  draw.first = 1;
  draw.baseVertex = -2;
  draw.stride = sizeof(Point);
  draw.indexSize = 2;
  draw.count = 8;
  draw.strip = true;
  auto measurement = probeQuadPlane(draw, Identity);
  assert(measurement && measurement->span > 100 && measurement->drawTriangles == 3);
  draw.baseVertex = -3;
  assert(!probeQuadPlane(draw, Identity));
}

static void checkUnityPrimitives() {
  D3D11QuadPlaneDraw draw;
  draw.stride = sizeof(Point);
  draw.indexSize = 2;
  draw.count = D3D11QuadPlaneDraw::UnityPlaneElements;
  draw.primitivesOnly = true;

  std::vector<Point> grid;
  std::vector<uint16_t> indices;
  for (int z = -5; z <= 5; z++)
    for (int x = -5; x <= 5; x++)
      grid.push_back({ float(x), 0, float(z) });
  for (uint16_t z = 0; z < 10; z++) {
    for (uint16_t x = 0; x < 10; x++) {
      uint16_t a = 11 * z + x, b = a + 1, c = a + 11, d = c + 1;
      if ((x + z) % 2)
        indices.insert(indices.end(), { a, c, b, b, c, d });
      else
        indices.insert(indices.end(), { a, d, b, a, c, d });
    }
  }
  draw.vertices = snapshot(grid);
  draw.indices = snapshot(indices);

  auto local = probeQuadPlane(draw, nullptr);
  assert(local && local->primitive == D3D11QuadPrimitive::Plane && !local->worldMeasured);
  assert(local->triangles == 200);
  assert(std::string_view(local->reportSizeSuffix()) == "-local");
  const float scaled[] = { 120,0,0,0, 0,1,0,0, 0,0,20,0, 0,0,0,1 };
  auto world = probeQuadPlane(draw, scaled);
  assert(world && world->primitive == D3D11QuadPrimitive::Plane && world->worldMeasured);
  assert(world->span > 1216 && world->span < 1217 && world->longestEdge > 120 && world->longestEdge < 122);
  assert(std::string_view(world->reportSizeSuffix()) == "-large-edge");

  auto damaged = indices;
  std::copy_n(damaged.begin(), 3, damaged.begin() + 3);
  draw.indices = snapshot(damaged);
  assert(!probeQuadPlane(draw, nullptr) && !probeQuadPlane(draw, scaled));
  draw.primitivesOnly = false;
  auto generic = probeQuadPlane(draw, scaled);
  assert(generic && generic->primitive == D3D11QuadPrimitive::None && generic->span >= 100);

  draw.count = D3D11QuadPlaneDraw::UnityQuadElements;
  draw.primitivesOnly = true;
  draw.indices = snapshot(std::vector<uint16_t>{ 0,1,2, 2,1,3 });
  draw.vertices = snapshot(std::vector<Point>{ {-.5f,-.5f,0}, {.5f,-.5f,0}, {-.5f,.5f,0}, {.5f,.5f,0} });
  auto quad = probeQuadPlane(draw, Identity);
  assert(quad && quad->primitive == D3D11QuadPrimitive::Quad && quad->span > 1.4 && quad->triangles == 2);
  assert(quad->longestSide == 1);
  std::array<Point, 6> corners = { Point{-.5f,-.5f,0}, Point{.5f,-.5f,0}, Point{-.5f,.5f,0},
                                   Point{-.5f,.5f,0}, Point{.5f,-.5f,0}, Point{.5f,.5f,0} };
  assert(Sha1Hash::compute(corners) == quad->geometry);
  std::swap(corners[0], corners[1]);
  assert(Sha1Hash::compute(corners) != quad->geometry);
  draw.vertices = snapshot(std::vector<Point>{ {-.5f,0,-.5f}, {.5f,0,-.5f}, {-.5f,0,.5f}, {.5f,0,.5f} });
  assert(!probeQuadPlane(draw, nullptr));
}

static void checkSuggestion(const D3D11QuadPlaneMeasurement& plane) {
  auto root = std::filesystem::temp_directory_path() /
    ("dxvk-plane-probe-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  D3D11QuadProfileDirectory profiles(root);
  D3D11QuadPair shaders = { Sha1Hash::compute(1u), Sha1Hash::compute(2u) };
  std::error_code error;
  assert(profiles.suggestPlane(shaders, plane, 2, 0, error));
  auto file = std::filesystem::directory_iterator(root / "suggestion")->path();
  {
    std::ifstream stream(file);
    std::string contents { std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
    assert(contents.find("# Planar triangles: 32 / 33") != std::string::npos);
    assert(contents.find("d3d11.quadSubdivisionProfiles") == std::string::npos);
  }
  std::filesystem::rename(file, root / "verified-target" / file.filename());
  auto live = profiles.read(error);
  assert(live && live->verified.size() == 1 && live->verified[0].planarTriangles == 32
    && live->verified[0].triangles == 33);
  assert(profiles.suggestPlane(shaders, plane, 2, 0, error) && !std::filesystem::exists(file));
  auto mixed = root / "verified-target" / file.filename();
  std::filesystem::rename(mixed, root / "debug-hide" / file.filename());
  live = profiles.read(error);
  assert(live && live->verified.empty() && live->hiddenPlanes.size() == 1
    && live->hiddenPlanes[0].triangles == 33 && !live->hiddenPlanes[0].quad);
  std::filesystem::rename(root / "debug-hide" / file.filename(), mixed);

  auto full = plane;
  full.drawTriangles = full.triangles;
  auto report = std::filesystem::directory_iterator(root / "verified-target")->path();
  std::filesystem::remove(report);
  assert(profiles.suggestPlane(shaders, full, 2, 0, error));
  report = std::filesystem::directory_iterator(root / "suggestion")->path();
  std::filesystem::rename(report, root / "verified-target" / report.filename());
  auto verifiedOnly = profiles.read(error, true);
  assert(verifiedOnly && verifiedOnly->verified.size() == 1 && verifiedOnly->verified[0].triangles == full.triangles
    && verifiedOnly->verified[0].geometry == full.geometry && !verifiedOnly->verified[0].quad);

  auto quadFile = root / "suggestion" / "existing-quad-report.conf";
  {
    std::ofstream stream(quadFile);
    stream << "# Plane analysis report\n# Shape: Unity Quad\n# VS SHA-1: " << shaders[0].toString()
           << "\n# PS SHA-1: " << shaders[1].toString() << "\n# Geometry SHA-1: " << plane.geometry.toString() << '\n';
  }
  live = profiles.read(error);
  assert(live && live->hiddenPlanes.empty());
  auto hidden = root / "debug-hide" / quadFile.filename();
  std::filesystem::rename(quadFile, hidden);
  live = profiles.read(error);
  assert(live && live->hiddenPlanes.size() == 1 && live->hiddenPlanes[0].shaders == shaders
    && live->hiddenPlanes[0].geometry == plane.geometry);
  assert(profiles.read(error, true)->hiddenPlanes.empty());
  std::filesystem::rename(hidden, root / "verified-untarget" / hidden.filename());
  assert(profiles.read(error)->hiddenPlanes.empty());

  auto unityPlane = full;
  unityPlane.primitive = D3D11QuadPrimitive::Plane;
  unityPlane.geometry = Sha1Hash::compute(4u);
  unityPlane.worldMeasured = false;
  unityPlane.triangles = unityPlane.drawTriangles = 200;
  assert(profiles.suggestPlane(shaders, unityPlane, 0, 0, error));
  auto unity = std::filesystem::directory_iterator(root / "suggestion")->path();
  auto approved = root / "verifid-target";
  std::filesystem::create_directory(approved);
  std::filesystem::rename(unity, approved / unity.filename());
  {
    std::ofstream manual(approved / unity.filename(), std::ios::app);
    manual << "# Manual world size (m): 1500\n# Manual split size (m): 25\n# Use model origin: true\n";
  }
  live = profiles.read(error);
  assert(live && std::any_of(live->verified.begin(), live->verified.end(), [] (const auto& item) {
    return item.triangles == 200 && !item.hasModel && item.manualWorldSize == 1500 && item.forceModelOrigin;
  }));

  std::filesystem::remove_all(root);
}

static void checkStagedPlane() {
  D3D11QuadPlaneDraw draw;
  draw.vertices = snapshot(std::vector<Point>{ {0,0,0}, {200,0,0}, {200,200,0}, {0,200,0} });
  draw.stride = sizeof(Point);
  draw.count = 6;
  draw.indexSize = 2;
  draw.indices = snapshot(std::vector<uint16_t>{ 0,1,2, 0,2,3 });
  auto ordinary = probeQuadPlane(draw, Identity);
  assert(ordinary && ordinary->topologyTag == 0 && ordinary->triangles == 2);

  draw.geometryStage = true;
  auto gs = probeQuadPlane(draw, nullptr);
  assert(gs && gs->topologyTag && gs->triangles == 2 && gs->geometry != ordinary->geometry);

  draw.adjacency = true;
  draw.count = 12;
  draw.indices = snapshot(std::vector<uint16_t>{ 0,3,1,3,2,1, 0,1,2,1,3,1 });
  auto adjacency = probeQuadPlane(draw, nullptr);
  assert(adjacency && adjacency->triangles == 2 && adjacency->geometry != gs->geometry);

  draw.strip = true;
  draw.count = 8;
  draw.indices = snapshot(std::vector<uint16_t>{ 1,3,2,3,0,1,3,1 });
  auto strip = probeQuadPlane(draw, nullptr);
  assert(strip && strip->triangles == 2 && strip->topologyTag != adjacency->topologyTag);

  draw.geometryStage = false;
  draw.adjacency = false;
  draw.strip = false;
  draw.indexSize = 0;
  draw.count = 4;
  draw.patchPoints = 4;
  auto patch = probeQuadPlane(draw, nullptr);
  assert(patch && patch->triangles == 2 && patch->geometry != ordinary->geometry);

  auto root = std::filesystem::temp_directory_path() /
    ("dxvk-staged-plane-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  D3D11QuadProfileDirectory profiles(root);
  D3D11QuadPair shaders = { Sha1Hash::compute(1u), Sha1Hash::compute(2u) };
  std::error_code error;
  assert(profiles.suggestPlane(shaders, *patch, 0, 0, error));
  auto suggestion = std::filesystem::directory_iterator(root / "suggestion")->path();
  auto verified = root / "verified-target" / suggestion.filename();
  std::filesystem::rename(suggestion, verified);
  auto live = profiles.read(error, true);
  assert(live && live->verified.size() == 1 && live->verified[0].topologyTag == patch->topologyTag);
  std::filesystem::rename(verified, root / "debug-hide" / verified.filename());
  live = profiles.read(error);
  assert(live && live->hiddenPlanes.size() == 1 && live->hiddenPlanes[0].topologyTag == patch->topologyTag);
  std::filesystem::remove_all(root);
}

int main() {
  checkSuggestion(checkTiledPlane());
  checkStrip();
  checkUnityPrimitives();
  checkStagedPlane();
}
