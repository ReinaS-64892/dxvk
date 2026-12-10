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
    vertices.insert(vertices.end(), { Point{left,0,0}, Point{right,0,0}, Point{left,0,20},
                                    Point{right,0,0}, Point{right,0,20}, Point{left,0,20} });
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
  assert(live && live->verified.empty());
  assert(profiles.suggestPlane(shaders, plane, 2, 0, error) && !std::filesystem::exists(file));
  std::filesystem::remove_all(root);
}

int main() {
  checkSuggestion(checkTiledPlane());
  checkStrip();
}
