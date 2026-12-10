#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <tuple>
#include <vector>

#include "d3d11_quad_plane_probe.h"

namespace dxvk {

  namespace {

    using Point = std::array<double, 3>;
    using Position = std::array<float, 3>;

    Point difference(const Point& a, const Point& b) {
      return { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    }

    double dot(const Point& a, const Point& b) {
      return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    Point cross(const Point& a, const Point& b) {
      return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
    }

    Point normalize(Point a) {
      double length = std::hypot(a[0], a[1], a[2]);

      if (length > 0)
        for (auto& v : a)
          v /= length;

      return a;
    }

    Point worldDifference(const Position& position, const Position& origin, const float* model) {
      Point result = { };

      for (size_t axis = 0; axis < 3; axis++) {
        double delta = double(position[axis]) - origin[axis];

        for (size_t component = 0; component < 3; component++)
          result[component] += delta * model[axis * 4 + component];
      }

      return result;
    }

    bool finite(const Position& p) {
      return std::all_of(p.begin(), p.end(), [] (float f) { return std::isfinite(f); });
    }

    struct Edge {
      Position a;
      Position b;
      uint32_t triangle;
      bool forward;
    };

    struct Triangle {
      Point normal;
      Point axis;
      double edgeSquared;
    };

    struct Component {
      uint32_t first = 0;
      uint32_t count = 0;
      bool planar = true;
      double edgeSquared = 0;
      Point lower = { };
      Point upper = { };
      std::array<Point, 4> extrema = { };
    };

  }

  static D3D11QuadPlaneMeasurement measurePlane(const std::vector<std::array<float, 3>>& positions, const float* model) {
    size_t count = positions.size() / 3;
    std::vector<Triangle> triangles(count);
    std::vector<Edge> edges;
    std::vector<uint32_t> parents(count);
    std::iota(parents.begin(), parents.end(), 0u);
    edges.reserve(count * 3);

    for (uint32_t i = 0; i < count; i++) {
      const auto* v = &positions[i * 3];
      const auto& p = v[0];
      const auto& q = v[1];
      const auto& r = v[2];

      if (!finite(p) || !finite(q) || !finite(r))
        continue;

      Point a = worldDifference(q, p, model);
      Point b = worldDifference(r, p, model);
      Point normal = normalize(cross(a, b));

      if (dot(normal, normal) < 0.5)
        continue;

      Point c = difference(b, a);
      triangles[i] = { normal, normalize(a), std::max({ dot(a, a), dot(b, b), dot(c, c) }) };

      for (uint32_t e = 0; e < 3; e++) {
        const auto& x = v[e];
        const auto& y = v[(e + 1) % 3];
        edges.push_back({ std::min(x, y), std::max(x, y), i, x < y });
      }
    }

    auto root = [&] (uint32_t i) {
      while (parents[i] != i) {
        parents[i] = parents[parents[i]];
        i = parents[i];
      }

      return i;
    };

    std::sort(edges.begin(), edges.end(), [] (const Edge& a, const Edge& b) {
      return std::tie(a.a, a.b) < std::tie(b.a, b.b);
    });

    // A manifold edge has exactly two incident triangles. Ambiguous edges
    // leave the surfaces separate and prevent whole-draw replacement.
    for (size_t i = 0; i < edges.size();) {
      size_t end = i + 1;

      while (end < edges.size() && edges[i].a == edges[end].a && edges[i].b == edges[end].b)
        end++;

      if (end == i + 2) {
        uint32_t a = edges[i].triangle;
        uint32_t b = edges[i + 1].triangle;

        if (edges[i].forward != edges[i + 1].forward && dot(triangles[a].normal, triangles[b].normal) >= 0.999999)
          parents[root(b)] = root(a);
      }

      i = end;
    }

    std::vector<Component> components(count);

    for (uint32_t i = 0; i < count; i++) {
      if (!triangles[i].edgeSquared)
        continue;

      auto& component = components[root(i)];

      if (!component.count++)
        component.first = i;

      const auto& basis = triangles[component.first];
      const auto& origin = positions[component.first * 3];
      Point perpendicular = cross(basis.normal, basis.axis);
      component.edgeSquared = std::max(component.edgeSquared, triangles[i].edgeSquared);

      for (size_t v = 0; v < 3; v++) {
        Point point = worldDifference(positions[i * 3 + v], origin, model);
        double depth = dot(point, basis.normal);
        component.planar &= std::abs(depth) <= 0.02;
        Point coordinates = { dot(point, basis.axis), dot(point, perpendicular), depth };

        for (size_t axis = 0; axis < coordinates.size(); axis++) {
          if (axis < 2) {
            if (coordinates[axis] < component.lower[axis])
              component.extrema[2 * axis] = point;

            if (coordinates[axis] > component.upper[axis])
              component.extrema[2 * axis + 1] = point;
          }

          component.lower[axis] = std::min(component.lower[axis], coordinates[axis]);
          component.upper[axis] = std::max(component.upper[axis], coordinates[axis]);
        }
      }
    }

    D3D11QuadPlaneMeasurement result;
    result.drawTriangles = uint32_t(count);

    for (size_t i = 0; i < components.size(); i++) {
      const auto& component = components[i];
      if (!component.planar || !component.count)
        continue;

      double spanSquared = component.edgeSquared;

      // The reported span is a lower bound on the diameter, based on actual
      // points rather than potentially empty corners of a bounding box.
      for (const auto& a : component.extrema) {
        for (const auto& b : component.extrema) {
          auto delta = difference(a, b);
          spanSquared = std::max(spanSquared, dot(delta, delta));
        }
      }

      double longest = std::sqrt(component.edgeSquared);
      double span = std::sqrt(spanSquared);

      if (span > result.span) {
        result.span = span;
        result.longestEdge = longest;
        result.triangles = component.count;
      }
    }

    if (result.span >= 100.0)
      result.geometry = Sha1Hash::compute(positions.data(), positions.size() * sizeof(positions[0]));

    return result;
  }


  std::optional<D3D11QuadPlaneMeasurement> probeQuadPlane(const D3D11QuadPlaneDraw& draw, const float* model) {
    if (!std::all_of(model, model + 16, [] (float value) { return std::isfinite(value); })
     || model[3] != 0 || model[7] != 0 || model[11] != 0 || model[15] != 1
     || !draw.stride || draw.count < 3 || draw.count > D3D11QuadPlaneDraw::MaxElements
     || (draw.indexSize && draw.indexSize != 2 && draw.indexSize != 4))
      return { };

    uint32_t count = draw.strip ? draw.count : draw.count - draw.count % 3;
    const uint8_t* indices = nullptr;
    if (draw.indexSize) {
      uint64_t offset = uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize;
      indices = draw.indices.range(offset, size_t(count) * draw.indexSize);
      if (!indices)
        return { };
    }

    std::vector<Position> positions;
    positions.reserve(draw.strip ? size_t(count - 2) * 3 : count);
    std::array<Position, 2> previous;
    uint32_t stripLength = 0;
    uint32_t restart = draw.indexSize == 2 ? 0xffffu : 0xffffffffu;
    for (uint32_t i = 0; i < count; i++) {
      int64_t vertex = int64_t(draw.first) + i;
      if (indices) {
        uint32_t index = 0;
        std::memcpy(&index, indices + i * draw.indexSize, draw.indexSize);
        if (draw.strip && index == restart) {
          stripLength = 0;
          continue;
        }
        vertex = int64_t(index) + draw.baseVertex;
      }

      if (vertex < 0 || vertex > UINT32_MAX)
        return { };
      uint64_t offset = uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride;
      auto data = draw.vertices.range(offset, sizeof(Position));
      if (!data)
        return { };

      Position position;
      std::memcpy(position.data(), data, sizeof(position));
      if (draw.strip) {
        if (stripLength >= 2)
          positions.insert(positions.end(), { previous[0], previous[1], position });
        previous[stripLength++ % 2] = position;
      } else {
        positions.push_back(position);
      }
    }

    return measurePlane(positions, model);
  }

}
