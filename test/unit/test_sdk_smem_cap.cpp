// SPDX-FileCopyrightText: Copyright (c) 2026, JAESOL SHIN
// SPDX-License-Identifier: PostgreSQL
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

enum cudaFuncAttribute { cudaFuncAttributeMaxDynamicSharedMemorySize };
struct cudaFuncAttributes { int maxDynamicSharedSizeBytes; };
constexpr int cudaSuccess = 0;
static int device = 0;
static bool read_fails = false;
static bool set_fails = false;
static std::array<int, 2> cap{49152, 49152};
static std::array<int, 2> sets{0, 0};

static int cudaFuncGetAttributes(cudaFuncAttributes* attrs, void (*)())
{
  attrs->maxDynamicSharedSizeBytes = cap[device];
  return read_fails ? 1 : cudaSuccess;
}

static int cudaFuncSetAttribute(void (*)(), cudaFuncAttribute, int value)
{
  if (set_fails) return 1;
  cap[device] = value;
  ++sets[device];
  return cudaSuccess;
}

#include "smem_utils.cuh"
#ifdef SDK_SMEM_STOCK
using cuvs::neighbors::detail::safely_launch_kernel_with_smem_size;
#else
using cuvs::neighbors::detail::launch_kernel_with_context_smem_cap;
#endif

static void kernel() {}

template <typename Launch>
static void launch_with_cap(uint32_t bytes, const Launch& launch)
{
#ifdef SDK_SMEM_STOCK
  safely_launch_kernel_with_smem_size(&kernel, bytes, launch);
#else
  launch_kernel_with_context_smem_cap(&kernel, bytes, launch);
#endif
}

static void require(bool v, const char* why)
{
  if (!v) {
    std::fprintf(stderr, "%s\n", why);
    std::exit(1);
  }
}

static void search(int gpu, uint32_t bytes)
{
  device = gpu;
  launch_with_cap(bytes, [&](auto const&) {
    require(cap[device] >= static_cast<int>(bytes), "launch exceeds this device's cap");
  });
}

int main(int argc, char** argv)
{
  require(argc == 2, "usage: test_sdk_smem_cap warm|opt-in|errors");
  if (std::strcmp(argv[1], "warm") == 0) {
    search(0, 3400);
    search(1, 3400);
    search(1, 6984);
    search(0, 6984);
    require(cap == std::array<int, 2>{49152, 49152}, "the default cap was lowered");
    require(sets == std::array<int, 2>{0, 0}, "sufficient cap reached setter");
  } else if (std::strcmp(argv[1], "opt-in") == 0) {
    search(0, 60000);
    search(1, 60000);
    search(0, 70000);
    search(1, 55000);
    require(cap == std::array<int, 2>{70000, 60000}, "devices did not keep their own caps");
    require(sets == std::array<int, 2>{2, 1}, "unexpected setter calls");
    // Recreate the context with its device default. An old receipt cannot be reused.
    cap[0] = 49152;
    search(0, 60000);
    require(cap[0] == 60000 && sets[0] == 3, "recreated context reused a stale cap");
  } else {
    require(std::strcmp(argv[1], "errors") == 0, "unknown test");
    for (int i = 0; i < 2; ++i) {
      read_fails = i == 0;
      set_fails = i == 1;
      bool caught = false;
      try {
        launch_with_cap(60000, [](auto const&) {
          require(false, "attribute error did not prevent launch");
        });
      } catch (const std::runtime_error&) {
        caught = true;
      }
      require(caught && sets[0] == 0, "attribute error did not propagate");
    }
  }
}
