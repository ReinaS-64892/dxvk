#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static void check(HRESULT hr, const char* operation) {
  if (FAILED(hr)) {
    std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(hr));
    std::exit(1);
  }
}

static ComPtr<ID3DBlob> compile(const char* source, const char* stage) {
  ComPtr<ID3DBlob> bytecode, errors;
  auto hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", stage,
    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, &errors);

  if (errors)
    std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));

  check(hr, stage);
  return bytecode;
}

static void dumpShader(const char* filename, ID3DBlob* shader) {
  auto* file = std::fopen(filename, "wb");

  if (!file) {
    std::perror(filename);
    std::exit(1);
  }

  auto size = shader->GetBufferSize();
  auto written = std::fwrite(shader->GetBufferPointer(), 1, size, file);
  int closed = std::fclose(file);

  if (written != size || closed)
    std::exit(1);
}

static constexpr char VertexShader[] = R"(
  cbuffer Transforms : register(b2) {
    float4 padding;
    row_major float4x4 objectToWorld;
  };
  struct Output {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
  };
  Output main(float3 position : POSITION, float2 uv : TEXCOORD0) {
    Output result;
    float4 world = mul(objectToWorld, float4(position, 1));
    result.position = float4(world.xy / 80.0, 0.5, 1.0);
    result.uv = uv;
    return result;
  }
)";

static constexpr char PixelShader[] = R"(
  float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {
    return float4(uv, position.z + 0.5, 1);
  }
)";

struct Vertex {
  float x, y, z, u, v;
};

