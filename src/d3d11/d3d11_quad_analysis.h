#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "../util/sha1/sha1_util.h"
#include "../util/thread.h"
#include "d3d11_quad_profiles.h"
#include "d3d11_quad_plane_probe.h"

namespace dxvk {

  struct D3D11QuadShaderCode {
    D3D11QuadShaderCode(const std::shared_ptr<std::atomic<size_t>>& budget,
                        const uint8_t* bytes, size_t size);
    ~D3D11QuadShaderCode();

    std::shared_ptr<std::atomic<size_t>> budget;
    std::vector<uint8_t> bytes;
  };

  class D3D11QuadAnalysis {

  public:

    using Code = std::shared_ptr<const D3D11QuadShaderCode>;
    using Pair = D3D11QuadPair;
    using Constants = std::array<std::vector<float>, 14>;
    static constexpr size_t MaxConstants = 1024; // Bytes per binding and sample.

    struct Candidate {
      Pair shaders;
      std::array<Code, 2> code;
      std::chrono::steady_clock::time_point nextSample = { };
      std::atomic<bool> complete = { false };
      bool reported = false;
    };

    D3D11QuadAnalysis(std::string path, bool verifiedOnly, bool managed,
                       std::shared_ptr<std::atomic<size_t>> codeBudget);
    ~D3D11QuadAnalysis();

    Code retainCode(const void* bytecode, size_t size);
    const auto& codeBudget() const { return m_budget; }

    // Callers on the immediate context are serialized. No worker lock is
    // required to look up candidates or decide when to collect a sample.
    std::shared_ptr<Candidate> beginSample(const Pair& shaders, const Code& vs, const Code& ps);
    void submit(std::shared_ptr<Candidate> candidate, Constants constants);
    void submitPlane(D3D11QuadPlaneDraw draw, const Pair& shaders, uint32_t slot, uint32_t byteOffset,
                     const std::optional<std::array<float, 16>>& model);
    std::shared_ptr<const D3D11QuadLiveProfiles> liveProfiles(uint64_t* revision = nullptr);

  private:

    struct PlaneJob {
      D3D11QuadPlaneDraw draw;
      Pair shaders;
      std::optional<std::array<float, 16>> model;
      uint32_t slot;
      uint32_t byteOffset;
    };

    struct Job {
      std::shared_ptr<Candidate> candidate;
      Constants constants;
      std::optional<PlaneJob> plane;
    };

    struct VertexResult {
      Sha1Hash hash;
      uint32_t slot = ~0u;
      uint32_t firstRegister = 0;
      bool affine = false;
    };

    std::optional<D3D11QuadProfileDirectory> m_directories;
    bool m_verifiedOnly;
    std::shared_ptr<const D3D11QuadLiveProfiles> m_liveProfiles;
    std::atomic<uint64_t> m_profileRevision = { 0 };
    bool m_directoryError = false;
    std::shared_ptr<std::atomic<size_t>> m_budget;
    std::vector<std::shared_ptr<Candidate>> m_candidates;
    std::chrono::steady_clock::time_point m_nextSample = { };
    std::vector<VertexResult> m_vertexResults;
    size_t m_profileCount = 0;
    uint64_t m_planeChecks = 0;
    uint64_t m_unavailablePlanes = 0;
    uint64_t m_primitiveMatches = 0;
    std::unordered_set<std::string> m_reportedPlanes;
    std::atomic<uint64_t> m_unretainedShaders = { 0u };
    uint64_t m_droppedSamples = 0;
    uint64_t m_checkedSamples = 0;

    dxvk::mutex m_mutex;
    dxvk::condition_variable m_ready;
    std::deque<Job> m_jobs;
    bool m_stopping = false;
    dxvk::thread m_worker;

    void run();
    void enqueue(Job job);
    void analyze(const Job& job);
    void analyzePlane(const PlaneJob& job);
    void reloadProfiles();

  };

}
