#pragma once
#include "mullion_buffer.hpp"
#include "mullion_texture.hpp"
#include <queue>
#include <vector>

namespace mullion {

class DynamicBuffer {
public:
  void incRef();
  void decRef();

  // filled: the names of the allocation a command list has just filled, none for its first; without, the immediate name
  Rc<BufferAllocation> allocate(uint64_t coherent_seq_id, std::optional<uint32_t> filled = {});
  void updateImmediateName(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation, uint32_t suballocation, bool owned_by_command_list);
  void recycle(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation);
  uint32_t nextSuballocation();

  Rc<BufferAllocation>
  immediateName() {
    return name_;
  }

  uint32_t
  immediateSuballocation() {
    return name_suballocation_;
  }

  void *
  immediateMappedMemory() {
    return name_->mappedMemory(name_suballocation_);
  }

#ifdef MULLION_NATIVE
  int32_t bindExternalFd(int fd, uint64_t backing_length, uint32_t cookie);
  int externalCookie(const void *mapped_ptr, uint32_t *out_cookie);
  bool hasExternalSlots() const noexcept {
    return has_external_.load(std::memory_order_acquire);
  }
  Rc<BufferAllocation> allocateImmediateExternal(uint64_t coherent_seq_id);
  Rc<BufferAllocation> tryPromoteExternal(uint64_t coherent_seq_id);
#endif

  DynamicBuffer(Buffer *buffer, Flags<BufferAllocationFlag> flags);

  struct QueueEntry {
    Rc<BufferAllocation> allocation;
    uint64_t will_free_at;
  };

  /**
   * readonly
   */
  Buffer *buffer;

private:
#ifdef MULLION_NATIVE
  struct ExternalSlot {
    Rc<BufferAllocation> allocation;
    void *mapped_ptr = nullptr;
    uint64_t will_free_at = 0;
    uint32_t cookie = 0;
    bool in_use = false;
  };
  bool isExternalLocked(const BufferAllocation *alloc) const noexcept;
  bool releaseExternalLocked(uint64_t current_seq_id, const BufferAllocation *alloc) noexcept;
#endif
  Flags<BufferAllocationFlag> flags_;
  std::atomic<uint32_t> refcount_ = {0u};
  std::queue<QueueEntry> fifo;
  mullion::mutex mutex_;
  Rc<BufferAllocation> name_;
  uint32_t name_suballocation_ = 0;
  bool owned_by_command_list_ = false;
#ifdef MULLION_NATIVE
  std::atomic<bool> has_external_ = {false};
  std::vector<ExternalSlot> external_slots_;
#endif
};

class DynamicLinearTexture {
public:
  void incRef();
  void decRef();

  Rc<TextureAllocation> allocate(uint64_t coherent_seq_id);
  void updateImmediateName(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation, bool owned_by_command_list);
  void recycle(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation);

  Rc<TextureAllocation>
  immediateName() {
    return name_;
  };

  void *
  mappedMemory() {
    return name_->mappedMemory;
  }

  DynamicLinearTexture(Texture *buffer, Flags<TextureAllocationFlag> flags);

  struct QueueEntry {
    Rc<TextureAllocation> allocation;
    uint64_t will_free_at;
  };
  /**
   * readonly
   */
  Texture *texture;

private:
  Flags<TextureAllocationFlag> flags_;
  std::atomic<uint32_t> refcount_ = {0u};
  std::queue<QueueEntry> fifo;
  mullion::mutex mutex_;
  Rc<TextureAllocation> name_;
  bool owned_by_command_list_ = false;
};

} // namespace mullion
