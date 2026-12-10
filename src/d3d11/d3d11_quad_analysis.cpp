#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>

#include <dxbc/dxbc_container.h>
#include <dxbc/dxbc_parser.h>
#include <dxbc/dxbc_signature.h>

#include "../util/log/log.h"
#include "../util/util_env.h"
#include "../util/util_string.h"

#include "d3d11_quad_analysis.h"
#include "d3d11_quad_transform.h"

namespace dxvk {

  namespace {

    using namespace dxbc_spv::dxbc;
    using dxbc_spv::util::Component;

    constexpr size_t ShaderBudget = 64u << 20;
    constexpr size_t ShaderSizeLimit = 128u << 10;
    constexpr size_t CandidateLimit = 256;
    constexpr size_t QueueLimit = 16;
    constexpr size_t RegisterLimit = 32;
    constexpr size_t InstructionLimit = 4096;
    constexpr size_t TransformGapLimit = 32;
    constexpr uint8_t IdentitySwizzle = 0xe4u;

    bool direct(const Operand& op, RegisterType type, uint32_t dimensions) {
      if (op.getRegisterType() != type || op.getIndexDimensions() != dimensions)
        return false;

      for (uint32_t i = 0; i < dimensions; i++) {
        if (op.getIndexType(i) != IndexType::eImm32)
          return false;
      }

      return true;
    }


    bool fullRegister(const Operand& op, RegisterType type, uint32_t index) {
      return direct(op, type, 1u) && op.getIndex(0) == index && uint8_t(op.getWriteMask()) == 0xf;
    }


    bool fullSource(const Operand& op, RegisterType type, uint32_t index) {
      return direct(op, type, 1u) && op.getIndex(0) == index && !op.getModifiers()
          && uint8_t(op.getSwizzle()) == IdentitySwizzle;
    }


    bool componentSource(const Operand& op, RegisterType type, uint32_t index, Component c) {
      return direct(op, type, 1u) && op.getIndex(0) == index && !op.getModifiers()
          && op.getSwizzle() == Swizzle(c);
    }


    bool constantVector(const Operand& op, uint8_t swizzleMask) {
      return direct(op, RegisterType::eCbv, 2u) && !op.getModifiers()
          && (uint8_t(op.getSwizzle()) & swizzleMask) == (IdentitySwizzle & swizzleMask);
    }


    bool operation(const Instruction& instruction, OpCode code, uint32_t sources) {
      auto token = instruction.getOpToken();
      return token.getOpCode() == code && !token.isSaturated()
          && instruction.getDstCount() == 1u && instruction.getSrcCount() == sources;
    }


    // Match one vector-by-scalar term, in either source-operand order.
    const Operand* matrixVector(const Instruction& instruction, RegisterType type, uint32_t input,
            Component c, uint8_t swizzleMask) {
      for (uint32_t i = 0; i < 2; i++) {
        if (componentSource(instruction.getSrc(i), type, input, c)
         && constantVector(instruction.getSrc(1u - i), swizzleMask))
          return &instruction.getSrc(1u - i);
      }

      return nullptr;
    }


    struct Matrix {
      uint32_t slot;
      uint32_t firstRegister;
      uint32_t output;
      bool usesInputW;
    };


