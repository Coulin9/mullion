// Verifies Mullion native per-game Metal shader cache, SQLite AIR cache, and
// D3D11 sharded MTLBinaryArchive across cold/warm process launches.
#include <windows.h>
#include <d3d11.h>
#include <directx-native/dxn_embedder.h>
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "com/com_pointer.hpp"
#include "../dxbc_hash.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <vector>

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "MULLION-CACHE FAIL line %d: %s\n", __LINE__, #cond); \
      return 1;                                                                \
    }                                                                          \
  } while (0)
#define CHECK_HR(call) CHECK(SUCCEEDED(call))

using mullion::Com;
using namespace microsoft;

static std::vector<uint8_t>
make_cs50_dxbc(uint32_t nonce) {
  auto uav = [](unsigned components) {
    return ENCODE_D3D10_SB_OPERAND_TYPE(D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW) |
           ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) | components;
  };
  auto immediate = ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
                   ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT);
  auto uint4 = ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 0) |
               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 1) |
               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 2) |
               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 3);
  std::initializer_list<uint32_t> tokens{
      uint32_t(ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D11_SB_COMPUTE_SHADER, 5, 0)), 0u,
      uint32_t(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED) |
               ENCODE_D3D10_SB_RESOURCE_DIMENSION(D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D) |
               ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4)),
      uint32_t(uav(ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT))), 0u, uint32_t(uint4),
      uint32_t(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_DCL_THREAD_GROUP) |
               ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4)),
      1u, 1u, 1u,
      uint32_t(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_STORE_UAV_TYPED) |
               ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(13)),
      uint32_t(uav(ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
                   ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                   D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL)),
      0u, uint32_t(immediate), 0u, 0u, 0u, 0u, uint32_t(immediate), nonce, 2u, 3u, 4u,
      uint32_t(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_RET) |
               ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1)),
  };
  std::vector<uint32_t> program(tokens.begin(), tokens.end());
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());

  const uint32_t empty[2] = {0, 8};
  struct Blob {
    DXBCFourCC fourcc;
    const void *data;
    uint32_t size;
  } blobs[] = {
      {DXBC_InputSignature, empty, sizeof(empty)},
      {DXBC_OutputSignature, empty, sizeof(empty)},
      {DXBC_GenericShaderEx, program.data(), uint32_t(program.size() * sizeof(uint32_t))},
  };
  constexpr uint32_t count = sizeof(blobs) / sizeof(blobs[0]);
  std::vector<uint8_t> out(sizeof(DXBCHeader) + count * sizeof(uint32_t));
  std::vector<uint32_t> offsets;
  for (auto &blob : blobs) {
    offsets.push_back(uint32_t(out.size()));
    DXBCBlobHeader bh{blob.fourcc, blob.size};
    out.insert(out.end(), (const uint8_t *)&bh, (const uint8_t *)&bh + sizeof(bh));
    out.insert(out.end(), (const uint8_t *)blob.data, (const uint8_t *)blob.data + blob.size);
  }
  DXBCHeader hdr{};
  hdr.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  hdr.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  hdr.ContainerSizeInBytes = uint32_t(out.size());
  hdr.BlobCount = count;
  std::memcpy(out.data(), &hdr, sizeof(hdr));
  std::memcpy(out.data() + sizeof(hdr), offsets.data(), count * sizeof(uint32_t));
  dxbc::sign(out);
  return out;
}

static void
print_metal_cache_path() {
  auto get_path = reinterpret_cast<void *(*)(void)>(dlsym(RTLD_DEFAULT, "MTLGetShaderCachePath"));
  auto sel_reg = reinterpret_cast<void *(*)(const char *)>(dlsym(RTLD_DEFAULT, "sel_registerName"));
  auto msg_send = reinterpret_cast<const char *(*)(void *, void *)>(dlsym(RTLD_DEFAULT, "objc_msgSend"));
  const char *path = "(unavailable)";
  if (get_path && sel_reg && msg_send) {
    void *ns = get_path();
    if (ns) {
      const char *utf8 = msg_send(ns, sel_reg("UTF8String"));
      if (utf8)
        path = utf8;
    } else {
      path = "(null)";
    }
  }
  std::printf("MULLION-CACHE: metal_cache=%s\n", path);
}

int
main(int argc, char **argv) {
  CHECK(argc == 4);
  void *module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    std::fprintf(stderr, "%s\n", dlerror());
    return 1;
  }
  auto set_exe = reinterpret_cast<PFN_dxn_set_executable_path>(dlsym(module, "mullion_set_executable_path"));
  auto create_d3d11 = reinterpret_cast<decltype(&D3D11CreateDevice)>(dlsym(module, "D3D11CreateDevice"));
  CHECK(set_exe && create_d3d11);

  if (std::strcmp(argv[2], "--none") != 0)
    CHECK(set_exe(argv[2]) == 0);

  uint32_t nonce = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 16));
  auto dxbc = make_cs50_dxbc(nonce);

  {
    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, actual = {};
    CHECK_HR(create_d3d11(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                          &device, &actual, &ctx));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4;
    td.Height = 4;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Com<ID3D11Texture2D> tex;
    CHECK_HR(device->CreateTexture2D(&td, nullptr, &tex));

    Com<ID3D11UnorderedAccessView> uav;
    CHECK_HR(device->CreateUnorderedAccessView(tex.ptr(), nullptr, &uav));

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Com<ID3D11Texture2D> staging;
    CHECK_HR(device->CreateTexture2D(&td, nullptr, &staging));

    const auto t0 = std::chrono::steady_clock::now();
    Com<ID3D11ComputeShader> cs;
    CHECK_HR(device->CreateComputeShader(dxbc.data(), dxbc.size(), nullptr, &cs));
    ID3D11UnorderedAccessView *uavs[] = {uav.ptr()};
    ctx->CSSetShader(cs.ptr(), nullptr, 0);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch(1, 1, 1);
    ctx->CopyResource(staging.ptr(), tex.ptr());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    CHECK_HR(ctx->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped));
    const auto t1 = std::chrono::steady_clock::now();
    const uint32_t *px = static_cast<const uint32_t *>(mapped.pData);
    CHECK(px[0] == nonce && px[1] == 2u && px[2] == 3u && px[3] == 4u);
    ctx->Unmap(staging.ptr(), 0);

    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    print_metal_cache_path();
    std::printf("MULLION-CACHE: compile_us=%lld\n", static_cast<long long>(us));
  }

  std::printf("MULLION-CACHE: PASS\n");
  return 0;
}
