// SPDX-License-Identifier: MIT
// From dxmt-win, run:
//   c++ -std=c++17 -Wall -Wextra -Werror tests/texture_limits_test.cpp -o /tmp/texture-limits && /tmp/texture-limits
#include "../pvg_texture_limits.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main() {
  using dxmt::TextureInLimits;
  assert(TextureInLimits(1, 16384, 1, 2048, 1) && TextureInLimits(1, 1, 0, 1, 1));
  assert(TextureInLimits(2, 16384, 16384, 2048, 1) && TextureInLimits(3, 2048, 2048, 2048, 1));
  for (uint32_t samples : {1, 2, 4, 8})
    assert(TextureInLimits(2, 64, 64, 1, samples));
  for (uint32_t samples : {0u, 3u, 16u, 2048u, ~0u})
    assert(!TextureInLimits(2, 64, 64, 1, samples));
  assert(!TextureInLimits(1, 64, 1, 1, 2) && !TextureInLimits(3, 64, 64, 64, 4));
  // Only the low half of the width would fit.
  assert(!TextureInLimits(2, (1ull << 32) + 16, 16, 1, 1) && !TextureInLimits(1, ~0ull, 1, 1, 1));
  assert(!TextureInLimits(2, 16385, 1, 1, 1) && !TextureInLimits(2, 1, 16385, 1, 1) && !TextureInLimits(2, 1, 1, 2049, 1));
  assert(!TextureInLimits(3, 2049, 1, 1, 1) && !TextureInLimits(3, 1, 2049, 1, 1) && !TextureInLimits(3, 1, 1, 2049, 1));
  assert(!TextureInLimits(2, 0, 1, 1, 1) && !TextureInLimits(2, 1, 0, 1, 1) && !TextureInLimits(2, 1, 1, 0, 1));
  assert(!TextureInLimits(0, 1, 1, 1, 1) && !TextureInLimits(4, 1, 1, 1, 1) && !TextureInLimits(~0u, 1, 1, 1, 1));

  using dxmt::BufferInLimits;
  using dxmt::FitsHeap;
  assert(BufferInLimits(1) && BufferInLimits(5ull << 30) && !BufferInLimits(~0ull) && !BufferInLimits(~0ull - 65535));
  assert(FitsHeap(65536, 0, 65536) && FitsHeap(65536, 65536, 131072) && FitsHeap(5ull << 30, 0, 5ull << 30));
  assert(!FitsHeap(65537, 0, 65536) && !FitsHeap(65536, 1, 65536) && !FitsHeap(1, 65537, 65536));
  // Their sum is 0.
  assert(!FitsHeap(65536, ~0ull - 65535, 65536) && !FitsHeap(~0ull - 65535, 65536, 1ull << 32));
  puts("texture_limits_test: PASS");
}