    std::optional<Matrix> multiplyMatrix(
            const Instruction* ops, RegisterType type, uint32_t input, bool implicitW, bool xyzOnly = false) {
      if (!operation(ops[0], OpCode::eMul, 2)
       || !operation(ops[1], OpCode::eMad, 3) || !operation(ops[2], OpCode::eMad, 3))
        return { };

      uint32_t temporary = ops[0].getDst(0).getIndex(0);
      uint8_t swizzleMask = xyzOnly ? 0x3f : 0xff;
      uint8_t writeMask = xyzOnly ? 0x7 : 0xf;
      auto destination = [writeMask] (const Operand& op, RegisterType reg, uint32_t index) {
        return direct(op, reg, 1u) && op.getIndex(0) == index
            && (uint8_t(op.getWriteMask()) & writeMask) == writeMask && !op.getModifiers();
      };
      auto accumulator = [temporary, swizzleMask] (const Operand& op) {
        return direct(op, RegisterType::eTemp, 1u) && op.getIndex(0) == temporary && !op.getModifiers()
            && (uint8_t(op.getSwizzle()) & swizzleMask) == (IdentitySwizzle & swizzleMask);
      };

      if ((type == RegisterType::eTemp && input == temporary)
       || !destination(ops[0].getDst(0), RegisterType::eTemp, temporary)
       || !destination(ops[1].getDst(0), RegisterType::eTemp, temporary)
       || !destination(ops[2].getDst(0), RegisterType::eTemp, temporary)
       || !accumulator(ops[1].getSrc(2)) || !accumulator(ops[2].getSrc(2)))
        return { };

      std::array<const Operand*, 3> columns = { };
      for (size_t i = 0; i < columns.size(); i++) {
        for (size_t axis = 0; axis < columns.size(); axis++) {
          if (auto column = matrixVector(ops[i], type, input, Component(axis), swizzleMask)) {
            if (columns[axis])
              return { };
            columns[axis] = column;
            break;
          }
        }
      }

      auto [x, y, z] = columns;

      if (!x || !y || !z || x->getIndex(1) > 4092u)
        return { };

      uint32_t slot = x->getIndex(0);
      uint32_t first = x->getIndex(1);

      if (y->getIndex(0) != slot || y->getIndex(1) != first + 1u
       || z->getIndex(0) != slot || z->getIndex(1) != first + 2u)
        return { };

      const Operand* w = nullptr;

      if (implicitW && operation(ops[3], OpCode::eAdd, 2)) {
        for (uint32_t i = 0; i < 2; i++) {
          if (accumulator(ops[3].getSrc(i)) && constantVector(ops[3].getSrc(1u - i), swizzleMask))
            w = &ops[3].getSrc(1u - i);
        }
      } else if (operation(ops[3], OpCode::eMad, 3)
              && accumulator(ops[3].getSrc(2))) {
        w = matrixVector(ops[3], type, input, Component::eW, swizzleMask);
      }

      if (!w || w->getIndex(0) != slot || w->getIndex(1) != first + 3u)
        return { };

      const auto& dst = ops[3].getDst(0);
      uint32_t output = dst.getIndex(0);

      if (!destination(dst, RegisterType::eTemp, output)
       && !destination(dst, RegisterType::eOutput, output))
        return { };

      return Matrix { slot, first, output, ops[3].getOpToken().getOpCode() == OpCode::eMad };
    }


    bool writes(const Instruction& instruction, RegisterType type, uint32_t index) {
      for (uint32_t i = 0; i < instruction.getDstCount(); i++) {
        const auto& op = instruction.getDst(i);

        if (direct(op, type, 1u) && op.getIndex(0) == index)
          return true;
      }

      return false;
    }


    // Recognize a model transform followed by a separate transform which
    // actually produces SV_Position. Merely finding four registers is
    // insufficient: view and projection data can also be bound as constants.
    std::optional<D3D11QuadTransform> findModelMatrix(
            const std::vector<Instruction>& ops, uint32_t position, uint32_t clip) {
      std::optional<D3D11QuadTransform> result;

      for (size_t i = 0; i + 7 < ops.size(); i++) {
        auto model = multiplyMatrix(&ops[i], RegisterType::eInput, position, true);

        if (!model || !fullRegister(ops[i+3].getDst(0), RegisterType::eTemp, model->output))
          continue;

        for (size_t j = i + 4; j + 3 < ops.size() && j < i + TransformGapLimit; j++) {
          auto projection = multiplyMatrix(&ops[j], RegisterType::eTemp, model->output, false);

          if (projection && (projection->slot != model->slot
           || projection->firstRegister >= model->firstRegister + 8u
           || projection->firstRegister + 4u <= model->firstRegister)) {
            const auto& dst = ops[j+3].getDst(0);
            bool producesClip = fullRegister(dst, RegisterType::eOutput, clip);

            if (fullRegister(dst, RegisterType::eTemp, projection->output)) {
              for (size_t k = j + 4; k < ops.size() && k < j + TransformGapLimit; k++) {
                if (operation(ops[k], OpCode::eMov, 1)
                 && fullRegister(ops[k].getDst(0), RegisterType::eOutput, clip)
                 && fullSource(ops[k].getSrc(0), RegisterType::eTemp, projection->output)) {
                  producesClip = true;

                  if (std::any_of(ops.begin() + k + 1, ops.end(), [&] (const Instruction& ins) {
                        return writes(ins, RegisterType::eOutput, clip);
                      }))
                    producesClip = false;

                  break;
                }

                if (writes(ops[k], RegisterType::eTemp, projection->output))
                  break;
              }
            } else if (producesClip) {
              producesClip = std::none_of(ops.begin() + j + 4, ops.end(), [&] (const Instruction& ins) {
                return writes(ins, RegisterType::eOutput, clip);
              });
            }

            if (producesClip) {
              D3D11QuadTransform transform = { { { model->slot, model->firstRegister }, position, model->usesInputW },
                                               { projection->slot, projection->firstRegister } };
              if (result && !(*result == transform))
                return { };

              result = transform;
              break;
            }
          }

          if (writes(ops[j], RegisterType::eTemp, model->output))
            break;
        }
      }

      return result;
    }


