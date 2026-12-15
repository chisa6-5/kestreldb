#include "kestreldb/db.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "db/compaction.h"
#include "db/internal_key.h"
#include "db/memtable.h"
#include "db/version_set.h"
#include "db/wal.h"
#include "table/merger.h"
#include "table/table_builder.h"
#include "util/coding.h"
#include "util/env.h"
#include "util/lru_cache.h"

namespace kestreldb {

namespace {

void EncodeWriteBatchRecord(SequenceNumber start_seq, const WriteBatch& batch,
                            std::string* out) {
  out->clear();
  coding::PutFixed64(out, start_seq);
  coding::PutFixed32(out, static_cast<uint32_t>(batch.Count()));
  for (const auto& op : batch.Operations()) {
    out->push_back(static_cast<char>(op.type));
    coding::PutLengthPrefixedSlice(out, op.key);
    if (op.type == WriteBatch::OpType::kPut) {
      coding::PutLengthPrefixedSlice(out, op.value);
    }
  }
}

Status ReplayWriteBatchRecord(const Slice& record, MemTable* mem,
                              SequenceNumber min_seq_exclusive,
                              SequenceNumber* max_seq_seen) {
  Slice in = record;
  if (in.size() < 12) {
    return Status::Corruption("Truncated WAL WriteBatch header");
  }
  SequenceNumber seq = coding::DecodeFixed64(in.data());
  in.remove_prefix(8);
  uint32_t count = coding::DecodeFixed32(in.data());
  in.remove_prefix(4);

  if (count == 0 || seq == 0 || seq > kMaxSequenceNumber ||
      count - 1 > kMaxSequenceNumber - seq) {
    return Status::Corruption("Invalid WAL WriteBatch sequence range");
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (in.empty()) {
      return Status::Corruption("Truncated WAL WriteBatch body");
    }
    const uint8_t tag = static_cast<uint8_t>(in[0]);
    in.remove_prefix(1);
    Slice key, value;
    if (!coding::GetLengthPrefixedSlice(&in, &key)) {
      return Status::Corruption("Corrupted WAL key");
    }
    if (tag == static_cast<uint8_t>(WriteBatch::OpType::kPut)) {
      if (!coding::GetLengthPrefixedSlice(&in, &value)) {
        return Status::Corruption("Corrupted WAL value");
      }
      if (seq > min_seq_exclusive) {
        mem->Add(seq, kTypeValue, key, value);
      }
    } else if (tag == static_cast<uint8_t>(WriteBatch::OpType::kDelete)) {
      if (seq > min_seq_exclusive) {
        mem->Add(seq, kTypeDeletion, key, Slice());
      }
    } else {
      return Status::Corruption("Unknown WAL op type");
    }
    if (seq > *max_seq_seen) *max_seq_seen = seq;
    ++seq;
  }
  if (!in.empty()) return Status::Corruption("Trailing WAL WriteBatch data");
  return Status::OK();
}

Status BuildL0TableFromMemTable(const Options& options, const std::string& db_path,
                                const std::shared_ptr<MemTable>& mem,
                                uint64_t file_number, FileMetadata* meta_out) {
  auto iter = mem->NewIterator();
  iter->SeekToFirst();
  if (!iter->Valid()) {
    meta_out->file_number = 0;
    meta_out->file_size = 0;
    return Status::OK();
  }

  const std::string path = TableFileName(db_path, file_number);
  TableBuilder builder(options, path);
  if (!builder.status().ok()) return builder.status();

  for (; iter->Valid(); iter->Next()) {
    builder.Add(iter->key(), iter->value());
    if (!builder.status().ok()) break;
  }

  Status s = builder.status();
  if (s.ok()) {
    s = builder.Finish();
  } else {
    builder.Abandon();
  }

  if (s.ok()) {
    meta_out->file_number = file_number;
    meta_out->file_size = builder.FileSize();
    meta_out->smallest = builder.SmallestKey();
    meta_out->largest = builder.LargestKey();
  }
  return s;
}

class SnapshotImpl : public Snapshot {
 public:
  explicit SnapshotImpl(SequenceNumber seq) noexcept : sequence_(seq) {}
  uint64_t sequence() const noexcept override { return sequence_; }

 private:
  SequenceNumber sequence_;
};

class DBIterator : public Iterator {
 public:
  DBIterator(std::unique_ptr<Iterator> internal_iter, SequenceNumber snapshot,
             std::shared_ptr<const MemTable> mem_pin,
             std::shared_ptr<const MemTable> imm_pin,
             std::shared_ptr<const Version> ver_pin)
      : iter_(std::move(internal_iter)),
        snapshot_(snapshot),
        mem_pin_(std::move(mem_pin)),
        imm_pin_(std::move(imm_pin)),
        ver_pin_(std::move(ver_pin)) {}

