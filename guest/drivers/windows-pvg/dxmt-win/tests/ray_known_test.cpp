// SPDX-License-Identifier: MIT
// Random writes to two buffers by two queues, beside a memory that knows all of
// them. What RayKnown says it knows must be so, and what a program does usually
// it must know.
#include "../pvg_ray_known.hpp"
#include <cstdio>
#include <random>
#include <vector>

using namespace dxmt;
static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(failed++ < 10 && printf("FAIL line %d: %s\n", __LINE__, #x)))

int
main() {
  std::mt19937 random(1);
  auto of = [&](uint32_t n) { return random() % n; };
  uint32_t looks = 0, known = 0, learned = 0;
  for (int program = 0; program < 400; ++program) {
    RayKnown k;
    std::vector<uint8_t> memory[2] = {std::vector<uint8_t>(1024), std::vector<uint8_t>(1024)}, bytes(1024);
    for (auto &m : memory)
      for (auto &b : m)
        b = uint8_t(random());
    int queues[2] = {};
    for (int step = 0; step < 300; ++step) {
      uint32_t b = of(2), at = of(16) * 32 + (of(8) ? 0 : 16);
      auto *q = &queues[of(10) == 0];
      if (of(3)) {
        k.follow(b + 1, at, q);
        auto p = k.look(b + 1, at, q);
        uint32_t now;
        memcpy(&now, &memory[b][at], 4);
        ++looks;
        known += p.known;
        CHECK(!p.known || p.shader == now);
        if (!p.known && of(2)) { // the GPU is asked, and others write meanwhile
          if (!of(4)) {
            memory[b][at + 1] ^= 0x55;
            k.written(b + 1, at + 1, 1, q, [] { return nullptr; });
          }
          k.learn(p, now);
          ++learned;
        }
      } else if (of(40) == 0) {
        k.gone(b + 1);
        for (auto &x : memory[b])
          x = uint8_t(random());
      } else {
        uint32_t size = of(4) ? 32 * (1 + of(6)) : 1 + of(200), to = of(4) ? at : of(700);
        for (auto &x : bytes)
          x = uint8_t(random());
        memcpy(&memory[b][to], bytes.data(), size);
        bool seen = of(6);
        k.written(b + 1, to, size, q, [&] { return seen ? bytes.data() : nullptr; });
      }
    }
  }
  CHECK(known > looks / 4 && learned > 1000);
  // As a game does it: one copy of the whole table each picture, then launches.
  RayKnown k;
  int queue = 0;
  uint32_t table[24] = {};
  for (uint32_t i = 0; i < 100; ++i) {
    for (uint32_t r = 0; r < 3; ++r)
      k.follow(7, 32 * r, &queue), table[8 * r] = i * 10 + r;
    k.written(7, 0, sizeof(table), &queue, [&] { return reinterpret_cast<uint8_t *>(table); });
    for (uint32_t r = 0; r < 3; ++r) {
      auto p = k.look(7, 32 * r, &queue);
      CHECK(p.known && p.shader == i * 10 + r);
    }
  }
  k.written(7, 40, UINT64_MAX - 40, &queue, [] { return nullptr; }); // to the end, whatever that is
  CHECK(k.look(7, 0, &queue).known && !k.look(7, 32, &queue).known && !k.look(7, 64, &queue).known);
  printf("Ray records known: %s, %u of %u\n", failed ? "FAILED" : "passed", known, looks);
  return failed != 0;
}