    // For diagnostics, an adjacent inverse in the bound buffer can
    // corroborate a model transform even when the clip path is unrecognized.
    std::optional<D3D11QuadModel> findPlaneModel(const std::vector<Instruction>& ops, uint32_t position) {
      std::optional<D3D11QuadModel> result;

      for (size_t i = 0; i + 3 < ops.size(); i++) {
        auto matrix = multiplyMatrix(&ops[i], RegisterType::eInput, position, true, true);
        if (!matrix || matrix->slot >= std::tuple_size_v<D3D11QuadAnalysis::Constants>)
          continue;

        D3D11QuadModel candidate = { { matrix->slot, matrix->firstRegister }, position, matrix->usesInputW };
        if (result && !(*result == candidate))
          return { };

        result = candidate;
      }

      return result;
    }


    enum class Value : uint8_t { Unknown, Constant, Affine };
    using Registers = std::array<std::array<Value, 4>, RegisterLimit>;

    Value add(Value a, Value b) {
      if (a == Value::Unknown || b == Value::Unknown)
        return Value::Unknown;

      return a == Value::Affine || b == Value::Affine ? Value::Affine : Value::Constant;
    }


    Value multiply(Value a, Value b) {
      return a == Value::Affine && b == Value::Affine ? Value::Unknown : add(a, b);
    }


