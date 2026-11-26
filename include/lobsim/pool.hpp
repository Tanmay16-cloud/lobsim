// A fixed-size object pool with stable addresses.
#pragma once

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace lobsim {

// ObjectPool hands out objects of type T from chunks allocated in bulk and
// recycles freed slots through an intrusive free list. After warm-up, create
// and destroy never touch the system allocator, and an object never moves,
// so raw pointers to it stay valid until it is destroyed.
//
// T must be trivially destructible: the pool releases its chunks without
// running destructors for objects that are still live.
template <class T>
class ObjectPool {
  static_assert(std::is_trivially_destructible_v<T>,
                "ObjectPool requires a trivially destructible type");

 public:
  explicit ObjectPool(std::size_t chunk_size = 4096) : chunk_size_(chunk_size) {}

  ObjectPool(const ObjectPool&) = delete;
  ObjectPool& operator=(const ObjectPool&) = delete;

  template <class... Args>
  T* create(Args&&... args) {
    if (free_ == nullptr) grow();
    Slot* slot = free_;
    free_ = slot->next;
    ++live_;
    return ::new (static_cast<void*>(slot->storage)) T{std::forward<Args>(args)...};
  }

  void destroy(T* obj) noexcept {
    // Slot is a union whose members all start at offset zero, so the
    // object's address is also its slot's address.
    Slot* slot = reinterpret_cast<Slot*>(obj);
    slot->next = free_;
    free_ = slot;
    --live_;
  }

  // Ensures at least n objects can be created without allocating.
  void reserve(std::size_t n) {
    while (capacity_ - live_ < n) grow();
  }

  std::size_t live() const noexcept { return live_; }
  std::size_t capacity() const noexcept { return capacity_; }

 private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // padded to the alignment of T, by design
#endif
  union Slot {
    Slot* next;
    alignas(T) std::byte storage[sizeof(T)];
  };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

  void grow() {
    auto chunk = std::make_unique<Slot[]>(chunk_size_);
    // Thread the new slots onto the free list in address order so that
    // consecutive creates return neighbouring memory.
    for (std::size_t i = chunk_size_; i-- > 0;) {
      chunk[i].next = free_;
      free_ = &chunk[i];
    }
    chunks_.push_back(std::move(chunk));
    capacity_ += chunk_size_;
  }

  std::size_t chunk_size_;
  std::vector<std::unique_ptr<Slot[]>> chunks_;
  Slot* free_ = nullptr;
  std::size_t live_ = 0;
  std::size_t capacity_ = 0;
};

}  // namespace lobsim