  bool Valid() const override { return valid_; }

  Slice key() const override {
    assert(valid_);
    return (direction_ == Direction::kForward) ? ExtractUserKey(iter_->key())
                                               : Slice(saved_key_);
  }

  Slice value() const override {
    assert(valid_);
    return (direction_ == Direction::kForward) ? iter_->value()
                                               : Slice(saved_value_);
  }

  Status status() const override {
    if (!status_.ok()) return status_;
    return iter_->status();
  }

  void SeekToFirst() override {
    direction_ = Direction::kForward;
    saved_key_.clear();
    saved_value_.clear();
    iter_->SeekToFirst();
    if (iter_->Valid()) {
      FindNextUserEntry(false, &saved_key_);
    } else {
      valid_ = false;
    }
  }

  void Seek(const Slice& target) override {
    direction_ = Direction::kForward;
    saved_key_.clear();
    saved_value_.clear();
    std::string internal_target =
        MakeInternalKey(target, snapshot_, kValueTypeForSeek);
    iter_->Seek(internal_target);
    if (iter_->Valid()) {
      FindNextUserEntry(false, &saved_key_);
    } else {
      valid_ = false;
    }
  }

  void SeekToLast() override {
    direction_ = Direction::kReverse;
    saved_key_.clear();
    saved_value_.clear();
    iter_->SeekToLast();
    FindPrevUserEntry();
  }

  void Next() override {
    assert(valid_);
    if (direction_ == Direction::kReverse) {
      direction_ = Direction::kForward;
      if (!iter_->Valid()) {
        iter_->SeekToFirst();
      } else {
        iter_->Next();
      }
      if (!iter_->Valid()) {
        valid_ = false;
        saved_key_.clear();
        return;
      }
    } else {
      saved_key_ = ExtractUserKey(iter_->key()).ToString();
      iter_->Next();
      if (!iter_->Valid()) {
        valid_ = false;
        saved_key_.clear();
        return;
      }
    }
    FindNextUserEntry(true, &saved_key_);
  }

  void Prev() override {
    assert(valid_);
    if (direction_ == Direction::kForward) {
      assert(iter_->Valid());
      saved_key_ = ExtractUserKey(iter_->key()).ToString();
      while (true) {
        iter_->Prev();
        if (!iter_->Valid()) {
          valid_ = false;
          saved_key_.clear();
          saved_value_.clear();
          return;
        }
        if (ExtractUserKey(iter_->key()).compare(Slice(saved_key_)) < 0) {
          break;
        }
      }
      direction_ = Direction::kReverse;
    }
    FindPrevUserEntry();
  }

 private:
  enum class Direction { kForward, kReverse };

  void FindNextUserEntry(bool skipping, std::string* skip) {
    assert(iter_->Valid());
    assert(direction_ == Direction::kForward);
    do {
      ParsedInternalKey ikey;
      if (ParseInternalKey(iter_->key(), &ikey) && ikey.sequence <= snapshot_) {
        switch (ikey.type) {
          case kTypeDeletion:
            *skip = ikey.user_key.ToString();
            skipping = true;
            break;
          case kTypeValue:
            if (skipping && ikey.user_key.compare(Slice(*skip)) <= 0) {
              // Hidden by a newer entry for this user key.
            } else {
              valid_ = true;
              saved_key_.clear();
              return;
            }
            break;
        }
      }
      iter_->Next();
    } while (iter_->Valid());
    saved_key_.clear();
    valid_ = false;
  }

  void FindPrevUserEntry() {
    assert(direction_ == Direction::kReverse);
    ValueType value_type = kTypeDeletion;
    if (iter_->Valid()) {
      do {
        ParsedInternalKey ikey;
        if (ParseInternalKey(iter_->key(), &ikey) && ikey.sequence <= snapshot_) {
          if ((value_type != kTypeDeletion) &&
              ikey.user_key.compare(Slice(saved_key_)) < 0) {
            break;
          }
          value_type = ikey.type;
          if (value_type == kTypeDeletion) {
            saved_key_.clear();
            saved_value_.clear();
          } else {
            saved_key_ = ikey.user_key.ToString();
            saved_value_ = iter_->value().ToString();
          }
        }
        iter_->Prev();
      } while (iter_->Valid());
    }

    if (value_type == kTypeDeletion) {
      valid_ = false;
      saved_key_.clear();
      saved_value_.clear();
      direction_ = Direction::kForward;
    } else {
      valid_ = true;
    }
  }

