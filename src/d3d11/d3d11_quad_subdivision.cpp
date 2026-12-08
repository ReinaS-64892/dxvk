#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <new>
#include <string_view>
#include <utility>

#include "d3d11_context_state.h"
#include "d3d11_device.h"
#include "d3d11_quad_analysis.h"
#include "d3d11_quad_subdivision.h"

namespace dxvk {

  namespace {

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

    constexpr std::array<uint32_t, 4> AttributeComponents = { 3, 2, 3, 4 };
    constexpr std::array<uint32_t, 4> AttributeStarts = { 0, 3, 5, 8 };

    bool parseDigest(std::string_view text, Sha1Hash& hash) {
      Sha1Digest bytes;

      if (text.size() != bytes.size() * 2)
        return false;

      for (size_t i = 0; i < bytes.size(); i++) {
        const char* start = text.data() + i * 2;
        auto result = std::from_chars(start, start + 2, bytes[i], 16);

        if (result.ec != std::errc() || result.ptr != start + 2)
          return false;
      }

      hash = Sha1Hash(bytes);
      return true;
    }

    bool parsePair(std::string_view pair, std::array<Sha1Hash, 2>& hashes) {
      auto separator = pair.find(',');
      return separator != pair.npos
          && parseDigest(pair.substr(0, separator), hashes[0])
          && parseDigest(pair.substr(separator + 1), hashes[1]);
    }

