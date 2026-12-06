#include "mullion_dynamic.hpp"
#include "mullion_texture.hpp"
#include "mullion_ring_bump_allocator.hpp"
#ifdef MULLION_NATIVE
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mullion {
DynamicBuffer::DynamicBuffer(Buffer *buffer, Flags<BufferAllocationFlag> flags) :
    buffer(buffer),
    flags_(flags),
    name_(buffer->current()) {}

void
DynamicBuffer::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
DynamicBuffer::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<BufferAllocation>
DynamicBuffer::allocate(uint64_t coherent_seq_id, std::optional<uint32_t> filled) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!fifo.empty() && fifo.front().will_free_at <= coherent_seq_id) {
    auto ret = std::move(fifo.front().allocation);
    fifo.pop();
    return ret;
  }
  // a command list's filled allocation, or an immediate one with an older name pending, doubles within a staging block
  // round its stride as BufferAllocation does (D3D11.3 5.6.1: Map pointers are 16-byte aligned)
  auto names = 2ull * filled.value_or(fifo.empty() ? 0 : name_suballocation_ + 1);
  return buffer->allocate(flags_, std::min<uint64_t>(names, kStagingBlockSize / align(name_->suballocation_size_, 16)));
}

void
DynamicBuffer::updateImmediateName(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation, uint32_t suballocation, bool owned_by_command_list) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!owned_by_command_list_) {
#ifdef MULLION_NATIVE
    if (!releaseExternalLocked(current_seq_id, name_.ptr()))
#endif
      fifo.push(QueueEntry{.allocation = std::move(name_), .will_free_at = current_seq_id});
  }
  name_ = std::move(allocation);
  name_suballocation_ = suballocation;
  owned_by_command_list_ = owned_by_command_list;
}

void
DynamicBuffer::recycle(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (owned_by_command_list_) {
    if (name_.ptr() == allocation.ptr()) {
      owned_by_command_list_ = false;
      auto _ = std::move(allocation);
      return;
    }
  }
#ifdef MULLION_NATIVE
  if (releaseExternalLocked(current_seq_id, allocation.ptr())) {
    auto _ = std::move(allocation);
    return;
  }
#endif
  fifo.push(QueueEntry{.allocation = std::move(allocation), .will_free_at = current_seq_id});
}

#ifdef MULLION_NATIVE
bool
DynamicBuffer::isExternalLocked(const BufferAllocation *alloc) const noexcept {
  for (const auto &slot : external_slots_) {
    if (slot.allocation.ptr() == alloc)
      return true;
  }
  return false;
}

bool
DynamicBuffer::releaseExternalLocked(uint64_t current_seq_id, const BufferAllocation *alloc) noexcept {
  for (auto &slot : external_slots_) {
    if (slot.allocation.ptr() == alloc) {
      slot.in_use = false;
      slot.will_free_at = current_seq_id;
      return true;
    }
  }
  return false;
}

int32_t
DynamicBuffer::bindExternalFd(int fd, uint64_t backing_length, uint32_t cookie) {
  const uint64_t page_size = std::max<uint64_t>(16384ull, static_cast<uint64_t>(getpagesize()));
  const uint64_t min_length = std::max<uint64_t>(buffer->length(), 256ull);
  struct stat info {};
  if (fd < 0 || !backing_length || backing_length < min_length || (backing_length % page_size) != 0 ||
      fstat(fd, &info) != 0 || info.st_size < 0 || backing_length > static_cast<uint64_t>(info.st_size))
    return E_INVALIDARG;

  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    for (const auto &slot : external_slots_) {
      if (slot.cookie == cookie)
        return E_INVALIDARG;
    }
  }

  void *addr = mmap(nullptr, backing_length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (addr == MAP_FAILED)
    return E_FAIL;

  auto mem = std::shared_ptr<void>(addr, [backing_length](void *mapped) { munmap(mapped, backing_length); });
  Flags<BufferAllocationFlag> ext_flags;
  auto alloc = buffer->allocate(ext_flags, 0, std::move(mem));
  if (!alloc || !alloc->buffer() || alloc->mappedMemory(0) != addr)
    return E_FAIL;

  std::lock_guard<mullion::mutex> lock(mutex_);
  for (const auto &slot : external_slots_) {
    if (slot.cookie == cookie)
      return E_INVALIDARG;
  }
  external_slots_.push_back(ExternalSlot{
      .allocation = std::move(alloc),
      .mapped_ptr = addr,
      .will_free_at = 0,
      .cookie = cookie,
      .in_use = false,
  });
  has_external_.store(true, std::memory_order_release);
  return S_OK;
}

int
DynamicBuffer::externalCookie(const void *mapped_ptr, uint32_t *out_cookie) {
  if (!mapped_ptr || !out_cookie || !hasExternalSlots())
    return -1;
  std::lock_guard<mullion::mutex> lock(mutex_);
  for (const auto &slot : external_slots_) {
    if (slot.mapped_ptr == mapped_ptr) {
      *out_cookie = slot.cookie;
      return 0;
    }
  }
  return -1;
}

Rc<BufferAllocation>
DynamicBuffer::allocateImmediateExternal(uint64_t coherent_seq_id) {
  if (!hasExternalSlots())
    return {};
  std::lock_guard<mullion::mutex> lock(mutex_);
  for (auto &slot : external_slots_) {
    if (!slot.in_use && slot.will_free_at <= coherent_seq_id) {
      slot.in_use = true;
      return slot.allocation;
    }
  }
  return {};
}

Rc<BufferAllocation>
DynamicBuffer::tryPromoteExternal(uint64_t coherent_seq_id) {
  if (!hasExternalSlots())
    return {};
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (isExternalLocked(name_.ptr()))
    return {};
  for (auto &slot : external_slots_) {
    if (!slot.in_use && slot.will_free_at <= coherent_seq_id) {
      slot.in_use = true;
      return slot.allocation;
    }
  }
  return {};
}
#endif

uint32_t
DynamicBuffer::nextSuballocation() {
  if (name_->hasSuballocatoin(name_suballocation_ + 1)) {
    return ++name_suballocation_;
  }
  return 0;
}

DynamicLinearTexture::DynamicLinearTexture(Texture *texture, Flags<TextureAllocationFlag> flags) :
    texture(texture),
    flags_(flags),
    name_(texture->current()) {}

void
DynamicLinearTexture::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
DynamicLinearTexture::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<TextureAllocation>
DynamicLinearTexture::allocate(uint64_t coherent_seq_id) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  Rc<TextureAllocation> ret;
  for (;;) {
    if (fifo.empty()) {
      break;
    }
    auto entry = fifo.front();
    if (entry.will_free_at > coherent_seq_id) {
      break;
    }
    ret = std::move(entry.allocation);
    fifo.pop();
    break;
  }
  if (!ret.ptr())
    ret = texture->allocate(flags_);
  return ret;
}

void
DynamicLinearTexture::updateImmediateName(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation, bool owned_by_command_list) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!owned_by_command_list_)
    fifo.push(QueueEntry{.allocation = std::move(name_), .will_free_at = current_seq_id});
  name_ = std::move(allocation);
  owned_by_command_list_ = owned_by_command_list;
}

void
DynamicLinearTexture::recycle(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (owned_by_command_list_) {
    if (name_.ptr() == allocation.ptr()) {
      owned_by_command_list_ = false;
      auto _ = std::move(allocation);
      return;
    }
  }
  fifo.push(QueueEntry{.allocation = std::move(allocation), .will_free_at = current_seq_id});
}

} // namespace mullion