  std::unique_ptr<Iterator> iter_;
  SequenceNumber snapshot_;
  std::shared_ptr<const MemTable> mem_pin_;
  std::shared_ptr<const MemTable> imm_pin_;
  std::shared_ptr<const Version> ver_pin_;

  Direction direction_ = Direction::kForward;
  bool valid_ = false;
  std::string saved_key_;
  std::string saved_value_;
  Status status_;
};

}  // namespace

class DBImpl : public DB {
 public:
  DBImpl(const Options& options, std::string db_path)
      : options_(options),
        db_path_(std::move(db_path)),
        block_cache_(options.block_cache_size > 0
                         ? std::make_shared<ShardedLRUCache>(
                               options.block_cache_size, options.block_cache_shards)
                         : nullptr),
        versions_(std::make_unique<VersionSet>(db_path_, options_, block_cache_)),
        mem_(std::make_shared<MemTable>()) {}

  ~DBImpl() override {
    {
      std::unique_lock<std::mutex> lock(mu_);
      shutting_down_ = true;
      bg_cv_.notify_all();
    }
    if (bg_thread_.joinable()) {
      bg_thread_.join();
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (wal_writer_) {
      wal_writer_->Sync();
      wal_writer_->Close();
      wal_writer_.reset();
    }
    CleanupObsoleteFilesLocked();
  }

  Status Init();

  Status Put(const WriteOptions& options, const Slice& key,
             const Slice& value) override {
    WriteBatch batch;
    batch.Put(key, value);
    return Write(options, batch);
  }

  Status Delete(const WriteOptions& options, const Slice& key) override {
    WriteBatch batch;
    batch.Delete(key);
    return Write(options, batch);
  }

  Status Write(const WriteOptions& options, const WriteBatch& batch) override;
  Status Get(const ReadOptions& options, const Slice& key,
             std::string* value) override;
  std::unique_ptr<Iterator> NewIterator(const ReadOptions& options) override;
  const Snapshot* GetSnapshot() override;
  void ReleaseSnapshot(const Snapshot* snapshot) override;
  Status Flush() override;
  Status CompactAll() override;
  Status CompactLevel(int level) override;
  DBStats GetStats() const override;
  std::vector<LiveFile> GetLiveFiles() const override;

 private:
  Status MakeRoomForWriteLocked(std::unique_lock<std::mutex>& lock, bool force);
  Status FlushImmLocked(std::unique_lock<std::mutex>& lock);
  Status RunSingleCompactionLocked(std::unique_lock<std::mutex>& lock,
                                   std::unique_ptr<CompactionTask> task);
  Status RunManualCompaction(int level);
  void BackgroundWorkerLoop();
  void CleanupObsoleteFilesLocked();
  SequenceNumber SmallestSnapshotLocked() const noexcept;
  Status RecoverWalsLocked();

  env::DirectoryLock directory_lock_;
  Options options_;
  std::string db_path_;
  std::shared_ptr<ShardedLRUCache> block_cache_;

  mutable std::mutex mu_;
  std::condition_variable bg_cv_;

  std::unique_ptr<VersionSet> versions_;
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  uint64_t mem_log_number_ = 0;
  uint64_t imm_log_number_ = 0;
  SequenceNumber imm_last_seq_ = 0;
  std::unique_ptr<wal::Writer> wal_writer_;

  SequenceNumber last_seq_ = 0;
  std::multiset<SequenceNumber> snapshots_;

  bool shutting_down_ = false;
  bool bg_work_active_ = false;
  bool manual_compaction_active_ = false;
  Status bg_error_;
  std::thread bg_thread_;

  std::set<uint64_t> pending_delete_ssts_;
  std::set<uint64_t> pending_delete_wals_;

  std::atomic<uint64_t> total_writes_{0};
  std::atomic<uint64_t> total_reads_{0};
  std::atomic<uint64_t> bloom_rejects_{0};
  std::atomic<uint64_t> compactions_completed_{0};
  std::atomic<uint64_t> bytes_compacted_{0};
  uint64_t compaction_entries_dropped_ = 0;
  std::atomic<uint64_t> flushes_completed_{0};
};

Status DBImpl::Init() {
  std::error_code ec;
  const auto dir = env::NativePath(db_path_);
  const bool dir_exists = std::filesystem::exists(dir, ec);
  if (ec) return Status::IOError(ec.message());
  if (!dir_exists && !options_.create_if_missing) {
    return Status::InvalidArgument("Database does not exist: " + db_path_);
  }

  if (!dir_exists) {
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      return Status::IOError("Failed to create DB directory: " + ec.message());
    }
  }

