// Lock-free queue between exactly one producer thread and one consumer thread.
//
// The producer owns tail_, the consumer owns head_. Writing a slot and then storing
// tail_ with memory_order_release, paired with an acquire load on the other side,
// guarantees the consumer sees the slot's contents before it sees the new tail.
//
// Each side also keeps a private copy of the other's index and re-reads the shared
// one only when that copy says the queue is full (or empty). This keeps the two
// cores from passing a cache line back and forth on every message.
#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace cx {

inline constexpr std::size_t kCacheLine = 64;

template <class T>
  requires std::is_trivially_copyable_v<T>
class SpscRing {
 public:
  explicit SpscRing(std::size_t capacity) : slots_(capacity), mask_(capacity - 1) {
    if (!std::has_single_bit(capacity)) throw std::invalid_argument("capacity must be 2^n");
  }

  bool try_push(const T& value) {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - cached_head_ == slots_.size()) {
      cached_head_ = head_.load(std::memory_order_acquire);
      if (tail - cached_head_ == slots_.size()) return false;
    }
    slots_[tail & mask_] = value;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool try_pop(T& out) {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    if (head == cached_tail_) {
      cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head == cached_tail_) return false;
    }
    out = slots_[head & mask_];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

 private:
  // The indices only ever grow; masking picks the slot, and unsigned wrap-around is fine.
  std::vector<T> slots_;
  std::size_t mask_;
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
  std::size_t cached_head_ = 0;  // producer only
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};
  std::size_t cached_tail_ = 0;  // consumer only
};

}  // namespace cx