    bool vertexIsAffine(const Signature& input, const Signature& output, const std::vector<Instruction>& ops) {
      Registers inputs = { }, temps = { }, outputs = { };

      for (const auto& entry : input) {
        auto r = uint32_t(entry.getRegisterIndex());

        if (r >= RegisterLimit || entry.getSystemValue() != SignatureSysval::eNone
         || entry.getSemanticIndex() || entry.isMinPrecision() || entry.getScalarType() != dxbc_spv::ir::ScalarType::eF32)
          return false;

        if (entry.matches("POSITION"))
          inputs[r] = { Value::Affine, Value::Affine, Value::Affine, Value::Constant };
        else if (entry.matches("TEXCOORD"))
          inputs[r] = { Value::Affine, Value::Affine, Value::Constant, Value::Constant };
        else if (entry.matches("NORMAL") || entry.matches("TANGENT"))
          inputs[r].fill(Value::Constant);
        else
          return false;
      }

      auto source = [&] (const Operand& op, uint32_t c) {
        auto type = op.getRegisterType();
        auto modifiers = op.getModifiers();

        if (modifiers.getPrecision() != MinPrecision() || modifiers.isNonUniform())
          return Value::Unknown;

        if (type == RegisterType::eImm32 || direct(op, RegisterType::eCbv, 2u))
          return Value::Constant;

        if (type != RegisterType::eInput && type != RegisterType::eTemp)
          return Value::Unknown;

        if (!direct(op, type, 1u) || op.getIndex(0) >= RegisterLimit)
          return Value::Unknown;

        const auto& r = type == RegisterType::eInput ? inputs : temps;
        auto value = r[op.getIndex(0)][uint32_t(op.getSwizzle().get(c))];
        return modifiers.isAbsolute() && value == Value::Affine ? Value::Unknown : value;
      };

      for (size_t i = 0; i < ops.size(); i++) {
        const auto& op = ops[i];
        auto code = op.getOpToken().getOpCode();
        switch (code) {
          case OpCode::eDclInput:
          case OpCode::eDclOutput:
          case OpCode::eDclOutputSiv:
          case OpCode::eDclConstantBuffer:
          case OpCode::eDclTemps:
          case OpCode::eDclGlobalFlags:
          case OpCode::eNop:
            continue;
          case OpCode::eRet:
            if (i + 1u != ops.size())
              return false;
            continue;
          case OpCode::eAdd: case OpCode::eMul: case OpCode::eMad: case OpCode::eMov:
          case OpCode::eDp2: case OpCode::eDp3: case OpCode::eDp4:
          case OpCode::eRsq: case OpCode::eSqrt: case OpCode::eDiv:
            break;
          default:
            return false;
        }

        if (op.getDstCount() != 1u || !op.getSrcCount())
          return false;

        const auto& dst = op.getDst(0);
        auto dstType = dst.getRegisterType();
        uint32_t r = dst.getIndex(0);

        if ((dstType != RegisterType::eOutput && dstType != RegisterType::eTemp)
         || !direct(dst, dstType, 1u) || r >= RegisterLimit || dst.getModifiers())
          return false;

        auto& reg = dstType == RegisterType::eOutput ? outputs[r] : temps[r];
        auto values = reg;

        for (uint32_t c = 0; c < 4; c++) {
          if (!(uint8_t(dst.getWriteMask()) & (1u << c)))
            continue;

          auto a = source(op.getSrc(0), c);
          auto b = op.getSrcCount() > 1u ? source(op.getSrc(1), c) : Value::Unknown;
          auto value = Value::Unknown;

          switch (code) {
            case OpCode::eMov: value = a; break;
            case OpCode::eAdd: value = add(a, b); break;
            case OpCode::eMul: value = multiply(a, b); break;
            case OpCode::eMad: value = add(multiply(a, b), source(op.getSrc(2), c)); break;
            case OpCode::eDiv: value = b == Value::Constant ? a : Value::Unknown; break;
            case OpCode::eRsq: case OpCode::eSqrt:
              value = a == Value::Constant ? a : Value::Unknown;
              break;
            case OpCode::eDp2: case OpCode::eDp3: case OpCode::eDp4: {
              uint32_t components = 2u + uint32_t(code) - uint32_t(OpCode::eDp2);
              value = Value::Constant;
              for (uint32_t k = 0; k < components; k++)
                value = add(value, multiply(source(op.getSrc(0), k), source(op.getSrc(1), k)));
              break;
            }
            default: break;
          }

          values[c] = op.getOpToken().isSaturated() && value == Value::Affine ? Value::Unknown : value;
        }

        reg = values;
      }

      for (const auto& entry : output) {
        auto r = uint32_t(entry.getRegisterIndex());
        auto sys = entry.getSystemValue();

        if (r >= RegisterLimit || (sys != SignatureSysval::eNone && sys != SignatureSysval::ePosition)
         || entry.isMinPrecision() || entry.getScalarType() != dxbc_spv::ir::ScalarType::eF32)
          return false;

        for (uint32_t c = 0; c < 4; c++) {
          if ((uint8_t(entry.getComponentMask()) & (1u << c)) && outputs[r][c] == Value::Unknown)
            return false;
        }
      }

      return true;
    }


