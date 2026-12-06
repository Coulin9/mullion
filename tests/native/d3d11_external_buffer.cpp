// Verify D3D11 DYNAMIC external shared-memory buffers: NO_OVERWRITE promotion and DISCARD rotation.
#include <windows.h>
#include <d3d11.h>
#include <directx-native/dxn_embedder.h>
#include <directx-native/dxn_shm.h>
#include "com/com_pointer.hpp"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition);                                                      \
      return 1;                                                                                                        \
    }                                                                                                                  \
  } while (0)
#define CHECK_HR(call) CHECK(SUCCEEDED(call))

using mullion::Com;

struct ShmSlot {
  int fd = -1;
  void *ptr = nullptr;
  size_t len = 0;

  bool init(size_t size) {
    len = static_cast<size_t>(dxn_shm_page_align(size));
    fd = dxn_shm_create(len);
    if (fd < 0)
      return false;
    ptr = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
      ptr = nullptr;
      close(fd);
      fd = -1;
      return false;
    }
    return true;
  }

  ~ShmSlot() {
    if (ptr)
      munmap(ptr, len);
    if (fd >= 0)
      close(fd);
  }
};

int
main(int argc, char **argv) {
  CHECK(argc == 2);
  void *module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    std::fprintf(stderr, "%s\n", dlerror());
    return 1;
  }

  auto create_device = reinterpret_cast<decltype(&D3D11CreateDevice)>(dlsym(module, "D3D11CreateDevice"));
  auto bind_fd = reinterpret_cast<PFN_dxn_d3d11_buffer_bind_external_fd>(
      dlsym(module, "mullion_d3d11_buffer_bind_external_fd"));
  auto ext_cookie = reinterpret_cast<PFN_dxn_d3d11_buffer_external_cookie>(
      dlsym(module, "mullion_d3d11_buffer_external_cookie"));
  CHECK(create_device && bind_fd && ext_cookie);

  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  CHECK_HR(create_device(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                         &device, nullptr, &ctx));

  // Unaligned ByteWidth (1 MiB + 16) over page-aligned shm backing.
  constexpr uint32_t kWidth = (1u << 20) + 16u;
  std::vector<uint8_t> init_data(kWidth, 0xA1);
  D3D11_SUBRESOURCE_DATA init {};
  init.pSysMem = init_data.data();

  D3D11_BUFFER_DESC dyn_desc {};
  dyn_desc.ByteWidth = kWidth;
  dyn_desc.Usage = D3D11_USAGE_DYNAMIC;
  dyn_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  dyn_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

  Com<ID3D11Buffer> dyn;
  CHECK_HR(device->CreateBuffer(&dyn_desc, &init, &dyn));

  D3D11_BUFFER_DESC stg_desc {};
  stg_desc.ByteWidth = kWidth;
  stg_desc.Usage = D3D11_USAGE_STAGING;
  stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  Com<ID3D11Buffer> staging;
  CHECK_HR(device->CreateBuffer(&stg_desc, nullptr, &staging));

  ShmSlot slot0, slot1;
  CHECK(slot0.init(kWidth) && slot1.init(kWidth));

  // Validation: reject staging buffer, unaligned backing, duplicate cookie.
  CHECK(FAILED(bind_fd(staging.ptr(), slot0.fd, slot0.len, 0)));
  CHECK(FAILED(bind_fd(dyn.ptr(), slot0.fd, kWidth, 0)));
  CHECK_HR(bind_fd(dyn.ptr(), slot0.fd, slot0.len, 7));
  CHECK(FAILED(bind_fd(dyn.ptr(), slot1.fd, slot1.len, 7)));

  // NO_OVERWRITE promotion without prior DISCARD must preserve initial data and alias slot0.
  D3D11_MAPPED_SUBRESOURCE mapped {};
  CHECK_HR(ctx->Map(dyn.ptr(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped));
  uint32_t cookie = 0;
  CHECK(ext_cookie(dyn.ptr(), mapped.pData, &cookie) == 0 && cookie == 7);
  auto *guest0 = static_cast<uint8_t *>(slot0.ptr);
  CHECK(guest0[0] == 0xA1 && guest0[kWidth - 1] == 0xA1);
  // Simulate zero-copy guest write directly into slot0.
  std::memset(guest0 + 64, 0xB2, 64);
  ctx->Unmap(dyn.ptr(), 0);

  ctx->CopyResource(staging.ptr(), dyn.ptr());
  CHECK_HR(ctx->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped));
  auto *readback = static_cast<const uint8_t *>(mapped.pData);
  CHECK(readback[0] == 0xA1 && readback[64] == 0xB2 && readback[127] == 0xB2 && readback[kWidth - 1] == 0xA1);
  ctx->Unmap(staging.ptr(), 0);

  // DISCARD rotation onto slot1.
  CHECK_HR(bind_fd(dyn.ptr(), slot1.fd, slot1.len, 8));
  CHECK_HR(ctx->Map(dyn.ptr(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
  CHECK(ext_cookie(dyn.ptr(), mapped.pData, &cookie) == 0 && cookie == 8);
  auto *guest1 = static_cast<uint8_t *>(slot1.ptr);
  std::memset(guest1, 0xC3, kWidth);
  ctx->Unmap(dyn.ptr(), 0);

  ctx->CopyResource(staging.ptr(), dyn.ptr());
  CHECK_HR(ctx->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped));
  readback = static_cast<const uint8_t *>(mapped.pData);
  CHECK(readback[0] == 0xC3 && readback[kWidth - 1] == 0xC3);
  ctx->Unmap(staging.ptr(), 0);

  std::fprintf(stderr, "PASS mullion d3d11_external_buffer\n");
  return 0;
}
