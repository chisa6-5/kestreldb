#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <new>

#include "util/arena.h"

namespace kestreldb {

// Arena-backed SkipList supporting a single writer and concurrent lock-free readers
// via acquire/release memory ordering on node forward pointers.
template <typename Key, class Comparator>
class SkipList {
 private:
  struct Node;

 public:
  explicit SkipList(Comparator cmp, Arena* arena);

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  // Insert key into the list (requires external synchronization for writers).
  void Insert(const Key& key);

  // Returns true iff an entry equal to key exists.
  bool Contains(const Key& key) const;

  class Iterator {
   public:
    explicit Iterator(const SkipList* list) noexcept : list_(list), node_(nullptr) {}

    bool Valid() const noexcept { return node_ != nullptr; }

    const Key& key() const noexcept {
      assert(Valid());
      return node_->key;
    }

    void Next() noexcept {
      assert(Valid());
      node_ = node_->Next(0);
    }

    void Prev() noexcept {
      assert(Valid());
      node_ = list_->FindLessThan(node_->key);
      if (node_ == list_->head_) {
        node_ = nullptr;
      }
    }

    void Seek(const Key& target) noexcept {
      node_ = list_->FindGreaterOrEqual(target, nullptr);
    }

    void SeekToFirst() noexcept { node_ = list_->head_->Next(0); }

    void SeekToLast() noexcept {
      node_ = list_->FindLast();
      if (node_ == list_->head_) {
        node_ = nullptr;
      }
    }

   private:
    const SkipList* list_;
    Node* node_;
  };

 private:
  static constexpr int kMaxHeight = 12;
  static constexpr unsigned int kBranching = 4;

  struct alignas(std::atomic<Node*>) Node {
    Key const key;

    explicit Node(const Key& k) : key(k) {}

    std::atomic<Node*>* NextPtr(int n) noexcept {
      assert(n >= 0);
      auto* base = reinterpret_cast<std::atomic<Node*>*>(
          reinterpret_cast<char*>(this) + sizeof(Node));
      return base + n;
    }

    const std::atomic<Node*>* NextPtr(int n) const noexcept {
      assert(n >= 0);
      const auto* base = reinterpret_cast<const std::atomic<Node*>*>(
          reinterpret_cast<const char*>(this) + sizeof(Node));
      return base + n;
    }

    Node* Next(int n) const noexcept {
      return NextPtr(n)->load(std::memory_order_acquire);
    }

    void SetNext(int n, Node* x) noexcept {
      NextPtr(n)->store(x, std::memory_order_release);
    }

    Node* NoBarrierNext(int n) const noexcept {
      return NextPtr(n)->load(std::memory_order_relaxed);
    }

    void NoBarrierSetNext(int n, Node* x) noexcept {
      NextPtr(n)->store(x, std::memory_order_relaxed);
    }
  };

  int GetMaxHeight() const noexcept {
    return max_height_.load(std::memory_order_relaxed);
  }

  Node* NewNode(const Key& key, int height);
  int RandomHeight();
  bool Equal(const Key& a, const Key& b) const noexcept {
    return compare_(a, b) == 0;
  }
  bool KeyIsAfterNode(const Key& key, Node* n) const noexcept {
    return (n != nullptr) && (compare_(n->key, key) < 0);
  }

  Node* FindGreaterOrEqual(const Key& key, Node** prev) const noexcept;
  Node* FindLessThan(const Key& key) const noexcept;
  Node* FindLast() const noexcept;

  Comparator const compare_;
  Arena* const arena_;
  Node* const head_;
  std::atomic<int> max_height_{1};
  uint32_t rnd_state_ = 0xdeadbeefU;
};

template <typename Key, class Comparator>
SkipList<Key, Comparator>::SkipList(Comparator cmp, Arena* arena)
    : compare_(cmp), arena_(arena), head_(NewNode(0, kMaxHeight)) {
  for (int i = 0; i < kMaxHeight; ++i) {
    head_->SetNext(i, nullptr);
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::NewNode(
    const Key& key, int height) {
  const size_t bytes =
      sizeof(Node) + sizeof(std::atomic<Node*>) * static_cast<size_t>(height);
  char* mem = arena_->AllocateAligned(bytes);
  Node* node = new (mem) Node(key);
  for (int i = 0; i < height; ++i) {
    new (node->NextPtr(i)) std::atomic<Node*>(nullptr);
  }
  return node;
}

template <typename Key, class Comparator>
int SkipList<Key, Comparator>::RandomHeight() {
  int height = 1;
  while (height < kMaxHeight) {
    // Fast XorShift32 PRNG (only called under writer synchronization).
    uint32_t x = rnd_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rnd_state_ = x;
    if ((x % kBranching) != 0) break;
    ++height;
  }
  return height;
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindGreaterOrEqual(const Key& key, Node** prev) const noexcept {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (KeyIsAfterNode(key, next)) {
      x = next;
    } else {
      if (prev != nullptr) prev[level] = x;
      if (level == 0) {
        return next;
      }
      --level;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::FindLessThan(
    const Key& key) const noexcept {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (next == nullptr || compare_(next->key, key) >= 0) {
      if (level == 0) return x;
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::FindLast() const noexcept {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (next == nullptr) {
      if (level == 0) return x;
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Insert(const Key& key) {
  Node* prev[kMaxHeight];
  Node* x = FindGreaterOrEqual(key, prev);
  (void)x;

  int height = RandomHeight();
  if (height > GetMaxHeight()) {
    for (int i = GetMaxHeight(); i < height; ++i) {
      prev[i] = head_;
    }
    max_height_.store(height, std::memory_order_relaxed);
  }

  x = NewNode(key, height);
  for (int i = 0; i < height; ++i) {
    x->NoBarrierSetNext(i, prev[i]->NoBarrierNext(i));
    prev[i]->SetNext(i, x);
  }
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Contains(const Key& key) const {
  Node* x = FindGreaterOrEqual(key, nullptr);
  return x != nullptr && Equal(key, x->key);
}

}  // namespace kestreldb
