// SPDX-License-Identifier: MIT
// What the records of ray generation shaders name, as far as the processor can
// know when lists are handed over. Programs write their tables with copies from
// upload memory, which stand in the lists in order. Whoever asks the GPU
// (pvg_ray_launch.hpp) need not, where this knows. Only for buffers no shader
// may write and that share their memory with no other: nothing else is seen.
// No Windows and no Metal in here, for tests/ray_known_test.cpp.
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace dxmt {

// A record's place in a buffer, and its state when it was looked at.
struct RayPlace {
  uint64_t buffer = 0, offset = 0, version = 0;
  uint32_t shader = 0; // the first word of the identifier
  bool known = false;
};

class RayKnown {
public:
  struct Record {
    uint32_t shader = 0;
    bool known = false;
    uint64_t version = 0;
    const void *queue = nullptr;
  };
  using State = std::map<std::pair<uint64_t, uint64_t>, Record>;

private:
  static constexpr uint64_t RecordBytes = 32; // of which the identifier is all
  static constexpr size_t Most = 4096;
  State records_;
  uint64_t clock_ = 0; // never the same version twice, also after gone()
  std::mutex lock_;

  void
  forget(Record &r) {
    r.known = false;
    r.version = ++clock_;
  }

public:
  // From now on copies to this place are followed.
  void
  follow(uint64_t buffer, uint64_t offset, const void *queue) {
    std::lock_guard guard(lock_);
    if (records_.size() >= Most)
      records_.clear();
    auto [i, fresh] = records_.try_emplace({buffer, offset});
    // The order of two queues' work is not seen here: the last to launch has it.
    if (fresh || i->second.queue != queue) {
      forget(i->second);
      i->second.queue = queue;
    }
  }

  // Something writes there. from() gives the bytes, or null if nobody knows them;
  // it is called only when a record is hit.
  template <typename From>
  void
  written(uint64_t buffer, uint64_t offset, uint64_t size, const void *queue, From &&from) {
    std::lock_guard guard(lock_);
    auto i = records_.lower_bound({buffer, offset < RecordBytes ? 0 : offset - RecordBytes + 1});
    const uint8_t *bytes = nullptr;
    bool asked = false;
    for (; i != records_.end() && i->first.first == buffer && i->first.second - offset + RecordBytes < size + RecordBytes; ++i) {
      auto at = i->first.second;
      auto &r = i->second;
      forget(r);
      if (at < offset || size < RecordBytes || at - offset > size - RecordBytes || r.queue != queue)
        continue; // a part of it, or another queue
      if (!std::exchange(asked, true))
        bytes = from();
      if (bytes) {
        memcpy(&r.shader, bytes + (at - offset), sizeof(r.shader));
        r.known = true;
      }
    }
  }

  RayPlace
  look(uint64_t buffer, uint64_t offset, const void *queue) {
    std::lock_guard guard(lock_);
    RayPlace p{buffer, offset};
    auto i = records_.find({buffer, offset});
    if (i == records_.end() || i->second.queue != queue)
      return p;
    p.version = i->second.version;
    p.shader = i->second.shader;
    p.known = i->second.known;
    return p;
  }

  // The GPU said what stood there when p was looked at.
  void
  learn(const RayPlace &p, uint32_t shader) {
    std::lock_guard guard(lock_);
    auto i = records_.find({p.buffer, p.offset});
    if (i == records_.end() || i->second.version != p.version)
      return; // written since
    i->second.shader = shader;
    i->second.known = true;
  }

  // For a call that is looked through and then not handed over: as if it had
  // not been. Nothing else may come in between.
  State
  save() {
    std::lock_guard guard(lock_);
    return records_;
  }
  void
  restore(State &&state) {
    std::lock_guard guard(lock_);
    records_ = std::move(state);
  }

  bool
  any() {
    std::lock_guard guard(lock_);
    return !records_.empty();
  }

  // The buffer goes, and another may get its name.
  void
  gone(uint64_t buffer) {
    std::lock_guard guard(lock_);
    records_.erase(records_.lower_bound({buffer, 0}), records_.upper_bound({buffer, UINT64_MAX}));
  }
};

} // namespace dxmt
