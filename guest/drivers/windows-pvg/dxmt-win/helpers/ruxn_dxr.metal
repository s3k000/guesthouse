// Copyright 2026 Guesthouse contributors
// SPDX-License-Identifier: MIT
// Instance conversion adapted from KosmicKrisp libkk/kk_acceleration.cl.
// Included with ordinary host pointers by the CPU tests as well.
#ifdef __METAL_VERSION__
#include <metal_stdlib>
using namespace metal;
#endif

struct RTParams {
  ulong dst, src, instances, token, resource_id, size;
  uint type, count, pointers, copy;
};

static inline void rt_prepare(constant RTParams &p, uint i) {
  device ulong *header = (device ulong *)p.dst;
  ulong offset = 64 + ((4ul * p.count + 7) & ~7ul);
  if (i == 0) {
    header[0] = p.token;
    header[1] = p.resource_id;
    header[2] = p.size;
    header[3] = ulong(p.type) | (2ul << 32);
    header[4] = p.type == 2 ? offset : 0ul;
    for (uint j = 5; j < 8; j++)
      header[j] = 0;
  }
  if (i >= p.count)
    return;
  device uint *sbt = (device uint *)(header + 8);
  device ulong *saved = (device ulong *)(p.dst + offset + 64ul * i);
  if (p.copy) {
    for (uint k = 0; k < 8; ++k)
      saved[k] = ((device const ulong *)(p.src + offset + 64ul * i))[k];
    sbt[i] = ((device const uint *)(p.src + 64))[i];
    return;
  }
  device const uint *src = p.pointers ? (device const uint *)((device const ulong *)p.src)[i]
                                      : (device const uint *)(p.src + 64ul * i);
  for (uint k = 0; k < 8; ++k)
    saved[k] = src ? ((device const ulong *)src)[k] : 0ul;
  device uint *out = (device uint *)(p.instances + 72ul * i);
  for (uint col = 0; col < 4; col++)
    for (uint row = 0; row < 3; row++)
      out[col * 3 + row] = src ? src[row * 4 + col] : 0u;
  uint id_mask = src ? src[12] : 0u;
  uint offset_flags = src ? src[13] : 0u;
  ulong child = src ? ((device const ulong *)src)[7] : 0ul;
  out[12] = (offset_flags >> 24) & 15u;
  out[13] = id_mask >> 24;
  out[14] = offset_flags & 0x00ffffffu;
  out[15] = id_mask & 0x00ffffffu;
  ((device ulong *)out)[8] = child ? *(device const ulong *)child : ~0ul;
  sbt[i] = child ? out[14] : 0u;
}

// Captured descriptors have D3D12_RAYTRACING_GEOMETRY_DESC layout.
// Store relative offsets so compact and clone need no fixups.
struct RTCapture {
  ulong base, desc, payload, src, indices, transform;
  uint count, stride, bytes, dst_stride, format, index_bytes, flags, vertices;
};

static inline void rt_capture(constant RTCapture &p, uint i) {
  bool boxes = p.dst_stride == 24;
  ulong skip = p.transform ? 48ul : 0ul;
  if (!i) {
    device ulong *d = (device ulong *)(p.base + p.desc);
    d[0] = ulong(boxes) | (ulong(p.flags) << 32);
    d[1] = boxes ? ulong(p.count) : (skip ? p.payload : 0ul);
    d[2] = boxes ? p.payload : (ulong(p.format) << 32);
    d[3] = boxes ? 24ul : (ulong(p.count) << 32);
    d[4] = 0;
    d[5] = boxes ? 0ul : p.payload + skip;
    d[6] = boxes ? 0ul : ulong(p.dst_stride);
    if (skip)
      for (uint j = 0; j < 12; ++j)
        ((device uint *)(p.base + p.payload))[j] = ((device const uint *)p.transform)[j];
    if (p.count & 1u && p.dst_stride == 12)
      *(device uint *)(p.base + p.payload + skip + ulong(p.count) * 12) = 0;
  }
  if (i >= p.count)
    return;
  uint index = p.index_bytes == 4 ? ((device const uint *)p.indices)[i] :
               p.index_bytes == 2 ? ((device const ushort *)p.indices)[i] : i;
  device const uchar *src = (device const uchar *)(p.src + ulong(index) * p.stride);
  device uchar *dst = (device uchar *)(p.base + p.payload + skip + ulong(i) * p.dst_stride);
  for (uint j = 0; j < 24 && j < p.dst_stride; ++j)
    dst[j] = index < p.vertices && j < p.bytes ? src[j] : 0;
}

struct RTRepack {
  ulong src, dst;
  uint count, stride, bytes, pad;
};

static inline void rt_repack(constant RTRepack &p, uint i) {
  if (i >= p.count)
    return;
  device const uchar *src = (device const uchar *)(p.src + ulong(i) * p.stride);
  device uchar *dst = (device uchar *)(p.dst + ulong(i) * p.bytes);
  for (uint k = 0; k < 16 && k < p.bytes; ++k)
    dst[k] = src[k];
}

#ifdef __METAL_VERSION__
[[kernel]] void ruxn_rt_prepare(constant RTParams &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  rt_prepare(p, i);
}

[[kernel]] void ruxn_rt_capture(constant RTCapture &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  rt_capture(p, i);
}

[[kernel]] void ruxn_rt_copy(constant ulong *p [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  if (i < p[2])
    ((device ulong *)p[0])[i] = ((device const ulong *)p[1])[i];
}

[[kernel]] void ruxn_rt_repack(constant RTRepack &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  rt_repack(p, i);
}

// Host compaction may be smaller than the header and contribution array.
// A current-size request supplies the exact size instead of a lower bound.
[[kernel]] void ruxn_rt_size(constant ulong *p [[buffer(0)]]) {
  device ulong *dst = (device ulong *)p[0];
  *dst = p[2] ? p[1] : max(*dst, p[1]);
}
#endif