    bool pixelSupportsSubdivision(const std::vector<uint8_t>& code) {
      Container container(code.data(), code.size());
      Signature input(container.getInputSignatureChunk());
      Signature output(container.getOutputSignatureChunk());
      Parser parser(container.getCodeChunk());

      if (!input || !output || !parser || parser.getShaderInfo().getType() != ShaderType::ePixel)
        return false;

      for (const auto& entry : input) {
        auto sys = entry.getSystemValue();

        if ((sys != SignatureSysval::eNone && sys != SignatureSysval::ePosition)
         || entry.isMinPrecision() || entry.getScalarType() != dxbc_spv::ir::ScalarType::eF32)
          return false;
      }

      for (const auto& entry : output) {
        auto sys = entry.getSystemValue();

        if (sys != SignatureSysval::eTarget && !(sys == SignatureSysval::eNone && entry.matches("SV_Target")))
          return false;
      }

      for (size_t count = 0; parser; count++) {
        auto op = parser.parseInstruction();

        if (!op || count >= InstructionLimit)
          return false;

        auto token = op.getOpToken();

        switch (token.getOpCode()) {
          case OpCode::eDclInputPs:
            if (token.getInterpolationMode() != InterpolationMode::eLinear)
              return false;
            break;
          case OpCode::eDclInputPsSiv:
            if (op.getImmCount() != 1u || op.getImm(0).getImmediate<uint32_t>(0) != uint32_t(Sysval::ePosition))
              return false;
            break;
          case OpCode::eDclOutput: case OpCode::eDclResource: case OpCode::eDclSampler:
          case OpCode::eDclConstantBuffer: case OpCode::eDclTemps: case OpCode::eDclGlobalFlags:
          case OpCode::eMov: case OpCode::eMovc: case OpCode::eAdd: case OpCode::eMul:
          case OpCode::eMad: case OpCode::eDiv: case OpCode::eDp2: case OpCode::eDp3:
          case OpCode::eDp4: case OpCode::eMin: case OpCode::eMax:
          case OpCode::eSqrt: case OpCode::eRsq: case OpCode::eEq: case OpCode::eNe:
          case OpCode::eGe: case OpCode::eLt: case OpCode::eLog: case OpCode::eExp: case OpCode::eFrc:
          case OpCode::eIf: case OpCode::eElse: case OpCode::eEndIf: case OpCode::eRet: case OpCode::eNop:
          case OpCode::eSample: case OpCode::eSampleC: case OpCode::eSampleL:
          case OpCode::eSampleD: case OpCode::eSampleB: case OpCode::eSampleClz:
            break;
          default:
            return false;
        }

        for (uint32_t i = 0; i < op.getSrcCount(); i++) {
          const auto& src = op.getSrc(i);

          for (uint32_t j = 0; j < src.getIndexDimensions(); j++) {
            if (src.getIndexType(j) != IndexType::eImm32)
              return false;
          }

          switch (src.getRegisterType()) {
            case RegisterType::eTemp: case RegisterType::eInput: case RegisterType::eImm32:
            case RegisterType::eCbv: case RegisterType::eResource: case RegisterType::eSampler:
              break;
            default:
              return false;
          }
        }
      }

      return true;
    }


    double inversePairScale(const std::vector<float>& constants, uint32_t firstRegister) {
      size_t offset = size_t(firstRegister) * 4;

      if (offset > constants.size() || constants.size() - offset < 32)
        return -1;

      const float* model = constants.data() + offset;
      if (!isQuadModelInversePair(model))
        return -1;

      return std::max(std::hypot(double(model[0]), double(model[1]), double(model[2])),
                    std::hypot(double(model[4]), double(model[5]), double(model[6])));
    }

  }


  bool isQuadModelInversePair(const float* model) {
    const float* inverse = model + 16;

    if (!std::all_of(model, inverse + 16, [] (float f) { return std::isfinite(f); }))
      return false;

    for (auto* matrix : { model, inverse }) {
      if (matrix[3] != 0 || matrix[7] != 0 || matrix[11] != 0 || matrix[15] != 1)
        return false;
    }

    for (size_t column = 0; column < 4; column++) {
      for (size_t row = 0; row < 4; row++) {
        double product = 0;

        for (size_t i = 0; i < 4; i++)
          product += double(model[4*i + row]) * inverse[4*column + i];

        if (std::abs(product - double(column == row)) > 0.001)
          return false;
      }
    }

    return true;
  }


  std::optional<D3D11QuadTransform> findQuadTransform(const void* bytecode, size_t size,
          bool* affine, std::optional<D3D11QuadModel>* planeModel) {
    if (planeModel)
      planeModel->reset();

    Container container(bytecode, size);
    Signature input(container.getInputSignatureChunk());
    Signature output(container.getOutputSignatureChunk());
    Parser parser(container.getCodeChunk());
    if (!input || !output || !parser || parser.getShaderInfo().getType() != ShaderType::eVertex)
      return { };

    std::vector<Instruction> ops;
    while (parser && ops.size() < InstructionLimit) {
      auto op = parser.parseInstruction();
      if (!op)
        return { };
      ops.push_back(std::move(op));
    }

    auto position = input.findSemantic(0u, "POSITION", 0u);
    auto clip = output.findSemantic(0u, "SV_Position", 0u);
    if (parser || position == input.end() || clip == output.end() || clip->getSystemValue() != SignatureSysval::ePosition)
      return { };

    auto transform = findModelMatrix(ops, uint32_t(position->getRegisterIndex()), uint32_t(clip->getRegisterIndex()));
    if (!transform || transform->model.slot >= std::tuple_size_v<D3D11QuadAnalysis::Constants>
     || transform->projection.slot >= std::tuple_size_v<D3D11QuadAnalysis::Constants>) {
      if (planeModel)
        *planeModel = findPlaneModel(ops, uint32_t(position->getRegisterIndex()));
      return { };
    }

    if (affine)
      *affine = vertexIsAffine(input, output, ops);
    return transform;
  }


