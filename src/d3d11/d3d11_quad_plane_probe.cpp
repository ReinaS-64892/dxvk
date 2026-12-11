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

    template<size_t Cells>
    bool matchesPrimitiveGrid(const Position* positions, size_t count, size_t secondAxis, size_t depthAxis) {
      constexpr float HalfWidth = float(Cells) / 2;
      constexpr float Tolerance = 0.0001f;
      std::array<uint8_t, Cells * Cells> triangles = { };

      for (size_t i = 0; i < count; i += 3) {
        std::array<int, 3> x, z;
        for (size_t j = 0; j < 3; j++) {
          const auto& p = positions[i + j];
          if (!finite(p) || std::abs(p[depthAxis]) > Tolerance
           || std::abs(p[0]) > HalfWidth + Tolerance || std::abs(p[secondAxis]) > HalfWidth + Tolerance)
            return false;

          x[j] = int(std::round(p[0] + HalfWidth));
          z[j] = int(std::round(p[secondAxis] + HalfWidth));
          if (std::abs(p[0] + HalfWidth - x[j]) > Tolerance || std::abs(p[secondAxis] + HalfWidth - z[j]) > Tolerance)
            return false;
        }

        int left = *std::min_element(x.begin(), x.end());
        int bottom = *std::min_element(z.begin(), z.end());
        if (left == int(Cells) || bottom == int(Cells))
          return false;

        uint32_t corners = 0;
        for (size_t j = 0; j < 3; j++) {
          int dx = x[j] - left, dz = z[j] - bottom;
          if (dx > 1 || dz > 1)
            return false;
          corners |= 1u << (dx + 2 * dz);
        }

        auto& cell = triangles[bottom * Cells + left];
        if (corners != 0x7 && corners != 0xe && corners != 0xb && corners != 0xd)
          return false;
        uint32_t shared = cell & corners;
        if (cell && ((cell | corners) != 0xf || (shared != 0x6 && shared != 0x9)))
          return false;
        cell = cell ? 0xf : corners;
      }

      return std::all_of(triangles.begin(), triangles.end(), [] (uint8_t cell) { return cell == 0xf; });
    }

    struct Edge {
      Position a;
      Position b;
      uint32_t triangle;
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

  const char* quadPrimitiveName(D3D11QuadPrimitive primitive) {
    switch (primitive) {
      case D3D11QuadPrimitive::Quad: return "Unity Quad";
      case D3D11QuadPrimitive::Plane: return "Unity Plane";
      default: return "generic plane";
    }
  }

  static D3D11QuadPlaneMeasurement measurePlane(const std::vector<Position>& positions, const float* model,
                                               std::vector<uint8_t>* selected = nullptr) {
    bool worldMeasured = model != nullptr;
    constexpr float LocalTransform[] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    if (!model)
      model = LocalTransform;
    size_t count = positions.size() / 3;
    std::vector<Triangle> triangles(count);
    std::vector<Edge> edges;
    std::vector<uint32_t> parents(count);
    std::iota(parents.begin(), parents.end(), 0u);
    edges.reserve(count * 3);
    auto tolerance = [&] (double edgeSquared) {
      return worldMeasured ? 0.02 : std::sqrt(edgeSquared) * 0.00001;
    };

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
        edges.push_back({ std::min(x, y), std::max(x, y), i });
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

        const auto* vertices = positions.data() + b * 3u;
        const auto& origin = positions[a * 3u];
        double epsilon = tolerance(std::min(triangles[a].edgeSquared, triangles[b].edgeSquared));
        if (std::all_of(vertices, vertices + 3, [&] (const auto& vertex) {
              return std::abs(dot(worldDifference(vertex, origin, model), triangles[a].normal)) <= epsilon;
            }))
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
        component.planar &= std::abs(depth) <= tolerance(basis.edgeSquared);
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
    result.worldMeasured = worldMeasured;
    size_t best = components.size();

    for (size_t i = 0; i < components.size(); i++) {
      const auto& component = components[i];
      if (!component.planar || !component.count || (!worldMeasured && count > 1 && component.count == 1))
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
        best = i;
        result.span = span;
        result.longestEdge = longest;
        result.triangles = component.count;
      }
    }

    if (selected && best != components.size()) {
      selected->resize(count);
      for (uint32_t i = 0; i < count; i++)
        (*selected)[i] = triangles[i].edgeSquared && root(i) == best;
    }
    return result;
  }

  std::vector<uint8_t> selectQuadPlaneTriangles(const std::vector<Position>& positions, const float* model) {
    std::vector<uint8_t> selected;
    measurePlane(positions, model, &selected);
    return selected;
  }

  std::optional<D3D11QuadPlaneMeasurement> probeQuadPlane(const D3D11QuadPlaneDraw& draw, const float* model) {
    bool worldMeasured = model && std::all_of(model, model + 16, [] (float value) { return std::isfinite(value); })
      && model[3] == 0 && model[7] == 0 && model[11] == 0 && model[15] == 1;
    bool triangleList = !draw.strip && !draw.adjacency && !draw.patchPoints;
    bool possibleQuad = triangleList && draw.count == D3D11QuadPlaneDraw::UnityQuadElements;
    bool possiblePlane = triangleList && draw.count == D3D11QuadPlaneDraw::UnityPlaneElements;
    if (!draw.stride
     || draw.count < 3 || draw.count > D3D11QuadPlaneDraw::MaxElements
     || (draw.patchPoints && draw.patchPoints < 3) || !draw.maxTriangleCount()
     || (draw.indexSize && draw.indexSize != 2 && draw.indexSize != 4))
      return { };

    uint32_t count = draw.elementCount();
    const uint8_t* indices = nullptr;
    if (draw.indexSize) {
      uint64_t offset = uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize;
      indices = draw.indices.range(offset, size_t(count) * draw.indexSize);
      if (!indices)
        return { };
    }

    std::vector<Position> positions;
    positions.reserve(size_t(draw.maxTriangleCount()) * 3);
    if (!visitPlaneVertices(draw, indices, [&] (uint32_t vertex) {
          uint64_t offset = uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride;
          auto data = draw.vertices.range(offset, sizeof(Position));
          if (!data)
            return false;
          Position position;
          std::memcpy(position.data(), data, sizeof(position));
          positions.push_back(position);
          return true;
        }))
      return { };

    auto primitive = D3D11QuadPrimitive::None;
    if (possibleQuad && matchesPrimitiveGrid<1>(positions.data(), positions.size(), 1, 2))
      primitive = D3D11QuadPrimitive::Quad;
    if (possiblePlane && matchesPrimitiveGrid<10>(positions.data(), positions.size(), 2, 1))
      primitive = D3D11QuadPrimitive::Plane;
    if (draw.primitivesOnly && primitive == D3D11QuadPrimitive::None)
      return { };

    D3D11QuadPlaneMeasurement result;
    if (primitive == D3D11QuadPrimitive::None)
      result = measurePlane(positions, worldMeasured ? model : nullptr);
    if (primitive != D3D11QuadPrimitive::None) {
      result.primitive = primitive;
      result.worldMeasured = worldMeasured;
      result.triangles = result.drawTriangles = uint32_t(positions.size() / 3);
      if (worldMeasured) {
        bool quad = primitive == D3D11QuadPrimitive::Quad;
        float h = quad ? 0.5f : 5.0f;
        Position upper = { h, quad ? h : 0, quad ? 0 : h };
        Position lower = { -h, quad ? -h : 0, quad ? 0 : -h };
        Position right = { h, lower[1], lower[2] };
        Position left = { -h, upper[1], upper[2] };
        auto a = worldDifference(upper, lower, model);
        auto b = worldDifference(right, left, model);
        result.span = std::max(std::hypot(a[0], a[1], a[2]), std::hypot(b[0], b[1], b[2]));
        auto u = worldDifference(right, lower, model);
        auto v = worldDifference(upper, right, model);
        result.longestSide = std::max(std::hypot(u[0], u[1], u[2]), std::hypot(v[0], v[1], v[2]));
        for (size_t i = 0; i < positions.size(); i += 3) {
          for (size_t j = 0; j < 3; j++) {
            auto edge = worldDifference(positions[i + j], positions[i + (j + 1) % 3], model);
            result.longestEdge = std::max(result.longestEdge, std::hypot(edge[0], edge[1], edge[2]));
          }
        }
      }
    }

    result.topologyTag = draw.topologyTag();
    if (primitive != D3D11QuadPrimitive::None || (worldMeasured ? result.span >= 100.0 : result.triangles != 0))
      result.geometry = hashQuadPlanePositions(positions, result.topologyTag);

    return result;
  }

  Sha1Hash hashQuadPlanePositions(const std::vector<std::array<float, 3>>& positions, uint8_t topologyTag) {
    Sha1Data chunks[] = { { &topologyTag, sizeof(topologyTag) },
                          { positions.data(), positions.size() * sizeof(positions[0]) } };
    return topologyTag ? Sha1Hash::compute(2, chunks) : Sha1Hash::compute(1, chunks + 1);
  }

}