    bool parseUint(std::string_view text, uint32_t& value) {
      if (text.empty())
        return false;

      auto result = std::from_chars(text.data(), text.data() + text.size(), value);
      return result.ec == std::errc() && result.ptr == text.data() + text.size();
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


  D3D11QuadSubdivision::D3D11QuadSubdivision(const D3D11Options& options)
  : m_subdivisions(options.quadSubdivision),
    m_cellSize(options.quadSubdivisionCellSize),
    m_maxSubdivisions(options.quadSubdivisionMaxSubdivisions),
    m_meshBudget(m_maxSubdivisions > StandardSubdivisionLimit ? LargeMeshBudget : StandardMeshBudget),
    m_diagnostics(options.quadSubdivisionDiagnostics) {
    std::string_view profiles = options.quadSubdivisionProfiles;

    while (!profiles.empty()) {
      auto end = profiles.find(';');
      auto entry = profiles.substr(0, end);
      profiles = end == entry.npos ? std::string_view() : profiles.substr(end + 1);

      std::array<std::string_view, 6> fields;

      for (size_t i = 0; i + 1 < fields.size(); i++) {
        auto delimiter = entry.find(',');
        fields[i] = entry.substr(0, delimiter);
        entry = delimiter == entry.npos ? std::string_view() : entry.substr(delimiter + 1);
      }

      fields.back() = entry;
      Profile profile;

      if ((!fields[5].empty() && fields[5] != "mapped")
       || !parseDigest(fields[0], profile.vs) || !parseDigest(fields[1], profile.ps)
       || !parseUint(fields[2], profile.slot) || profile.slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT
       || !parseUint(fields[3], profile.byteOffset) || profile.byteOffset % 16u
       || profile.byteOffset > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u - 64u
       || (fields[4] != "rows" && fields[4] != "columns")
       || m_profiles.size() >= MaxProfiles
       || std::any_of(m_profiles.begin(), m_profiles.end(), [&] (const Profile& p) {
            return p.vs == profile.vs && p.ps == profile.ps;
          })) {
        Logger::warn("D3D11 quad subdivision: invalid, duplicate or excess profile, ignoring the profile list");
        m_profiles.clear();
        break;
      }

      profile.columnStorage = fields[4] == "columns";
      profile.mappedBuffers = fields[5] == "mapped";
      m_profiles.push_back(profile);
    }

    m_mappedProfiles = std::any_of(m_profiles.begin(), m_profiles.end(),
      [] (const Profile& p) { return p.mappedBuffers; });

    std::string_view hidden = options.quadSubdivisionHide;
    m_hideAll = hidden == "all";

    while (!m_hideAll && !hidden.empty()) {
      auto end = hidden.find(';');
      auto pair = hidden.substr(0, end);
      std::array<Sha1Hash, 2> hashes;

      if (m_hiddenPairs.size() >= MaxProfiles || !parsePair(pair, hashes)) {
        Logger::warn("D3D11 quad subdivision: invalid or excess hide pairs, hiding disabled");
        m_hiddenPairs.clear();
        break;
      }

      m_hiddenPairs.push_back(hashes);
      hidden = end == hidden.npos ? std::string_view() : hidden.substr(end + 1);
    }

    if (m_hideAll || !m_hiddenPairs.empty())
      Logger::info("D3D11 quad subdivision: hiding matching position quads for diagnostics");

    if (!options.quadSubdivisionCapture.empty()) {
      std::array<Sha1Hash, 2> pair;

      if (!parsePair(options.quadSubdivisionCapture, pair) || options.quadSubdivisionCapturePath.empty()) {
        Logger::warn("D3D11 quad subdivision: capture requires a VS/PS pair and DXVK_QUAD_CAPTURE_PATH");
      } else {
        m_capturePair = pair;
        m_capturePath = options.quadSubdivisionCapturePath;
        m_captureDevice = g_captureDevice.fetch_add(1, std::memory_order_relaxed);
        Logger::info(str::format("D3D11 quad subdivision: capturing VS ", pair[0].toString(),
          ", PS ", pair[1].toString(), " to ", m_capturePath));
      }
    }

    if (options.quadSubdivisionAnalyze) {
      try {
        m_analysis = std::make_unique<D3D11QuadAnalysis>(options.quadSubdivisionAnalysisPath);
        Logger::info("D3D11 quad analysis: background diagnostics enabled");
      } catch (const std::exception& e) {
        Logger::warn(str::format("D3D11 quad analysis: could not start worker: ", e.what()));
      } catch (const DxvkError& e) {
        Logger::warn(str::format("D3D11 quad analysis: could not start worker: ", e.message()));
      }
    }

    if (m_cellSize && m_diagnostics)
      Logger::info(str::format("D3D11 quad subdivision: adaptive cell size ", m_cellSize,
        " m, subdivision limit ", m_maxSubdivisions, ", mesh budget ", m_meshBudget >> 20, " MiB"));

    if ((m_subdivisions || m_cellSize) && m_profiles.empty()) {
      if (m_diagnostics)
        Logger::info("D3D11 quad subdivision: detecting candidates without replacement profiles");
      else
        Logger::warn("D3D11 quad subdivision: no replacement profiles configured");
    }
  }


  D3D11QuadSubdivision::~D3D11QuadSubdivision() {
    if (m_diagnostics && m_counts.candidates)
      logSummary();
  }


  bool D3D11QuadSubdivision::reserveSnapshot(size_t bytes) {
    size_t used = m_snapshotBytes.load(std::memory_order_relaxed);

    do {
      if (bytes > MaxSnapshotBytes - used)
        return false;
    } while (!m_snapshotBytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));

    return true;
  }


