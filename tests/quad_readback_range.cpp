// Native test: c++ -std=c++17 -O2 tests/quad_readback_range.cpp -o quad-readback-range
#include <cassert>

#include "../src/d3d11/d3d11_quad_plane_probe.h"

int main() {
  using namespace dxvk;

  D3D11QuadPlaneDraw draw;
  draw.count = 6;
  draw.first = 40;
  auto range = quadPlaneVertexRange(draw, nullptr);
  assert(range && range->first == 40 && range->second == 45);

  const uint16_t indices[] = { 100, 102, 103, 100, 103, 101 };
  const auto* bytes = reinterpret_cast<const uint8_t*>(indices);
  draw.indexSize = sizeof(indices[0]);
  draw.baseVertex = -100;
  range = quadPlaneVertexRange(draw, bytes);
  assert(range && range->first == 0 && range->second == 3);
  assert(!quadPlaneVertexRange(draw, nullptr));

  draw.baseVertex = -101;
  assert(!quadPlaneVertexRange(draw, bytes));

  const uint32_t strip[] = { 1000, 1001, 1002, UINT32_MAX, 1020, 1021, 1022 };
  draw.count = sizeof(strip) / sizeof(strip[0]);
  draw.indexSize = sizeof(strip[0]);
  draw.baseVertex = -1000;
  draw.strip = true;
  range = quadPlaneVertexRange(draw, reinterpret_cast<const uint8_t*>(strip));
  assert(range && range->first == 0 && range->second == 22);

  draw.count = 0;
  assert(!quadPlaneVertexRange(draw, reinterpret_cast<const uint8_t*>(strip)));
}
