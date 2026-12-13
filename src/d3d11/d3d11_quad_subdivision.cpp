#include <algorithm>
#include <cmath>
#include <fstream>
#include <new>
#include <string_view>
#include <utility>

#include "../dxvk/dxvk_context.h"
#include "../util/sha1/sha1.h"
#include "../util/util_env.h"
#include "d3d11_context_state.h"
#include "d3d11_device.h"
#include "d3d11_quad_analysis.h"
#include "d3d11_quad_distance.h"
#include "d3d11_quad_subdivision.h"

namespace dxvk {

  namespace {

    bool isAffineModel(const std::array<float, 16>& matrix) {
      return std::all_of(matrix.begin(), matrix.end(), [] (float value) { return std::isfinite(value); })
          && matrix[3] == 0 && matrix[7] == 0 && matrix[11] == 0 && matrix[15] == 1;
    }

    constexpr uint32_t StandardSubdivisionLimit = 512;
    constexpr size_t MaxSnapshotBytes = 32u << 20;
    constexpr size_t MaxDefaultGeometryBufferBytes = 64u << 10;
    constexpr size_t StandardMeshBudget = 64u << 20;
    // A 2048x2048 grid at Unity's 48-byte stride needs about 288 MiB
    // for positions, the remaining vertex attributes and 32-bit indices.
    constexpr size_t LargeMeshBudget = 320u << 20;
    constexpr size_t MaxMeshes = 64;
    constexpr size_t MaxProfiles = 32;
    constexpr size_t MaxReportedPairs = 64;
    constexpr size_t MaxCaptureBufferBytes = 16u << 10;
    constexpr uint32_t MaxCaptureSamples = 16;
    std::atomic<uint32_t> g_captureDevice = { 0u };
    std::atomic<uint64_t> g_bufferEpoch = { 1u };

    constexpr std::array<uint32_t, 4> AttributeComponents = { 3, 2, 3, 4 };
    constexpr std::array<uint32_t, 4> AttributeStarts = { 0, 3, 5, 8 };

    using Component = D3D11QuadDistanceGeometry::Component;

    Component vertexComponent(VkFormat format) {
      switch (format) {
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R32G32B32A32_SFLOAT: return Component::Float32;
        case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SFLOAT: return Component::Float16;
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM: return Component::UNorm8;
        case VK_FORMAT_R8_SNORM:
        case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R8G8B8A8_SNORM: return Component::SNorm8;
        case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R16G16B16A16_UNORM: return Component::UNorm16;
        case VK_FORMAT_R16_SNORM:
        case VK_FORMAT_R16G16_SNORM:
        case VK_FORMAT_R16G16B16A16_SNORM: return Component::SNorm16;
        default: return Component::Copy;
      }
    }

    bool isTrianglePatchDraw(const D3D11ContextState& state) {
      return state.ia.primitiveTopology == D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
          && state.hs && state.ds && !state.gs;
    }

    template<typename T, typename U>
    T bitCast(U value) {
      static_assert(sizeof(T) == sizeof(U));
      T result;
      std::memcpy(&result, &value, sizeof(result));
      return result;
    }

    bool isNear(float a, float b) {
      return std::abs(a - b) <= 1e-5f;
    }

  }


  struct D3D11QuadSubdivision::DistanceWorker {
    using Space = D3D11QuadDistanceSpace;

    struct VertexFields {
      std::array<D3D11QuadDistanceGeometry::Field, MaxNumVertexAttributes> fields = { };
      std::array<uint8_t, MaxNumVertexAttributes> streams = { };
      uint32_t count = 0;
      bool requireUnitW = false;

      bool operator==(const VertexFields& other) const {
        return count == other.count && requireUnitW == other.requireUnitW
            && std::equal(fields.begin(), fields.begin() + count, other.fields.begin())
            && std::equal(streams.begin(), streams.begin() + count, other.streams.begin());
      }
    };

    struct InputStream {
      uint64_t cookie;
      uint64_t revision;
      uint32_t slot;
      uint32_t offset;
      uint32_t stride;
      uint32_t packedOffset;
      uint32_t sourceStride;

      bool operator==(const InputStream& other) const {
        return cookie == other.cookie && revision == other.revision && slot == other.slot
            && offset == other.offset && stride == other.stride && packedOffset == other.packedOffset
            && sourceStride == other.sourceStride;
      }
    };

    struct PlanarKey {
      std::array<uint64_t, 10> draw;
      D3D11QuadPair shaders;
      VertexFields fields = { };
      std::optional<Sha1Hash> capturedVertices = std::nullopt;
      std::vector<InputStream> streams;
      uint64_t readbackEpoch = 0;

      bool operator==(const PlanarKey& other) const {
        return draw == other.draw && shaders == other.shaders && fields == other.fields
            && capturedVertices == other.capturedVertices && streams == other.streams
            && readbackEpoch == other.readbackEpoch;
      }
    };

    struct PlanarSource {
      D3D11QuadPlaneDraw draw;
      std::shared_ptr<const D3D11QuadLiveProfiles> profiles;
      std::vector<D3D11QuadPlaneDraw::Snapshot> streams;
      bool allowWorldOrigin = true;
    };

    struct Entry {
      Quad quad;
      Space space;
      std::optional<PlanarKey> key;
      PlanarSource source;
      Rc<DxvkDevice> device;
      Mesh mesh;
      uint64_t lastUse = 0;
      bool pending = true;
    };

    dxvk::mutex mutex;
    dxvk::condition_variable ready;
    std::deque<std::shared_ptr<Entry>> jobs;
    std::vector<std::shared_ptr<Entry>> cache;
    uint64_t serial = 0;
    size_t bytes = 0;
    std::atomic<bool> stopping = { false };
    dxvk::thread worker;

    DistanceWorker() : worker([this] { run(); }) {
      worker.set_priority(ThreadPriority::Lowest);
    }

    ~DistanceWorker() {
      {
        std::lock_guard lock(mutex);
        stopping = true;
      }
      ready.notify_one();
      worker.join();
    }

    Mesh get(const Rc<DxvkDevice>& device, const Quad& quad, const Space& space, bool& evaluated) {
      return get(device, quad, space, evaluated, std::nullopt, PlanarSource());
    }

    Mesh get(const Rc<DxvkDevice>& device, const Quad& quad, const Space& space, bool& evaluated,
             const std::optional<PlanarKey>& key, PlanarSource source, const uint8_t* captured = nullptr) {
      std::unique_lock lock(mutex, std::try_to_lock);
      if (!lock)
        return { };

      for (auto& entry : cache) {
        if (entry->key == key && entry->space == space && entry->quad == quad) {
          entry->lastUse = ++serial;
          evaluated = !entry->pending;
          return entry->mesh;
        }
      }

      if (jobs.size() >= 8u)
        return { };

      try {
        if (captured) {
          uint32_t size = source.draw.count * source.draw.stride;
          auto copy = std::shared_ptr<uint8_t[]>(new uint8_t[size]);
          std::memcpy(copy.get(), captured, size);
          source.draw.vertices = { std::move(copy), 0, size, 0 };
        }
        auto entry = std::make_shared<Entry>();
        entry->quad = quad;
        entry->space = space;
        entry->key = key;
        entry->source = std::move(source);
        entry->device = device;
        entry->lastUse = ++serial;
        cache.push_back(entry);
        try {
          jobs.push_back(std::move(entry));
        } catch (...) {
          cache.pop_back();
          throw;
        }
      } catch (const std::bad_alloc&) {
        return { };
      }

      lock.unlock();
      ready.notify_one();
      return { };
    }

    Mesh getCaptured(const Rc<DxvkDevice>& device, const Quad& quad, const Space& space,
                     bool& evaluated, bool& readable, PlanarKey key, PlanarSource source,
                     BufferData vertices, BufferData indices, const std::vector<BufferData>& streams) {
      auto& draw = source.draw;
      uint32_t count = draw.elementCount();
      uint64_t firstIndex = uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize;
      if (draw.indexSize && (!indices.data || !indices.contains(firstIndex, size_t(count) * draw.indexSize)))
        return { };
      if ((!vertices.data && streams.empty()) || !count || count > D3D11QuadPlaneDraw::UnityQuadElements
       || draw.stride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
        return { };

      std::array<uint8_t, D3D11QuadPlaneDraw::UnityQuadElements * D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES> packed;
      uint32_t size = count * draw.stride;
      std::memset(packed.data(), 0, size);
      for (uint32_t i = 0; i < count; i++) {
        int64_t vertex = int64_t(draw.first) + i;
        if (draw.indexSize) {
          uint32_t index = 0;
          std::memcpy(&index, indices.data + (firstIndex - indices.first) + i * draw.indexSize, draw.indexSize);
          vertex = int64_t(index) + draw.baseVertex;
        }
        if (vertex < 0 || vertex > UINT32_MAX)
          return { };
        uint64_t offset = uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride;
        for (uint32_t j = 0; j < key.fields.count; j++) {
          const auto& field = key.fields.fields[j];
          auto data = vertices;
          uint64_t start = offset + field.offset;
          if (!streams.empty()) {
            uint32_t streamIndex = key.fields.streams[j];
            const auto& stream = key.streams[streamIndex];
            data = streams[streamIndex];
            start = uint64_t(stream.offset) + uint64_t(vertex) * stream.sourceStride + (field.offset - stream.packedOffset);
          }
          if (!data.data || !data.contains(start, field.size))
            return { };
          std::memcpy(packed.data() + i * draw.stride + field.offset,
                      data.data + (start - data.first), field.size);
        }
      }

      key.draw[1] = 0;
      key.draw[3] = 0;
      for (auto& stream : key.streams)
        stream.revision = 0;
      key.capturedVertices = Sha1Hash::compute(packed.data(), size);
      draw.count = count;
      draw.first = 0;
      draw.vertexOffset = 0;
      draw.indexSize = 0;
      draw.indices = { };
      source.streams.clear();
      readable = true;
      return get(device, quad, space, evaluated, key, std::move(source), packed.data());
    }

    void run() {
      env::setThreadName("dxvk-quad-distance");
      for (;;) {
        std::shared_ptr<Entry> entry;
        {
          std::unique_lock lock(mutex);
          ready.wait(lock, [&] { return stopping || !jobs.empty(); });
          if (stopping)
            return;
          entry = std::move(jobs.front());
          jobs.pop_front();
        }

        Mesh mesh;
        try {
          mesh = build(*entry);
        } catch (const DxvkError& error) {
          Logger::warn(str::format("D3D11 quad distance: ", error.message()));
        } catch (const std::exception& error) {
          Logger::warn(str::format("D3D11 quad distance: ", error.what()));
        }

        std::lock_guard lock(mutex);
        bytes += mesh.vertices.length() + mesh.indices.length();
        entry->mesh = std::move(mesh);
        entry->pending = false;
        entry->device = nullptr;
        entry->source = { };
        while (cache.size() > MaxMeshes || bytes > LargeMeshBudget) {
          auto oldest = cache.end();
          for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (*it != entry && !(*it)->pending && (oldest == cache.end() || (*it)->lastUse < (*oldest)->lastUse))
              oldest = it;
          }
          if (oldest == cache.end())
            break;
          bytes -= (*oldest)->mesh.vertices.length() + (*oldest)->mesh.indices.length();
          cache.erase(oldest);
        }
      }
    }

    bool loadPlanar(const Entry& entry, D3D11QuadDistanceGeometry& geometry, Space& space) const {
      const auto& draw = entry.source.draw;
      const uint8_t* indices = nullptr;
      if (draw.indexSize) {
        uint32_t count = draw.elementCount();
        indices = draw.indices.range(uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize,
                                     size_t(count) * draw.indexSize);
        if (!indices)
          return false;
      }

      if (!visitPlaneVertices(draw, indices, [&] (uint32_t vertex) {
            uint64_t offset = uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride;
            size_t start = geometry.vertices.size();
            geometry.vertices.resize(start + draw.stride);
            auto output = geometry.vertices.data() + start;
            for (size_t i = 0; i < geometry.fields.size(); i++) {
              const auto& field = geometry.fields[i];
              const uint8_t* data;
              if (entry.source.streams.empty()) {
                data = draw.vertices.range(offset + field.offset, field.size);
              } else {
                uint32_t streamIndex = entry.key->fields.streams[i];
                const auto& stream = entry.key->streams[streamIndex];
                uint64_t start = uint64_t(stream.offset) + uint64_t(vertex) * stream.sourceStride + (field.offset - stream.packedOffset);
                data = entry.source.streams[streamIndex].range(start, field.size);
              }
              if (!data)
                return false;
              std::memcpy(output + field.offset, data, field.size);
            }
            auto position = output + entry.quad.attributes[0].offset;
            if (entry.key->fields.requireUnitW && !entry.space.local()) {
              float w;
              std::memcpy(&w, position + 3 * sizeof(float), sizeof(w));
              if (w != 1.0f)
                return false;
            }
            std::array<float, 3> xyz;
            std::memcpy(xyz.data(), position, sizeof(xyz));
            geometry.positions.push_back(xyz);
            return true;
          }))
        return false;

      uint8_t topologyTag = draw.topologyTag();
      auto hash = hashQuadPlanePositions(geometry.positions, topologyTag);
      const auto& reports = entry.source.profiles->verified;
      const Profile* report = nullptr;
      for (const auto& approval : reports) {
        if (approval.shaders != entry.key->shaders || approval.topologyTag != topologyTag || approval.geometry != hash
         || approval.triangles != geometry.positions.size() / 3)
          continue;
        if (!report || (approval.forceModelOrigin && !report->forceModelOrigin)
         || (approval.forceModelOrigin == report->forceModelOrigin
          && (entry.space.local() || approval.forceModelOrigin)
          && report->manualWorldSize == 0.0 && approval.manualWorldSize > 0.0))
          report = &approval;
      }
      if (!report || (!entry.source.allowWorldOrigin && !report->forceModelOrigin))
        return false;
      space.forceModelOrigin = report->forceModelOrigin;
      space.detailMultiplier = report->detailMultiplier;
      geometry.manualWorldSize = report->manualWorldSize;
      if (report->planarTriangles != report->triangles) {
        geometry.selectedTriangles = selectQuadPlaneTriangles(geometry.positions,
          entry.space.local() || !report->hasModel ? nullptr : entry.space.model->data());
        if (geometry.selectedTriangles.empty())
          return false;
      }
      return true;
    }