  D3D11QuadShaderCode::D3D11QuadShaderCode(const std::shared_ptr<std::atomic<size_t>>& budget,
          const uint8_t* bytes, size_t size)
  : budget(budget), bytes(bytes, bytes + size) { }


  D3D11QuadShaderCode::~D3D11QuadShaderCode() {
    budget->fetch_sub(bytes.size(), std::memory_order_relaxed);
  }


  D3D11QuadAnalysis::D3D11QuadAnalysis(std::string path, bool verifiedOnly)
  : m_verifiedOnly(verifiedOnly) {
    if (!path.empty())
      m_directories.emplace(str::topath(path.c_str()).c_str());

    m_worker = dxvk::thread([this] { run(); });
    m_worker.set_priority(ThreadPriority::Lowest);
  }


  D3D11QuadAnalysis::~D3D11QuadAnalysis() {
    {
      std::lock_guard lock(m_mutex);
      m_stopping = true;
    }

    m_ready.notify_one();
    m_worker.join();

    Logger::info(str::format("D3D11 quad analysis: pairs ", m_candidates.size(),
      ", samples checked ", m_checkedSamples, ", dropped samples ", m_droppedSamples,
      ", unretained shader bytecodes ", m_unretainedShaders.load(std::memory_order_relaxed),
      ", profile candidates ", m_profileCount));
  }


  D3D11QuadAnalysis::Code D3D11QuadAnalysis::retainCode(const void* bytecode, size_t size) {
    if (!bytecode || !size || size > ShaderSizeLimit) {
      m_unretainedShaders.fetch_add(1, std::memory_order_relaxed);
      return { };
    }

    size_t used = m_budget->load(std::memory_order_relaxed);

    do {
      if (size > ShaderBudget - used) {
        m_unretainedShaders.fetch_add(1, std::memory_order_relaxed);
        return { };
      }
    } while (!m_budget->compare_exchange_weak(used, used + size, std::memory_order_relaxed));

    try {
      return std::make_shared<D3D11QuadShaderCode>(m_budget, static_cast<const uint8_t*>(bytecode), size);
    } catch (const std::bad_alloc&) {
      m_budget->fetch_sub(size, std::memory_order_relaxed);
      m_unretainedShaders.fetch_add(1, std::memory_order_relaxed);
      return { };
    }
  }


  std::shared_ptr<D3D11QuadAnalysis::Candidate> D3D11QuadAnalysis::beginSample(
          const Pair& shaders, const Code& vs, const Code& ps) {
    if (!vs || !ps)
      return { };

    auto entry = std::find_if(m_candidates.begin(), m_candidates.end(), [&] (const auto& value) {
      return value->shaders == shaders;
    });

    if (entry == m_candidates.end()) {
      if (m_candidates.size() >= CandidateLimit)
        return { };

      auto candidate = std::make_shared<Candidate>();
      candidate->shaders = shaders;
      candidate->code = { vs, ps };
      m_candidates.push_back(std::move(candidate));
      entry = std::prev(m_candidates.end());
    }

    auto& candidate = *entry;

    if (candidate->complete.load(std::memory_order_relaxed))
      return { };

    auto now = std::chrono::steady_clock::now();

    if (now < m_nextSample || now < candidate->nextSample)
      return { };

    m_nextSample = now + std::chrono::milliseconds(10);
    candidate->nextSample = now + std::chrono::seconds(1);
    return candidate;
  }


  void D3D11QuadAnalysis::submit(std::shared_ptr<Candidate> candidate, Constants constants) {
    enqueue({ std::move(candidate), std::move(constants), std::nullopt });
  }


  void D3D11QuadAnalysis::submitPlane(
          D3D11QuadPlaneDraw draw, const Pair& shaders, uint32_t slot, uint32_t byteOffset,
          const std::optional<std::array<float, 16>>& model) {
    enqueue({ nullptr, { }, PlaneJob { std::move(draw), shaders, model, slot, byteOffset } });
  }


