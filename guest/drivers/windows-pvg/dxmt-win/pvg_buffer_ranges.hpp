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

  // For a view longer than every buffer it starts in: the one that holds the
  // most of it, the newest of several alike. A pool and its first mesh begin
  // at one address, so the newest alone could hold next to nothing.
  Allocation *lookupMost(uint64_t address, uint64_t &offset, uint64_t bytes) const {
    Allocation *best = nullptr;
    uint64_t most = 0;
    offset = 0;
    auto it = ranges_.upper_bound(address);
    while (it != ranges_.begin() && most < bytes) {
      --it;
      const uint64_t start = address - it->first;
      const uint64_t length = it->second->length();
      if (start < length && length - start > most) {
        most = length - start;
        offset = start;
        best = it->second;
      }
    }
    return best;
  }
};
