#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include <util/util_float16.h>

#include "d3d11_quad_distance.h"

namespace dxvk {

  namespace {

    using Point = D3D11QuadDistancePoint;
    using Position = std::array<float, 3>;

    Point positionAsPoint(const Position& p) {
      return { p[0], p[1], p[2] };
    }

    Point subtract(const Point& a, const Point& b) {
      return { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    }

    double dot(const Point& a, const Point& b) {
      return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    Point cross(const Point& a, const Point& b) {
      return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
    }

    double length(const Point& v) {
      return std::hypot(v[0], v[1], v[2]);
    }

    bool selectedTriangle(const D3D11QuadDistanceGeometry& geometry, size_t index) {
      return geometry.selectedTriangles.empty() || geometry.selectedTriangles[index];
    }

    double manualLocalEdgeLength(const D3D11QuadDistanceGeometry& geometry) {
      Point lower = { INFINITY, INFINITY, INFINITY };
      Point upper = { -INFINITY, -INFINITY, -INFINITY };
      for (size_t i = 0; i < geometry.positions.size(); i++) {
        if (!selectedTriangle(geometry, i / 3))
          continue;
        for (size_t axis = 0; axis < 3; axis++) {
          auto value = double(geometry.positions[i][axis]);
          lower[axis] = std::min(lower[axis], value);
          upper[axis] = std::max(upper[axis], value);
        }
      }
      double target = geometry.manualSplitSize > 0.0 ? geometry.manualSplitSize : 10.0;
      return length(subtract(upper, lower)) * (target / geometry.manualWorldSize);
    }

    Point worldPosition(const Position& p, const D3D11QuadDistanceView& view) {
      Point result = { };

      for (uint32_t i = 0; i < 3; i++) {
        result[i] = double(view.model[12 + i]) - view.eye[i];
        for (uint32_t j = 0; j < 3; j++)
          result[i] += double(p[j]) * view.model[4 * j + i];
      }

      return result;
    }

    bool needsSplit(const Point& a, const Point& b, double eyeRadius) {
      const auto& start = std::min(a, b);
      const auto& end = std::max(a, b);
      auto delta = subtract(end, start);
      double squared = dot(delta, delta);

      constexpr double NearEdgeLimit = 10.0;
      if (squared <= NearEdgeLimit * NearEdgeLimit)
        return false;

      double t = std::clamp(-dot(start, delta) / squared, 0.0, 1.0);
      Point closest = { start[0] + t * delta[0], start[1] + t * delta[1], start[2] + t * delta[2] };
      // Include nearby triangle interiors even when the original edges lie
      // outside the near band. The shared edge alone determines the split.
      double distance = length(closest) - eyeRadius - std::sqrt(squared);
      double boundary = 100.0;
      double limit = NearEdgeLimit;
      while (distance > boundary) {
        limit = boundary;
        boundary *= 10.0;
      }

      return squared > limit * limit;
    }

    bool validPosition(const Position& p) {
      return std::all_of(p.begin(), p.end(), [] (float value) { return std::isfinite(value); });
    }

    struct Vertex {
      Point world;
      Point weights;
    };

    using Triangle = std::array<Vertex, 3>;

    Vertex midpoint(const Vertex& a, const Vertex& b) {
      Vertex result;
      for (uint32_t i = 0; i < 3; i++) {
        result.world[i] = 0.5 * (a.world[i] + b.world[i]);
        result.weights[i] = 0.5 * (a.weights[i] + b.weights[i]);
      }
      return result;
    }

    template<typename T, typename Decode, typename Encode>
    void interpolateField(uint8_t* output, const uint8_t* source, uint32_t stride,
                          const D3D11QuadDistanceGeometry::Field& field, const Point& weights,
                          Decode decode, Encode encode) {
      for (uint32_t byte = field.offset; byte < field.offset + field.size; byte += sizeof(T)) {
        double sum = 0.0;
        for (uint32_t i = 0; i < 3; i++) {
          if (!weights[i])
            continue;
          T value;
          std::memcpy(&value, source + i * stride + byte, sizeof(value));
          sum += decode(value) * weights[i];
        }

        if (std::isfinite(sum)) {
          T value = encode(sum);
          std::memcpy(output + byte, &value, sizeof(value));
        }
      }
    }

    template<typename T>
    void interpolateNormalizedField(uint8_t* output, const uint8_t* source, uint32_t stride,
                                    const D3D11QuadDistanceGeometry::Field& field, const Point& weights) {
      constexpr int Maximum = std::numeric_limits<T>::max();
      constexpr int Minimum = std::numeric_limits<T>::is_signed ? -Maximum : 0;
      interpolateField<T>(output, source, stride, field, weights,
        [] (T value) { return double(std::max(+Minimum, int(value))); },
        [] (double value) { return T(std::clamp(std::round(value), double(Minimum), double(Maximum))); });
    }

    void interpolateVertex(uint8_t* output, const D3D11QuadDistanceGeometry& geometry, size_t base, const Point& weights) {
      const auto* positions = geometry.positions.data() + base;
      const auto* source = geometry.vertices.data() + base * geometry.stride;
      uint32_t nearest = 0;

      for (uint32_t i = 1; i < 3; i++) {
        if (weights[i] > weights[nearest] || (weights[i] == weights[nearest] && positions[i] < positions[nearest]))
          nearest = i;
      }

      std::memcpy(output, source + nearest * geometry.stride, geometry.stride);
      if (weights[nearest] == 1.0)
        return;

      using Component = D3D11QuadDistanceGeometry::Component;
      uint32_t stride = geometry.stride;
      for (const auto& field : geometry.fields) {
        switch (field.component) {
          case Component::Float32:
            interpolateField<float>(output, source, stride, field, weights,
              [] (float value) { return double(value); }, [] (double value) { return float(value); });
            break;
          case Component::Float16:
            interpolateField<uint16_t>(output, source, stride, field, weights,
              [] (uint16_t value) { return double(dxbc_spv::util::f16tof32(value)); },
              [] (double value) { return dxbc_spv::util::f32tof16(float(value)); });
            break;
          case Component::UNorm8: interpolateNormalizedField<uint8_t>(output, source, stride, field, weights); break;
          case Component::SNorm8: interpolateNormalizedField<int8_t>(output, source, stride, field, weights); break;
          case Component::UNorm16: interpolateNormalizedField<uint16_t>(output, source, stride, field, weights); break;
          case Component::SNorm16: interpolateNormalizedField<int16_t>(output, source, stride, field, weights); break;
          case Component::Copy: break;
        }
      }
    }

  }


  std::optional<D3D11QuadDistanceView> readQuadDistanceView(const float* model, const float* projection) {
    for (auto* matrix : { model, projection }) {
      if (!std::all_of(matrix, matrix + 16, [] (float value) { return std::isfinite(value); }))
        return { };
    }

    // The perspective eye is the intersection of the clip X=0, Y=0 and
    // W=0 planes. This also works for off-axis perspective projection.
    Point x = { projection[0], projection[4], projection[8] };
    Point y = { projection[1], projection[5], projection[9] };
    Point w = { projection[3], projection[7], projection[11] };
    auto yz = cross(y, w);
    auto zx = cross(w, x);
    auto xy = cross(x, y);
    double determinant = dot(x, yz);
    if (!std::isfinite(determinant) || std::abs(determinant) <= 1e-8 * length(x) * length(y) * length(w))
      return { };

    D3D11QuadDistanceView view;
    std::copy_n(model, 16, view.model.begin());

    // A replacement is reusable as the eye moves within the same cell. The
    // radius keeps the edge test conservative anywhere in that cell.
    constexpr double CellSize = 16.0;
    view.eyeRadius = std::sqrt(3.0) * CellSize / 2.0;
    for (uint32_t i = 0; i < 3; i++) {
      double eye = -(projection[12] * yz[i] + projection[13] * zx[i] + projection[15] * xy[i]) / determinant;
      view.eye[i] = std::floor(eye / CellSize) * CellSize + CellSize / 2.0;
    }

    return view;
  }

  D3D11QuadDistanceView localQuadDistanceView() {
    return { { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }, { }, 0.0, true };
  }

  double minimumManualSubdivisionTriangles(const D3D11QuadDistanceGeometry& geometry) {
    size_t count = geometry.positions.size() / 3;
    if (!count || geometry.positions.size() % 3 || geometry.manualWorldSize <= 0.0
     || (!geometry.selectedTriangles.empty() && geometry.selectedTriangles.size() != count))
      return 0.0;

    size_t unchanged = 0;
    double area = 0.0;
    for (size_t i = 0; i < count; i++) {
      if (!selectedTriangle(geometry, i)) {
        ++unchanged;
        continue;
      }
      auto a = positionAsPoint(geometry.positions[3 * i]);
      auto b = positionAsPoint(geometry.positions[3 * i + 1]);
      auto c = positionAsPoint(geometry.positions[3 * i + 2]);
      area += 0.5 * length(cross(subtract(b, a), subtract(c, a)));
    }

    if (!(area > 0.0))
      return 0.0;
    double edge = manualLocalEdgeLength(geometry);
    // An equilateral triangle has the largest area for a given maximum edge length.
    double largestArea = (std::sqrt(3.0) / 4.0) * edge * edge;
    return unchanged + std::max(area / largestArea, double(count - unchanged));
  }


  bool subdivideQuadByDistance(
          const D3D11QuadDistanceGeometry& geometry, const D3D11QuadDistanceView& view,
          const std::function<bool(const D3D11QuadDistanceMesh&)>& upload) {
    if (!geometry.stride || geometry.positions.empty() || geometry.positions.size() % 3
     || geometry.vertices.size() != geometry.stride * geometry.positions.size()
     || !std::all_of(geometry.positions.begin(), geometry.positions.end(), validPosition))
      return false;

    size_t count = geometry.positions.size() / 3;
    if (!geometry.selectedTriangles.empty() && geometry.selectedTriangles.size() != count)
      return false;
    double localLimitSquared = 0;
    if (view.local && geometry.manualWorldSize > 0.0) {
      double localLimit = manualLocalEdgeLength(geometry);
      localLimitSquared = localLimit * localLimit;
    } else if (view.local) {
      for (size_t i = 0; i < count; i++) {
        if (!selectedTriangle(geometry, i))
          continue;
        for (uint32_t j = 0; j < 3; j++) {
          const auto& a = geometry.positions[3 * i + j];
          const auto& b = geometry.positions[3 * i + (j + 1) % 3];
          Point edge = { double(a[0]) - b[0], double(a[1]) - b[1], double(a[2]) - b[2] };
          localLimitSquared = std::max(localLimitSquared, dot(edge, edge));
        }
      }
      // Use eight segments along the longest source edge when metres and eye position are unknown.
      localLimitSquared /= 64.0;
    }
    if (view.local && !localLimitSquared)
      return false;
    bool subdivided = false;
    constexpr size_t PartBytes = 4u << 20;
    const size_t TriangleBytes = 3 * (geometry.stride + sizeof(uint32_t));
    D3D11QuadDistanceMesh mesh;
    auto flush = [&] {
      if (!upload(mesh))
        return false;
      mesh.vertices.clear();
      mesh.indices.clear();
      return true;
    };

    std::vector<Triangle> stack;
    stack.reserve(64);
    for (size_t i = 0; i < count; i++) {
      size_t base = 3 * i;
      const auto* positions = geometry.positions.data() + base;
      Triangle original = { };
      for (uint32_t j = 0; j < 3; j++) {
        original[j].world = worldPosition(positions[j], view);
        original[j].weights[j] = 1.0;
      }
      stack.push_back(original);

      while (!stack.empty()) {
        auto triangle = stack.back();
        stack.pop_back();
        uint32_t longest = 3;
        double longestSquared = 0.0;
        for (uint32_t j = 0; j < 3 && selectedTriangle(geometry, i); j++) {
          const auto& a = triangle[j].world;
          const auto& b = triangle[(j + 1) % 3].world;
          auto delta = subtract(b, a);
          double squared = dot(delta, delta);
          if (squared > longestSquared
           && (view.local ? squared > localLimitSquared : needsSplit(a, b, view.eyeRadius))) {
            longest = j;
            longestSquared = squared;
          }
        }

        if (longest < 3) {
          subdivided = true;
          uint32_t next = (longest + 1) % 3;
          uint32_t last = (longest + 2) % 3;
          const auto& a = triangle[longest];
          const auto& b = triangle[next];
          const auto& c = triangle[last];
          auto middle = midpoint(a, b);
          if (middle.world == a.world || middle.world == b.world)
            return false;

          stack.push_back({ middle, b, c });
          stack.push_back({ a, middle, c });
          continue;
        }

        if (mesh.vertices.size() + mesh.indices.size() * sizeof(uint32_t) + TriangleBytes > PartBytes && !flush())
          return false;

        uint32_t index = uint32_t(mesh.indices.size());
        size_t offset = mesh.vertices.size();
        mesh.vertices.resize(offset + 3 * geometry.stride);
        for (uint32_t j = 0; j < 3; j++) {
          interpolateVertex(mesh.vertices.data() + offset + j * geometry.stride, geometry, base, triangle[j].weights);
          mesh.indices.push_back(index + j);
        }
      }
    }

    return subdivided && flush();
  }

}