    void loadQuad(const Quad& quad, D3D11QuadDistanceGeometry& geometry) const {
      geometry.vertices.resize(6u * quad.stride);
      for (size_t i = 0; i < quad.corners.size(); i++) {
        const auto& values = quad.values[quad.corners[i]];
        std::array<float, 3> position;
        std::memcpy(position.data(), values.data(), sizeof(position));
        geometry.positions.push_back(position);

        for (size_t a = 0; a < quad.attributes.size(); a++) {
          const auto& attr = quad.attributes[a];
          if (!attr.components)
            continue;
          auto size = uint32_t(attr.components * sizeof(uint32_t));
          std::memcpy(geometry.vertices.data() + i * quad.stride + attr.offset,
                      values.data() + AttributeStarts[a], size);
        }
      }
    }

    Mesh build(const Entry& entry) const {
      const auto& quad = entry.quad;
      auto space = entry.space;
      D3D11QuadDistanceGeometry geometry;
      geometry.stride = quad.stride;
      for (const auto& attr : quad.attributes) {
        if (attr.components)
          geometry.fields.push_back({ attr.offset, uint32_t(attr.components * sizeof(float)), Component::Float32 });
      }
      if (entry.key) {
        const auto& fields = entry.key->fields;
        if (fields.count)
          geometry.fields.assign(fields.fields.begin(), fields.fields.begin() + fields.count);
        if (!loadPlanar(entry, geometry, space))
          return { };
      } else {
        loadQuad(quad, geometry);
      }

      bool manual = space.usesModelOrigin() && geometry.manualWorldSize > 0.0;
      constexpr size_t TriangleVertices = 3;
      D3D11QuadDistanceMesh result;
      bool manualInputTooFine = false;
      bool budgeted = space.detailMultiplier > 1.0 || space.usesModelOrigin()
        || (entry.key && !entry.key->streams.empty());
      bool complete = subdivideQuadByDistance(geometry, space, [&] (const D3D11QuadDistanceMesh& part) {
        if (stopping || result.indices.size() + part.indices.size() > UINT32_MAX)
          return false;
        if (budgeted && result.vertices.size() + part.vertices.size()
         + (result.indices.size() + part.indices.size()) * sizeof(uint32_t) > LargeMeshBudget) {
          if (manual) {
            Logger::warn(str::format("D3D11 quad distance: manual subdivision input too fine for the mesh budget",
              ", world size ", geometry.manualWorldSize, " m, at least ",
              (result.indices.size() + part.indices.size()) / TriangleVertices, " triangles, budget ",
              LargeMeshBudget >> 20, " MiB, VS ", entry.key->shaders[0].toString(),
              ", PS ", entry.key->shaders[1].toString()));
            manualInputTooFine = true;
          } else {
            Logger::warn("D3D11 quad distance: subdivision exceeded the mesh memory budget");
          }
          return false;
        }

        uint32_t base = uint32_t(result.vertices.size() / quad.stride);
        result.vertices.insert(result.vertices.end(), part.vertices.begin(), part.vertices.end());
        for (uint32_t index : part.indices)
          result.indices.push_back(base + index);
        return true;
      });
      if (!complete || stopping) {
        Mesh rejected;
        rejected.manualInputTooFine = manualInputTooFine;
        return rejected;
      }

      const auto& device = entry.device;
      auto ctx = device->createContext();
      ctx->beginRecording(device->createCommandList());
      auto upload = [&] (size_t size, VkBufferUsageFlagBits usage, VkAccessFlagBits access, auto write) {
        DxvkBufferCreateInfo info = { };
        info.size = size;
        info.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.stages = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        info.access = access;
        auto buffer = device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        DxvkBufferCreateInfo stagingInfo = { };
        stagingInfo.size = size;
        stagingInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        stagingInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        stagingInfo.access = VK_ACCESS_TRANSFER_READ_BIT;
        auto staging = device->createBuffer(stagingInfo,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        auto mapped = static_cast<uint8_t*>(staging->mapPtr(0));
        if (!mapped)
          throw DxvkError("distance mesh staging buffer has no mapping");
        write(mapped);
        ctx->uploadBuffer(buffer, 0, staging, 0, size);
        return buffer;
      };

      std::shared_ptr<std::vector<Mesh::VertexStream>> streams;
      size_t vertexBytes = result.vertices.size();
      size_t vertexCount = vertexBytes / quad.stride;
      if (entry.key && !entry.key->streams.empty()) {
        streams = std::make_shared<std::vector<Mesh::VertexStream>>();
        vertexBytes = 0;
        for (const auto& stream : entry.key->streams) {
          size_t length = vertexCount * stream.stride;
          vertexBytes = align(vertexBytes, size_t(16));
          streams->push_back({ stream.slot, stream.stride, vertexBytes, length });
          vertexBytes += length;
        }
      }
      auto vertices = upload(vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
        [&] (uint8_t* output) {
          if (!streams) {
            std::memcpy(output, result.vertices.data(), vertexBytes);
            return;
          }
          for (size_t i = 0; i < streams->size(); i++) {
            const auto& stream = (*streams)[i];
            size_t packedOffset = entry.key->streams[i].packedOffset;
            for (size_t vertex = 0; vertex < vertexCount; vertex++)
              std::memcpy(output + stream.offset + vertex * stream.stride,
                          result.vertices.data() + vertex * quad.stride + packedOffset, stream.stride);
          }
        });
      size_t indexBytes = result.indices.size() * sizeof(uint32_t);
      auto indices = upload(indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_ACCESS_INDEX_READ_BIT,
        [&] (uint8_t* output) { std::memcpy(output, result.indices.data(), indexBytes); });
      ctx->flushCommandList(nullptr, 0u);
      device->waitForResource(*indices, DxvkAccess::Write);
      Logger::info(str::format("D3D11 quad distance: prepared ", result.indices.size() / 3,
        entry.source.draw.patchPoints ? " three-control-point patches" : " triangles",
        manual ? str::format(", manual world size ", geometry.manualWorldSize, " m")
          : "",
        space.detailMultiplier != 1.0 ? str::format(", detail multiplier ", space.detailMultiplier) : ""));
      return { DxvkBufferSlice(std::move(vertices)), DxvkBufferSlice(std::move(indices)),
               VK_INDEX_TYPE_UINT32, uint32_t(result.indices.size()), 0u, std::move(streams), false, space.usesModelOrigin() };
    }
  };


  D3D11QuadSubdivision::D3D11QuadSubdivision(const D3D11Options& options, const D3D11QuadSubdivision* previous)
  : m_subdivisions(options.quadSubdivision),
    m_cellSize(options.quadSubdivisionCellSize),
    m_maxSubdivisions(options.quadSubdivisionMaxSubdivisions),
    m_meshBudget(m_maxSubdivisions > StandardSubdivisionLimit ? LargeMeshBudget : StandardMeshBudget),
    m_diagnostics(options.quadSubdivisionAnalyzeFull && options.quadSubdivisionDiagnostics),
    m_liveDirectories(!options.quadSubdivisionAnalysisPath.empty()),
    m_analyze(options.quadSubdivisionAnalyze),
    m_analyzeFull(options.quadSubdivisionAnalyzeFull),
    m_snapshotBytes(previous ? previous->m_snapshotBytes : std::make_shared<std::atomic<size_t>>(0u)),
    m_activationId(previous ? previous->m_activationId : g_bufferEpoch.fetch_add(1, std::memory_order_relaxed)),
    m_bufferEpoch(previous ? previous->m_bufferEpoch
      : std::make_shared<std::atomic<uint64_t>>(g_bufferEpoch.fetch_add(1, std::memory_order_relaxed))) {
    std::string_view hidden = m_analyze ? std::string_view(options.quadSubdivisionHide) : std::string_view();
    m_hideAll = hidden == "all";

    while (!m_hideAll && !hidden.empty()) {
      auto end = hidden.find(';');
      auto pair = hidden.substr(0, end);
      std::array<Sha1Hash, 2> hashes;

      if (m_hiddenPairs.size() >= MaxProfiles || !parseQuadPair(pair, hashes)) {
        Logger::warn("D3D11 quad subdivision: invalid or excess hide pairs, hiding disabled");
        m_hiddenPairs.clear();
        break;
      }

      m_hiddenPairs.push_back(hashes);
      hidden = end == hidden.npos ? std::string_view() : hidden.substr(end + 1);
    }

    if (m_hideAll || !m_hiddenPairs.empty())
      Logger::info("D3D11 quad subdivision: hiding matching position quads for diagnostics");

    if (m_analyze && !options.quadSubdivisionCapture.empty()) {
      std::array<Sha1Hash, 2> pair;

      if (!parseQuadPair(options.quadSubdivisionCapture, pair) || options.quadSubdivisionCapturePath.empty()) {
        Logger::warn("D3D11 quad subdivision: capture requires a VS/PS pair and DXVK_QUAD_CAPTURE_PATH");
      } else {
        m_capturePair = pair;
        m_capturePath = options.quadSubdivisionCapturePath;
        m_captureDevice = g_captureDevice.fetch_add(1, std::memory_order_relaxed);
        Logger::info(str::format("D3D11 quad subdivision: capturing VS ", pair[0].toString(),
          ", PS ", pair[1].toString(), " to ", m_capturePath));
      }
    }

    if (m_analyze || m_liveDirectories) {
      try {
        m_analysis = std::make_unique<D3D11QuadAnalysis>(options.quadSubdivisionAnalysisPath, !m_analyze,
          options.quadSubdivisionManaged, previous && previous->m_analysis ? previous->m_analysis->codeBudget() : nullptr);
        if (m_analyze)
          Logger::info(m_analyzeFull ? "D3D11 quad analysis: full mode" : "D3D11 quad analysis: primitive mode");
      } catch (const std::exception& e) {
        Logger::warn(str::format("D3D11 quad analysis: could not start worker: ", e.what()));
      } catch (const DxvkError& e) {
        Logger::warn(str::format("D3D11 quad analysis: could not start worker: ", e.message()));
      }
    }

    if (options.quadSubdivisionDistance) {
      try {
        m_distance = std::make_unique<DistanceWorker>();
        Logger::info("D3D11 quad subdivision: distance mode enabled");
      } catch (const std::exception& error) {
        Logger::warn(str::format("D3D11 quad distance: could not start worker: ", error.what()));
      } catch (const DxvkError& error) {
        Logger::warn(str::format("D3D11 quad distance: could not start worker: ", error.message()));
      }
    }

    if (m_cellSize && m_diagnostics)
      Logger::info(str::format("D3D11 quad subdivision: adaptive cell size ", m_cellSize,
        " m, subdivision limit ", m_maxSubdivisions, ", mesh budget ", m_meshBudget >> 20, " MiB"));

    if ((m_subdivisions || m_cellSize || m_distance) && !m_liveDirectories)
      Logger::warn("D3D11 quad subdivision: set DXVK_QUAD_ANALYSIS_PATH for verified reports");
  }


  D3D11QuadSubdivision::~D3D11QuadSubdivision() {
    if (m_diagnostics && m_counts.candidates)
      logSummary();
  }


  std::shared_ptr<uint8_t[]> D3D11QuadSubdivision::allocateSnapshot(size_t bytes) {
    auto budget = m_snapshotBytes;
    size_t used = budget->load(std::memory_order_relaxed);
    size_t limit = m_analyze || tracksVerifiedDistanceGeometry() ? 192u << 20 : MaxSnapshotBytes;
    do {
      if (used > limit || bytes > limit - used)
        return { };
    } while (!budget->compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));

    auto* data = new (std::nothrow) uint8_t[bytes];
    if (!data) {
      budget->fetch_sub(bytes, std::memory_order_relaxed);
      return { };
    }

    try {
      return std::shared_ptr<uint8_t[]>(data, [budget, bytes] (uint8_t* ptr) {
        delete[] ptr;
        budget->fetch_sub(bytes, std::memory_order_relaxed);
      });
    } catch (const std::bad_alloc&) {
      return { };
    }
  }