int main(int argc, char** argv) {
  bool probeAdaptive = argc == 2 && !std::strcmp(argv[1], "--probe-adaptive");
  bool probeMeterMax = argc == 2 && !std::strcmp(argv[1], "--probe-meter-max");
  bool probeMeter = probeMeterMax || (argc == 2 && !std::strcmp(argv[1], "--probe-meter"));
  bool probeRuntime = argc == 2 && !std::strcmp(argv[1], "--probe-runtime-mapping");
  bool probeCapture = probeRuntime || (argc == 2 && !std::strcmp(argv[1], "--probe-capture"));
  bool expectHidden = argc == 2 && !std::strcmp(argv[1], "--expect-hidden");
  bool probePosition = expectHidden || probeRuntime || (argc == 2 && !std::strcmp(argv[1], "--probe-position"));
  bool probeDynamic = probePosition || (argc == 2 && !std::strcmp(argv[1], "--probe-dynamic"));
  auto vsBytecode = compile(VertexShader, "vs_5_0");
  auto psBytecode = compile(PixelShader, "ps_5_0");

  if (argc == 2 && !std::strcmp(argv[1], "--dump-shaders")) {
    dumpShader("quad_vs.dxbc", vsBytecode.Get());
    dumpShader("quad_ps.dxbc", psBytecode.Get());
    return 0;
  }

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> ctx;
  check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
    D3D11_SDK_VERSION, &device, nullptr, &ctx), "D3D11CreateDevice");
  ComPtr<ID3D11DeviceContext1> ctx1;
  check(ctx.As(&ctx1), "ID3D11DeviceContext1");

  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  check(device->CreateVertexShader(vsBytecode->GetBufferPointer(), vsBytecode->GetBufferSize(), nullptr, &vs), "CreateVertexShader");
  check(device->CreatePixelShader(psBytecode->GetBufferPointer(), psBytecode->GetBufferSize(), nullptr, &ps), "CreatePixelShader");
  ctx->VSSetShader(vs.Get(), nullptr, 0);
  ctx->PSSetShader(ps.Get(), nullptr, 0);

  constexpr D3D11_INPUT_ELEMENT_DESC elements[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 1, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };

  ComPtr<ID3D11InputLayout> layout;
  check(device->CreateInputLayout(elements, 2, vsBytecode->GetBufferPointer(), vsBytecode->GetBufferSize(), &layout), "CreateInputLayout");
  ctx->IASetInputLayout(layout.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  auto immutable = [&] (UINT bind, const auto& data) {
    D3D11_BUFFER_DESC desc = { UINT(sizeof(data)), D3D11_USAGE_IMMUTABLE, bind };
    D3D11_SUBRESOURCE_DATA initial = { &data };
    ComPtr<ID3D11Buffer> buffer;
    check(device->CreateBuffer(&desc, &initial, &buffer), "CreateBuffer immutable");
    return buffer;
  };

  // Padding vertex, negative base vertex, both index types and both diagonals.
  constexpr Vertex vertices[] = {
    { 0, 0, 0, 0, 0 },
    { -0.5f, -0.5f, 0, 0, 0 }, { 0.5f, -0.5f, 0, 1, 0 },
    { -0.5f,  0.5f, 0, 0, 1 }, { 0.5f,  0.5f, 0, 1, 1 },
  };
  constexpr uint16_t indices16[] = { 0, 0, 12, 14, 13, 13, 14, 15 };
  constexpr uint32_t indices32[] = { 0, 0, 12, 14, 15, 12, 15, 13 };
  auto vb = immutable(D3D11_BIND_VERTEX_BUFFER, vertices);
  auto ib16 = immutable(D3D11_BIND_INDEX_BUFFER, indices16);
  auto ib32 = immutable(D3D11_BIND_INDEX_BUFFER, indices32);
  UINT stride = sizeof(Vertex), vertexOffset = sizeof(Vertex);
  ctx->IASetVertexBuffers(1, 1, vb.GetAddressOf(), &stride, &vertexOffset);
  ctx->IASetIndexBuffer(ib16.Get(), DXGI_FORMAT_R16_UINT, sizeof(uint16_t));

  // Bind only the second 16-register range. The matrix begins one register into it.
  std::array<float, 128> constants = { };
  float* matrix = constants.data() + 68;
  matrix[5] = 100.0f;
  matrix[10] = matrix[15] = 1.0f;
  D3D11_BUFFER_DESC cbDesc = { sizeof(constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
  ComPtr<ID3D11Buffer> cb, cbCopy;
  check(device->CreateBuffer(&cbDesc, nullptr, &cb), "CreateBuffer constants");
  check(device->CreateBuffer(&cbDesc, nullptr, &cbCopy), "CreateBuffer constants copy");
  UINT firstConstant = 16, constantCount = 16;
  ctx1->VSSetConstantBuffers1(2, 1, cb.GetAddressOf(), &firstConstant, &constantCount);

  constexpr UINT TileSize = 64;
  const UINT tileCount = 11 + (probeDynamic ? 4 : 0) + (probePosition ? 2 : 0)
    + (probeRuntime ? 1 : 0) + (probeAdaptive ? 4 : 0) + (probeMeter ? 2 : 0);
  D3D11_TEXTURE2D_DESC textureDesc = { TileSize * tileCount, TileSize, 1, 1,
    DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
  ComPtr<ID3D11Texture2D> target, staging;
  ComPtr<ID3D11RenderTargetView> rtv;
  check(device->CreateTexture2D(&textureDesc, nullptr, &target), "CreateTexture2D");
  check(device->CreateRenderTargetView(target.Get(), nullptr, &rtv), "CreateRenderTargetView");
  ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  constexpr float black[4] = { };
  ctx->ClearRenderTargetView(rtv.Get(), black);
  textureDesc.Usage = D3D11_USAGE_STAGING;
  textureDesc.BindFlags = 0;
  textureDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  check(device->CreateTexture2D(&textureDesc, nullptr, &staging), "CreateTexture2D staging");

  D3D11_QUERY_DESC queryDesc = { D3D11_QUERY_PIPELINE_STATISTICS, 0 };
  ComPtr<ID3D11Query> query;
  check(device->CreateQuery(&queryDesc, &query), "CreateQuery pipeline statistics");

  UINT tile = 0;
  auto draw = [&] (UINT instances = 1) {
    D3D11_VIEWPORT viewport = { float(tile++ * TileSize), 0, TileSize, TileSize, 0, 1 };
    ctx->RSSetViewports(1, &viewport);

    if (instances == 1)
      ctx->DrawIndexed(6, 1, -12);
    else
      ctx->DrawIndexedInstanced(6, instances, 1, -12, 0);
  };

  auto scale = [&] (float sx, float sy, float sz = 1.0f) {
    matrix[0] = sx;
    matrix[5] = sy;
    matrix[10] = sz;
    ctx->UpdateSubresource(cb.Get(), 0, nullptr, constants.data(), 0, 0);
  };

  if (probeAdaptive) {
    scale(1500.0f, 1500.0f); draw();
    scale(3000.0f, 1000.0f); draw();
    scale(6000.0f, 1500.0f); draw();
    scale(1500.0f, 1500.0f); draw();
  }

  if (probeMeter) {
    struct PaddedVertex {
      Vertex data;
      float padding[7] = { };
    };

    std::array<PaddedVertex, 5> padded;
    for (size_t i = 0; i < padded.size(); i++)
      padded[i].data = vertices[i];

    auto paddedBuffer = immutable(D3D11_BIND_VERTEX_BUFFER, padded);
    UINT paddedStride = sizeof(PaddedVertex), paddedOffset = paddedStride;
    ctx->IASetVertexBuffers(1, 1, paddedBuffer.GetAddressOf(), &paddedStride, &paddedOffset);
    scale(probeMeterMax ? 3000.0f : 1500.0f, 1500.0f);
    draw();
    draw();
    ctx->IASetVertexBuffers(1, 1, vb.GetAddressOf(), &stride, &vertexOffset);
  }

  if (probeCapture) {
    auto dynamicDesc = cbDesc;
    dynamicDesc.Usage = D3D11_USAGE_DYNAMIC;
    dynamicDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> dynamicCb;
    check(device->CreateBuffer(&dynamicDesc, nullptr, &dynamicCb), "CreateBuffer dynamic constants");

    matrix[0] = probeRuntime ? 100.0f : 99.9f;
    matrix[5] = 80.0f;
    D3D11_MAPPED_SUBRESOURCE map;
    check(ctx->Map(dynamicCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map), "Map dynamic constants");
    std::memcpy(map.pData, constants.data(), sizeof(constants));
    ctx->Unmap(dynamicCb.Get(), 0);
    ctx1->VSSetConstantBuffers1(2, 1, dynamicCb.GetAddressOf(), &firstConstant, &constantCount);
    draw();

    if (probeRuntime) {
      ComPtr<ID3D11DeviceContext> deferred;
      ComPtr<ID3D11CommandList> commands;
      check(device->CreateDeferredContext(0, &deferred), "CreateDeferredContext for mapped constants");
      check(deferred->FinishCommandList(FALSE, &commands), "FinishCommandList for mapped constants");
      ctx->ExecuteCommandList(commands.Get(), TRUE);
      draw();
    }

    ctx1->VSSetConstantBuffers1(2, 1, cb.GetAddressOf(), &firstConstant, &constantCount);
  } else {
    scale(99.9f, 80.0f); draw();
  }

  scale(100.0f, 80.0f); draw();
  scale(99.9f, 80.0f); draw(); // Original IA bindings restored after replacement.
  scale(100.1f, 80.0f); draw();
  scale(80.0f, 80.0f, 500.0f); draw();
  ctx->IASetIndexBuffer(ib32.Get(), DXGI_FORMAT_R32_UINT, sizeof(uint32_t));
  scale(80.0f, 100.0f); draw();
  ctx->Begin(query.Get());
  draw();
  ctx->End(query.Get());
  draw(2);
  ctx->UpdateSubresource(cbCopy.Get(), 0, nullptr, constants.data(), 0, 0);
  ctx->CopyResource(cb.Get(), cbCopy.Get());
  draw(); // Contents are valid on the GPU and unknown to the CPU shadow.
  D3D11_BOX row = { 68 * sizeof(float), 0, 0, 72 * sizeof(float), 1, 1 };
  ctx1->UpdateSubresource1(cb.Get(), 0, &row, matrix, 0, 0, 0);
  draw(); // One row cannot establish the full matrix.
  row.left = row.right;
  row.right = 84 * sizeof(float);
  ctx1->UpdateSubresource1(cb.Get(), 0, &row, matrix + 4, 0, 0, 0);
  draw(); // Adjacent writes have now established all four rows.

  if (probeDynamic) {
    auto dynamic = [&] (UINT bind, UINT bytes) {
      D3D11_BUFFER_DESC desc = { bytes, D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE };
      ComPtr<ID3D11Buffer> buffer;
      check(device->CreateBuffer(&desc, nullptr, &buffer), "CreateBuffer dynamic");
      return buffer;
    };

    auto write = [&] (ID3D11Buffer* buffer, D3D11_MAP type, const void* data, size_t size) {
      D3D11_MAPPED_SUBRESOURCE map;
      check(ctx->Map(buffer, 0, type, 0, &map), "Map dynamic");
      std::memcpy(map.pData, data, size);
      ctx->Unmap(buffer, 0);
    };

    auto dynamicVb = dynamic(D3D11_BIND_VERTEX_BUFFER, sizeof(vertices));
    auto dynamicIb = dynamic(D3D11_BIND_INDEX_BUFFER, sizeof(indices32));
    auto writeDiscard = [&] {
      write(dynamicVb.Get(), D3D11_MAP_WRITE_DISCARD, vertices, sizeof(vertices));
      write(dynamicIb.Get(), D3D11_MAP_WRITE_DISCARD, indices32, sizeof(indices32));
    };

    writeDiscard();
    ctx->IASetVertexBuffers(1, 1, dynamicVb.GetAddressOf(), &stride, &vertexOffset);
    ctx->IASetIndexBuffer(dynamicIb.Get(), DXGI_FORMAT_R32_UINT, sizeof(uint32_t));
    draw();

    // Only touch the unused padding bytes before issuing another draw.
    write(dynamicVb.Get(), D3D11_MAP_WRITE_NO_OVERWRITE, vertices, sizeof(Vertex));
    write(dynamicIb.Get(), D3D11_MAP_WRITE_NO_OVERWRITE, indices32, sizeof(uint32_t));
    draw();

    ComPtr<ID3D11DeviceContext> deferred;
    ComPtr<ID3D11CommandList> commands;
    check(device->CreateDeferredContext(0, &deferred), "CreateDeferredContext");
    check(deferred->FinishCommandList(FALSE, &commands), "FinishCommandList");
    ctx->ExecuteCommandList(commands.Get(), TRUE);
    draw();

    writeDiscard();
    draw();
  }

  if (probePosition) {
    D3D11_BUFFER_DESC vbDesc = { sizeof(vertices), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER };
    D3D11_BUFFER_DESC ibDesc = { sizeof(indices32), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER };
    D3D11_SUBRESOURCE_DATA initial = { vertices };
    ComPtr<ID3D11Buffer> defaultVb, defaultIb;
    check(device->CreateBuffer(&vbDesc, &initial, &defaultVb), "CreateBuffer default vertices");
    check(device->CreateBuffer(&ibDesc, nullptr, &defaultIb), "CreateBuffer default indices");
    ctx->UpdateSubresource(defaultIb.Get(), 0, nullptr, indices32, 0, 0);

    if (probeRuntime)
      scale(80.0f, 100.0f);

    ctx->IASetVertexBuffers(1, 1, defaultVb.GetAddressOf(), &stride, &vertexOffset);
    ctx->IASetIndexBuffer(defaultIb.Get(), DXGI_FORMAT_R32_UINT, sizeof(uint32_t));
    draw();

    // Keep the same shader but bind TEXCOORD from another vertex slot.
    D3D11_INPUT_ELEMENT_DESC splitElements[] = { elements[0], elements[1] };
    splitElements[1].InputSlot = 2;
    splitElements[1].AlignedByteOffset = 3 * sizeof(float);
    ComPtr<ID3D11InputLayout> split;
    check(device->CreateInputLayout(splitElements, 2,
      vsBytecode->GetBufferPointer(), vsBytecode->GetBufferSize(), &split), "CreateInputLayout split");
    ctx->IASetInputLayout(split.Get());
    ctx->IASetVertexBuffers(2, 1, defaultVb.GetAddressOf(), &stride, &vertexOffset);
    draw();
  }

  D3D11_QUERY_DATA_PIPELINE_STATISTICS stats = { };
  HRESULT status;
  while ((status = ctx->GetData(query.Get(), &stats, sizeof(stats), 0)) == S_FALSE)
    Sleep(1);
  check(status, "GetData pipeline statistics");

  if (stats.IAPrimitives != 2) {
    std::fprintf(stderr, "Scoped query observed %llu primitives, expected 2\n",
      static_cast<unsigned long long>(stats.IAPrimitives));
    return 1;
  }

  ctx->CopyResource(staging.Get(), target.Get());
  D3D11_MAPPED_SUBRESOURCE mapped;
  check(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map staging");
  uint32_t checksum = 2166136261u;

  for (UINT y = 0; y < TileSize; y++) {
    auto rowBytes = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch;

    for (UINT x = 0; x < 4 * TileSize * tileCount; x++)
      checksum = (checksum ^ rowBytes[x]) * 16777619u;
  }

  for (UINT i = 0; i < tileCount; i++) {
    auto pixel = static_cast<const uint8_t*>(mapped.pData) + TileSize / 2 * mapped.RowPitch
      + (i * TileSize + TileSize / 2) * 4;

    // The scoped query, instanced draw and invalidated mapped buffers
    // still render when all recognized position quads are hidden.
    bool hidden = expectHidden && i != 6 && i != 7 && i != 13;
    bool matches = hidden
      ? pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 0
      : pixel[0] >= 120 && pixel[0] <= 136 && pixel[1] >= 120 && pixel[1] <= 136 && pixel[2] == 255 && pixel[3] == 255;

    if (!matches) {
      std::fprintf(stderr, "Unexpected center pixel in tile %u (%u, %u, %u, %u)\n",
        i, pixel[0], pixel[1], pixel[2], pixel[3]);
      ctx->Unmap(staging.Get(), 0);
      return 1;
    }
  }

  ctx->Unmap(staging.Get(), 0);
  std::printf("%u rendered tiles, checksum %08x, scoped primitives 2\n", tile, checksum);
}
