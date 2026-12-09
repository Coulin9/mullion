#pragma once
#include "thread.hpp"
#include <algorithm>
#include <mutex>
#include <optional>
#include <vector>
#include <windows.h>
#include "util_win32_compat.h"

namespace mullion {

// address space a device's command allocators record into, handed out in runs of blocks: a list has room for whatever
// it records, an allocator holds what its lists recorded and, for some Resets, what its lists before them did
// (MTLD3D12CommandAllocatorImpl::Cursor), and everything recorded is at an offset into one piece, which the words
// and addresses in it rely on. the pages are the system's until they are written. it is
// the device's, not each allocator's: address space counts as a process's committed memory where Wine reports it,
// and an application that sees itself far over its memory stops loading what it shows
class RecordingArena {
public:
  struct Run {
    size_t offset, length;
  };
  // a sixteenth of the process's address space at most
  static constexpr size_t kSize = std::min<size_t>(size_t(1) << 30, SIZE_MAX / 16 + 1);

  void *base = nullptr;

  ~RecordingArena() {
    if (base)
      VirtualFree(base, 0, MEM_RELEASE);
  }

  // blocks are what the system gives address space in. the first `usable` bytes of it are handed out until Grow
  bool
  Initialize(size_t usable = kSize) {
    if (base)
      return true;
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    block_ = system.dwAllocationGranularity;
    used_.assign(kSize / block_, false);
    used_blocks_ = 0;
    limit_ = std::clamp<size_t>(usable / block_, 1, used_.size());
    return (base = VirtualAlloc(nullptr, kSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  }

  // how much of it from its start is handed out
  size_t
  Usable() {
    std::lock_guard<mullion::mutex> lock(mutex_);
    return limit_ * block_;
  }

  // how much of the WHOLE arena is not in use — free blocks across all of kSize, not just the handed-out window.
  // the pressure signal for optional Spill=false tessellation callers, which back off well before the arena fills
  size_t
  FreeBytes() {
    std::lock_guard<mullion::mutex> lock(mutex_);
    return (used_.size() - used_blocks_) * block_;
  }

  // hands out the first `usable` bytes, no fewer than it did
  void
  Grow(size_t usable) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    limit_ = std::clamp<size_t>(usable / block_, limit_, used_.size());
  }

  // the first whole blocks in one piece that hold `bytes`, of those handed out. `reserve_bytes` keeps that much of
  // the WHOLE arena free — checked against total capacity (used_.size()), not the handed-out window, so a small
  // window does not force a premature GrowArguments. An optional Spill=false caller passes a reserve so mandatory
  // Spill=true allocations (TessellationPass, CBVs, draws) always have room, and fails cleanly once free space would
  // drop under it instead of starving them
  std::optional<Run>
  Acquire(size_t bytes, size_t reserve_bytes = 0, bool from_top = false) {
    size_t count = std::max<size_t>(bytes + block_ - 1, block_) / block_;
    size_t reserve = reserve_bytes ? (reserve_bytes + block_ - 1) / block_ : 0;
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (used_blocks_ + count + reserve > used_.size())
      return {};
    if (from_top) {
      // transient Spill=false hull/tessellation runs come off the TOP so small persistent Spill=true runs keep the
      // low end tight and a large contiguous middle stays unfragmented for the mandatory allocations (M4-BUG-03)
      for (size_t i = limit_, free = 0; i > 0; i--) {
        free = used_[i - 1] ? 0 : free + 1;
        if (free == count) {
          size_t start = i - 1;
          std::fill_n(used_.begin() + start, count, true);
          used_blocks_ += count;
          return Run{start * block_, count * block_};
        }
      }
    } else {
      for (size_t i = 0, free = 0; i < limit_; i++) {
        free = used_[i] ? 0 : free + 1;
        if (free == count) {
          std::fill_n(used_.begin() + (i + 1 - count), count, true);
          used_blocks_ += count;
          return Run{(i + 1 - count) * block_, count * block_};
        }
      }
    }
    return {};
  }

  void
  Release(const Run &run) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    size_t count = run.length / block_;
    std::fill_n(used_.begin() + run.offset / block_, count, false);
    used_blocks_ = used_blocks_ >= count ? used_blocks_ - count : 0;
  }

private:
  size_t block_ = 0, limit_ = 0;
  size_t used_blocks_ = 0;
  std::vector<bool> used_;
  mullion::mutex mutex_;
};

} // namespace mullion
