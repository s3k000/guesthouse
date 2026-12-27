// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>

// The device's residency lock protects the index. Placed resources may
// overlap, even at their first byte. Among equal bases prefer the newest
// live allocation containing the entire requested range.
template<class Allocation>
class PvgBufferRanges {
  std::multimap<uint64_t, Allocation *> ranges_;

public:
  void insert(Allocation *allocation) {
    ranges_.emplace(allocation->gpuAddress(), allocation);
  }

  void erase(Allocation *allocation) {
    auto range = ranges_.equal_range(allocation->gpuAddress());
    for (auto it = range.first; it != range.second; ++it) {
      if (it->second == allocation) {
        ranges_.erase(it);
        break;
      }
    }
  }

  Allocation *lookup(uint64_t address, uint64_t &offset, uint64_t bytes = 1) const {
    auto it = ranges_.upper_bound(address);
    while (it != ranges_.begin()) {
      --it;
      const uint64_t start = address - it->first;
      const uint64_t length = it->second->length();
      if (start < length && bytes <= length - start) {
        offset = start;
        return it->second;
      }
    }
    offset = 0;
    return nullptr;
  }
};
