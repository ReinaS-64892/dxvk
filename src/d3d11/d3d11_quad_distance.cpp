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

    double length(const Point& v) {
      return std::hypot(v[0], v[1], v[2]);
    }

    bool selectedTriangle(const D3D11QuadDistanceGeometry& geometry, size_t index) {
      return geometry.selectedTriangles.empty() || geometry.selectedTriangles[index];
    }

    constexpr double NearEdgeLimit = 10.0;

    double localDistanceScale(const D3D11QuadDistanceGeometry& geometry) {
      if (geometry.manualWorldSize > 0.0) {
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
        return geometry.manualWorldSize / length(subtract(upper, lower));
      }

      double longestEdge = 0.0;
      for (size_t i = 0; i < geometry.positions.size() / 3; i++) {
        if (!selectedTriangle(geometry, i))
          continue;
        for (size_t j = 0; j < 3; j++) {
          auto a = positionAsPoint(geometry.positions[3 * i + j]);
          auto b = positionAsPoint(geometry.positions[3 * i + (j + 1) % 3]);
          longestEdge = std::max(longestEdge, length(subtract(a, b)));
        }
      }

      // Preserve the former eight-segment resolution near the model origin
      // when no conversion from model units to metres is known.
      return (8.0 * NearEdgeLimit) / longestEdge;
    }

    Point distancePosition(const Position& p, const D3D11QuadDistanceSpace& space, double localScale) {
      if (!space.model)
        return { p[0] * localScale, p[1] * localScale, p[2] * localScale };

      const auto& model = *space.model;
      Point result = { };
      for (uint32_t i = 0; i < 3; i++) {
        result[i] = space.forceModelOrigin ? 0.0 : model[12 + i];
        for (uint32_t j = 0; j < 3; j++)
          result[i] += double(p[j]) * model[4 * j + i];
      }
      return result;
    }

    bool needsSplit(const Point& a, const Point& b, double squared, double detailMultiplier) {
      double nearLimit = NearEdgeLimit / detailMultiplier;
      if (squared <= nearLimit * nearLimit)
        return false;

      const auto& start = std::min(a, b);
      const auto& end = std::max(a, b);
      auto delta = subtract(end, start);

      double t = std::clamp(-dot(start, delta) / squared, 0.0, 1.0);
      Point closest = { start[0] + t * delta[0], start[1] + t * delta[1], start[2] + t * delta[2] };
      // Include nearby triangle interiors even when the original edges lie
      // outside the near band. The shared edge alone determines the split.
      double distance = length(closest) - std::sqrt(squared);
      double boundary = 100.0;
      double limit = NearEdgeLimit;
      while (distance > boundary) {
        limit = boundary;
        boundary *= 10.0;
      }

      limit /= detailMultiplier;
      return squared > limit * limit;
    }

    bool validPosition(const Position& p) {
      return std::all_of(p.begin(), p.end(), [] (float value) { return std::isfinite(value); });
    }

    struct Vertex {
      Point position;
      Point weights;
    };

    using Triangle = std::array<Vertex, 3>;

    Vertex midpoint(const Vertex& a, const Vertex& b) {
      Vertex result;
      for (uint32_t i = 0; i < 3; i++) {
        result.position[i] = 0.5 * (a.position[i] + b.position[i]);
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


  bool subdivideQuadByDistance(
          const D3D11QuadDistanceGeometry& geometry, const D3D11QuadDistanceSpace& space,
          const std::function<bool(const D3D11QuadDistanceMesh&)>& upload) {
    if (!geometry.stride || geometry.positions.empty() || geometry.positions.size() % 3
     || geometry.vertices.size() != geometry.stride * geometry.positions.size()
     || !std::all_of(geometry.positions.begin(), geometry.positions.end(), validPosition))
      return false;

    size_t count = geometry.positions.size() / 3;
    if (!geometry.selectedTriangles.empty() && geometry.selectedTriangles.size() != count)
      return false;
    // An explicit size replaces the model's linear scale. Without one,
    // keep the actual linear transform when it is known.
    auto metricSpace = space;
    if (space.usesModelOrigin() && geometry.manualWorldSize > 0.0)
      metricSpace.model.reset();
    double localScale = metricSpace.local() ? localDistanceScale(geometry) : 1.0;
    if (!std::isfinite(localScale) || localScale <= 0.0)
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
        original[j].position = distancePosition(positions[j], metricSpace, localScale);
        if (!std::isfinite(dot(original[j].position, original[j].position)))
          return false;
        original[j].weights[j] = 1.0;
      }
      stack.push_back(original);

      while (!stack.empty()) {
        auto triangle = stack.back();
        stack.pop_back();
        uint32_t longest = 3;
        double longestSquared = 0.0;
        for (uint32_t j = 0; j < 3 && selectedTriangle(geometry, i); j++) {
          const auto& a = triangle[j].position;
          const auto& b = triangle[(j + 1) % 3].position;
          auto delta = subtract(b, a);
          double squared = dot(delta, delta);
          if (std::isfinite(squared) && squared > longestSquared
           && needsSplit(a, b, squared, space.detailMultiplier)) {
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
          if (middle.position == a.position || middle.position == b.position)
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
