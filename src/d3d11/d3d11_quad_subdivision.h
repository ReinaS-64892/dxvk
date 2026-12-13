#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <memory>
#include <vector>

#include "../dxvk/dxvk_buffer.h"
#include "../util/sha1/sha1_util.h"
#include "../util/sync/sync_signal.h"
#include "d3d11_quad_profiles.h"
#include "d3d11_quad_plane_probe.h"

namespace dxvk {

  class D3D11QuadAnalysis;
  struct D3D11QuadShaderCode;
  class D3D11Buffer;
  class D3D11Device;
  struct D3D11Options;
  struct D3D11ContextState;

  enum class D3D11QuadAttribute : uint8_t {
    Unsupported,
    Position,
    Texcoord,
    Normal,
    Tangent,
  };

  class D3D11QuadSubdivision {

  public:

    struct Mesh {
      struct VertexStream {
        uint32_t slot;
        uint32_t stride;
        VkDeviceSize offset;
        VkDeviceSize length;
      };

      DxvkBufferSlice vertices;
      DxvkBufferSlice indices;
      VkIndexType indexType = VK_INDEX_TYPE_UINT16;
      uint32_t indexCount = 0;
      uint32_t slot = 0;
      std::shared_ptr<const std::vector<VertexStream>> streams = nullptr;
      bool manualInputTooFine = false;
      bool modelOrigin = false;
    };

    struct DrawResult {
      Mesh mesh;
      bool hidden = false;
    };

    struct ReadbackCopy {
      Rc<DxvkBuffer> source;
      Rc<DxvkBuffer> staging;
      Rc<sync::Fence> ready;
      uint32_t offset;
      uint32_t size;
    };

    D3D11QuadSubdivision(const D3D11Options& options, const D3D11QuadSubdivision* previous);
    ~D3D11QuadSubdivision();

    bool hasLiveProfiles() const { return m_liveDirectories; }

    void setFullAnalysis(bool full) {
      m_analyzeFull.store(full, std::memory_order_relaxed);
    }

    unsigned analysisMode() const {
      return analyzesPlanes() ? (m_analyzeFull.load(std::memory_order_relaxed) ? 2u : 1u) : 0u;
    }

    bool enabled() const {
      return m_analysis || m_distance;
    }

    void updateBuffer(D3D11Buffer& buffer, size_t offset, size_t size,
                      const void* data, bool discard);

    void invalidateTrackedBuffers();

    bool observesMappedBuffers() const {
      return m_diagnostics || m_liveDirectories || analyzesPlanes();
    }

    void onMap(D3D11Buffer& buffer, D3D11_MAP type);
    void onUnmap(D3D11Buffer& buffer);

    void captureShader(VkShaderStageFlagBits stage, const Sha1Hash& digest,
                       const void* bytecode, size_t size);

    std::shared_ptr<const D3D11QuadShaderCode> retainAnalysisCode(const void* bytecode, size_t size);

    bool inspectPlane(const D3D11ContextState& state, const VkDrawIndexedIndirectCommand& draw,
                      bool indexed, bool statisticsActive);

    bool analyzesPlanes() const {
      return m_analyze && m_analysis;
    }

    DrawResult prepareDraw(D3D11Device& device, const D3D11ContextState& state,
                           const VkDrawIndexedIndirectCommand& draw, bool statisticsActive, bool indexed,
                           std::vector<ReadbackCopy>& readbacks);

  private:

    struct DistanceWorker;
    using Profile = D3D11QuadProfile;

    struct BufferData {
      const uint8_t* data = nullptr;
      size_t size = 0;
      size_t first = 0;

      bool contains(uint64_t offset, size_t length) const {
        return offset >= first && offset <= size && length <= size - offset;
      }
    };

    struct Readback {
      uint64_t cookie;
      uint64_t revision;
      uint64_t epoch;
      uint32_t offset;
      uint32_t size;
      Rc<DxvkBuffer> staging;
      Rc<sync::Fence> ready;
    };

    std::vector<std::shared_ptr<Readback>> m_readbacks;
    bool m_reportedReadback = false;

    D3D11QuadPlaneDraw::Snapshot readbackBuffer(const Rc<DxvkDevice>& device,
      const D3D11Buffer& buffer, uint64_t begin, uint64_t end,
      std::vector<ReadbackCopy>& copies, bool& pending);

    struct Attribute {
      uint32_t offset = 0;
      uint32_t components = 0;

      bool operator == (const Attribute& other) const {
        return offset == other.offset && components == other.components;
      }
    };

    struct Quad {
      uint32_t stride = 0;
      std::array<Attribute, 4> attributes = { };
      std::array<std::array<uint32_t, 12>, 4> values = { };
      std::array<uint8_t, 6> corners = { };

      bool operator == (const Quad& other) const {
        return stride == other.stride && attributes == other.attributes
            && values == other.values && corners == other.corners;
      }
    };

    struct CachedMesh {
      Quad quad;
      uint32_t subdivisions;
      Mesh mesh;
    };

