#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace kestreldb {

// Thread-safe Sharded LRU Cache storing immutable shared byte buffers.
// Partitioning across N shards eliminates global lock contention under parallel reads.
class ShardedLRUCache {
 public:
  ShardedLRUCache(size_t capacity_bytes, size_t num_shards = 16);

  std::shared_ptr<const std::string> Get(uint64_t file_number, uint64_t block_offset);

  void Put(uint64_t file_number, uint64_t block_offset,
           std::shared_ptr<const std::string> block);

  void EvictFile(uint64_t file_number);
  void Clear();

  uint64_t Hits() const noexcept { return hits_.load(std::memory_order_relaxed); }
  uint64_t Misses() const noexcept { return misses_.load(std::memory_order_relaxed); }
  size_t Usage() const noexcept;

 private:
  struct CacheKey {
    uint64_t file_number;
    uint64_t block_offset;
    bool operator==(const CacheKey& o) const noexcept {
      return file_number == o.file_number && block_offset == o.block_offset;
    }
  };

  struct CacheKeyHash {
    size_t operator()(const CacheKey& k) const noexcept {
      // SplitMix64 mixing
      uint64_t x = k.file_number * 0x9e3779b97f4a7c15ULL ^ (k.block_offset + 0xbf58476d1ce4e5b9ULL);
      x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
      x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
      return static_cast<size_t>(x ^ (x >> 31));
    }
  };

  struct Entry {
    CacheKey key;
    std::shared_ptr<const std::string> value;
    size_t charge;
  };

  struct Shard {
    mutable std::mutex mu;
    size_t capacity = 0;
    size_t usage = 0;
    std::list<Entry> lru;  // front = MRU, back = LRU
    std::unordered_map<CacheKey, std::list<Entry>::iterator, CacheKeyHash> table;
  };

  size_t ShardIndex(const CacheKey& key) const noexcept {
    return CacheKeyHash{}(key) & shard_mask_;
  }

  std::vector<std::unique_ptr<Shard>> shards_;
  size_t shard_mask_ = 0;
  std::atomic<uint64_t> hits_{0};
  std::atomic<uint64_t> misses_{0};
};

}  // namespace kestreldb