  void D3D11QuadSubdivision::updateBuffer(
          D3D11Buffer& buffer, size_t offset, size_t size, const void* data, bool discard) {
    const auto& desc = *buffer.Desc();
    bool constant = desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER;
    constexpr UINT GeometryFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
    constexpr UINT ReadOnlyFlags = GeometryFlags | D3D11_BIND_SHADER_RESOURCE;
    bool immutable = desc.Usage == D3D11_USAGE_IMMUTABLE && !(desc.BindFlags & ~GeometryFlags);
    bool trackedDefault = (m_diagnostics || m_mappedProfiles || m_analysis) && desc.Usage == D3D11_USAGE_DEFAULT
      && desc.ByteWidth <= MaxDefaultGeometryBufferBytes && !(desc.BindFlags & ~ReadOnlyFlags);
    bool geometry = (immutable || trackedDefault) && (desc.BindFlags & GeometryFlags);

    if ((constant ? (m_profiles.empty() && !m_capturePair && !m_analysis) : !geometry) || desc.MiscFlags
     || buffer.m_quadDataExternal.load(std::memory_order_relaxed)) {
      buffer.InvalidateQuadData();
      return;
    }

    uint64_t epoch = m_bufferEpoch.load(std::memory_order_relaxed);

    if (discard || buffer.m_quadDataEpoch != epoch || !data)
      buffer.InvalidateQuadData();

    if (!data || !size || offset > desc.ByteWidth || size > desc.ByteWidth - offset)
      return;

    if (!buffer.m_quadData) {
      if (!reserveSnapshot(desc.ByteWidth))
        return;

      buffer.m_quadData.reset(new (std::nothrow) uint8_t[desc.ByteWidth]);

      if (!buffer.m_quadData) {
        releaseSnapshot(desc.ByteWidth);
        return;
      }
    }

    std::memcpy(buffer.m_quadData.get() + offset, data, size);
    uint32_t begin = uint32_t(offset);
    uint32_t end = uint32_t(offset + size);

    // Preserve adjacent and overlapping writes. For disjoint runs, keep
    // the newest run so unknown bytes can never complete a matrix.
    if (buffer.m_quadKnownEnd && begin <= buffer.m_quadKnownEnd && end >= buffer.m_quadKnownBegin) {
      begin = std::min(begin, buffer.m_quadKnownBegin);
      end = std::max(end, buffer.m_quadKnownEnd);
    }

    buffer.m_quadDataEpoch = epoch;
    buffer.m_quadKnownBegin = begin;
    buffer.m_quadKnownEnd = end;
  }


  void D3D11QuadSubdivision::onMap(D3D11Buffer& buffer, D3D11_MAP type) {
    uint64_t epoch = m_bufferEpoch.load(std::memory_order_relaxed);
    bool previouslyMapped = buffer.m_quadMappedEpoch == epoch;
    buffer.InvalidateQuadData();

    const auto& desc = *buffer.Desc();
    constexpr UINT GeometryFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;

    bool geometry = m_diagnostics && (desc.BindFlags & GeometryFlags) && !(desc.BindFlags & ~GeometryFlags);
    bool constant = (m_capturePair || m_mappedProfiles || m_analysis) && desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER;

    if (desc.Usage == D3D11_USAGE_DYNAMIC && !desc.MiscFlags && (geometry || constant)
     && (type == D3D11_MAP_WRITE_DISCARD || (type == D3D11_MAP_WRITE_NO_OVERWRITE && previouslyMapped)))
      buffer.m_quadPendingMapEpoch = epoch;
  }


  void D3D11QuadSubdivision::onUnmap(D3D11Buffer& buffer) {
    if (buffer.m_quadPendingMapEpoch)
      buffer.m_quadMappedEpoch = std::exchange(buffer.m_quadPendingMapEpoch, 0u);
  }


  D3D11QuadSubdivision::BufferData D3D11QuadSubdivision::mappedBufferData(const D3D11Buffer& buffer) const {
    if (buffer.m_quadMappedEpoch != m_bufferEpoch.load(std::memory_order_relaxed)
     || buffer.m_quadDataExternal.load(std::memory_order_relaxed))
      return { };

    // This host mapping belongs to the application's current buffer slice.
    // The application defines the bytes consumed by its shaders before drawing.
    // Replacement profiles read only the validated matrix range. Other reads
    // from mapped resources are for diagnostics.
    return { static_cast<const uint8_t*>(buffer.GetMapPtr()), buffer.Desc()->ByteWidth };
  }