  void D3D11QuadSubdivision::invalidateTrackedBuffers() {
    m_bufferEpoch->store(g_bufferEpoch.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
  }


  void D3D11QuadSubdivision::updateBuffer(
          D3D11Buffer& buffer, size_t offset, size_t size, const void* data, bool discard) {
    const auto& desc = *buffer.Desc();
    bool constant = desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER;
    constexpr UINT GeometryFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
    constexpr UINT ReadOnlyFlags = GeometryFlags | D3D11_BIND_SHADER_RESOURCE;
    bool immutable = desc.Usage == D3D11_USAGE_IMMUTABLE && !(desc.BindFlags & ~GeometryFlags);
    // A report can be approved after the application creates its source buffers.
    size_t defaultLimit = m_analyze || tracksVerifiedDistanceGeometry() ? 16u << 20 : MaxDefaultGeometryBufferBytes;
    bool trackedDefault = (m_diagnostics || m_liveDirectories || m_analyze) && desc.Usage == D3D11_USAGE_DEFAULT
      && desc.ByteWidth <= defaultLimit && !(desc.BindFlags & ~ReadOnlyFlags);
    bool geometry = (immutable || trackedDefault) && (desc.BindFlags & GeometryFlags);

    if ((constant ? (!m_capturePair && !m_analysis) : !geometry) || desc.MiscFlags
     || buffer.m_quadDataExternal.load(std::memory_order_relaxed)) {
      buffer.InvalidateQuadData();
      return;
    }

    uint64_t epoch = m_bufferEpoch->load(std::memory_order_relaxed);

    if (discard || buffer.m_quadDataEpoch != epoch || !data)
      buffer.InvalidateQuadData();

    if (!data || !size || offset > desc.ByteWidth || size > desc.ByteWidth - offset)
      return;

    if (!buffer.m_quadData || !buffer.m_quadData.unique()) {
      auto replacement = allocateSnapshot(desc.ByteWidth);
      if (!replacement) {
        buffer.InvalidateQuadData();
        return;
      }

      if (buffer.m_quadKnownEnd > buffer.m_quadKnownBegin) {
        size_t begin = buffer.m_quadKnownBegin;
        std::memcpy(replacement.get() + begin, buffer.m_quadData.get() + begin, buffer.m_quadKnownEnd - begin);
      }
      buffer.m_quadData = std::move(replacement);
    }

    std::memcpy(buffer.m_quadData.get() + offset, data, size);
    buffer.m_quadRevision.fetch_add(1, std::memory_order_relaxed);
    uint32_t begin = uint32_t(offset);
    uint32_t end = uint32_t(offset + size);

    // Preserve adjacent and overlapping writes. For disjoint runs, keep
    // the newest run so unknown bytes can never complete a matrix.
    if (buffer.m_quadKnownEnd && begin <= buffer.m_quadKnownEnd && end >= buffer.m_quadKnownBegin) {
      begin = std::min(begin, buffer.m_quadKnownBegin);
      end = std::max(end, buffer.m_quadKnownEnd);
    }

    buffer.m_quadDataEpoch = epoch;
    buffer.m_quadActivationId = m_activationId;
    buffer.m_quadKnownBegin = begin;
    buffer.m_quadKnownEnd = end;
  }


  void D3D11QuadSubdivision::onMap(D3D11Buffer& buffer, D3D11_MAP type) {
    uint64_t epoch = m_bufferEpoch->load(std::memory_order_relaxed);
    bool previouslyMapped = buffer.m_quadMappedEpoch == epoch;
    buffer.InvalidateQuadData();

    const auto& desc = *buffer.Desc();
    constexpr UINT GeometryFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;

    bool geometry = (m_diagnostics || m_analyze || tracksVerifiedDistanceGeometry())
      && (desc.BindFlags & GeometryFlags) && !(desc.BindFlags & ~GeometryFlags);
    bool constant = (m_capturePair || m_liveDirectories || m_analyze) && desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER;

    if (desc.Usage == D3D11_USAGE_DYNAMIC && !desc.MiscFlags && (geometry || constant)
     && (type == D3D11_MAP_WRITE_DISCARD || (type == D3D11_MAP_WRITE_NO_OVERWRITE && previouslyMapped)))
      buffer.m_quadPendingMapEpoch.store(epoch, std::memory_order_relaxed);
  }


  void D3D11QuadSubdivision::onUnmap(D3D11Buffer& buffer) {
    if (auto epoch = buffer.m_quadPendingMapEpoch.exchange(0, std::memory_order_relaxed))
      buffer.m_quadMappedEpoch = epoch;
  }


  D3D11QuadSubdivision::BufferData D3D11QuadSubdivision::mappedBufferData(const D3D11Buffer& buffer) const {
    if (buffer.m_quadMappedEpoch != m_bufferEpoch->load(std::memory_order_relaxed)
     || buffer.m_quadDataExternal.load(std::memory_order_relaxed))
      return { };

    // This host mapping belongs to the application's current buffer slice.
    // The application defines the bytes consumed by its shaders before drawing.
    // Replacement profiles read validated matrix and geometry ranges.
    return { static_cast<const uint8_t*>(buffer.GetMapPtr()), buffer.Desc()->ByteWidth };
  }


  D3D11QuadSubdivision::BufferData D3D11QuadSubdivision::bufferData(
          const D3D11Buffer& buffer, uint64_t offset, size_t size) const {
    if (buffer.m_quadActivationId != m_activationId
     || offset < buffer.m_quadKnownBegin || offset >= buffer.m_quadKnownEnd
     || size > buffer.m_quadKnownEnd - offset || buffer.m_quadDataExternal.load(std::memory_order_relaxed))
      return { };

    if ((buffer.Desc()->Usage == D3D11_USAGE_DEFAULT || buffer.Desc()->BindFlags == D3D11_BIND_CONSTANT_BUFFER)
     && buffer.m_quadDataEpoch != m_bufferEpoch->load(std::memory_order_relaxed))
      return { };

    return { buffer.m_quadData.get() + offset, size };
  }


  D3D11QuadPlaneDraw::Snapshot D3D11QuadSubdivision::readbackBuffer(
          const Rc<DxvkDevice>& device, const D3D11Buffer& buffer, uint64_t begin, uint64_t end,
          std::vector<ReadbackCopy>& copies, bool& pending) {
    constexpr uint32_t MaxReadbackBytes = 1u << 20;
    constexpr size_t MaxReadbacks = 16;
    if (begin >= end || end > buffer.Desc()->ByteWidth || end - begin > MaxReadbackBytes)
      return { };

    if (auto snapshot = planeSnapshot(buffer, begin, end - begin);
        snapshot.range(begin, end - begin))
      return snapshot;

    // Only track resources whose writes are observed by D3D11. External,
    // sparse, stream-output and UAV writes cannot safely reuse a CPU copy.
    const auto& desc = *buffer.Desc();
    constexpr UINT GeometryFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
    if (!(desc.BindFlags & GeometryFlags)
     || (desc.BindFlags & ~(GeometryFlags | D3D11_BIND_SHADER_RESOURCE))
     || (desc.Usage != D3D11_USAGE_IMMUTABLE && desc.Usage != D3D11_USAGE_DEFAULT)
     || desc.MiscFlags || buffer.m_quadDataExternal.load(std::memory_order_relaxed))
      return { };

    // A 16-bit index range can begin or end on a half word.
    const auto offset = uint32_t(begin) & ~3u;
    const auto endOffset = std::min<uint64_t>(desc.ByteWidth, (end + 3u) & ~uint64_t(3u));
    const auto size = uint32_t(endOffset - offset);
    if (size > MaxReadbackBytes)
      return { };

    const auto cookie = buffer.GetCookie();
    const auto revision = buffer.m_quadRevision.load(std::memory_order_relaxed);
    const auto epoch = desc.Usage == D3D11_USAGE_IMMUTABLE ? 0u
      : m_bufferEpoch->load(std::memory_order_relaxed);
    for (const auto& entry : m_readbacks) {
      if (entry->cookie != cookie || entry->revision != revision || entry->epoch != epoch
       || entry->offset > begin || uint64_t(entry->offset) + entry->size < end)
        continue;

      if (!entry->ready->value()) {
        pending = true;
        return { };
      }
      auto* bytes = static_cast<const uint8_t*>(entry->staging->mapPtr(0));
      return { std::shared_ptr<const uint8_t[]>(entry, bytes),
               entry->offset, entry->offset + entry->size, entry->offset };
    }

    if (m_readbacks.size() >= MaxReadbacks) {
      auto victim = std::find_if(m_readbacks.begin(), m_readbacks.end(), [] (const auto& entry) {
        return entry.use_count() == 1 && entry->ready->value();
      });
      if (victim == m_readbacks.end()) {
        pending = true;
        return { };
      }
      m_readbacks.erase(victim);
    }

    try {
      DxvkBufferCreateInfo info = { };
      info.size = size;
      info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
      auto staging = device->createBuffer(info,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (!staging->mapPtr(0))
        return { };

      Rc<sync::Fence> ready(new sync::Fence());
      m_readbacks.push_back(std::make_shared<Readback>(Readback {
        cookie, revision, epoch, offset, size, staging, ready }));
      try {
        copies.push_back({ buffer.GetBuffer(), std::move(staging), std::move(ready), offset, size });
      } catch (...) {
        m_readbacks.pop_back();
        throw;
      }
      pending = true;
      if (!m_reportedReadback) {
        m_reportedReadback = true;
        Logger::info("D3D11 quad distance: queued asynchronous GPU geometry readback");
      }
    } catch (const std::bad_alloc&) {
    } catch (const DxvkError&) {
    }
    return { };
  }


  bool D3D11QuadSubdivision::readQuad(
          Quad& quad, BufferData vertices, uint32_t vertexOffset,
          BufferData indices, uint32_t indexOffset,
          uint32_t indexSize, const VkDrawIndexedIndirectCommand& draw, bool distance) {
    uint64_t firstByte = uint64_t(indexOffset) + uint64_t(draw.firstIndex) * indexSize;

    if (indexSize && !indices.contains(firstByte, 6 * indexSize))
      return false;

    std::array<int64_t, 4> cornerIndices = { -1, -1, -1, -1 };

    for (uint32_t i = 0; i < 6; i++) {
      int64_t vertex = int64_t(draw.firstIndex) + i;
      if (indexSize) {
        uint32_t index = 0;
        std::memcpy(&index, indices.data + (firstByte - indices.first) + i * indexSize, indexSize);
        vertex = int64_t(index) + draw.vertexOffset;
      }

      if (vertex < 0)
        return false;

      uint64_t start = uint64_t(vertexOffset) + uint64_t(vertex) * quad.stride;
      std::array<uint32_t, 12> values = { };

      for (uint32_t a = 0; a < quad.attributes.size(); a++) {
        const auto& attribute = quad.attributes[a];

        if (!attribute.components)
          continue;

        uint64_t offset = start + attribute.offset;
        size_t bytes = attribute.components * sizeof(float);

        if (!vertices.contains(offset, bytes))
          return false;

        std::memcpy(&values[AttributeStarts[a]], vertices.data + (offset - vertices.first), bytes);
      }

      float x = bitCast<float>(values[0]);
      float y = bitCast<float>(values[1]);
      uint8_t corner = uint8_t(x > 0.0f) | (uint8_t(y > 0.0f) << 1);

      if (!isNear(x, corner & 1 ? 0.5f : -0.5f)
       || !isNear(y, corner & 2 ? 0.5f : -0.5f)
       || !isNear(bitCast<float>(values[2]), 0.0f)
       || (!distance && quad.attributes[1].components && (!isNear(bitCast<float>(values[3]), float(corner & 1))
                                         || !isNear(bitCast<float>(values[4]), float(corner >> 1)))))
        return false;

      if (cornerIndices[corner] != -1 && quad.values[corner] != values)
        return false;

      cornerIndices[corner] = vertex;
      quad.values[corner] = values;
      quad.corners[i] = corner;
    }

    if (std::find(cornerIndices.begin(), cornerIndices.end(), -1) != cornerIndices.end())
      return false;

    // The fixed grid assumes unit UVs and constant normals and tangents.
    // Distance subdivision interpolates the source triangles instead.
    for (uint32_t i = distance ? 3 : 5; i < quad.values[0].size(); i++) {
      if (!std::isfinite(bitCast<float>(quad.values[0][i])))
        return false;

      for (uint32_t corner = 1; corner < 4; corner++) {
        if (!std::isfinite(bitCast<float>(quad.values[corner][i]))
         || (!distance && quad.values[corner][i] != quad.values[0][i]))
          return false;
      }
    }

    auto winding = [&] (uint32_t first) {
      int a = quad.corners[first + 0];
      int b = quad.corners[first + 1];
      int c = quad.corners[first + 2];
      return ((b & 1) - (a & 1)) * ((c >> 1) - (a >> 1))
           - ((c & 1) - (a & 1)) * ((b >> 1) - (a >> 1));
    };

    uint32_t left = 0, right = 0;

    for (uint32_t i = 0; i < 3; i++) {
      left  |= 1u << quad.corners[i];
      right |= 1u << quad.corners[i + 3];
    }

    uint32_t shared = left & right;
    int orientation = winding(0);

    // Four corners, a common diagonal and equal winding imply opposite
    // directions on the shared edge and a consistent outer boundary.
    return (shared == 0b1001u || shared == 0b0110u)
        && orientation && orientation == winding(3);
  }


  double D3D11QuadSubdivision::worldScale(const std::array<float, 16>& matrix) {
    auto at = [&] (size_t row, size_t column) -> double {
      return matrix[4 * column + row];
    };

    if (!isAffineModel(matrix))
      return -1;

    double x0 = at(0, 0), x1 = at(1, 0), x2 = at(2, 0);
    double y0 = at(0, 1), y1 = at(1, 1), y2 = at(2, 1);

    if (x1 * y2 == x2 * y1 && x2 * y0 == x0 * y2 && x0 * y1 == x1 * y0)
      return -1;

    return std::max(std::hypot(x0, x1, x2), std::hypot(y0, y1, y2));
  }


  D3D11QuadSubdivision::Mesh D3D11QuadSubdivision::getMesh(
          D3D11Device& device, const Quad& quad, uint32_t n) {
    for (const auto& entry : m_meshes) {
      if (entry.subdivisions == n && entry.quad == quad)
        return entry.mesh;
    }

    uint32_t side = n + 1;
    size_t vertexCount = size_t(side) * side;
    size_t vertexBytes = vertexCount * quad.stride;
    size_t indexCount = size_t(n) * n * 6;
    bool useShortIndices = vertexCount <= 0x10000u;
    size_t bytes = vertexBytes + indexCount * (useShortIndices ? sizeof(uint16_t) : sizeof(uint32_t));

    if (m_meshes.size() == MaxMeshes || bytes > m_meshBudget - m_meshBytes)
      return { };

    try {
      std::vector<uint8_t> vertices(vertexBytes);

      auto upload = [&] (size_t size, UINT flags, const void* data) {
        D3D11_BUFFER_DESC desc = { };
        desc.ByteWidth = uint32_t(size);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = flags;

        Com<D3D11Buffer, false> buffer = new D3D11Buffer(&device, &desc, nullptr);
        D3D11_SUBRESOURCE_DATA initial = { data, 0u, 0u };
        device.m_initializer->InitBuffer(buffer.ptr(), &initial);
        return buffer->GetBufferSlice();
      };

      auto build = [&] (auto index) {
        using Index = decltype(index);
        std::vector<Index> indices;
        indices.reserve(indexCount);

        uint32_t firstTriangle = (1u << quad.corners[0]) | (1u << quad.corners[1]) | (1u << quad.corners[2]);

        for (uint32_t triangle = 0; triangle < 6; triangle += 3) {
          uint32_t a = quad.corners[triangle];
          uint32_t b = quad.corners[triangle + 1];
          uint32_t c = quad.corners[triangle + 2];

          auto grid = [&] (uint32_t i, uint32_t j) -> Index {
            uint32_t k = n - i - j;
            uint32_t x = (a & 1) * k + (b & 1) * i + (c & 1) * j;
            uint32_t y = (a >> 1) * k + (b >> 1) * i + (c >> 1) * j;
            return Index(y * side + x);
          };

          for (uint32_t i = 0; i <= n; i++) {
            for (uint32_t j = 0; j <= n - i; j++) {
              uint32_t k = n - i - j;
              Index vertex = grid(i, j);

              // The first triangle owns the shared diagonal, including its endpoints.
              uint32_t mask = (k ? 1u << a : 0u) | (i ? 1u << b : 0u) | (j ? 1u << c : 0u);

              if (!triangle || (mask & ~firstTriangle)) {
                auto* dst = vertices.data() + size_t(vertex) * quad.stride;

                for (uint32_t attr = 0; attr < quad.attributes.size(); attr++) {
                  const auto& attribute = quad.attributes[attr];

                  for (uint32_t component = 0; component < attribute.components; component++) {
                    uint32_t componentIndex = AttributeStarts[attr] + component;
                    uint32_t va = quad.values[a][componentIndex];
                    uint32_t vb = quad.values[b][componentIndex];
                    uint32_t vc = quad.values[c][componentIndex];
                    uint32_t value = va;

                    if (i == n) {
                      value = vb;
                    } else if (j == n) {
                      value = vc;
                    } else if (k != n && (va != vb || va != vc)) {
                      float v = float((bitCast<float>(va) * double(k)
                                     + bitCast<float>(vb) * double(i)
                                     + bitCast<float>(vc) * double(j)) / n);
                      value = bitCast<uint32_t>(v);
                    }

                    std::memcpy(dst + attribute.offset + component * sizeof(value), &value, sizeof(value));
                  }
                }
              }

              if (i + j < n)
                indices.insert(indices.end(), { vertex, grid(i + 1, j), grid(i, j + 1) });

              if (i + j + 1 < n)
                indices.insert(indices.end(), { grid(i + 1, j), grid(i + 1, j + 1), grid(i, j + 1) });
            }
          }
        }

        Mesh mesh;
        mesh.vertices = upload(vertexBytes, D3D11_BIND_VERTEX_BUFFER, vertices.data());
        std::vector<uint8_t>().swap(vertices);
        mesh.indices = upload(indices.size() * sizeof(Index), D3D11_BIND_INDEX_BUFFER, indices.data());
        mesh.indexType = useShortIndices ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        mesh.indexCount = uint32_t(indices.size());
        return mesh;
      };

      auto mesh = useShortIndices ? build(uint16_t(0)) : build(uint32_t(0));

      m_meshes.push_back({ quad, n, mesh });
      m_meshBytes += bytes;

      if (m_diagnostics && m_cellSize)
        Logger::info(str::format("D3D11 quad subdivision: cached adaptive grid ", n, "x", n,
          ", triangles ", indexCount / 3, ", index bits ", useShortIndices ? 16 : 32));

      return mesh;
    } catch (const DxvkError& e) {
      if (m_diagnostics && !m_counts.meshUnavailable)
        Logger::warn(str::format("D3D11 quad subdivision: mesh allocation failed: ", e.message()));
    } catch (const std::bad_alloc&) {
      if (m_diagnostics && !m_counts.meshUnavailable)
        Logger::warn("D3D11 quad subdivision: mesh allocation failed");
    }

    return { };
  }


  bool D3D11QuadSubdivision::writeCapture(const std::string& filename, const void* data, size_t bytes) const {
    auto path = str::topath(str::format(m_capturePath, "/", filename).c_str());
    std::ofstream output(path.c_str(), std::ios::binary | std::ios::trunc);
    output.write(static_cast<const char*>(data), bytes);
    output.close();

    if (!output)
      Logger::warn(str::format("D3D11 quad subdivision: could not write ", filename));

    return bool(output);
  }


  std::shared_ptr<const D3D11QuadShaderCode> D3D11QuadSubdivision::retainAnalysisCode(
          const void* bytecode, size_t size) {
    return m_analyze && m_analysis ? m_analysis->retainCode(bytecode, size) : nullptr;
  }


  void D3D11QuadSubdivision::captureShader(
          VkShaderStageFlagBits stage, const Sha1Hash& digest, const void* bytecode, size_t size) {
    uint32_t index = stage == VK_SHADER_STAGE_VERTEX_BIT ? 0u : 1u;

    if (!m_capturePair || digest != (*m_capturePair)[index])
      return;

    std::call_once(m_captureShaders[index], [&] {
      auto filename = str::format(index == 0 ? "qs-vs-" : "qs-ps-", digest.toString(), ".dxbc");

      if (writeCapture(filename, bytecode, size))
        Logger::info(str::format("D3D11 quad subdivision: wrote ", filename));
    });
  }


  void D3D11QuadSubdivision::captureConstants(const D3D11ContextState& state) {
    if (!m_capturePair || state.vs->quadDigest != (*m_capturePair)[0] || state.ps->quadDigest != (*m_capturePair)[1])
      return;

    auto now = std::chrono::steady_clock::now();

    if (now < m_nextCapture)
      return;

    m_nextCapture = now + std::chrono::seconds(1);
    uint64_t sample = m_captureSamples++;

    const auto& bindings = state.cbv[D3D11ShaderType::eVertex];

    for (uint32_t slot = 0; slot < bindings.maxCount; slot++) {
      const auto& cb = bindings.buffers[slot];

      if (!cb.buffer || !cb.constantBound)
        continue;

      uint64_t offset = uint64_t(cb.constantOffset) * 16u;
      size_t size = std::min(MaxCaptureBufferBytes, size_t(cb.constantBound) * 16u);
      auto data = bufferData(*cb.buffer.ptr(), offset, size);
      bool mapped = !data.data;

      if (mapped) {
        auto buffer = mappedBufferData(*cb.buffer.ptr());

        if (buffer.data && buffer.contains(offset, size))
          data = { buffer.data + offset, size };
      }

      if (!data.data) {
        Logger::info(str::format("D3D11 quad subdivision: capture candidate ", m_counts.candidates,
          ", VS CB b", slot, ", contents unavailable"));
        continue;
      }

      auto filename = str::format("qs-cb-", m_captureDevice, "-", sample % MaxCaptureSamples, "-b", slot, ".bin");

      if (writeCapture(filename, data.data, data.size))
        Logger::info(str::format("D3D11 quad subdivision: wrote ", filename, " for candidate ", m_counts.candidates,
          ", sample ", sample, ", first constant ", cb.constantOffset, ", bytes ", data.size, ", mapped ", mapped));
    }
  }


  void D3D11QuadSubdivision::analyzeConstants(const D3D11ContextState& state) {
    if (!m_analyzeFull || !m_analysis)
      return;

    try {
      auto candidate = m_analysis->beginSample({ state.vs->quadDigest, state.ps->quadDigest },
        state.vs->quadAnalysisCode, state.ps->quadAnalysisCode);

      if (!candidate)
        return;

      D3D11QuadAnalysis::Constants constants;
      const auto& bindings = state.cbv[D3D11ShaderType::eVertex];

      for (uint32_t slot = 0; slot < bindings.maxCount; slot++) {
        const auto& cb = bindings.buffers[slot];

        if (!cb.buffer || !cb.constantBound || cb.buffer->Desc()->BindFlags != D3D11_BIND_CONSTANT_BUFFER)
          continue;

        uint64_t offset = uint64_t(cb.constantOffset) * 16u;
        size_t size = std::min(D3D11QuadAnalysis::MaxConstants, size_t(cb.constantBound) * 16u);
        auto data = bufferData(*cb.buffer.ptr(), offset, size);

        if (!data.data) {
          auto mapped = mappedBufferData(*cb.buffer.ptr());

          if (mapped.data && mapped.contains(offset, size))
            data = { mapped.data + offset, size };
        }

        if (data.data) {
          constants[slot].resize(size / sizeof(float));
          std::memcpy(constants[slot].data(), data.data, size);
        }
      }

      m_analysis->submit(std::move(candidate), std::move(constants));
    } catch (const std::bad_alloc&) {
      // A failed diagnostic allocation must leave the application's draw intact.
    }
  }


  bool D3D11QuadSubdivision::probePositions(
          const D3D11ContextState& state, const VkDrawIndexedIndirectCommand& draw, bool hide) {
    const auto* layout = state.ia.inputLayout.ptr();
    const auto& ib = state.ia.indexBuffer;

    if (!layout)
      return false;

    layout->PrepareQuadMetadata();
    if (layout->quadPositionAttribute >= layout->GetAttributeCount() || !ib.buffer
     || layout->quadSignature != state.vs->quadSignature
     || (ib.format != DXGI_FORMAT_R16_UINT && ib.format != DXGI_FORMAT_R32_UINT))
      return false;

    auto position = layout->GetInput(layout->quadPositionAttribute).attribute();
    const auto& vb = state.ia.vertexBuffers[position.binding];

    if (!vb.buffer || vb.stride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES
     || position.offset + 3 * sizeof(float) > vb.stride)
      return false;

    for (uint32_t i = 0; i < layout->GetBindingCount(); i++) {
      auto binding = layout->GetInput(layout->GetAttributeCount() + i).binding();

      if (binding.binding == position.binding && binding.inputRate != VK_VERTEX_INPUT_RATE_VERTEX)
        return false;
    }

    auto vertices = bufferData(*vb.buffer.ptr(), 0, vb.buffer->Desc()->ByteWidth);
    auto indices = bufferData(*ib.buffer.ptr(), 0, ib.buffer->Desc()->ByteWidth);
    bool mapped = !vertices.data || !indices.data;

    if (!vertices.data)
      vertices = mappedBufferData(*vb.buffer.ptr());

    if (!indices.data)
      indices = mappedBufferData(*ib.buffer.ptr());

    if (!vertices.data || !indices.data) {
      count(&Counters::positionUnknown);
      return false;
    }

    count(&Counters::positionChecked);

    Quad quad;
    quad.stride = vb.stride;
    quad.attributes[0] = { position.offset, 3 };

    if (!readQuad(quad, vertices, vb.offset, indices, ib.offset,
                  ib.format == DXGI_FORMAT_R16_UINT ? 2u : 4u, draw))
      return false;

    count(&Counters::positionQuads);

    reportQuad(state, position.binding, mapped, true, hide);
    captureConstants(state);
    return hide;
  }


  void D3D11QuadSubdivision::reportQuad(
          const D3D11ContextState& state, uint32_t slot, bool mapped, bool positionOnly, bool hidden) {
    const auto& vs = state.vs->quadDigest;
    const auto& ps = state.ps->quadDigest;

    if (m_reportedPairs.size() >= MaxReportedPairs
     || std::any_of(m_reportedPairs.begin(), m_reportedPairs.end(), [&] (const ReportedQuad& q) {
          return q.vs == vs && q.ps == ps && q.mapped == mapped && q.positionOnly == positionOnly;
        }))
      return;

    m_reportedPairs.push_back({ vs, ps, mapped, positionOnly });

    const auto& vb = state.ia.vertexBuffers[slot];
    const auto& ib = state.ia.indexBuffer;
    Logger::info(str::format("D3D11 quad subdivision: ", positionOnly ? "position quad" : "quad",
      " VS SHA-1 ", vs.toString(), ", PS SHA-1 ", ps.toString(),
      ", VS dump name ", state.vs->GetCommonShader()->GetName(),
      ", PS dump name ", state.ps->GetCommonShader()->GetName(),
      ", candidate ", m_counts.candidates, ", vertex slot ", slot,
      ", stride ", vb.stride, ", VB usage ", uint32_t(vb.buffer->Desc()->Usage),
      ", IB usage ", uint32_t(ib.buffer->Desc()->Usage), ", mapped ", mapped, ", hidden ", hidden));

    const auto& bindings = state.cbv[D3D11ShaderType::eVertex];

    for (uint32_t cbSlot = 0; cbSlot < bindings.maxCount; cbSlot++) {
      const auto& cbv = bindings.buffers[cbSlot];

      if (cbv.buffer && cbv.constantBound)
        Logger::info(str::format("D3D11 quad subdivision: candidate ", m_counts.candidates,
          " VS CB b", cbSlot, ", usage ", uint32_t(cbv.buffer->Desc()->Usage),
          ", first constant ", cbv.constantOffset, ", constants ", cbv.constantBound));
    }
  }


  D3D11QuadPlaneDraw::Snapshot D3D11QuadSubdivision::planeSnapshot(
          const D3D11Buffer& buffer, uint64_t offset, size_t size) {
    if (buffer.m_quadKnownEnd && bufferData(buffer, buffer.m_quadKnownBegin, 1).data)
      return { buffer.m_quadData, buffer.m_quadKnownBegin, buffer.m_quadKnownEnd, 0 };

    constexpr size_t MaxMappedRead = 1u << 20;
    auto mapped = mappedBufferData(buffer);
    if (!mapped.data || offset >= mapped.size)
      return { };
    if (!size)
      size = std::min(MaxMappedRead, size_t(mapped.size - offset));
    if (size > MaxMappedRead || !mapped.contains(offset, size))
      return { };

    auto copy = allocateSnapshot(size);
    if (!copy)
      return { };
    std::memcpy(copy.get(), mapped.data + offset, size);
    return { std::move(copy), uint32_t(offset), uint32_t(offset + size), uint32_t(offset) };
  }


  void D3D11QuadSubdivision::refreshLiveProfiles() {
    if (m_liveDirectories && m_analysis) {
      if (auto profiles = m_analysis->liveProfiles(&m_liveProfileRevision)) {
        if (!m_liveProfiles || m_liveProfiles->verified != profiles->verified) {
          m_planarDrawCounts.clear();
          m_trianglePatchDrawCounts.clear();
          m_hasStagedTargets = false;
          for (const auto& report : profiles->verified) {
            if (report.topologyTag) {
              m_hasStagedTargets = true;
              if (report.topologyTag == 3)
                m_trianglePatchDrawCounts.push_back(report.triangles * 3);
            } else if (!report.quad) {
              m_planarDrawCounts.push_back(report.triangles * 3);
            }
          }
          std::sort(m_planarDrawCounts.begin(), m_planarDrawCounts.end());
          std::sort(m_trianglePatchDrawCounts.begin(), m_trianglePatchDrawCounts.end());
          m_reportedDistancePairs.clear();
          m_reportedDistanceSkips.clear();
          m_reportedStagedTargets.clear();
        }
        m_liveProfiles = std::move(profiles);
        m_hiddenDrawCounts.clear();
        for (const auto& report : m_liveProfiles->hiddenPlanes)
          m_hiddenDrawCounts.push_back(report.triangles);
        std::sort(m_hiddenDrawCounts.begin(), m_hiddenDrawCounts.end());
        m_reportedHiddenPlane = false;
      }
    }
  }


  bool D3D11QuadSubdivision::readPrimitivePositions(const D3D11Buffer& vb, const D3D11Buffer* ib,
          const D3D11QuadPlaneDraw& draw, void* positions) const {
    auto range = [&] (const D3D11Buffer& buffer, BufferData mapped, uint64_t offset, size_t size) {
      auto data = bufferData(buffer, offset, size);
      return data.data ? data.data : mapped.contains(offset, size) ? mapped.data + offset : nullptr;
    };

    const uint8_t* indices = nullptr;
    if (ib) {
      indices = range(*ib, mappedBufferData(*ib), uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize,
                      size_t(draw.count) * draw.indexSize);
      if (!indices)
        return false;
    }

    constexpr size_t PositionBytes = 3 * sizeof(float);
    auto mapped = mappedBufferData(vb);
    auto* output = static_cast<uint8_t*>(positions);
    for (uint32_t i = 0; i < draw.count; i++) {
      int64_t vertex = int64_t(draw.first) + i;
      if (indices) {
        uint32_t index = 0;
        std::memcpy(&index, indices + i * draw.indexSize, draw.indexSize);
        vertex = int64_t(index) + draw.baseVertex;
      }
      if (vertex < 0 || vertex > UINT32_MAX)
        return false;

      auto data = range(vb, mapped, uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride, PositionBytes);
      if (!data)
        return false;
      std::memcpy(output + i * PositionBytes, data, PositionBytes);
    }
    return true;
  }


  bool D3D11QuadSubdivision::matchPlaneDraw(const D3D11QuadPlaneDraw& draw, const D3D11Buffer& vb,
          const D3D11Buffer* ib, const D3D11QuadPair& shaders, bool verified) {
    uint8_t topologyTag = draw.topologyTag();
    auto eligible = [&] (const auto& report) {
      return report.shaders == shaders && report.topologyTag == topologyTag
          && (draw.strip ? report.triangles <= draw.maxTriangleCount() : report.triangles == draw.maxTriangleCount());
    };
    auto hasReport = [&] (auto match) {
      if (verified)
        return std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), match);
      return std::any_of(m_liveProfiles->hiddenPlanes.begin(), m_liveProfiles->hiddenPlanes.end(), match);
    };
    if (!hasReport(eligible))
      return false;

    auto pack = [] (uint32_t a, uint32_t b) { return (uint64_t(a) << 32) | b; };
    std::array<uint64_t, 12> key = { vb.GetCookie(), vb.m_quadRevision.load(std::memory_order_relaxed),
      ib ? ib->GetCookie() : 0, ib ? ib->m_quadRevision.load(std::memory_order_relaxed) : 0,
      pack(draw.first, draw.count), pack(uint32_t(draw.baseVertex), draw.indexOffset),
      pack(draw.vertexOffset, draw.stride), pack(draw.indexSize, draw.strip | (topologyTag << 1) | (verified << 8)), m_liveProfileRevision,
      pack(shaders[0].dword(0), shaders[1].dword(0)), m_bufferEpoch->load(std::memory_order_relaxed),
      pack(shaders[0].dword(1), shaders[1].dword(1)) };

    if (vb.m_quadDataExternal.load(std::memory_order_relaxed)
     || (ib && ib->m_quadDataExternal.load(std::memory_order_relaxed)))
      return false;

    uint64_t hash = 0;
    for (auto part : key)
      hash = (hash * 1099511628211ull) ^ (part ^ (part >> 32));
    auto& cached = m_hiddenDraws[hash % m_hiddenDraws.size()];
    if (cached.key == key && cached.shaders == shaders)
      return cached.hide;

    auto range = [&] (const D3D11Buffer& buffer) {
      auto known = bufferData(buffer, buffer.m_quadKnownBegin, 1);
      if (known.data)
        return BufferData { known.data, buffer.m_quadKnownEnd, buffer.m_quadKnownBegin };
      return mappedBufferData(buffer);
    };

    const uint8_t* indices = nullptr;
    if (ib) {
      auto data = range(*ib);
      uint64_t start = uint64_t(draw.indexOffset) + uint64_t(draw.first) * draw.indexSize;
      uint32_t count = draw.elementCount();
      if (!data.data || !data.contains(start, size_t(count) * draw.indexSize))
        return false;
      indices = data.data + (start - data.first);
    }
    auto data = range(vb);
    if (!data.data)
      return false;

    SHA1_CTX context;
    SHA1Init(&context);
    if (topologyTag)
      SHA1Update(&context, &topologyTag, sizeof(topologyTag));
    uint32_t vertices = 0;
    if (!visitPlaneVertices(draw, indices, [&] (uint32_t vertex) {
          constexpr size_t PositionBytes = 3 * sizeof(float);
          uint64_t offset = uint64_t(draw.vertexOffset) + uint64_t(vertex) * draw.stride;
          if (!data.contains(offset, PositionBytes))
            return false;
          SHA1Update(&context, data.data + (offset - data.first), PositionBytes);
          ++vertices;
          return true;
        }))
      return false;

    Sha1Digest digest;
    SHA1Final(digest.data(), &context);
    Sha1Hash geometry(digest);
    bool matched = hasReport([&] (const auto& report) {
      return eligible(report) && report.triangles == vertices / 3 && report.geometry == geometry;
    });
    cached = { key, shaders, matched };
    return matched;
  }


