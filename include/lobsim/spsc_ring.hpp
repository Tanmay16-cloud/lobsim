// A lock-free single-producer, single-consumer ring buffer.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace lobsim {

// Tells the CPU this is a spin-wait loop: on x86 it saves power and frees
// execution resources for the other hyperthread.
inline void cpu_relax() noexcept {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}

// SpscRing passes values from exactly one producer thread to exactly one
// consumer thread without locks.
//
//   * The producer only writes `tail` and the consumer only writes `head`,
//     so each index has one writer and needs no read-modify-write atomics:
//     a release store publishes, an acquire load observes.
//   * Each side keeps a private cached copy of the other side's index and
//     reads the shared one only when the cache says the ring looks full (or
//     empty). In steady flow most operations touch no shared cache line
//     except the slot itself.
//   * Producer state, consumer state and the slots sit on separate cache
//     lines, so the two threads do not false-share.
//   * Indexes grow without wrapping (64-bit), and the capacity is a power of
//     two, so the slot is `index & mask` and fullness is `tail - head`.
//   * The producer can write several items and then make them visible with
//     one publish (stage + publish). Small items share cache lines, and if
//     the consumer reads each item the moment it is published, the line
//     bounces between the two cores for every item. Publishing a batch at a
//     time lets the consumer read the whole batch in one pass.
template <class T>
class SpscRing {
  static_assert(std::is_trivially_copyable_v<T>, "slots are copied with plain assignment");

 public:
  explicit SpscRing(std::size_t capacity)
      : mask_(std::bit_ceil(std::max<std::size_t>(capacity, 2)) - 1), slots_(mask_ + 1) {}

  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  // Producer only. Writes v without making it visible to the consumer yet.
  // Returns false if the ring is full.
  bool try_stage(const T& v) noexcept {
    const std::size_t t = prod_.staged;
    if (t - prod_.head_cache > mask_) {
      prod_.head_cache = cons_.head.load(std::memory_order_acquire);
      if (t - prod_.head_cache > mask_) return false;
    }
    slots_[t & mask_] = v;
    prod_.staged = t + 1;
    return true;
  }

  // Producer only. Stages v, publishing and spinning while the ring is full.
  // (Publishing first matters: the consumer cannot free a slot it cannot see.)
  void stage(const T& v) noexcept {
    while (!try_stage(v)) {
      publish();
      cpu_relax();
    }
  }

  // Producer only. Makes every staged item visible to the consumer.
  void publish() noexcept { prod_.tail.store(prod_.staged, std::memory_order_release); }

  // Producer only. Returns false if the ring is full.
  bool try_push(const T& v) noexcept {
    if (!try_stage(v)) return false;
    publish();
    return true;
  }

  // Producer only. Spins while the ring is full.
  void push(const T& v) noexcept {
    stage(v);
    publish();
  }

  // Consumer only. Returns false if the ring is empty.
  bool try_pop(T& out) noexcept {
    const std::size_t h = cons_.head.load(std::memory_order_relaxed);
    if (h == cons_.tail_cache) {
      cons_.tail_cache = prod_.tail.load(std::memory_order_acquire);
      if (h == cons_.tail_cache) return false;
    }
    out = slots_[h & mask_];
    cons_.head.store(h + 1, std::memory_order_release);
    return true;
  }

  std::size_t capacity() const noexcept { return mask_ + 1; }

  // Approximate when called while the other thread is active.
  std::size_t size() const noexcept {
    return prod_.tail.load(std::memory_order_acquire) - cons_.head.load(std::memory_order_acquire);
  }
  bool empty() const noexcept { return size() == 0; }

 private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // padded to a cache line, by design
#endif
  struct alignas(64) Producer {
    std::atomic<std::size_t> tail{0};  // published
    std::size_t staged = 0;            // written; tail <= staged
    std::size_t head_cache = 0;
  };
  struct alignas(64) Consumer {
    std::atomic<std::size_t> head{0};
    std::size_t tail_cache = 0;
  };
  Producer prod_;
  Consumer cons_;
  alignas(64) const std::size_t mask_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
  std::vector<T> slots_;
};

}  // namespace lobsim
