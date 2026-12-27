// SPDX-License-Identifier: MIT
//
// The tessellator of the mesh route, air_tessellation.metal itself, run as an object group and its mesh groups would.
#include AIR_TESSELLATION
#include "patch.h"
#include <cstring>

// what convert_dxbc_tesselator_domain_shader declares for factors up to 64
static constexpr int kMost = (65 + 1) * 2 + 1;

template <partitioning P>
static Patch
run(bool quad, bool clockwise, const float *f) {
  static int data[256 * sizeof(TessMeshWorkload) / sizeof(int)];
  int count = 0;
  Patch out;
  memset(data, 0x55, sizeof(data));
  if (quad)
    gen_workload_quad_impl<P>(7, &count, data, f[4], f[5], f[0], f[1], f[2], f[3]);
  else
    gen_workload_triangle_impl<P>(7, &count, data, f[3], f[0], f[1], f[2]);
  if (count > 256) {
    out.fault = "more strips than there is room for";
    return out;
  }
  for (int w = 0; w < count; w++) {
    const int base = int(out.points.size());
    int vertices = 0;
    for (domain_location at; (at = get_domain_location_impl<P>(w, vertices, data)).active; vertices++)
      out.points.push_back({int(lrintf(at.uv.x * 32768)), int(lrintf(at.uv.y * 32768))});
    metal::mesh_data mesh;
    if (clockwise)
      generatePrimitiveTriangle(w, data, mesh);
    else
      generatePrimitiveTriangleCCW(w, data, mesh);
    if (mesh.outside || mesh.primitives > kMost || vertices > kMost)
      out.fault = "past what a mesh may hold";
    if (get_domain_patch_index(w, data) != 7)
      out.fault = "another patch's number";
    for (int i = 0; i < 3 * mesh.primitives && !out.fault; i++) {
      if (mesh.index[i] < 0 || mesh.index[i] >= vertices)
        out.fault = "a triangle with a corner that is not there";
      out.triangles.push_back(base + mesh.index[i]);
    }
  }
  return out;
}

Patch
ours(bool quad, int partition, bool clockwise, const float *f) {
  switch (partition) {
  case INTEGER: return run<partitioning::integer>(quad, clockwise, f);
  case POW2: return run<partitioning::pow2>(quad, clockwise, f);
  case ODD: return run<partitioning::fractional_odd>(quad, clockwise, f);
  default: return run<partitioning::fractional_even>(quad, clockwise, f);
  }
}