  bool D3D11QuadSubdivision::inspectPlane(const D3D11ContextState& state,
          const VkDrawIndexedIndirectCommand& draw, bool indexed, bool statisticsActive) {
    const auto& ia = state.ia;
    auto topology = ia.primitiveTopology;
    D3D11QuadPlaneDraw sample;
    sample.count = draw.indexCount;
    sample.strip = topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                || topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
    sample.adjacency = topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ
                    || topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
    sample.geometryStage = bool(state.gs);
    if (topology >= D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
     && topology <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
      sample.patchPoints = uint8_t(topology - D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1);
    bool primitive = topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
      && (draw.indexCount == D3D11QuadPlaneDraw::UnityQuadElements
       || draw.indexCount == D3D11QuadPlaneDraw::UnityPlaneElements);
    if ((!sample.strip && !sample.adjacency && !sample.patchPoints && topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
     || !sample.maxTriangleCount() || draw.indexCount > D3D11QuadPlaneDraw::MaxElements
     || !draw.instanceCount || !state.vs || !state.ps
     || state.instances[D3D11ShaderType::eVertex].instanceCount)
      return false;

    const auto* layout = ia.inputLayout.ptr();
    if (!layout)
      return false;

    layout->PrepareQuadMetadata();
    if (layout->quadPositionAttribute >= layout->GetAttributeCount())
      return false;

    bool unitQuad = primitive && draw.indexCount == D3D11QuadPlaneDraw::UnityQuadElements;
    refreshLiveProfiles();
    bool checkHidden = m_analyze && m_liveProfiles && !m_hiddenDrawCounts.empty()
      && (sample.strip || std::binary_search(m_hiddenDrawCounts.begin(), m_hiddenDrawCounts.end(), sample.maxTriangleCount()));
    bool checkVerified = sample.topologyTag() && !(m_distance && isTrianglePatchDraw(state)) && m_hasStagedTargets
      && m_reportedStagedTargets.size() < MaxReportedPairs;
    bool full = m_analyzeFull.load(std::memory_order_relaxed);
    bool analyze = m_analyze && (primitive || full);
    if (!checkHidden && !checkVerified && !analyze)
      return false;

    const auto& transform = state.vs->quadTransform;
    const auto* model = transform ? &static_cast<const D3D11QuadModel&>(*transform)
      : state.vs->quadPlaneModel ? &*state.vs->quadPlaneModel : nullptr;
    auto now = std::chrono::steady_clock::now();
    auto& nextWorldSample = primitive ? m_nextPrimitiveSample[unitQuad ? 0 : 1] : m_nextPlaneSample;
    auto earliestSample = primitive ? nextWorldSample : std::min(nextWorldSample, m_nextLocalPlaneSample);
    if (!checkHidden && !checkVerified && now < earliestSample)
      return false;

    auto position = layout->GetInput(layout->quadPositionAttribute).attribute();
    const auto& vb = ia.vertexBuffers[position.binding];
    const auto& ib = ia.indexBuffer;
    if (!vb.buffer || !vb.stride || vb.stride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES
     || uint64_t(position.offset) + 3 * sizeof(float) > vb.stride
     || uint64_t(vb.offset) + position.offset > UINT32_MAX
     || (indexed && (!ib.buffer || (ib.format != DXGI_FORMAT_R16_UINT && ib.format != DXGI_FORMAT_R32_UINT))))
      return false;

    for (uint32_t i = 0; i < layout->GetBindingCount(); i++) {
      auto binding = layout->GetInput(layout->GetAttributeCount() + i).binding();
      if (binding.binding == position.binding && binding.inputRate != VK_VERTEX_INPUT_RATE_VERTEX)
        return false;
    }

    sample.first = draw.firstIndex;
    sample.baseVertex = draw.vertexOffset;
    sample.primitivesOnly = !full;
    sample.vertexOffset = vb.offset + position.offset;
    sample.stride = vb.stride;
    if (indexed) {
      sample.indexSize = ib.format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
      sample.indexOffset = ib.offset;
    }

    if (checkHidden && !statisticsActive && state.om.minUav >= state.om.maxUav
     && !state.instances[D3D11ShaderType::ePixel].instanceCount
     && (!state.rs.state || state.rs.state->Desc().FillMode == D3D11_FILL_SOLID)
     && std::none_of(state.so.targets.begin(), state.so.targets.end(), [] (const auto& target) { return target.buffer != nullptr; })) {
      D3D11QuadPair shaders = { state.vs->quadDigest, state.ps->quadDigest };
      if (matchPlaneDraw(sample, *vb.buffer.ptr(), indexed ? ib.buffer.ptr() : nullptr, shaders, false)) {
        if (!m_reportedHiddenPlane) {
          Logger::info(str::format("D3D11 quad analysis: hid plane report, VS ", shaders[0].toString(), ", PS ", shaders[1].toString()));
          m_reportedHiddenPlane = true;
        }
        return true;
      }
    }

    if (checkVerified) {
      D3D11QuadPair shaders = { state.vs->quadDigest, state.ps->quadDigest };
      if (std::find(m_reportedStagedTargets.begin(), m_reportedStagedTargets.end(), shaders) == m_reportedStagedTargets.end()
       && matchPlaneDraw(sample, *vb.buffer.ptr(), indexed ? ib.buffer.ptr() : nullptr, shaders, true)) {
        Logger::info(str::format("D3D11 quad distance: matched verified input plane, kept original geometry or tessellation pipeline, VS ",
          shaders[0].toString(), ", PS ", shaders[1].toString()));
        m_reportedStagedTargets.push_back(shaders);
      }
    }

    if (!analyze)
      return false;

    if (now < earliestSample)
      return false;

    std::optional<std::array<float, 16>> matrix;
    if (model && position.location == model->positionRegister
     && (!model->usesPositionW || position.format == VK_FORMAT_R32G32B32_SFLOAT)) {
      const auto& binding = model->model;
      const auto& cb = state.cbv[D3D11ShaderType::eVertex].buffers[binding.slot];
      size_t bytes = transform ? 16 * sizeof(float) : 32 * sizeof(float);
      uint64_t offset = uint64_t(binding.firstRegister) * 16u;
      if (cb.buffer && cb.buffer->Desc()->BindFlags == D3D11_BIND_CONSTANT_BUFFER
       && offset + bytes <= uint64_t(cb.constantBound) * 16u) {
        offset += uint64_t(cb.constantOffset) * 16u;
        auto data = bufferData(*cb.buffer.ptr(), offset, bytes);
        if (!data.data) {
          auto mapped = mappedBufferData(*cb.buffer.ptr());
          if (mapped.contains(offset, bytes))
            data.data = mapped.data + offset;
        }
        if (data.data) {
          std::array<float, 32> values;
          std::memcpy(values.data(), data.data, bytes);
          if (transform || isQuadModelInversePair(values.data()))
            std::copy_n(values.begin(), 16, matrix.emplace().begin());
        }
      }
    }


    auto& nextSample = (primitive || matrix) ? nextWorldSample : m_nextLocalPlaneSample;
    if (now < nextSample)
      return false;

    auto pack = [] (uint32_t a, uint32_t b) { return (uint64_t(a) << 32) | b; };
    uint64_t basis = matrix ? 1 : 0;
    if (matrix) {
      for (size_t i = 0; i < 12; i++)
        basis = (basis * 1099511628211ull) ^ bitCast<uint32_t>((*matrix)[i]);
    }
    PlaneKey key = { vb.buffer->GetCookie(), indexed ? ib.buffer->GetCookie() : 0,
      pack(draw.firstIndex, draw.indexCount), pack(uint32_t(draw.vertexOffset), indexed ? ib.offset : 0),
      pack(vb.offset, vb.stride), pack(position.offset, uint32_t(topology) | (uint32_t(sample.geometryStage) << 8) | (uint32_t(full) << 9)),
      pack(state.vs->quadDigest.dword(0), state.ps->quadDigest.dword(0)), basis };

    uint64_t hash = 0;
    for (uint64_t part : key)
      hash = (hash * 1099511628211ull) ^ (part ^ (part >> 32));
    auto& prior = m_planeHistory[hash % m_planeHistory.size()];
    if (prior.second > now && prior.first == key)
      return false;
    prior = { key, now + std::chrono::seconds(15) };
    nextSample = now + std::chrono::milliseconds(primitive || !matrix ? 75 : 25);

    if (primitive) {
      constexpr uint32_t PositionBytes = 3 * sizeof(float);
      uint32_t bytes = sample.count * PositionBytes;
      auto positions = allocateSnapshot(bytes);
      if (positions && readPrimitivePositions(*vb.buffer.ptr(), indexed ? ib.buffer.ptr() : nullptr, sample, positions.get())) {
        sample.vertices = { std::move(positions), 0, bytes, 0 };
        sample.first = 0;
        sample.indexSize = 0;
        sample.vertexOffset = 0;
        sample.stride = PositionBytes;
      }
    } else if (indexed) {
      uint64_t indexStart = uint64_t(ib.offset) + uint64_t(draw.firstIndex) * sample.indexSize;
      size_t indexCount = sample.elementCount();
      sample.indices = planeSnapshot(*ib.buffer.ptr(), indexStart, indexCount * sample.indexSize);
      if (sample.indices.bytes)
        sample.vertices = planeSnapshot(*vb.buffer.ptr(), sample.vertexOffset, 0);
    } else {
      uint64_t vertexStart = uint64_t(sample.vertexOffset) + uint64_t(sample.first) * sample.stride;
      size_t vertexBytes = size_t(sample.count - 1) * sample.stride + 3 * sizeof(float);
      sample.vertices = planeSnapshot(*vb.buffer.ptr(), vertexStart, vertexBytes);
    }

    auto& attempts = primitive ? m_primitiveAttempts : m_planeAttempts;
    auto& missing = primitive ? m_primitiveMissingGeometry : m_planeMissingGeometry;
    ++attempts;
    if (!matrix)
      ++m_planeMissingTransform;
    if (sample.vertices.bytes) {
      m_analysis->submitPlane(std::move(sample), { state.vs->quadDigest, state.ps->quadDigest },
                              matrix ? model->model.slot : 0, matrix ? model->model.firstRegister * 16u : 0, matrix);
    } else {
      ++missing;
    }

    if (attempts == 1 || !(attempts % 256)) {
      Logger::info(str::format("D3D11 plane analysis: sampled draws ", m_planeAttempts,
        ", missing geometry ", m_planeMissingGeometry, ", samples without world transform ", m_planeMissingTransform,
        ", primitive-sized draws ", m_primitiveAttempts, ", primitive missing geometry ", m_primitiveMissingGeometry));
    }
    return false;
  }


  D3D11QuadSubdivision::DrawResult D3D11QuadSubdivision::prepareDraw(
          D3D11Device& device, const D3D11ContextState& state,
          const VkDrawIndexedIndirectCommand& draw, bool statisticsActive, bool indexed,
          std::vector<ReadbackCopy>& readbacks) {
    bool trianglePatch = m_distance && isTrianglePatchDraw(state);
    if (!trianglePatch && !m_analyze && m_liveDirectories && m_analysis && (state.gs || state.hs || state.ds))
      inspectPlane(state, draw, indexed, statisticsActive);

    bool strip = state.ia.primitiveTopology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    bool sixPositions = !trianglePatch && !strip && draw.indexCount == 6;
    if (!sixPositions) {
      if (!m_distance || draw.indexCount < 3
       || draw.indexCount > D3D11QuadPlaneDraw::MaxElements)
        return { };
      refreshLiveProfiles();
      const auto& counts = trianglePatch ? m_trianglePatchDrawCounts : m_planarDrawCounts;
      bool candidate = strip ? !counts.empty()
        : std::binary_search(counts.begin(), counts.end(), draw.indexCount - draw.indexCount % 3);
      if (!candidate)
        return { };
    }

    count(&Counters::candidates);

    if (!state.vs || !state.ps)
      return { };

    const auto& vs = state.vs->quadDigest;
    const auto& ps = state.ps->quadDigest;
    D3D11QuadPair pair = { vs, ps };
    refreshLiveProfiles();

    auto sameDraw = [&] (const Profile& report) {
      return report.topologyTag == (trianglePatch ? 3 : 0) && report.shaders == pair && (strip ? report.triangles <= draw.indexCount - 2
                                              : report.triangles == draw.indexCount / 3);
    };
    bool reviewed = m_liveProfiles
      && std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), sameDraw);

    auto unsupported = [&] (uint64_t Counters::*reason, std::string_view message,
                             const D3D11InputLayout* layout = nullptr, uint32_t attribute = 0, uint32_t stride = 0) {
      count(reason);
      std::pair entry = { pair, message };
      if (reviewed && m_distance && m_reportedDistanceSkips.size() < MaxReportedPairs
       && std::find(m_reportedDistanceSkips.begin(), m_reportedDistanceSkips.end(), entry) == m_reportedDistanceSkips.end()) {
        m_reportedDistanceSkips.push_back(entry);
        auto details = [&] {
          if (!layout || attribute >= layout->quadAttributeDescriptions.size())
            return std::string();
          const auto& description = layout->quadAttributeDescriptions[attribute];
          auto input = layout->GetInput(attribute).attribute();
          return str::format(", input ", description.semantic, description.semanticIndex, ", DXGI format ", uint32_t(description.format),
            ", location ", input.location, ", slot ", input.binding, ", offset ", input.offset, ", stride ", stride);
        };
        Logger::info(str::format("D3D11 quad distance: skipped verified draw, ", message, details(),
          ", VS ", vs.toString(), ", PS ", ps.toString()));
      }
      return DrawResult();
    };

    if (!draw.instanceCount || (!m_distance && (draw.instanceCount != 1 || draw.firstInstance)))
      return unsupported(&Counters::instanced, "unsupported instance count or base instance");

    const auto& ia = state.ia;
    if ((!trianglePatch && ((!strip && ia.primitiveTopology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) || state.hs || state.ds || state.gs))
     || statisticsActive || state.om.minUav < state.om.maxUav
     || state.instances[D3D11ShaderType::eVertex].instanceCount
     || state.instances[D3D11ShaderType::ePixel].instanceCount
     || std::any_of(state.so.targets.begin(), state.so.targets.end(), [] (const auto& target) { return target.buffer != nullptr; })
     || (state.rs.state && state.rs.state->Desc().FillMode != D3D11_FILL_SOLID))
      return unsupported(&Counters::unsupported, "unsupported pipeline state");

    auto contains = [&] (const auto& pairs) {
      return std::find(pairs.begin(), pairs.end(), pair) != pairs.end();
    };
    bool hide = m_analyze && (m_hideAll || contains(m_hiddenPairs) || (m_liveProfiles && contains(m_liveProfiles->hidden)));
    if (indexed && sixPositions && (m_diagnostics || hide) && probePositions(state, draw, hide)) {
      count(&Counters::hidden);
      return { { }, true };
    }

    const auto& transform = state.vs->quadTransform;
    const auto& planeModel = state.vs->quadPlaneModel;
    auto matchesDraw = [&] (const Profile& report) {
      return sameDraw(report) && (m_distance || (transform
          && (!report.hasModel || (transform->model.slot == report.slot
                                && transform->model.firstRegister * 16u == report.byteOffset))));
    };
    bool approved = !hide && reviewed
      && std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), matchesDraw);
    if (reviewed && !hide && !approved)
      return unsupported(&Counters::matrixUnknown, transform
        ? "model binding differs from report" : "world-to-clip transform unrecognized");
    bool planar = approved && m_distance
      && std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), [&] (const auto& report) {
           return (trianglePatch || !report.quad) && matchesDraw(report);
         });
    bool mayForceModelOrigin = approved && m_distance
      && std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), [&] (const auto& report) {
           return report.forceModelOrigin && matchesDraw(report);
         });
    bool manual = approved && m_distance
      && std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), [&] (const auto& report) {
           return report.manualWorldSize > 0.0 && matchesDraw(report);
         });
    if (!planar && (!sixPositions || (!approved && !m_analyzeFull)))
      return { };

    auto* layout = ia.inputLayout.ptr();
    const auto& ib = ia.indexBuffer;

    if (!layout)
      return unsupported(&Counters::layoutUnsupported, "no input layout bound");

    layout->PrepareQuadMetadata();
    if (layout->quadSignature != state.vs->quadSignature)
      return unsupported(&Counters::layoutUnsupported, "input layout signature differs from vertex shader");
    if (indexed && !ib.buffer)
      return unsupported(&Counters::layoutUnsupported, "no index buffer bound");
    if (indexed && ib.format != DXGI_FORMAT_R16_UINT && ib.format != DXGI_FORMAT_R32_UINT)
      return unsupported(&Counters::layoutUnsupported, "unsupported index buffer format");

    const uint32_t attributeCount = layout->GetAttributeCount();
    uint32_t position = layout->quadPositionAttribute;
    uint32_t positionSlot = position < attributeCount ? layout->GetInput(position).attribute().binding : UINT32_MAX;
    bool allowPacking = approved && m_distance;
    constexpr uint32_t MaxStride = D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES;
    std::array<uint32_t, DxvkLimits::MaxNumVertexBindings> slots;
    std::array<uint32_t, DxvkLimits::MaxNumVertexBindings> outputStrides;
    uint32_t slotCount = 0;
    uint32_t unboundSlots = 0;
    uint32_t constantSlots = 0;
    bool compactStride = false;
    for (uint32_t i = 0; i < layout->GetBindingCount(); i++) {
      auto binding = layout->GetInput(attributeCount + i).binding();
      if (m_distance && binding.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE)
        continue;
      if (binding.inputRate != VK_VERTEX_INPUT_RATE_VERTEX)
        return unsupported(&Counters::layoutUnsupported, "unsupported vertex input rate");

      uint32_t slot = binding.binding;
      const auto& buffer = ia.vertexBuffers[slot];
      // These bindings are independent of the vertex index. Leave the original
      // binding in place so a replacement draw still sees the same values.
      if (!buffer.buffer || !buffer.stride) {
        if (allowPacking && slot != positionSlot) {
          if (buffer.buffer)
            ++constantSlots;
          else
            ++unboundSlots;
          continue;
        }
        return unsupported(&Counters::layoutUnsupported, !buffer.buffer
          ? "missing position vertex buffer" : "zero stride on the position vertex buffer", layout, position, buffer.stride);
      }

      uint32_t stride = buffer.stride;
      if (stride > MaxStride) {
        if (!allowPacking)
          return unsupported(&Counters::layoutUnsupported, "source vertex stride requires an approved distance report");
        stride = align(binding.extent, 4u);
        if (!stride || stride > MaxStride)
          return unsupported(&Counters::layoutUnsupported, "vertex attributes do not fit in a replacement stream");
        compactStride = true;
      }
      slots[slotCount] = slot;
      outputStrides[slotCount++] = stride;
    }

    if (!slotCount)
      return unsupported(&Counters::layoutUnsupported, "missing per-vertex input stream");
    bool packStreams = slotCount > 1 || compactStride;
    if (packStreams && !allowPacking)
      return unsupported(&Counters::layoutUnsupported, "multiple vertex streams require an approved distance report");

    uint32_t vertexBinding = packStreams && positionSlot != UINT32_MAX ? positionSlot : slots[0];
    const auto& vb = ia.vertexBuffers[vertexBinding];

    Quad quad;
    std::vector<DistanceWorker::InputStream> streams;
    if (packStreams)
      streams.reserve(slotCount);
    std::array<uint8_t, DxvkLimits::MaxNumVertexBindings> streamIndices = { };
    std::array<bool, DxvkLimits::MaxNumVertexBindings> perVertex = { };
    for (uint32_t i = 0; i < slotCount; i++) {
      uint32_t slot = slots[i];
      const auto& buffer = ia.vertexBuffers[slot];
      perVertex[slot] = true;
      if (packStreams) {
        streamIndices[slot] = uint8_t(i);
        quad.stride = align(quad.stride, 16u);
        streams.push_back({ buffer.buffer->GetCookie(), buffer.buffer->m_quadRevision.load(std::memory_order_relaxed),
          slot, buffer.offset, outputStrides[i], quad.stride, buffer.stride });
      }
      quad.stride += outputStrides[i];
    }

    bool flexible = packStreams;
    auto mayCopyAttributes = [&] {
      flexible = approved && m_distance;
      return flexible;
    };
    for (uint32_t i = 0; i < attributeCount && !flexible; i++) {
      auto attr = layout->GetInput(i).attribute();
      if (attr.binding != vertexBinding)
        continue;
      auto semantic = layout->quadAttributes[i];

      if (semantic == D3D11QuadAttribute::Unsupported) {
        if (mayCopyAttributes())
          break;
        return unsupported(&Counters::attributesUnsupported, "unsupported per-vertex semantic or format", layout, i, vb.stride);
      }

      size_t a = size_t(semantic) - 1;
      uint32_t extent = attr.offset + AttributeComponents[a] * sizeof(float);

      if (quad.attributes[a].components) {
        if (mayCopyAttributes())
          break;
        return unsupported(&Counters::attributesUnsupported, "duplicate per-vertex semantic", layout, i, vb.stride);
      }
      if (extent > vb.stride)
        return unsupported(&Counters::attributesUnsupported, "per-vertex attribute extends past the stride", layout, i, vb.stride);

      for (const auto& existing : quad.attributes) {
        if (existing.components && attr.offset < existing.offset + existing.components * sizeof(float)
         && existing.offset < extent) {
          if (mayCopyAttributes())
            break;
          return unsupported(&Counters::attributesUnsupported, "overlapping per-vertex attributes", layout, i, vb.stride);
        }
      }

      if (flexible)
        break;
      quad.attributes[a] = { attr.offset, AttributeComponents[a] };
    }

    DistanceWorker::VertexFields fields;
    if (flexible) {
      uint32_t position = layout->quadPositionAttribute;
      if (position >= attributeCount)
        return unsupported(&Counters::attributesUnsupported, "POSITION0 uses an unsupported format");
      auto xyz = layout->GetInput(position).attribute();
      if (!perVertex[xyz.binding] || (transform && xyz.location != transform->positionRegister))
        return unsupported(&Counters::attributesUnsupported, "POSITION0 does not match the vertex transform", layout, position, vb.stride);

      fields.requireUnitW = xyz.format == VK_FORMAT_R32G32B32A32_SFLOAT
        && (transform ? transform->usesPositionW : planeModel && planeModel->usesPositionW);
      quad.attributes = { };
      quad.attributes[0] = { xyz.offset + (packStreams ? streams[streamIndices[xyz.binding]].packedOffset : 0), 3 };
      auto overlaps = [] (uint32_t a, uint32_t aSize, uint32_t b, uint32_t bSize) {
        return a < b + bSize && b < a + aSize;
      };
      for (uint32_t i = 0; i < attributeCount; i++) {
        auto input = layout->GetInput(i).attribute();
        if (!perVertex[input.binding])
          continue;
        uint32_t stride = ia.vertexBuffers[input.binding].stride;
        uint32_t size = uint32_t(lookupFormatInfo(input.format)->elementSize);
        if (!size || input.offset > stride || size > stride - input.offset)
          return unsupported(&Counters::attributesUnsupported, "per-vertex attribute extends past the stride", layout, i, stride);
        uint32_t streamIndex = streamIndices[input.binding];
        uint32_t packedOffset = packStreams ? streams[streamIndex].packedOffset : 0;
        auto component = vertexComponent(input.format);
        if (component != Component::Copy && i != position) {
          // Aliases of the same source lanes produce identical interpolated bytes.
          uint32_t componentBytes = component == Component::Float32 ? 4u
            : component == Component::UNorm8 || component == Component::SNorm8 ? 1u : 2u;
          for (uint32_t j = 0; j < attributeCount; j++) {
            auto other = layout->GetInput(j).attribute();
            bool sameLanes = component == vertexComponent(other.format)
              && input.offset % componentBytes == other.offset % componentBytes;
            if (i != j && other.binding == input.binding && !sameLanes
             && overlaps(input.offset, size, other.offset, uint32_t(lookupFormatInfo(other.format)->elementSize))) {
              component = Component::Copy;
              break;
            }
          }
        }
        fields.streams[fields.count] = uint8_t(streamIndex);
        fields.fields[fields.count++] = { packedOffset + input.offset, size, component };
      }
    }

    if (!quad.attributes[0].components)
      return unsupported(&Counters::attributesUnsupported, "POSITION0 missing from the per-vertex stream");

    auto known = [&] (const D3D11Buffer& buffer) {
      auto range = bufferData(buffer, buffer.m_quadKnownBegin, 1);
      return BufferData { range.data, buffer.m_quadKnownEnd, buffer.m_quadKnownBegin };
    };
    uint32_t indexSize = indexed ? (ib.format == DXGI_FORMAT_R16_UINT ? 2u : 4u) : 0;
    auto makeDraw = [&] {
      D3D11QuadPlaneDraw source;
      source.count = draw.indexCount;
      source.strip = strip;
      source.patchPoints = trianglePatch ? 3u : 0u;
      source.first = draw.firstIndex;
      source.baseVertex = draw.vertexOffset;
      source.vertexOffset = vb.offset;
      source.stride = quad.stride;
      source.indexOffset = indexed ? ib.offset : 0;
      source.indexSize = indexSize;
      return source;
    };

    auto indexBegin = uint64_t(indexed ? ib.offset : 0u) + uint64_t(draw.firstIndex) * indexSize;
    auto indexEnd = [&] (const D3D11QuadPlaneDraw& source) {
      return indexBegin + uint64_t(source.elementCount()) * indexSize;
    };

    auto snapshotData = [] (const D3D11QuadPlaneDraw::Snapshot& snapshot) -> BufferData {
      if (!snapshot.bytes)
        return { };
      return { snapshot.bytes.get() + (snapshot.begin - snapshot.storageOffset), snapshot.end, snapshot.begin };
    };

    constexpr uint32_t MaxReadbackElements = 4096;
    auto vertexRange = [&] (const D3D11QuadPlaneDraw& source, const BufferData& indices)
        -> std::optional<std::pair<uint32_t, uint32_t>> {
      if (!source.elementCount() || source.elementCount() > MaxReadbackElements)
        return std::nullopt;

      const uint8_t* indexData = nullptr;
      if (indexed) {
        if (!indices.data || !indices.contains(indexBegin, indexEnd(source) - indexBegin))
          return std::nullopt;
        indexData = indices.data + (indexBegin - indices.first);
      }

      return quadPlaneVertexRange(source, indexData);
    };

    auto stageVertices = [&] (const D3D11Buffer& buffer, uint32_t offset, uint32_t stride,
                             const std::pair<uint32_t, uint32_t>& range, bool& pending) {
      return readbackBuffer(device.GetDXVKDevice(), buffer,
        uint64_t(offset) + uint64_t(range.first) * stride,
        uint64_t(offset) + (uint64_t(range.second) + 1u) * stride, readbacks, pending);
    };

    bool buffered = planar || flexible || manual || mayForceModelOrigin;
    const Profile* quadProfile = nullptr;
    if (!buffered) {
      auto vertices = known(*vb.buffer.ptr());
      auto indices = indexed ? known(*ib.buffer.ptr()) : BufferData();
      bool mapped = !vertices.data || (indexed && !indices.data);
      if (!vertices.data)
        vertices = mappedBufferData(*vb.buffer.ptr());
      if (indexed && !indices.data)
        indices = mappedBufferData(*ib.buffer.ptr());
      D3D11QuadPlaneDraw::Snapshot stagedVertices, stagedIndices;
      if ((!vertices.data || (indexed && !indices.data)) && approved && m_distance) {
        auto source = makeDraw();
        bool pending = false;
        if (indexed && (!indices.data || !indices.contains(indexBegin, indexEnd(source) - indexBegin))) {
          stagedIndices = readbackBuffer(device.GetDXVKDevice(), *ib.buffer.ptr(),
            indexBegin, indexEnd(source), readbacks, pending);
          indices = snapshotData(stagedIndices);
        }
        if (!vertices.data) {
          if (auto range = vertexRange(source, indices)) {
            stagedVertices = stageVertices(*vb.buffer.ptr(), vb.offset, vb.stride, *range, pending);
            vertices = snapshotData(stagedVertices);
          }
        }
        if (pending)
          return { };
      }
      if (!vertices.data || (indexed && !indices.data))
        return unsupported(&Counters::dataUnknown, "source vertex or index data unavailable");

      if (!readQuad(quad, vertices, vb.offset, indices, indexed ? ib.offset : 0, indexSize, draw, approved && m_distance))
        return unsupported(&Counters::shapeMismatch, "source triangles or vertex attributes failed validation");

      count(&Counters::quads);
      if (m_diagnostics && indexed)
        reportQuad(state, vertexBinding, mapped, false);
      analyzeConstants(state);

      if (!approved || (!m_distance && !m_cellSize && !m_subdivisions))
        return { };

      std::array<std::array<uint32_t, 3>, 6> positions;
      for (size_t i = 0; i < positions.size(); i++)
        std::copy_n(quad.values[quad.corners[i]].begin(), 3, positions[i].begin());
      auto geometry = Sha1Hash::compute(positions.data(), sizeof(positions));
      const auto& reports = m_liveProfiles->verified;
      auto report = std::find_if(reports.begin(), reports.end(), [&] (const Profile& report) {
            return report.quad && report.geometry == geometry && matchesDraw(report);
          });
      if (report == reports.end())
        return unsupported(&Counters::profileMismatch, "source geometry hash differs from report");
      quadProfile = &*report;
    }

    bool mappedMatrix = false;
    auto readMatrix = [&] (const D3D11QuadModel::Binding& binding, bool validateInverse)
        -> std::optional<std::array<float, 16>> {
      const auto& cbv = state.cbv[D3D11ShaderType::eVertex].buffers[binding.slot];
      uint64_t offset = uint64_t(binding.firstRegister) * 16u;
      size_t size = (validateInverse ? 32 : 16) * sizeof(float);
      if (!cbv.buffer || cbv.buffer->Desc()->BindFlags != D3D11_BIND_CONSTANT_BUFFER
       || offset + size > uint64_t(cbv.constantBound) * 16u)
        return { };

      offset += uint64_t(cbv.constantOffset) * 16u;
      auto bytes = bufferData(*cbv.buffer.ptr(), offset, size);
      if (!bytes.data) {
        auto mapped = mappedBufferData(*cbv.buffer.ptr());
        if (!mapped.data || !mapped.contains(offset, size))
          return { };
        bytes.data = mapped.data + offset;
        mappedMatrix = true;
      }

      std::array<float, 32> values;
      std::memcpy(values.data(), bytes.data, size);
      if (validateInverse && !isQuadModelInversePair(values.data()))
        return { };

      std::array<float, 16> matrix;
      std::copy_n(values.begin(), matrix.size(), matrix.begin());
      return matrix;
    };

    auto matrix = transform ? readMatrix(transform->model, false) : std::nullopt;
    if (!matrix && m_distance && planeModel && position < attributeCount
     && layout->GetInput(position).attribute().location == planeModel->positionRegister)
      matrix = readMatrix(planeModel->model, true);
    double scale = matrix ? worldScale(*matrix) : -1.0;

    if (m_distance) {
      D3D11QuadDistanceSpace space = { matrix && isAffineModel(*matrix) ? matrix : std::nullopt };
      if (quadProfile)
        space.detailMultiplier = quadProfile->detailMultiplier;

      bool allowWorldOrigin = space.local() || planar || scale >= 100;
      if (!allowWorldOrigin && !mayForceModelOrigin) {
        count(&Counters::belowThreshold);
        return { };
      }

      if (space.model && mayForceModelOrigin
       && std::none_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), [&] (const auto& report) {
            return !report.forceModelOrigin && matchesDraw(report);
          }))
        std::fill_n(space.model->begin() + 12, 3, 0.0f);

      Mesh mesh;
      bool evaluated = false;
      if (buffered) {
        auto snapshot = [&] (const D3D11Buffer& buffer) -> D3D11QuadPlaneDraw::Snapshot {
          if (!bufferData(buffer, buffer.m_quadKnownBegin, 1).data)
            return { };
          return { buffer.m_quadData, buffer.m_quadKnownBegin, buffer.m_quadKnownEnd, 0 };
        };

        auto source = makeDraw();
        source.vertices = snapshot(*vb.buffer.ptr());
        if (indexed)
          source.indices = snapshot(*ib.buffer.ptr());
        bool smallPatchDraw = trianglePatch && source.elementCount() <= D3D11QuadPlaneDraw::UnityQuadElements;
        DistanceWorker::PlanarKey key = { { vb.buffer->GetCookie(), vb.buffer->m_quadRevision.load(std::memory_order_relaxed),
          indexed ? ib.buffer->GetCookie() : 0, indexed ? ib.buffer->m_quadRevision.load(std::memory_order_relaxed) : 0,
          draw.firstIndex, draw.indexCount, uint32_t(draw.vertexOffset), vb.offset,
          (uint64_t(indexSize | (strip ? 8u : 0u) | (uint32_t(source.patchPoints) << 4)) << 32) | source.indexOffset,
          m_liveProfileRevision }, pair, fields, std::nullopt, std::move(streams) };
        DistanceWorker::PlanarSource job = { std::move(source), m_liveProfiles, { }, allowWorldOrigin };
        job.streams.reserve(key.streams.size());
        for (const auto& stream : key.streams)
          job.streams.push_back(snapshot(*ia.vertexBuffers[stream.slot].buffer.ptr()));
        bool allStreamsKnown = packStreams ? std::all_of(job.streams.begin(), job.streams.end(), [] (const auto& stream) {
          return bool(stream.bytes);
        }) : bool(job.draw.vertices.bytes);
        bool readable = allStreamsKnown && (!indexed || job.draw.indices.bytes);
        bool captured = false;
        if (!readable && (sixPositions || smallPatchDraw)) {
          if (!key.fields.count) {
            for (const auto& attribute : quad.attributes) {
              if (attribute.components)
                key.fields.fields[key.fields.count++] = { attribute.offset, attribute.components * uint32_t(sizeof(float)), Component::Float32 };
            }
          }
          auto readableBuffer = [&] (const D3D11Buffer& buffer) {
            auto data = known(buffer);
            return data.data ? data : mappedBufferData(buffer);
          };
          auto vertices = readableBuffer(*vb.buffer.ptr());
          auto indices = indexed ? readableBuffer(*ib.buffer.ptr()) : BufferData();
          std::vector<BufferData> streamData;
          streamData.reserve(key.streams.size());
          for (const auto& stream : key.streams)
            streamData.push_back(readableBuffer(*ia.vertexBuffers[stream.slot].buffer.ptr()));

          mesh = m_distance->getCaptured(device.GetDXVKDevice(), quad, space, evaluated, captured,
            key, job, vertices, indices, streamData);
          readable = captured;
        }

        if (!readable && approved && job.draw.elementCount() <= MaxReadbackElements) {
          bool pending = false;
          if (indexed && !job.draw.indices.range(indexBegin, indexEnd(job.draw) - indexBegin)) {
            job.draw.indices = readbackBuffer(device.GetDXVKDevice(), *ib.buffer.ptr(),
              indexBegin, indexEnd(job.draw), readbacks, pending);
          }

          if (auto range = vertexRange(job.draw, snapshotData(job.draw.indices))) {
            if (packStreams) {
              for (size_t i = 0; i < key.streams.size(); i++) {
                const auto& stream = key.streams[i];
                auto begin = uint64_t(stream.offset) + uint64_t(range->first) * stream.sourceStride;
                auto length = (uint64_t(range->second) - range->first + 1u) * stream.sourceStride;
                if (!job.streams[i].range(begin, length))
                  job.streams[i] = stageVertices(*ia.vertexBuffers[stream.slot].buffer.ptr(),
                    stream.offset, stream.sourceStride, *range, pending);
              }
              readable = std::all_of(job.streams.begin(), job.streams.end(), [] (const auto& stream) {
                return bool(stream.bytes);
              });
            } else {
              auto begin = uint64_t(vb.offset) + uint64_t(range->first) * vb.stride;
              auto length = (uint64_t(range->second) - range->first + 1u) * vb.stride;
              if (!job.draw.vertices.range(begin, length))
                job.draw.vertices = stageVertices(*vb.buffer.ptr(), vb.offset, vb.stride, *range, pending);
              readable = bool(job.draw.vertices.bytes);
            }
            key.readbackEpoch = m_bufferEpoch->load(std::memory_order_relaxed);
          }

          if (pending)
            return { };
        }
        if (!readable)
          return unsupported(&Counters::dataUnknown, "source vertex or index data unavailable");
        if (!captured)
          mesh = m_distance->get(device.GetDXVKDevice(), quad, space, evaluated, std::move(key), std::move(job));
      } else {
        mesh = m_distance->get(device.GetDXVKDevice(), quad, space, evaluated);
      }
      if (mesh.manualInputTooFine)
        return { };
      if (evaluated && !mesh.indexCount)
        return unsupported(&Counters::meshUnavailable, space.local()
          ? "worker produced no local-coordinate mesh" : "worker produced no world-origin subdivision mesh");
      if (mesh.indexCount) {
        count(&Counters::replaced);
        mesh.slot = vertexBinding;
        auto reported = std::pair { pair, mesh.modelOrigin };
        if (m_reportedDistancePairs.size() < MaxReportedPairs
         && std::find(m_reportedDistancePairs.begin(), m_reportedDistancePairs.end(), reported) == m_reportedDistancePairs.end()) {
          m_reportedDistancePairs.push_back(reported);
          Logger::info(str::format("D3D11 quad distance: using ", mesh.indexCount / 3,
            trianglePatch ? " three-control-point patches, VS " : " triangles, VS ", vs.toString(),
            ", PS ", ps.toString(), space.local() ? ", local-coordinate subdivision (model origin)"
              : mesh.modelOrigin ? ", model-origin subdivision (manual override)" : ", world-origin subdivision",
            mesh.streams ? str::format(", vertex streams ", mesh.streams->size()) : "",
            unboundSlots || constantSlots ? str::format(", kept ", unboundSlots, " unbound and ",
              constantSlots, " zero-stride vertex slots") : ""));
          if (m_analyzeFull) {
            std::string inputs;
            uint32_t fieldIndex = 0;
            for (uint32_t i = 0; i < attributeCount; i++) {
              auto input = layout->GetInput(i).attribute();
              auto slot = input.binding;
              if (!perVertex[slot])
                continue;

              auto component = flexible ? fields.fields[fieldIndex++].component : Component::Float32;
              const auto& description = layout->quadAttributeDescriptions[i];
              inputs += str::format(", ", description.semantic, description.semanticIndex,
                " DXGI ", uint32_t(description.format), " slot ", slot, " offset ", input.offset,
                component == Component::Copy ? " copied" : " interpolated");
            }
            Logger::info(str::format("D3D11 quad distance: vertex inputs, VS ", vs.toString(), ", PS ", ps.toString(), inputs));
          }
        }
      }
      return { std::move(mesh), false };
    }

    if (scale < 0)
      return unsupported(&Counters::matrixUnknown, "model matrix unavailable or invalid");
    if (scale < 100) {
      count(&Counters::belowThreshold);
      return { };
    }

    double requested = m_cellSize ? std::ceil(scale / m_cellSize) : m_subdivisions;
    uint32_t subdivisions = m_cellSize
      ? uint32_t(std::min(requested, double(m_maxSubdivisions)))
      : m_subdivisions;
    auto mesh = getMesh(device, quad, subdivisions);

    if (mesh.indexCount) {
      if (requested > subdivisions)
        count(&Counters::adaptiveCapped);

      if (m_diagnostics && !m_counts.replaced) {
        const auto& model = transform->model;
        const auto& binding = state.cbv[D3D11ShaderType::eVertex].buffers[model.slot];
        uint64_t cbBase = uint64_t(binding.constantOffset) * 16u;
        uint64_t cbBytes = uint64_t(binding.constantBound) * 16u;
        uint64_t offset = cbBase + uint64_t(model.firstRegister) * 16u;
        Logger::info(str::format("D3D11 quad subdivision: first replacement, VS ", vs.toString(),
          ", PS ", ps.toString(), ", b", model.slot, ", binding bytes [", cbBase, ", ", cbBase + cbBytes,
          "), matrix byte offset ", offset, ", scale ", scale, ", subdivisions ", subdivisions,
          ", mapped matrix ", mappedMatrix, ", longest grid side ", scale / subdivisions, " m"));
      }

      count(&Counters::replaced);
      mesh.slot = vertexBinding;
    } else {
      count(&Counters::meshUnavailable);
    }

    return { std::move(mesh), false };
  }


  void D3D11QuadSubdivision::count(uint64_t Counters::*counter) {
    if (m_diagnostics) {
      if (counter == &Counters::candidates && m_counts.candidates && !(m_counts.candidates % 4096u))
        logSummary();

      ++(m_counts.*counter);
    }
  }


  void D3D11QuadSubdivision::logSummary() const {
    Logger::info(str::format("D3D11 quad subdivision: candidates=", m_counts.candidates,
      ", unsupported=", m_counts.unsupported, ", unsupported_layout=", m_counts.layoutUnsupported,
      ", unsupported_attributes=", m_counts.attributesUnsupported, ", instanced=", m_counts.instanced,
      ", geometry_unknown=", m_counts.dataUnknown, ", mapped_geometry=", m_counts.mappedGeometry,
      ", shape_mismatch=", m_counts.shapeMismatch, ", quad=", m_counts.quads,
      ", dynamic_quad=", m_counts.dynamicQuads, ", default_quad=", m_counts.defaultQuads,
      ", position_checked=", m_counts.positionChecked, ", position_unknown=", m_counts.positionUnknown,
      ", position_quad=", m_counts.positionQuads, ", profile_mismatch=", m_counts.profileMismatch, ", matrix_unknown=", m_counts.matrixUnknown,
      ", below_100=", m_counts.belowThreshold, ", mesh_unavailable=", m_counts.meshUnavailable,
      ", replaced=", m_counts.replaced, ", hidden=", m_counts.hidden,
      ", adaptive_capped=", m_counts.adaptiveCapped, ", cache_bytes=", m_meshBytes,
      ", snapshot_bytes=", m_snapshotBytes->load(std::memory_order_relaxed)));
  }

}
