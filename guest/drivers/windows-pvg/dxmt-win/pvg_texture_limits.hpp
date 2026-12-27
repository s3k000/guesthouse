// SPDX-License-Identifier: MIT
// Direct3D 12's limits of a resource, in the width of its descriptor's fields.
// Metal's own take less room: a wide one would be another, smaller texture.
#pragma once

#include <cstdint>

namespace dxmt {

// rank: 1, 2 or 3 sides. layers: the third side of a volume.
inline bool
TextureInLimits(unsigned rank, uint64_t width, uint32_t height, uint32_t layers, uint32_t samples) {
  const uint32_t side = rank == 3 ? 2048 : 16384;
  if (rank < 1 || rank > 3 || !width || width > side || !layers || layers > 2048)
    return false;
  if (rank > 1 && (!height || height > side))
    return false;
  // 16 samples and more are for Direct3D to allow and not for this GPU.
  return samples == 1 || (rank == 2 && (samples == 2 || samples == 4 || samples == 8));
}

// More than any Mac has. Sizes below can be rounded up without a wrap.
inline bool
BufferInLimits(uint64_t width) {
  return width <= 1ull << 40;
}

inline bool
FitsHeap(uint64_t size, uint64_t offset, uint64_t heap_size) {
  return offset <= heap_size && size <= heap_size - offset;
}

} // namespace dxmt