  void D3D11QuadAnalysis::enqueue(Job job) {
    std::unique_lock lock(m_mutex, std::try_to_lock);

    if (!lock || m_jobs.size() >= QueueLimit) {
      m_droppedSamples++;
      return;
    }

    try {
      m_jobs.push_back(std::move(job));
    } catch (const std::bad_alloc&) {
      ++m_droppedSamples;
      return;
    }
    lock.unlock();
    m_ready.notify_one();
  }


  std::shared_ptr<const D3D11QuadLiveProfiles> D3D11QuadAnalysis::liveProfiles(uint64_t* revision) {
    if (revision && *revision == m_profileRevision.load(std::memory_order_relaxed))
      return nullptr;

    std::unique_lock lock(m_mutex, std::try_to_lock);
    if (!lock)
      return nullptr;
    if (revision)
      *revision = m_profileRevision.load(std::memory_order_relaxed);
    return m_liveProfiles;
  }


  void D3D11QuadAnalysis::run() {
    env::setThreadName("dxvk-quad-analysis");
    auto nextPoll = std::chrono::steady_clock::now();
    constexpr auto PollInterval = std::chrono::milliseconds(250);

    for (;;) {
      Job job;
      {
        std::unique_lock lock(m_mutex);
        auto ready = [&] { return m_stopping || !m_jobs.empty(); };
        if (m_directories) {
          auto remaining = nextPoll - std::chrono::steady_clock::now();
          if (remaining > std::chrono::milliseconds::zero())
            m_ready.wait_for(lock, std::chrono::ceil<std::chrono::milliseconds>(remaining), ready);
        } else {
          m_ready.wait(lock, ready);
        }

        if (m_jobs.empty() && m_stopping)
          return;
        if (!m_jobs.empty()) {
          job = std::move(m_jobs.front());
          m_jobs.pop_front();
        }
      }

      try {
        if (m_directories && std::chrono::steady_clock::now() >= nextPoll) {
          reloadProfiles();
          nextPoll = std::chrono::steady_clock::now() + PollInterval;
        }
        if (job.plane)
          analyzePlane(*job.plane);
        else if (job.candidate && !job.candidate->complete.load(std::memory_order_relaxed))
          analyze(job);
      } catch (const std::bad_alloc&) {
        nextPoll = std::chrono::steady_clock::now() + PollInterval;
        if (job.candidate)
          job.candidate->complete.store(true, std::memory_order_relaxed);
      }
    }
  }


  void D3D11QuadAnalysis::analyze(const Job& job) {
    m_checkedSamples++;
    auto& candidate = *job.candidate;
    auto result = std::find_if(m_vertexResults.begin(), m_vertexResults.end(), [&] (const VertexResult& r) {
      return r.hash == candidate.shaders[0];
    });

    if (result == m_vertexResults.end()) {
      VertexResult vertex = { candidate.shaders[0] };
      const auto& bytes = candidate.code[0]->bytes;
      if (auto transform = findQuadTransform(bytes.data(), bytes.size(), &vertex.affine)) {
        vertex.slot = transform->model.slot;
        vertex.firstRegister = transform->model.firstRegister;
      }

      m_vertexResults.push_back(vertex);
      result = std::prev(m_vertexResults.end());
    }

    auto description = str::format("D3D11 quad analysis: VS ", candidate.shaders[0].toString(),
      ", PS ", candidate.shaders[1].toString());

    if (result->slot == ~0u) {
      Logger::info(str::format(description, ", transform pattern unknown"));
      candidate.complete.store(true, std::memory_order_relaxed);
      return;
    }

    double scale = inversePairScale(job.constants[result->slot], result->firstRegister);

    if (scale < 100.0) {
      if (!candidate.reported) {
        Logger::info(str::format(description, ", b", result->slot, "[", result->firstRegister,
          "], ", scale < 0.0 ? "waiting for model/inverse values" : "waiting for scale >= 100"));
        candidate.reported = true;
      }

      return;
    }

    bool safe = result->affine && pixelSupportsSubdivision(candidate.code[1]->bytes);
    if (safe && m_directoryError)
      return;

    Logger::info(str::format(description, ", b", result->slot, "[", result->firstRegister,
      "], scale ", scale, ", ", safe ? "profile candidate" : "subdivision compatibility unknown"));

    if (safe) {
      D3D11QuadProfile profile = { candidate.shaders, result->slot, result->firstRegister * 16u, true, true };
      auto hasPair = [&] (const auto& pairs) {
        return std::find(pairs.begin(), pairs.end(), candidate.shaders) != pairs.end();
      };
      bool managed = m_liveProfiles && (hasPair(m_liveProfiles->hidden) || hasPair(m_liveProfiles->suggestions)
        || hasPair(m_liveProfiles->untarget)
        || std::any_of(m_liveProfiles->verified.begin(), m_liveProfiles->verified.end(), [&] (const auto& old) {
             return old.shaders == candidate.shaders;
           }));
      if (m_directories && !managed) {
        std::error_code error;
        if (!m_directories->suggest(profile, error)) {
          Logger::warn(str::format("D3D11 quad analysis: could not write suggestion: ", error.message()));
          return;
        }
      }
      ++m_profileCount;
    }

    candidate.complete.store(true, std::memory_order_relaxed);
  }


