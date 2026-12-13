#include "../util/util_math.h"
#include "../util/util_string.h"

#include "d3d11_options.h"

namespace dxvk {
  
  static bool IsAPITracingDXGI() {
#ifdef _WIN32
    return !!::GetModuleHandle("dxgitrace.dll");
#else
    return false;
#endif
  }

  D3D11Options::D3D11Options(const Config& config) {
    this->forceComputeLdsBarriers = config.getOption<bool>("d3d11.forceComputeLdsBarriers", false);
    this->forceComputeUavBarriers = config.getOption<bool>("d3d11.forceComputeUavBarriers", false);
    this->relaxedBarriers       = config.getOption<bool>("d3d11.relaxedBarriers", false);
    this->relaxedGraphicsBarriers = config.getOption<bool>("d3d11.relaxedGraphicsBarriers", false);
    this->maxTessFactor         = config.getOption<int32_t>("d3d11.maxTessFactor", 0);
    this->samplerAnisotropy     = config.getOption<int32_t>("d3d11.samplerAnisotropy", -1);
    this->samplerLodBias        = config.getOption<float>("d3d11.samplerLodBias", 0.0f);
    this->clampNegativeLodBias  = config.getOption<bool>("d3d11.clampNegativeLodBias", false);
    this->forceSampleRateShading = config.getOption<bool>("d3d11.forceSampleRateShading", false);
    this->disableMsaa           = config.getOption<bool>("d3d11.disableMsaa", false);
    this->enableContextLock     = config.getOption<bool>("d3d11.enableContextLock", false);
    this->deferSurfaceCreation  = config.getOption<bool>("dxgi.deferSurfaceCreation", false);
    this->maxFrameLatency       = config.getOption<int32_t>("dxgi.maxFrameLatency", 0);
    this->exposeDriverCommandLists = config.getOption<bool>("d3d11.exposeDriverCommandLists", true);
    this->reproducibleCommandStream = config.getOption<bool>("d3d11.reproducibleCommandStream", false);
    this->disableDirectImageMapping = config.getOption<bool>("d3d11.disableDirectImageMapping", false);
    this->ignoreExplicitFlush   = config.getOption<bool>("d3d11.ignoreExplicitFlush", false);

    auto subdivisions = config.getOption<std::string>("d3d11.quadSubdivision", "0");

    this->quadSubdivisionDistance = subdivisions == "distance";

    if (subdivisions == "1m")
      this->quadSubdivisionCellSize = 1;
    else if (subdivisions == "10m")
      this->quadSubdivisionCellSize = 10;
    else if (subdivisions == "32")
      this->quadSubdivision = 32;
    else if (subdivisions == "128")
      this->quadSubdivision = 128;

    if (this->quadSubdivisionCellSize) {
      constexpr int32_t maxLimit = 2048;
      int32_t defaultLimit = this->quadSubdivisionCellSize == 1 ? maxLimit : 512;
      auto limit = config.getOption<int32_t>("d3d11.quadSubdivisionMaxSubdivisions", defaultLimit);

      if (limit < 1 || limit > maxLimit) {
        Logger::warn("D3D11: quadSubdivisionMaxSubdivisions expects a value from 1 to 2048, using the mode default");
        limit = defaultLimit;
      }

      this->quadSubdivisionMaxSubdivisions = uint32_t(limit);
    }

    if (this->quadSubdivision || this->quadSubdivisionCellSize || this->quadSubdivisionDistance) {
      this->quadSubdivisionDiagnostics = config.getOption<bool>("d3d11.quadSubdivisionDiagnostics", false);

      if (this->quadSubdivisionDiagnostics) {
        this->quadSubdivisionHide = config.getOption<std::string>("d3d11.quadSubdivisionHide", "");
        this->quadSubdivisionCapture = config.getOption<std::string>("d3d11.quadSubdivisionCapture", "");

        if (!this->quadSubdivisionCapture.empty())
          this->quadSubdivisionCapturePath = env::getEnvVar("DXVK_QUAD_CAPTURE_PATH");
      }
    } else if (subdivisions != "0") {
      Logger::warn("D3D11: quadSubdivision expects 0, 32, 128, 10m, 1m or distance");
    }

    this->quadSubdivisionAnalysisPath = env::getEnvVar("DXVK_QUAD_ANALYSIS_PATH");
    auto analysis = str::tolower(config.getOption<std::string>("d3d11.quadSubdivisionAnalyze", ""));
    if (analysis.empty())
      analysis = config.getOption<bool>("d3d11.quadSubdivisionAnalyzePlanes", false) ? "full" : "off";

    auto analysisOverride = env::getEnvVar("DXVK_QS_ANALYSIS");
    if (analysisOverride == "0")
      analysis = "off";
    else if (analysisOverride == "1" && analysis != "full" && analysis != "true")
      analysis = "primitive";
    else if (!analysisOverride.empty() && analysisOverride != "1")
      Logger::warn("D3D11: DXVK_QS_ANALYSIS expects 0 or 1");

    this->quadSubdivisionAnalyzeFull = analysis == "full" || analysis == "true";
    this->quadSubdivisionAnalyze = this->quadSubdivisionAnalyzeFull || analysis == "primitive";
    if (!this->quadSubdivisionAnalyze && analysis != "off" && analysis != "false")
      Logger::warn("D3D11: quadSubdivisionAnalyze expects off, primitive or full");

    // Clamp LOD bias so that people don't abuse this in unintended ways
    this->samplerLodBias = dxvk::fclamp(this->samplerLodBias, -2.0f, 1.0f);

    auto cachedDynamicResources = config.getOption<std::string>("d3d11.cachedDynamicResources", std::string());

    if (IsAPITracingDXGI()) {
      // apitrace reads back all mapped resources on the CPU, so
      // allocating everything in cached memory is necessary to
      // achieve acceptable performance
      this->cachedDynamicResources = ~0u;
    } else {
      this->cachedDynamicResources = 0u;

      for (char c : cachedDynamicResources) {
        switch (c) {
          case 'c': this->cachedDynamicResources |= D3D11_BIND_CONSTANT_BUFFER;   break;
          case 'v': this->cachedDynamicResources |= D3D11_BIND_VERTEX_BUFFER;     break;
          case 'i': this->cachedDynamicResources |= D3D11_BIND_INDEX_BUFFER;      break;
          case 'r': this->cachedDynamicResources |= D3D11_BIND_SHADER_RESOURCE;   break;
          case 'a': this->cachedDynamicResources  = ~0u;                          break;
          default:  Logger::warn(str::format("Unknown flag for d3d11.cachedDynamicResources option: ", c));
        }
      }
    }

    // Shader dump path is only available via an environment variable
    this->shaderDumpPath = env::getEnvVar("DXVK_SHADER_DUMP_PATH");
  }
  
}
