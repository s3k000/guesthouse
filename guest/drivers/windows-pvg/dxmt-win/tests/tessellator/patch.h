// SPDX-License-Identifier: MIT
#pragma once
#include <vector>

// One tessellated patch: places in the domain in 1/32768, and triangles of them.
struct Patch {
  struct Point { int u, v; };
  std::vector<Point> points;
  std::vector<int> triangles; // three of `points` each
  const char *fault = nullptr;
};

enum { INTEGER, POW2, ODD, EVEN }; // partitionings

// factors: a triangle's edges u = 0, v = 0, w = 0 and its inside; a quad's u = 0, v = 0, u = 1, v = 1 and its two insides
Patch ours(bool quad, int partitioning, bool clockwise, const float *factors);
