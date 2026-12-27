// SPDX-License-Identifier: MIT
//
// The mesh route's tessellator against Microsoft's published one, on the CPU (check-tessellator.py). How a ring is cut
// into triangles is free in Direct3D, the points are not: so the points have to be the same, the triangles have to
// cover the patch once, all the same way round, without a gap.
#include "patch.h"
#include "tessellator.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>

static const char *const kPartition[] = {"integer", "pow2", "odd", "even"};

static Patch
microsofts(bool quad, int partition, bool clockwise, const float *f) {
  static auto t = std::make_unique<CHWTessellator>();
  static const PIPE_TESSELLATOR_PARTITIONING kind[] = {
      PIPE_TESSELLATOR_PARTITIONING_INTEGER, PIPE_TESSELLATOR_PARTITIONING_POW2,
      PIPE_TESSELLATOR_PARTITIONING_FRACTIONAL_ODD, PIPE_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN};
  t->Init(kind[partition], clockwise ? PIPE_TESSELLATOR_OUTPUT_TRIANGLE_CW : PIPE_TESSELLATOR_OUTPUT_TRIANGLE_CCW);
  if (quad)
    t->TessellateQuadDomain(f[0], f[1], f[2], f[3], f[4], f[5]);
  else
    t->TessellateTriDomain(f[0], f[1], f[2], f[3]);
  Patch out;
  for (int i = 0; i < t->GetPointCount(); i++)
    out.points.push_back({int(lrintf(t->GetPoints()[i].u * 32768)), int(lrintf(t->GetPoints()[i].v * 32768))});
  for (int i = 0; i < t->GetIndexCount(); i++)
    out.triangles.push_back(t->GetIndices()[i]);
  return out;
}

using Place = std::pair<int, int>;

struct Shape {
  std::set<Place> points;
  std::map<std::pair<Place, Place>, int> open; // directed sides without the other way round
  double area = 0;                             // of the whole domain, 1; with the sign of the way round
  int triangles = 0, flat = 0, turned = 0;
};

static Shape
shape(const Patch &p, bool quad) {
  Shape s;
  for (size_t i = 0; i + 2 < p.triangles.size(); i += 3) {
    Place c[3];
    for (int k = 0; k < 3; k++)
      c[k] = {p.points[p.triangles[i + k]].u, p.points[p.triangles[i + k]].v};
    if (c[0] == c[1] || c[1] == c[2] || c[2] == c[0]) {
      s.flat++;
      continue;
    }
    const double a = (double(c[1].first - c[0].first) * (c[2].second - c[0].second) -
                      double(c[2].first - c[0].first) * (c[1].second - c[0].second)) / (32768.0 * 32768) / (quad ? 2 : 1);
    s.area += a;
    s.turned += a < 0;
    s.triangles++;
    for (int k = 0; k < 3; k++) {
      s.points.insert(c[k]);
      const auto a_side = std::make_pair(c[k], c[(k + 1) % 3]), back = std::make_pair(a_side.second, a_side.first);
      if (auto at = s.open.find(back); at != s.open.end()) {
        if (!--at->second)
          s.open.erase(at);
      } else {
        s.open[a_side]++;
      }
    }
  }
  return s;
}

static bool
on_edge(Place a, Place b, bool quad) {
  auto both = [&](auto f) { return f(a) && f(b); };
  return both([](Place p) { return p.first == 0; }) || both([](Place p) { return p.second == 0; }) ||
         (quad ? both([](Place p) { return p.first == 32768; }) || both([](Place p) { return p.second == 32768; })
               : both([](Place p) { return p.first + p.second == 32768; }));
}

static int
away(const std::set<Place> &from, const std::set<Place> &to) {
  constexpr int kNear = 4; // ours has half the bits
  int n = 0;
  for (auto p : from) {
    bool found = false;
    for (auto at = to.lower_bound({p.first - kNear, -9}); !found && at != to.end() && at->first <= p.first + kNear; ++at)
      found = std::abs(at->second - p.second) <= kNear;
    n += !found;
  }
  return n;
}

static std::map<std::string, std::pair<int, std::string>> faults;
static int cases;

static void
check(bool quad, int partition, bool clockwise, const float *f) {
  char text[200];
  const Patch a = ours(quad, partition, clockwise, f), b = microsofts(quad, partition, clockwise, f);
  const Shape s = shape(a, quad), r = shape(b, quad);
  int gaps = 0;
  for (auto &side : s.open)
    gaps += !on_edge(side.first.first, side.first.second, quad);
  auto say = [&](const char *what, double got, double wanted) {
    snprintf(text, sizeof(text), "%g %g %g %g %g %g: %g, Microsoft's %g", f[0], f[1], f[2], f[3], quad ? f[4] : 0,
             quad ? f[5] : 0, got, wanted);
    auto &at = faults[std::string(quad ? "quad " : "triangle ") + kPartition[partition] + ": " + what];
    if (!at.first++)
      at.second = text;
  };
  cases++;
  if (a.fault)
    return say(a.fault, 0, 0);
  if (const int n = away(r.points, s.points)) say("points missing", n, 0);
  if (const int n = away(s.points, r.points)) say("points too many", n, 0);
  if (s.triangles != r.triangles) say("number of triangles", s.triangles, r.triangles);
  if (std::abs(s.area - r.area) > 1e-3) say("area", s.area, r.area);
  if (s.turned != 0 && s.turned != s.triangles) say("triangles the other way round", std::min(s.turned, s.triangles - s.turned), 0);
  if ((s.turned > 0) != (r.turned > 0)) say("the whole patch the other way round", s.turned, r.turned);
  if (gaps) say("sides inside with one triangle", gaps, 0);
}

// tessellator PART: 0 to 7, a domain and a partitioning
int
main(int argc, char **argv) {
  const int part = argc > 1 ? atoi(argv[1]) : -1;
  srand(1 + part);
  auto any = [](float most) { return 1 + (most - 1) * float(rand()) / float(RAND_MAX); };
  for (int quad = 0; quad < 2; quad++)
    for (int partition = 0; partition < 4; partition++) {
      if (part >= 0 && part != 4 * quad + partition)
        continue;
      for (int clockwise = 0; clockwise < 2; clockwise++) {
        float f[6];
        for (int k = 0; k <= 4 * 64; k++) { // all the same, in quarters
          std::fill(f, f + 6, k / 4.0f);
          if (partition == POW2 && (k % 4 || (k / 4) & (k / 4 - 1)))
            continue;
          check(quad, partition, clockwise, f);
        }
        for (int k = 0; k < 1500; k++) { // each its own, small ones more often, some whole
          const float most = k % 3 ? k % 3 == 1 ? 6 : 20 : 64;
          for (auto &x : f) {
            x = k % 5 ? any(most) : std::round(any(most));
            if (partition == POW2) // the hull shader rounds these itself
              x = 1 << rand() % 7;
          }
          check(quad, partition, clockwise, f);
        }
        const float nothing[][6] = {{0, 4, 4, 4, 4, 4}, {4, -1, 4, 4, 4, 4}, {4, 4, NAN, 4, 4, 4}, {4, 4, 4, 4, 0, 0}};
        for (auto &n : nothing)
          check(quad, partition, clockwise, n);
      }
    }
  for (auto &x : faults)
    printf("%6d x %s\n         first: %s\n", x.second.first, x.first.c_str(), x.second.second.c_str());
  printf("tessellator_test: %d patches, %s\n", cases, faults.empty() ? "PASS" : "FAIL");
  return !faults.empty();
}