  D3D11QuadSubdivision::BufferData D3D11QuadSubdivision::bufferData(
          const D3D11Buffer& buffer, uint64_t offset, size_t size) const {
    if (offset < buffer.m_quadKnownBegin || offset >= buffer.m_quadKnownEnd
     || size > buffer.m_quadKnownEnd - offset || buffer.m_quadDataExternal.load(std::memory_order_relaxed))
      return { };

    if ((buffer.Desc()->Usage == D3D11_USAGE_DEFAULT || buffer.Desc()->BindFlags == D3D11_BIND_CONSTANT_BUFFER)
     && buffer.m_quadDataEpoch != m_bufferEpoch.load(std::memory_order_relaxed))
      return { };

    return { buffer.m_quadData.get() + offset, size };
  }


  bool D3D11QuadSubdivision::readQuad(
          Quad& quad, BufferData vertices, uint32_t vertexOffset,
          BufferData indices, uint32_t indexOffset,
          uint32_t indexSize, const VkDrawIndexedIndirectCommand& draw) {
    uint64_t firstByte = uint64_t(indexOffset) + uint64_t(draw.firstIndex) * indexSize;

    if (!indices.contains(firstByte, 6 * indexSize))
      return false;

    std::array<int64_t, 4> cornerIndices = { -1, -1, -1, -1 };

    for (uint32_t i = 0; i < 6; i++) {
      uint32_t index = 0;
      std::memcpy(&index, indices.data + firstByte + i * indexSize, indexSize);

      int64_t vertex = int64_t(index) + draw.vertexOffset;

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

        std::memcpy(&values[AttributeStarts[a]], vertices.data + offset, bytes);
      }

      float x = bitCast<float>(values[0]);
      float y = bitCast<float>(values[1]);
      uint8_t corner = uint8_t(x > 0.0f) | (uint8_t(y > 0.0f) << 1);

      if (!isNear(x, corner & 1 ? 0.5f : -0.5f)
       || !isNear(y, corner & 2 ? 0.5f : -0.5f)
       || !isNear(bitCast<float>(values[2]), 0.0f)
       || (quad.attributes[1].components && (!isNear(bitCast<float>(values[3]), float(corner & 1))
                                         || !isNear(bitCast<float>(values[4]), float(corner >> 1)))))
        return false;

      if (cornerIndices[corner] != -1 && cornerIndices[corner] != vertex)
        return false;

      cornerIndices[corner] = vertex;
      quad.values[corner] = values;
      quad.corners[i] = corner;
    }

    if (std::find(cornerIndices.begin(), cornerIndices.end(), -1) != cornerIndices.end())
      return false;