    struct Counters {
      uint64_t candidates = 0;
      uint64_t unsupported = 0;
      uint64_t layoutUnsupported = 0;
      uint64_t attributesUnsupported = 0;
      uint64_t instanced = 0;
      uint64_t dataUnknown = 0;
      uint64_t shapeMismatch = 0;
      uint64_t quads = 0;
      uint64_t dynamicQuads = 0;
      uint64_t mappedGeometry = 0;
      uint64_t defaultQuads = 0;
      uint64_t positionChecked = 0;
      uint64_t positionUnknown = 0;
      uint64_t positionQuads = 0;
      uint64_t profileMismatch = 0;
      uint64_t matrixUnknown = 0;
      uint64_t belowThreshold = 0;
      uint64_t meshUnavailable = 0;
      uint64_t adaptiveCapped = 0;
      uint64_t replaced = 0;
      uint64_t hidden = 0;
    };

    uint32_t m_subdivisions;
    uint32_t m_cellSize;
    uint32_t m_maxSubdivisions;
    size_t m_meshBudget;
    bool m_diagnostics;
    bool m_liveDirectories;
    bool m_analyze;
    std::atomic<bool> m_analyzeFull;
    bool m_hideAll = false;
    std::vector<std::array<Sha1Hash, 2>> m_hiddenPairs;
    std::optional<std::array<Sha1Hash, 2>> m_capturePair;
    std::string m_capturePath;
    std::array<std::once_flag, 2> m_captureShaders;
    std::chrono::steady_clock::time_point m_nextCapture = { };
    uint32_t m_captureDevice = 0;
    uint64_t m_captureSamples = 0;
    std::vector<std::pair<D3D11QuadPair, bool>> m_reportedDistancePairs;
    std::vector<std::pair<D3D11QuadPair, std::string_view>> m_reportedDistanceSkips;
    std::unique_ptr<D3D11QuadAnalysis> m_analysis;
    std::shared_ptr<const D3D11QuadLiveProfiles> m_liveProfiles;
    std::vector<uint32_t> m_planarDrawCounts;
    std::vector<uint32_t> m_trianglePatchDrawCounts;
    std::vector<uint32_t> m_hiddenDrawCounts;
    uint64_t m_liveProfileRevision = 0;
    bool m_reportedHiddenPlane = false;
    bool m_hasStagedTargets = false;
    std::vector<D3D11QuadPair> m_reportedStagedTargets;
    std::unique_ptr<DistanceWorker> m_distance;
    struct ReportedQuad {
      Sha1Hash vs;
      Sha1Hash ps;
      bool mapped;
      bool positionOnly;
    };

    std::vector<ReportedQuad> m_reportedPairs;
    std::shared_ptr<std::atomic<size_t>> m_snapshotBytes;
    uint64_t m_activationId;
    std::shared_ptr<std::atomic<uint64_t>> m_bufferEpoch;
    std::vector<CachedMesh> m_meshes;
    size_t m_meshBytes = 0;
    Counters m_counts;

    using PlaneKey = std::array<uint64_t, 8>;
    struct HiddenDraw {
      std::array<uint64_t, 12> key = { };
      D3D11QuadPair shaders = { Sha1Digest(), Sha1Digest() };
      bool hide = false;
    };
    std::array<HiddenDraw, 64> m_hiddenDraws = { };
    std::array<std::pair<PlaneKey, std::chrono::steady_clock::time_point>, 256> m_planeHistory = { };
    uint64_t m_planeAttempts = 0;
    uint64_t m_planeMissingGeometry = 0;
    uint64_t m_planeMissingTransform = 0;
    uint64_t m_primitiveAttempts = 0;
    uint64_t m_primitiveMissingGeometry = 0;
    std::chrono::steady_clock::time_point m_nextPlaneSample = { };
    std::chrono::steady_clock::time_point m_nextLocalPlaneSample = { };
    std::array<std::chrono::steady_clock::time_point, 2> m_nextPrimitiveSample = { };

    std::shared_ptr<uint8_t[]> allocateSnapshot(size_t bytes);
    D3D11QuadPlaneDraw::Snapshot planeSnapshot(const D3D11Buffer& buffer, uint64_t offset, size_t size);
    bool readPrimitivePositions(const D3D11Buffer& vb, const D3D11Buffer* ib,
                                const D3D11QuadPlaneDraw& draw, void* positions) const;
    void refreshLiveProfiles();
    bool matchPlaneDraw(const D3D11QuadPlaneDraw& draw, const D3D11Buffer& vb, const D3D11Buffer* ib,
                        const D3D11QuadPair& shaders, bool verified);

    bool tracksVerifiedDistanceGeometry() const {
      return m_distance && m_liveDirectories;
    }

    BufferData bufferData(const D3D11Buffer& buffer, uint64_t offset, size_t size) const;

    BufferData mappedBufferData(const D3D11Buffer& buffer) const;

    void captureConstants(const D3D11ContextState& state);
    void analyzeConstants(const D3D11ContextState& state);
    bool writeCapture(const std::string& filename, const void* data, size_t bytes) const;

    bool probePositions(const D3D11ContextState& state, const VkDrawIndexedIndirectCommand& draw, bool hide);

    void reportQuad(const D3D11ContextState& state, uint32_t slot,
                    bool mapped, bool positionOnly, bool hidden = false);

    static bool readQuad(Quad& quad,
                         BufferData vertices, uint32_t vertexOffset,
                         BufferData indices, uint32_t indexOffset,
                         uint32_t indexSize, const VkDrawIndexedIndirectCommand& draw, bool distance = false);

    static double worldScale(const std::array<float, 16>& matrix);

    Mesh getMesh(D3D11Device& device, const Quad& quad, uint32_t subdivisions);

    void count(uint64_t Counters::*counter);
    void logSummary() const;

  };

}