  Status s = directory_lock_.Acquire(dir);
  if (!s.ok()) return s;
  const bool current_exists = std::filesystem::exists(dir / "CURRENT", ec);
  if (ec) return Status::IOError(ec.message());
  if (current_exists && options_.error_if_exists) {
    return Status::InvalidArgument("Database already exists: " + db_path_);
  }
  if (!current_exists && !options_.create_if_missing) {
    return Status::InvalidArgument("Database does not exist: " + db_path_);
  }

  std::unique_lock<std::mutex> lock(mu_);
  if (current_exists) {
    s = versions_->Recover();
    if (!s.ok()) return s;
    last_seq_ = versions_->LastSequence();
    s = RecoverWalsLocked();
    if (!s.ok()) return s;
  } else {
    s = versions_->InitNewDB();
    if (!s.ok()) return s;
    last_seq_ = 0;
  }

  // Open fresh active WAL.
  mem_log_number_ = versions_->NewFileNumber();
  wal_writer_ = std::make_unique<wal::Writer>();
  s = wal_writer_->Open(WalFileName(db_path_, mem_log_number_));
  if (!s.ok()) return s;

  VersionEdit edit;
  edit.SetLogNumber(mem_log_number_);
  edit.SetLastSequence(last_seq_);
  s = versions_->LogAndApply(&edit);
  if (!s.ok()) return s;

  CleanupObsoleteFilesLocked();

