// SPDX-License-Identifier: MIT
#include "../pvg_buffer_ranges.hpp"
#include <cassert>
#include <cstdio>

struct Allocation {
  uint64_t base, bytes;
  uint64_t gpuAddress() const { return base; }
  uint64_t length() const { return bytes; }
};

int main() {
  PvgBufferRanges<Allocation> ranges;
  Allocation old{0x100000, 0x400000}, alias = old;
  Allocation inner{0x200000, 0x10000}, short_alias{old.base, 64};
  uint64_t offset = 1;
  ranges.insert(&old);
  ranges.insert(&alias);
  assert(ranges.lookup(alias.base, offset) == &alias && offset == 0);
  ranges.erase(&old);
  assert(ranges.lookup(alias.base + 4, offset) == &alias && offset == 4);
  ranges.insert(&inner);
  ranges.insert(&short_alias);
  assert(ranges.lookup(alias.base, offset) == &short_alias);
  assert(ranges.lookup(alias.base, offset, 64) == &short_alias);
  assert(ranges.lookup(alias.base + 4, offset, 61) == &alias && offset == 4);
  assert(ranges.lookup(inner.base, offset, 0x10001) == &alias && offset == 0x100000);
  assert(!ranges.lookup(alias.base + 1, offset, UINT64_MAX) && offset == 0);
  assert(!ranges.lookup(alias.base + 1, offset, alias.bytes) && offset == 0);

  // A mesh pool and its first mesh can share a base address. The index
  // view covers the pool, including meshes beyond the first allocation.
  Allocation pool{0x100683a0000, 256u << 20}, mesh{pool.base, 0x15410};
  ranges.insert(&pool);
  ranges.insert(&mesh);
  assert(ranges.lookup(pool.base, offset, pool.bytes) == &pool && offset == 0);
  assert(ranges.lookup(pool.base, offset, mesh.bytes) == &mesh && offset == 0);
  ranges.erase(&pool);
  assert(!ranges.lookup(pool.base, offset, pool.bytes));
  ranges.erase(&mesh);
  assert(ranges.lookup(alias.base + 64, offset) == &alias && offset == 64);
  assert(ranges.lookup(inner.base, offset) == &inner && offset == 0);
  assert(ranges.lookup(0x300000, offset) == &alias && offset == 0x200000);
  assert(!ranges.lookup(0x500000, offset) && offset == 0);
  ranges.erase(&inner);
  ranges.erase(&short_alias);
  assert(ranges.lookup(alias.base, offset) == &alias);
  ranges.erase(&alias);
  assert(!ranges.lookup(0x200000, offset));

  // Views longer than what exists. The rest of the pool is longer than the
  // mesh at its start, which is newer, and than the buffer around both.
  ranges.insert(&pool);
  ranges.insert(&mesh);
  assert(ranges.lookupMost(pool.base, offset, pool.bytes + 2) == &pool && offset == 0);
  assert(ranges.lookupMost(pool.base + 6, offset, UINT64_MAX) == &pool && offset == 6);
  Allocation around{pool.base - 0x10000, 0x20000};
  ranges.insert(&around);
  assert(ranges.lookupMost(pool.base, offset, pool.bytes + 2) == &pool && offset == 0);
  ranges.erase(&pool);
  assert(ranges.lookupMost(pool.base, offset, pool.bytes) == &mesh && offset == 0);
  assert(ranges.lookupMost(pool.base + 0x8000, offset, pool.bytes) == &mesh && offset == 0x8000);
  ranges.erase(&mesh);
  assert(ranges.lookupMost(pool.base, offset, pool.bytes) == &around && offset == 0x10000);
  // A view that fits gets what lookup finds, one of no buffer nothing.
  Allocation twin = around;
  ranges.insert(&twin);
  for (uint64_t bytes : {uint64_t(1), uint64_t(0x10000)})
    assert(ranges.lookupMost(pool.base, offset, bytes) == ranges.lookup(pool.base, offset, bytes));
  assert(ranges.lookupMost(pool.base, offset, pool.bytes) == &twin);
  assert(!ranges.lookupMost(pool.base + 0x10000, offset, 4) && offset == 0);
  assert(!ranges.lookupMost(0, offset, 4) && offset == 0);
  puts("Overlapping, nested and replaced D3D12 VA ranges passed");
}
