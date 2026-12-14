#include "util/lru_cache.h"

#include <algorithm>

namespace kestreldb {

ShardedLRUCache::ShardedLRUCache(size_t capacity_bytes, size_t num_shards) {
  size_t shards = 1;
  while (shards < num_shards && shards < 256) {
    shards <<= 1;
  }
  shard_mask_ = shards - 1;
  const size_t per_shard = (capacity_bytes + shards - 1) / shards;
  shards_.reserve(shards);
  for (size_t i = 0; i < shards; ++i) {
    auto s = std::make_unique<Shard>();
    s->capacity = per_shard;
    shards_.push_back(std::move(s));
  }
}

std::shared_ptr<const std::string> ShardedLRUCache::Get(uint64_t file_number,
                                                        uint64_t block_offset) {
  CacheKey key{file_number, block_offset};
  Shard& shard = *shards_[ShardIndex(key)];
  std::lock_guard<std::mutex> lock(shard.mu);

  auto it = shard.table.find(key);
  if (it == shard.table.end()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  // Promote to MRU front.
  shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
  hits_.fetch_add(1, std::memory_order_relaxed);
  return it->second->value;
}

void ShardedLRUCache::Put(uint64_t file_number, uint64_t block_offset,
                          std::shared_ptr<const std::string> block) {
  if (!block) return;
  CacheKey key{file_number, block_offset};
  Shard& shard = *shards_[ShardIndex(key)];
  if (shard.capacity == 0) return;

  const size_t charge = block->size() + sizeof(Entry);
  std::lock_guard<std::mutex> lock(shard.mu);

  auto it = shard.table.find(key);
  if (it != shard.table.end()) {
    shard.usage -= it->second->charge;
    it->second->value = std::move(block);
    it->second->charge = charge;
    shard.usage += charge;
    shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
  } else {
    shard.lru.push_front(Entry{key, std::move(block), charge});
    shard.table.emplace(key, shard.lru.begin());
    shard.usage += charge;
  }

  while (shard.usage > shard.capacity && !shard.lru.empty()) {
    auto last = std::prev(shard.lru.end());
    shard.usage -= last->charge;
    shard.table.erase(last->key);
    shard.lru.erase(last);
  }
}

void ShardedLRUCache::EvictFile(uint64_t file_number) {
  for (auto& shard_ptr : shards_) {
    std::lock_guard<std::mutex> lock(shard_ptr->mu);
    for (auto it = shard_ptr->lru.begin(); it != shard_ptr->lru.end();) {
      if (it->key.file_number == file_number) {
        shard_ptr->usage -= it->charge;
        shard_ptr->table.erase(it->key);
        it = shard_ptr->lru.erase(it);
      } else {
        ++it;
      }
    }
  }
}

void ShardedLRUCache::Clear() {
  for (auto& shard_ptr : shards_) {
    std::lock_guard<std::mutex> lock(shard_ptr->mu);
    shard_ptr->lru.clear();
    shard_ptr->table.clear();
    shard_ptr->usage = 0;
  }
}

size_t ShardedLRUCache::Usage() const noexcept {
  size_t total = 0;
  for (const auto& shard_ptr : shards_) {
    std::lock_guard<std::mutex> lock(shard_ptr->mu);
    total += shard_ptr->usage;
  }
  return total;
}

}  // namespace kestreldb