  if (options_.enable_background_compaction) {
    bg_thread_ = std::thread(&DBImpl::BackgroundWorkerLoop, this);
  }
  return Status::OK();
}

Status DBImpl::RecoverWalsLocked() {
  std::vector<uint64_t> wal_numbers;
  std::error_code ec;
  std::filesystem::directory_iterator files(env::NativePath(db_path_), ec);
  for (; !ec && files != std::filesystem::directory_iterator(); files.increment(ec)) {
    const auto& entry = *files;
    if (!entry.is_regular_file(ec)) {
      if (ec) break;
      continue;
    }
    const std::string fname = env::PathString(entry.path().filename());
    if (fname.size() > 4 && fname.ends_with(".wal") &&
        fname.find_first_not_of("0123456789") == fname.size() - 4) {
      try {
        uint64_t num = std::stoull(fname.substr(0, fname.size() - 4));
        if (num >= versions_->LogNumber()) {
          wal_numbers.push_back(num);
        } else {
          pending_delete_wals_.insert(num);
        }
      } catch (...) {
      }
    }
  }
  if (ec) return Status::IOError("Failed to enumerate logs: " + ec.message());
  std::sort(wal_numbers.begin(), wal_numbers.end());
  if (versions_->LogNumber() != 0 &&
      (wal_numbers.empty() || wal_numbers.front() != versions_->LogNumber())) {
    return Status::Corruption("Missing active WAL");
  }

  bool recovered_any = false;
  for (uint64_t log_num : wal_numbers) {
    wal::Reader reader;
    Status s = reader.Open(WalFileName(db_path_, log_num));
    if (!s.ok()) return s;

    std::string record;
    while (reader.ReadRecord(&record)) {
      s = ReplayWriteBatchRecord(Slice(record), mem_.get(),
                                 versions_->LastSequence(), &last_seq_);
      if (!s.ok()) return s;
      recovered_any = true;
    }
    if (!reader.status().ok()) return reader.status();

    pending_delete_wals_.insert(log_num);
  }

  Status manifest = versions_->StartManifest();
  if (!manifest.ok()) return manifest;
  if (recovered_any && mem_->EntryCount() > 0) {
    const uint64_t fnum = versions_->NewFileNumber();
    FileMetadata meta;
    Status s = BuildL0TableFromMemTable(options_, db_path_, mem_, fnum, &meta);
    if (!s.ok()) return s;

    VersionEdit edit;
    if (meta.file_size > 0) {
      edit.AddFile(0, meta);
    }
    edit.SetLastSequence(last_seq_);
    s = versions_->LogAndApply(&edit);
    if (!s.ok()) return s;

    mem_ = std::make_shared<MemTable>();
    flushes_completed_.fetch_add(1, std::memory_order_relaxed);
  }

  return Status::OK();
}

Status DBImpl::Write(const WriteOptions& options, const WriteBatch& batch) {
  if (batch.Empty()) return Status::OK();

  std::unique_lock<std::mutex> lock(mu_);
  Status s = MakeRoomForWriteLocked(lock, false);
  if (!s.ok()) return s;

  if (batch.Count() > UINT32_MAX || batch.Count() > kMaxSequenceNumber - last_seq_) {
    return Status::InvalidArgument("WriteBatch exceeds sequence space");
  }
  const SequenceNumber start_seq = last_seq_ + 1;
  const SequenceNumber end_seq = last_seq_ + batch.Count();

  if (!options.disable_wal) {
    std::string record;
    EncodeWriteBatchRecord(start_seq, batch, &record);
    s = wal_writer_->AddRecord(Slice(record));
    if (s.ok() && options.sync) s = wal_writer_->Sync();
    if (!s.ok()) {
      // A failed append may already have written a partial record. Stop
      // accepting writes instead of acknowledging data past a broken tail.
      bg_error_ = s;
      bg_cv_.notify_all();
      return s;
    }
  }

  SequenceNumber seq = start_seq;
  for (const auto& op : batch.Operations()) {
    if (op.type == WriteBatch::OpType::kPut) {
      mem_->Add(seq, kTypeValue, op.key, op.value);
    } else {
      mem_->Add(seq, kTypeDeletion, op.key, Slice());
    }
    ++seq;
  }

  last_seq_ = end_seq;
  total_writes_.fetch_add(batch.Count(), std::memory_order_relaxed);
  return Status::OK();
}

Status DBImpl::MakeRoomForWriteLocked(std::unique_lock<std::mutex>& lock, bool force) {
  while (true) {
    if (!bg_error_.ok()) return bg_error_;

    if (!force && (mem_->EntryCount() == 0 ||
                   mem_->ApproximateMemoryUsage() < options_.write_buffer_size)) {
      return Status::OK();
    }

    if (imm_ != nullptr) {
      if (options_.enable_background_compaction) {
        // Backpressure: wait for background thread to finish flushing imm_.
        bg_cv_.wait(lock, [this]() {
          return imm_ == nullptr || shutting_down_ || !bg_error_.ok();
        });
        if (!bg_error_.ok()) return bg_error_;
        if (shutting_down_) return Status::IOError("DB is shutting down");
        continue;
      } else {
        Status s = FlushImmLocked(lock);
        if (!s.ok()) return s;
        continue;
      }
    }

    if (force && mem_->EntryCount() == 0) {
      return Status::OK();
    }

    // Freeze current memtable -> imm_, rotate WAL.
    const uint64_t new_log_number = versions_->NewFileNumber();
    auto new_wal = std::make_unique<wal::Writer>();
    Status s = new_wal->Open(WalFileName(db_path_, new_log_number));
    if (!s.ok()) return s;

    if (wal_writer_) {
      wal_writer_->Close();
    }
    wal_writer_ = std::move(new_wal);

    imm_ = std::move(mem_);
    imm_log_number_ = mem_log_number_;
    imm_last_seq_ = last_seq_;
    mem_ = std::make_shared<MemTable>();
    mem_log_number_ = new_log_number;

    if (options_.enable_background_compaction) {
      bg_cv_.notify_all();
    } else {
      s = FlushImmLocked(lock);
      if (!s.ok()) return s;
    }

    force = false;
  }
}

Status DBImpl::FlushImmLocked(std::unique_lock<std::mutex>& lock) {
  if (!imm_) return Status::OK();

  auto mem_to_flush = imm_;
  const uint64_t old_wal_num = imm_log_number_;
  const uint64_t active_wal_num = mem_log_number_;
  const SequenceNumber flushed_seq = imm_last_seq_;
  const uint64_t fnum = versions_->NewFileNumber();

  // The worker is the sole flusher in background mode. In foreground mode
  // serialize the build so a second writer cannot install the same imm_.
  if (options_.enable_background_compaction) lock.unlock();
  FileMetadata meta;
  Status s = BuildL0TableFromMemTable(options_, db_path_, mem_to_flush, fnum, &meta);
  if (options_.enable_background_compaction) lock.lock();

  if (!s.ok()) {
    bg_error_ = s;
    return s;
  }

  VersionEdit edit;
  edit.SetLogNumber(active_wal_num);
  edit.SetLastSequence(std::max(versions_->LastSequence(), flushed_seq));
  if (meta.file_size > 0) {
    edit.AddFile(0, meta);
  }

  s = versions_->LogAndApply(&edit);
  if (!s.ok()) {
    bg_error_ = s;
    return s;
  }

  imm_.reset();
  if (old_wal_num != 0 && old_wal_num < active_wal_num) {
    pending_delete_wals_.insert(old_wal_num);
  }
  flushes_completed_.fetch_add(1, std::memory_order_relaxed);
  CleanupObsoleteFilesLocked();
  bg_cv_.notify_all();
  return Status::OK();
}

Status DBImpl::RunSingleCompactionLocked(std::unique_lock<std::mutex>& lock,
                                         std::unique_ptr<CompactionTask> task) {
  if (!task) return Status::OK();

  const SequenceNumber smallest_snap = SmallestSnapshotLocked();
  auto alloc_fnum = [this]() -> uint64_t {
    std::lock_guard<std::mutex> lg(mu_);
    return versions_->NewFileNumber();
  };

  lock.unlock();
  CompactionResult result;
  Status s = ExecuteCompaction(options_, db_path_, *task, smallest_snap,
                               alloc_fnum, &result);
  lock.lock();

  if (!s.ok()) {
    bg_error_ = s;
    return s;
  }

  VersionEdit edit;
  for (const auto& f : task->inputs[0]) {
    edit.RemoveFile(task->level, f.file_number);
  }
  for (const auto& f : task->inputs[1]) {
    edit.RemoveFile(task->level + 1, f.file_number);
  }
  for (const auto& out_meta : result.outputs) {
    edit.AddFile(task->level + 1, out_meta);
  }

  s = versions_->LogAndApply(&edit);
  if (!s.ok()) {
    bg_error_ = s;
    return s;
  }

  const uint64_t compacted_bytes = task->TotalInputBytes() + result.bytes_written;
  for (const auto& f : task->inputs[0]) pending_delete_ssts_.insert(f.file_number);
  for (const auto& f : task->inputs[1]) pending_delete_ssts_.insert(f.file_number);

  // Release task's references to old Version / Tables BEFORE trying to delete files.
  task.reset();

  compaction_entries_dropped_ += result.entries_dropped;
  compactions_completed_.fetch_add(1, std::memory_order_relaxed);
  bytes_compacted_.fetch_add(compacted_bytes, std::memory_order_relaxed);
  CleanupObsoleteFilesLocked();
  bg_cv_.notify_all();
  return Status::OK();
}

void DBImpl::BackgroundWorkerLoop() {
  std::unique_lock<std::mutex> lock(mu_);
  while (!shutting_down_) {
    bg_cv_.wait(lock, [this]() {
      return shutting_down_ || !bg_error_.ok() ||
             (!manual_compaction_active_ &&
              (imm_ != nullptr || versions_->NeedsCompaction()));
    });

    if (shutting_down_ || !bg_error_.ok()) break;

    bg_work_active_ = true;
    if (imm_ != nullptr) {
      FlushImmLocked(lock);
    } else if (versions_->NeedsCompaction()) {
      auto task = versions_->PickCompaction();
      if (task) {
        RunSingleCompactionLocked(lock, std::move(task));
      }
    }
    bg_work_active_ = false;
    bg_cv_.notify_all();
  }
}

void DBImpl::CleanupObsoleteFilesLocked() {
  auto live_ssts = versions_->LiveFileNumbers();

  for (auto it = pending_delete_ssts_.begin(); it != pending_delete_ssts_.end();) {
    const uint64_t fnum = *it;
    if (live_ssts.count(fnum) > 0) {
      it = pending_delete_ssts_.erase(it);
      continue;
    }
    if (block_cache_) block_cache_->EvictFile(fnum);
    std::error_code ec;
    const auto path = env::NativePath(TableFileName(db_path_, fnum));
    if (!std::filesystem::exists(path, ec) || std::filesystem::remove(path, ec)) {
      it = pending_delete_ssts_.erase(it);
    } else {
      // File may still be pinned by an active reader on Windows; retry later.
      ++it;
    }
  }

  for (auto it = pending_delete_wals_.begin(); it != pending_delete_wals_.end();) {
    const uint64_t lnum = *it;
    if (lnum >= versions_->LogNumber()) {
      it = pending_delete_wals_.erase(it);
      continue;
    }
    std::error_code ec;
    const auto path = env::NativePath(WalFileName(db_path_, lnum));
    if (!std::filesystem::exists(path, ec) || std::filesystem::remove(path, ec)) {
      it = pending_delete_wals_.erase(it);
    } else {
      ++it;
    }
  }
}

SequenceNumber DBImpl::SmallestSnapshotLocked() const noexcept {
  if (snapshots_.empty()) return last_seq_;
  return *snapshots_.begin();
}

Status DBImpl::Get(const ReadOptions& options, const Slice& key,
                   std::string* value) {
  std::shared_ptr<const MemTable> mem;
  std::shared_ptr<const MemTable> imm;
  std::shared_ptr<const Version> current;
  SequenceNumber snapshot = 0;

  {
    std::lock_guard<std::mutex> lock(mu_);
    snapshot = options.snapshot ? options.snapshot->sequence() : last_seq_;
    mem = mem_;
    imm = imm_;
    current = versions_->Current();
  }

  total_reads_.fetch_add(1, std::memory_order_relaxed);
  LookupKey lkey(key, snapshot);

  auto* trace = options.trace;
  if (trace) {
    trace->snapshot_sequence = snapshot;
    trace->probes.clear();
  }
  bool deleted = false;
  auto search = [&](const MemTable& table, ReadProbe::Source source) {
    ReadProbe* probe = trace ? &trace->probes.emplace_back() : nullptr;
    if (probe) probe->source = source;
    bool hit = table.Get(lkey, value, &deleted, probe ? &probe->sequence : nullptr);
    if (probe && hit) {
      probe->result = deleted ? ReadProbe::Result::kTombstone : ReadProbe::Result::kValue;
    }
    return hit;
  };
  if (search(*mem, ReadProbe::Source::kMemTable) ||
      (imm && search(*imm, ReadProbe::Source::kImmutable))) {
    return deleted ? Status::NotFound() : Status::OK();
  }

  bool found = false;
  Status s = current->Get(options, lkey, value, &found, &deleted, &bloom_rejects_);
  if (!s.ok()) return s;
  if (found && !deleted) return Status::OK();
  return Status::NotFound();
}

std::unique_ptr<Iterator> DBImpl::NewIterator(const ReadOptions& options) {
  std::shared_ptr<const MemTable> mem;
  std::shared_ptr<const MemTable> imm;
  std::shared_ptr<const Version> current;
  SequenceNumber snapshot = 0;

  {
    std::lock_guard<std::mutex> lock(mu_);
    snapshot = options.snapshot ? options.snapshot->sequence() : last_seq_;
    mem = mem_;
    imm = imm_;
    current = versions_->Current();
  }

  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(mem->NewIterator());
  if (imm) {
    children.push_back(imm->NewIterator());
  }
  current->AddIterators(options, &children);

  auto merging = NewMergingIterator(std::move(children));
  return std::make_unique<DBIterator>(std::move(merging), snapshot,
                                      std::move(mem), std::move(imm),
                                      std::move(current));
}

const Snapshot* DBImpl::GetSnapshot() {
  std::lock_guard<std::mutex> lock(mu_);
  snapshots_.insert(last_seq_);
  return new SnapshotImpl(last_seq_);
}

void DBImpl::ReleaseSnapshot(const Snapshot* snapshot) {
  if (!snapshot) return;
  std::lock_guard<std::mutex> lock(mu_);
  auto it = snapshots_.find(snapshot->sequence());
  if (it != snapshots_.end()) {
    snapshots_.erase(it);
  }
  delete snapshot;
}

Status DBImpl::Flush() {
  std::unique_lock<std::mutex> lock(mu_);
  Status s = MakeRoomForWriteLocked(lock, true);
  if (!s.ok()) return s;

  if (options_.enable_background_compaction) {
    bg_cv_.wait(lock, [this]() {
      return (imm_ == nullptr && !bg_work_active_) || shutting_down_ ||
             !bg_error_.ok();
    });
    return bg_error_;
  }
  return Status::OK();
}

Status DBImpl::CompactAll() {
  Status s = Flush();
  if (!s.ok()) return s;
  return RunManualCompaction(-1);
}

Status DBImpl::CompactLevel(int level) {
  if (level < 0 || level >= options_.max_levels - 1) {
    return Status::InvalidArgument("Level must have a destination below it");
  }
  return RunManualCompaction(level);
}

Status DBImpl::RunManualCompaction(int level) {
  std::unique_lock<std::mutex> lock(mu_);
  // Wait for any in-flight background or manual compaction so compactions never overlap.
  bg_cv_.wait(lock, [this]() {
    return (!bg_work_active_ && !manual_compaction_active_) || shutting_down_ ||
           !bg_error_.ok();
  });
  if (!bg_error_.ok()) return bg_error_;
  if (shutting_down_) return Status::IOError("DB is shutting down");

  manual_compaction_active_ = true;
  struct Guard {
    bool* flag;
    std::condition_variable* cv;
    ~Guard() {
      *flag = false;
      cv->notify_all();
    }
  } guard{&manual_compaction_active_, &bg_cv_};

  if (level >= 0) {
    return RunSingleCompactionLocked(lock, versions_->PickCompactionForLevel(level));
  }
  const int max_levels = versions_->Current()->NumLevels();
  for (int l = 0; l < max_levels - 1; ++l) {
    while (!versions_->Current()->Files(l).empty()) {
      // Stop pushing down if all lower levels are empty and l >= 1 has <= 1 file.
      if (l >= 1 && versions_->Current()->Files(l).size() <= 1) {
        bool lower_has_files = false;
        for (int k = l + 1; k < max_levels; ++k) {
          if (!versions_->Current()->Files(k).empty()) {
            lower_has_files = true;
            break;
          }
        }
        if (!lower_has_files) break;
      }

      auto task = versions_->PickCompactionForLevel(l);
      if (!task) break;
      Status s = RunSingleCompactionLocked(lock, std::move(task));
      if (!s.ok()) return s;
    }
  }
  return Status::OK();
}

DBStats DBImpl::GetStats() const {
  DBStats stats;
  std::lock_guard<std::mutex> lock(mu_);
  stats.memtable_bytes = mem_ ? mem_->ApproximateMemoryUsage() : 0;
  stats.imm_memtable_bytes = imm_ ? imm_->ApproximateMemoryUsage() : 0;
  stats.total_writes = total_writes_.load(std::memory_order_relaxed);
  stats.total_reads = total_reads_.load(std::memory_order_relaxed);
  stats.cache_hits = block_cache_ ? block_cache_->Hits() : 0;
  stats.cache_misses = block_cache_ ? block_cache_->Misses() : 0;
  stats.bloom_rejects = bloom_rejects_.load(std::memory_order_relaxed);
  stats.compactions_completed =
      compactions_completed_.load(std::memory_order_relaxed);
  stats.bytes_compacted = bytes_compacted_.load(std::memory_order_relaxed);
  stats.flushes_completed = flushes_completed_.load(std::memory_order_relaxed);
  stats.latest_sequence = last_seq_;
  stats.memtable_entries = mem_->EntryCount();
  stats.wal_bytes = wal_writer_->FileSize();
  stats.active_snapshots = snapshots_.size();
  stats.compaction_entries_dropped = compaction_entries_dropped_;

  auto ver = versions_->Current();
  stats.levels.reserve(static_cast<size_t>(ver->NumLevels()));
  for (int l = 0; l < ver->NumLevels(); ++l) {
    LevelStats ls;
    ls.level = l;
    ls.num_files = ver->Files(l).size();
    ls.total_bytes = ver->LevelBytes(l);
    stats.levels.push_back(ls);
  }
  return stats;
}

std::vector<LiveFile> DBImpl::GetLiveFiles() const {
  std::shared_ptr<const Version> version;
  {
    std::lock_guard<std::mutex> lock(mu_);
    version = versions_->Current();
  }
  std::vector<LiveFile> files;
  for (int level = 0; level < version->NumLevels(); ++level) {
    for (const auto& file : version->Files(level)) {
      files.push_back({level, file.file_number, file.file_size,
                       ExtractUserKey(file.smallest).ToString(),
                       ExtractUserKey(file.largest).ToString()});
    }
  }
  return files;
}

Status DB::Open(const Options& options, const std::string& path,
                std::unique_ptr<DB>* db_out) {
  if (!db_out) return Status::InvalidArgument("Missing database handle output");
  db_out->reset();
  if (path.empty() || options.max_levels < 2 || options.l0_compaction_trigger < 1 ||
      options.write_buffer_size == 0 || options.block_size == 0 ||
      options.block_restart_interval < 1 || options.max_file_size == 0 ||
      options.l1_max_bytes == 0 || options.bloom_bits_per_key < 0) {
    return Status::InvalidArgument("Invalid database path or storage options");
  }
  auto impl = std::make_unique<DBImpl>(options, path);
  Status s;
  try {
    s = impl->Init();
  } catch (const std::filesystem::filesystem_error& e) {
    return Status::IOError(e.what());
  }
  if (!s.ok()) return s;
  *db_out = std::move(impl);
  return Status::OK();
}

Status DB::DestroyDB(const std::string& path) {
  std::error_code ec;
  try {
    std::filesystem::remove_all(env::NativePath(path), ec);
  } catch (const std::filesystem::filesystem_error& e) {
    return Status::IOError(e.what());
  }
  if (ec) {
    return Status::IOError("Failed to destroy DB: " + ec.message());
  }
  return Status::OK();
}

}  // namespace kestreldb