    // Normals and tangents must be constant. Preserve their bit patterns.
    for (uint32_t i = 5; i < quad.values[0].size(); i++) {
      if (!std::isfinite(bitCast<float>(quad.values[0][i])))
        return false;

      for (uint32_t corner = 1; corner < 4; corner++) {
        if (quad.values[corner][i] != quad.values[0][i])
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


  double D3D11QuadSubdivision::worldScale(const float (&matrix)[16], bool columnStorage) {
    auto at = [&] (size_t row, size_t column) -> double {
      return matrix[columnStorage ? 4 * column + row : 4 * row + column];
    };

    if (!std::all_of(std::begin(matrix), std::end(matrix), [] (float value) { return std::isfinite(value); })
     || at(3, 0) != 0 || at(3, 1) != 0 || at(3, 2) != 0 || at(3, 3) != 1)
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
    return m_analysis ? m_analysis->retainCode(bytecode, size) : nullptr;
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
    if (!m_analysis)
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
          const D3D11ContextState& state, const VkDrawIndexedIndirectCommand& draw) {
    const auto* layout = state.ia.inputLayout.ptr();
    const auto& ib = state.ia.indexBuffer;

    if (!layout || layout->quadPositionAttribute >= layout->GetAttributeCount() || !ib.buffer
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

    bool hide = m_hideAll;

    if (!hide && !m_hiddenPairs.empty()) {
      std::array pair = { state.vs->quadDigest, state.ps->quadDigest };
      hide = std::find(m_hiddenPairs.begin(), m_hiddenPairs.end(), pair) != m_hiddenPairs.end();
    }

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


  D3D11QuadSubdivision::DrawResult D3D11QuadSubdivision::prepareDraw(
          D3D11Device& device, const D3D11ContextState& state,
          const VkDrawIndexedIndirectCommand& draw, bool statisticsActive) {
    if (draw.indexCount != 6)
      return { };

    count(&Counters::candidates);

    auto unsupported = [&] (uint64_t Counters::*reason) {
      count(reason);
      return DrawResult();
    };

    if (draw.instanceCount != 1 || draw.firstInstance != 0) {
      count(&Counters::instanced);
      return { };
    }

    const auto& ia = state.ia;

    if (ia.primitiveTopology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
     || !state.vs || !state.ps || state.hs || state.ds || state.gs
     || statisticsActive || state.om.minUav < state.om.maxUav
     || state.instances[D3D11ShaderType::eVertex].instanceCount
     || state.instances[D3D11ShaderType::ePixel].instanceCount
     || std::any_of(state.so.targets.begin(), state.so.targets.end(), [] (const auto& target) { return target.buffer != nullptr; })
     || (state.rs.state && state.rs.state->Desc().FillMode != D3D11_FILL_SOLID))
      return unsupported(&Counters::unsupported);

    if (m_diagnostics && probePositions(state, draw)) {
      count(&Counters::hidden);
      return { { }, true };
    }

    auto* layout = ia.inputLayout.ptr();
    const auto& ib = ia.indexBuffer;

    if (!layout || layout->GetBindingCount() != 1u || !ib.buffer
     || layout->quadSignature != state.vs->quadSignature
     || (ib.format != DXGI_FORMAT_R16_UINT && ib.format != DXGI_FORMAT_R32_UINT))
      return unsupported(&Counters::layoutUnsupported);

    const auto& vs = state.vs->quadDigest;
    const auto& ps = state.ps->quadDigest;
    auto profile = std::find_if(m_profiles.begin(), m_profiles.end(), [&] (const Profile& p) {
      return p.vs == vs && p.ps == ps;
    });

    if (profile == m_profiles.end() && !m_diagnostics && !m_analysis)
      return { };

    auto binding = layout->GetInput(layout->GetAttributeCount()).binding();
    const auto& vb = ia.vertexBuffers[binding.binding];

    if (binding.inputRate != VK_VERTEX_INPUT_RATE_VERTEX || !vb.buffer
     || !vb.stride || vb.stride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
      return unsupported(&Counters::layoutUnsupported);

    Quad quad;
    quad.stride = vb.stride;

    for (uint32_t i = 0; i < layout->GetAttributeCount(); i++) {
      auto semantic = layout->quadAttributes[i];

      if (semantic == D3D11QuadAttribute::Unsupported)
        return unsupported(&Counters::attributesUnsupported);

      size_t a = size_t(semantic) - 1;
      auto attr = layout->GetInput(i).attribute();
      uint32_t extent = attr.offset + AttributeComponents[a] * sizeof(float);

      if (quad.attributes[a].components || attr.binding != binding.binding || extent > vb.stride)
        return unsupported(&Counters::attributesUnsupported);

      for (const auto& existing : quad.attributes) {
        if (existing.components && attr.offset < existing.offset + existing.components * sizeof(float)
         && existing.offset < extent)
          return unsupported(&Counters::attributesUnsupported);
      }

      quad.attributes[a] = { attr.offset, AttributeComponents[a] };
    }

    if (!quad.attributes[0].components || !quad.attributes[1].components)
      return unsupported(&Counters::attributesUnsupported);

    auto vertices = bufferData(*vb.buffer.ptr(), 0, vb.buffer->Desc()->ByteWidth);
    auto indices = bufferData(*ib.buffer.ptr(), 0, ib.buffer->Desc()->ByteWidth);

    bool mapped = !vertices.data || !indices.data;

    if (!vertices.data)
      vertices = mappedBufferData(*vb.buffer.ptr());

    if (!indices.data)
      indices = mappedBufferData(*ib.buffer.ptr());

    if (!vertices.data || !indices.data) {
      if (m_diagnostics && !m_counts.dataUnknown)
        Logger::info(str::format("D3D11 quad subdivision: first candidate with unknown geometry, VS ", vs.toString(),
          ", PS ", ps.toString(), ", VB usage ", uint32_t(vb.buffer->Desc()->Usage),
          ", IB usage ", uint32_t(ib.buffer->Desc()->Usage)));

      count(&Counters::dataUnknown);
      return { };
    }

    if (mapped)
      count(&Counters::mappedGeometry);

    if (!readQuad(quad, vertices, vb.offset, indices, ib.offset,
                  ib.format == DXGI_FORMAT_R16_UINT ? 2u : 4u, draw)) {
      count(&Counters::shapeMismatch);
      return { };
    }

    count(&Counters::quads);

    if (m_diagnostics)
      reportQuad(state, binding.binding, mapped, false);

    if (mapped) {
      count(&Counters::dynamicQuads);
      return { };
    }

    analyzeConstants(state);

    if (vb.buffer->Desc()->Usage != D3D11_USAGE_IMMUTABLE
     || ib.buffer->Desc()->Usage != D3D11_USAGE_IMMUTABLE) {
      count(&Counters::defaultQuads);

      if (profile == m_profiles.end() || !profile->mappedBuffers)
        return { };
    }

    if (profile == m_profiles.end()) {
      count(&Counters::profileMismatch);
      return { };
    }

    const auto& cbv = state.cbv[D3D11ShaderType::eVertex].buffers[profile->slot];
    uint64_t cbBase = uint64_t(cbv.constantOffset) * 16u;
    uint64_t cbBytes = uint64_t(cbv.constantBound) * 16u;
    uint64_t offset = cbBase + profile->byteOffset;
    float matrix[16];

    if (!cbv.buffer || cbv.buffer->Desc()->BindFlags != D3D11_BIND_CONSTANT_BUFFER
     || profile->byteOffset + sizeof(matrix) > cbBytes) {
      count(&Counters::matrixUnknown);
      return { };
    }

    auto bytes = bufferData(*cbv.buffer.ptr(), offset, sizeof(matrix));
    bool mappedMatrix = false;

    if (!bytes.data && profile->mappedBuffers) {
      auto buffer = mappedBufferData(*cbv.buffer.ptr());

      if (buffer.data && buffer.contains(offset, sizeof(matrix))) {
        bytes = { buffer.data + offset, sizeof(matrix) };
        mappedMatrix = true;
      }
    }

    if (!bytes.data) {
      count(&Counters::matrixUnknown);
      return { };
    }

    std::memcpy(matrix, bytes.data, sizeof(matrix));
    double scale = worldScale(matrix, profile->columnStorage);

    if (scale < 0) {
      count(&Counters::matrixUnknown);
      return { };
    }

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

      if (m_diagnostics && !m_counts.replaced)
        Logger::info(str::format("D3D11 quad subdivision: first replacement, VS ", vs.toString(),
          ", PS ", ps.toString(), ", b", profile->slot, ", binding bytes [", cbBase, ", ", cbBase + cbBytes,
          "), matrix byte offset ", offset, ", scale ", scale, ", subdivisions ", subdivisions,
          ", mapped matrix ", mappedMatrix, ", longest grid side ", scale / subdivisions, " m"));

      count(&Counters::replaced);
      mesh.slot = binding.binding;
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
      ", snapshot_bytes=", m_snapshotBytes.load(std::memory_order_relaxed)));
  }

}