  void D3D11QuadAnalysis::analyzePlane(const PlaneJob& job) {
    ++m_planeChecks;
    auto plane = probeQuadPlane(job.draw, job.model ? job.model->data() : nullptr);
    if (!plane)
      ++m_unavailablePlanes;
    bool primitive = plane && plane->primitive != D3D11QuadPrimitive::None;
    if (primitive)
      ++m_primitiveMatches;

    if (!(m_planeChecks % 128))
      Logger::info(str::format("D3D11 plane analysis: checked ", m_planeChecks,
        ", unavailable or unmatched ", m_unavailablePlanes, ", primitive matches ", m_primitiveMatches,
        ", suggestions ", m_reportedPlanes.size()));

    if (!plane || (!primitive && plane->span < 100.0) || m_directoryError)
      return;

    auto vs = job.shaders[0].toString();
    auto ps = job.shaders[1].toString();
    auto geometry = plane->geometry.toString();
    auto key = vs + ps + geometry + plane->reportSizeSuffix();
    if (m_reportedPlanes.count(key))
      return;

    if (m_directories) {
      std::error_code error;
      if (!m_directories->suggestPlane(job.shaders, *plane, job.slot, job.byteOffset, error)) {
        Logger::warn(str::format("D3D11 plane analysis: could not write suggestion: ", error.message()));
        return;
      }
    }

    m_reportedPlanes.insert(std::move(key));
    if (primitive) {
      Logger::info(str::format("D3D11 plane analysis: ", quadPrimitiveName(plane->primitive), ", VS ", vs, ", PS ", ps, ", geometry ", geometry,
        plane->worldMeasured ? str::format(", longest side ", plane->longestSide, " m, span ", plane->span,
                                           " m, longest triangle edge ", plane->longestEdge, " m")
                             : ", world size unavailable"));
      return;
    }

    Logger::info(str::format("D3D11 plane analysis: suggestion, VS ", vs, ", PS ", ps,
      ", geometry ", geometry, ", b", job.slot, " byte ", job.byteOffset,
      ", span ", plane->span, " m, longest edge ", plane->longestEdge, " m, planar triangles ", plane->triangles,
      " / ", plane->drawTriangles));
  }


  void D3D11QuadAnalysis::reloadProfiles() {
    std::error_code error;
    auto read = m_directories->read(error, m_verifiedOnly);
    if (!read && !m_directoryError)
      Logger::warn(str::format("D3D11 quad analysis: cannot read profile directories: ", error.message()));
    m_directoryError = !read;

    auto profiles = read ? std::move(*read) : D3D11QuadLiveProfiles();
    if (m_liveProfiles && *m_liveProfiles == profiles)
      return;

    auto next = std::make_shared<const D3D11QuadLiveProfiles>(std::move(profiles));
    {
      std::lock_guard lock(m_mutex);
      m_liveProfiles = next;
      m_profileRevision.fetch_add(1, std::memory_order_relaxed);
    }
    if (!m_directoryError)
      Logger::info(str::format("D3D11 quad analysis: profiles reloaded, verified ", next->verified.size(),
        ", hidden ", next->hidden.size(), ", hidden Quad reports ", next->hiddenQuads.size(),
        ", suggestions ", next->suggestions.size(), ", untarget ", next->untarget.size()));
  }

}
