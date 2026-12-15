#include "db/version_set.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "util/coding.h"
#include "util/env.h"

namespace kestreldb {

namespace {

enum EditTag : uint32_t {
  kLogNumber = 1,
  kNextFileNumber = 2,
  kLastSequence = 3,
  kDeletedFile = 4,
  kNewFile = 5,
};

std::string FormatNumber(uint64_t number) {
  std::ostringstream oss;
  oss << std::setw(6) << std::setfill('0') << number;
  return oss.str();
}

// Concatenating iterator over sorted, non-overlapping SSTables at level >= 1.
class LevelFileIterator : public Iterator {
 public:
  LevelFileIterator(const ReadOptions& options, std::vector<FileMetadata> files)
      : options_(options), files_(std::move(files)) {}

  bool Valid() const override { return file_iter_ && file_iter_->Valid(); }

  Slice key() const override {
    assert(Valid());
    return file_iter_->key();
  }

  Slice value() const override {
    assert(Valid());
    return file_iter_->value();
  }

  Status status() const override {
    if (file_iter_ && !file_iter_->status().ok()) return file_iter_->status();
    return status_;
  }

  void SeekToFirst() override {
    if (files_.empty()) {
      index_ = 0;
      file_iter_.reset();
      return;
    }
    index_ = 0;
    OpenCurrentFile();
    if (file_iter_) file_iter_->SeekToFirst();
    SkipEmptyForward();
  }

  void SeekToLast() override {
    if (files_.empty()) {
      index_ = 0;
      file_iter_.reset();
      return;
    }
    index_ = files_.size() - 1;
    OpenCurrentFile();
    if (file_iter_) file_iter_->SeekToLast();
    SkipEmptyBackward();
  }

  void Seek(const Slice& target) override {
    if (files_.empty()) {
      file_iter_.reset();
      return;
    }
    // Binary search for first file whose largest internal key >= target.
    size_t left = 0;
    size_t right = files_.size();
    while (left < right) {
      size_t mid = left + (right - left) / 2;
      if (InternalKeyComparator::Compare(files_[mid].largest, target) < 0) {
        left = mid + 1;
      } else {
        right = mid;
      }
    }
    if (left >= files_.size()) {
      index_ = files_.size();
      file_iter_.reset();
      return;
    }
    index_ = left;
    OpenCurrentFile();
    if (file_iter_) file_iter_->Seek(target);
    SkipEmptyForward();
  }

  void Next() override {
    assert(Valid());
    file_iter_->Next();
    SkipEmptyForward();
  }

  void Prev() override {
    assert(Valid());
    file_iter_->Prev();
    SkipEmptyBackward();
  }

 private:
  void OpenCurrentFile() {
    if (index_ >= files_.size() || !files_[index_].table) {
      file_iter_.reset();
      return;
    }
    file_iter_ = files_[index_].table->NewIterator(options_);
  }

  void SkipEmptyForward() {
    while (!file_iter_ || !file_iter_->Valid()) {
      if (file_iter_ && !file_iter_->status().ok()) {
        status_ = file_iter_->status();
        file_iter_.reset();
        return;
      }
      if (index_ + 1 >= files_.size()) {
        file_iter_.reset();
        return;
      }
      ++index_;
      OpenCurrentFile();
      if (file_iter_) file_iter_->SeekToFirst();
    }
  }

  void SkipEmptyBackward() {
    while (!file_iter_ || !file_iter_->Valid()) {
      if (file_iter_ && !file_iter_->status().ok()) {
        status_ = file_iter_->status();
        file_iter_.reset();
        return;
      }
      if (index_ == 0) {
        file_iter_.reset();
        return;
      }
      --index_;
      OpenCurrentFile();
      if (file_iter_) file_iter_->SeekToLast();
    }
  }

  ReadOptions options_;
  std::vector<FileMetadata> files_;
  size_t index_ = 0;
  std::unique_ptr<Iterator> file_iter_;
  Status status_;
};

}  // namespace

std::string TableFileName(const std::string& db_path, uint64_t number) {
  return env::PathString(env::NativePath(db_path) / (FormatNumber(number) + ".sst"));
}

std::string WalFileName(const std::string& db_path, uint64_t number) {
  return env::PathString(env::NativePath(db_path) / (FormatNumber(number) + ".wal"));
}

std::string ManifestFileName(const std::string& db_path, uint64_t number) {
  return env::PathString(env::NativePath(db_path) / ("MANIFEST-" + FormatNumber(number)));
}

std::string CurrentFileName(const std::string& db_path) {
  return env::PathString(env::NativePath(db_path) / "CURRENT");
}

std::unique_ptr<Iterator> NewLevelFileIterator(
    const ReadOptions& options, std::vector<FileMetadata> files) {
  return std::make_unique<LevelFileIterator>(options, std::move(files));
}

// --- Version ---

uint64_t Version::LevelBytes(int level) const noexcept {
  uint64_t sum = 0;
  for (const auto& f : levels_[static_cast<size_t>(level)]) {
    sum += f.file_size;
  }
  return sum;
}

Status Version::Get(const ReadOptions& options, const LookupKey& key,
                    std::string* value, bool* found, bool* deleted,
                    std::atomic<uint64_t>* bloom_rejects) const {
  *found = false;
  *deleted = false;
  Slice ukey = key.user_key();
  Slice ikey = key.internal_key();

  auto search = [&](const FileMetadata& file, int level) {
    ReadProbe* probe = nullptr;
    if (options.trace) {
      probe = &options.trace->probes.emplace_back();
      probe->source = ReadProbe::Source::kSSTable;
      probe->level = level;
      probe->file_number = file.file_number;
    }
    Status s = file.table->InternalGet(options, ikey, value, found, deleted,
                                       bloom_rejects, probe);
    if (probe && !s.ok()) probe->result = ReadProbe::Result::kError;
    return s;
  };

  // Level 0: files may overlap; search newest file first (highest file_number).
  const auto& l0 = levels_[0];
  for (auto it = l0.rbegin(); it != l0.rend(); ++it) {
    if (ukey.compare(ExtractUserKey(it->smallest)) >= 0 &&
        ukey.compare(ExtractUserKey(it->largest)) <= 0) {
      Status s = search(*it, 0);
      if (!s.ok() || *found) return s;
    }
  }

  // Levels 1..N-1: files are strictly sorted & non-overlapping -> O(log F) binary search.
  for (size_t level = 1; level < levels_.size(); ++level) {
    const auto& files = levels_[level];
    if (files.empty()) continue;

    size_t left = 0;
    size_t right = files.size();
    while (left < right) {
      size_t mid = left + (right - left) / 2;
      if (ExtractUserKey(files[mid].largest).compare(ukey) < 0) {
        left = mid + 1;
      } else {
        right = mid;
      }
    }

    if (left < files.size() &&
        ExtractUserKey(files[left].smallest).compare(ukey) <= 0) {
      Status s = search(files[left], static_cast<int>(level));
      if (!s.ok() || *found) return s;
    }
  }

  return Status::OK();
}

void Version::GetOverlappingInputs(int level, const Slice& begin_user_key,
                                   const Slice& end_user_key,
                                   std::vector<FileMetadata>* inputs) const {
  inputs->clear();
  if (level < 0 || level >= NumLevels()) return;

  std::string user_begin = begin_user_key.ToString();
  std::string user_end = end_user_key.ToString();
  const auto& files = levels_[static_cast<size_t>(level)];

  // For L0, overlapping files can expand the range, so loop until fixed point.
  bool expanded = true;
  while (expanded) {
    expanded = false;
    inputs->clear();
    for (const auto& f : files) {
      Slice fstart = ExtractUserKey(f.smallest);
      Slice flimit = ExtractUserKey(f.largest);
      if (flimit.compare(Slice(user_begin)) < 0 ||
          fstart.compare(Slice(user_end)) > 0) {
        continue;
      }
      inputs->push_back(f);
      if (level == 0) {
        if (fstart.compare(Slice(user_begin)) < 0) {
          user_begin = fstart.ToString();
          expanded = true;
        }
        if (flimit.compare(Slice(user_end)) > 0) {
          user_end = flimit.ToString();
          expanded = true;
        }
      }
    }
  }
}

bool Version::OverlapInLowerLevels(int level, const Slice& begin_user_key,
                                   const Slice& end_user_key) const {
  for (int l = level + 1; l < NumLevels(); ++l) {
    for (const auto& f : levels_[static_cast<size_t>(l)]) {
      Slice fstart = ExtractUserKey(f.smallest);
      Slice flimit = ExtractUserKey(f.largest);
      if (flimit.compare(begin_user_key) >= 0 && fstart.compare(end_user_key) <= 0) {
        return true;
      }
    }
  }
  return false;
}

void Version::AddIterators(const ReadOptions& options,
                           std::vector<std::unique_ptr<Iterator>>* iters) const {
  // L0: each file gets its own iterator because ranges may overlap.
  for (const auto& f : levels_[0]) {
    if (f.table) {
      iters->push_back(f.table->NewIterator(options));
    }
  }
  // L1+: one concatenating iterator per non-empty level.
  for (size_t l = 1; l < levels_.size(); ++l) {
    if (!levels_[l].empty()) {
      iters->push_back(NewLevelFileIterator(options, levels_[l]));
    }
  }
}

// --- VersionEdit ---

void VersionEdit::Clear() {
  has_log_number_ = false;
  has_next_file_number_ = false;
  has_last_sequence_ = false;
  deleted_files_.clear();
  new_files_.clear();
}

void VersionEdit::EncodeTo(std::string* dst) const {
  if (has_log_number_) {
    coding::PutVarint32(dst, kLogNumber);
    coding::PutVarint64(dst, log_number_);
  }
  if (has_next_file_number_) {
    coding::PutVarint32(dst, kNextFileNumber);
    coding::PutVarint64(dst, next_file_number_);
  }
  if (has_last_sequence_) {
    coding::PutVarint32(dst, kLastSequence);
    coding::PutVarint64(dst, last_sequence_);
  }
  for (const auto& [level, fnum] : deleted_files_) {
    coding::PutVarint32(dst, kDeletedFile);
    coding::PutVarint32(dst, static_cast<uint32_t>(level));
    coding::PutVarint64(dst, fnum);
  }
  for (const auto& [level, meta] : new_files_) {
    coding::PutVarint32(dst, kNewFile);
    coding::PutVarint32(dst, static_cast<uint32_t>(level));
    coding::PutVarint64(dst, meta.file_number);
    coding::PutVarint64(dst, meta.file_size);
    coding::PutLengthPrefixedSlice(dst, meta.smallest);
    coding::PutLengthPrefixedSlice(dst, meta.largest);
  }
}

Status VersionEdit::DecodeFrom(const Slice& src) {
  Clear();
  Slice input = src;
  uint32_t tag = 0;

  while (coding::GetVarint32(&input, &tag)) {
    switch (tag) {
      case kLogNumber:
        if (!coding::GetVarint64(&input, &log_number_)) {
          return Status::Corruption("Manifest: bad log number");
        }
        has_log_number_ = true;
        break;
      case kNextFileNumber:
        if (!coding::GetVarint64(&input, &next_file_number_)) {
          return Status::Corruption("Manifest: bad next file number");
        }
        has_next_file_number_ = true;
        break;
      case kLastSequence:
        if (!coding::GetVarint64(&input, &last_sequence_)) {
          return Status::Corruption("Manifest: bad last sequence");
        }
        has_last_sequence_ = true;
        break;
      case kDeletedFile: {
        uint32_t level = 0;
        uint64_t fnum = 0;
        if (!coding::GetVarint32(&input, &level) ||
            !coding::GetVarint64(&input, &fnum)) {
          return Status::Corruption("Manifest: bad deleted file");
        }
        deleted_files_.emplace(static_cast<int>(level), fnum);
        break;
      }
      case kNewFile: {
        uint32_t level = 0;
        FileMetadata meta;
        Slice smallest, largest;
        if (!coding::GetVarint32(&input, &level) ||
            !coding::GetVarint64(&input, &meta.file_number) ||
            !coding::GetVarint64(&input, &meta.file_size) ||
            !coding::GetLengthPrefixedSlice(&input, &smallest) ||
            !coding::GetLengthPrefixedSlice(&input, &largest)) {
          return Status::Corruption("Manifest: bad new file");
        }
        meta.smallest = smallest.ToString();
        meta.largest = largest.ToString();
        new_files_.emplace_back(static_cast<int>(level), std::move(meta));
        break;
      }
      default:
        return Status::Corruption("Manifest: unknown record tag");
    }
  }
  return input.empty() ? Status::OK()
                       : Status::Corruption("Manifest: trailing garbage");
}

// --- VersionSet ---

VersionSet::VersionSet(const std::string& db_path, const Options& options,
                       std::shared_ptr<ShardedLRUCache> block_cache)
    : db_path_(db_path),
      options_(options),
      block_cache_(std::move(block_cache)),
      current_(std::make_shared<Version>(options.max_levels)) {}

Status VersionSet::InitNewDB() {
  manifest_file_number_ = 1;
  next_file_number_ = 2;
  log_number_ = 0;
  last_sequence_ = 0;
  current_ = std::make_shared<Version>(options_.max_levels);

  manifest_writer_ = std::make_unique<wal::Writer>();
  Status s = manifest_writer_->Open(ManifestFileName(db_path_, manifest_file_number_));
  if (!s.ok()) return s;

  VersionEdit init_edit;
  init_edit.SetLogNumber(log_number_);
  init_edit.SetNextFileNumber(next_file_number_);
  init_edit.SetLastSequence(last_sequence_);
  std::string record;
  init_edit.EncodeTo(&record);
  s = manifest_writer_->AddRecord(record);
  if (!s.ok()) return s;
  s = manifest_writer_->Sync();
  if (!s.ok()) return s;

  std::string manifest_name = "MANIFEST-" + FormatNumber(manifest_file_number_) + "\n";
  return env::AtomicWriteFile(env::NativePath(CurrentFileName(db_path_)), manifest_name);
}

Status VersionSet::Recover() {
  std::string manifest_name;
  {
    std::ifstream cur_in(env::NativePath(CurrentFileName(db_path_)));
    if (!cur_in) {
      return Status::IOError("CURRENT file missing");
    }
    std::getline(cur_in, manifest_name);
  }
  while (!manifest_name.empty() &&
         (manifest_name.back() == '\r' || manifest_name.back() == '\n')) {
    manifest_name.pop_back();
  }
  if (!manifest_name.starts_with("MANIFEST-") || manifest_name.size() <= 9 ||
      manifest_name.find_first_not_of("0123456789", 9) != std::string::npos) {
    return Status::Corruption("Invalid MANIFEST name in CURRENT");
  }

  std::string manifest_path =
      env::PathString(env::NativePath(db_path_) / manifest_name);
  wal::Reader reader;
  Status s = reader.Open(manifest_path);
  if (!s.ok()) return s;

  auto recovered = std::make_shared<Version>(options_.max_levels);
  std::string record;
  uint64_t max_file_num = 1;
  bool has_snapshot = false;

  while (reader.ReadRecord(&record)) {
    VersionEdit edit;
    s = edit.DecodeFrom(record);
    if (!s.ok()) return s;

    if (!has_snapshot && !(edit.has_log_number_ && edit.has_next_file_number_ &&
                           edit.has_last_sequence_)) {
      return Status::Corruption("MANIFEST does not start with a snapshot");
    }
    has_snapshot = true;
    if (edit.has_log_number_) log_number_ = edit.log_number_;
    if (edit.has_next_file_number_) next_file_number_ = edit.next_file_number_;
    if (edit.has_last_sequence_) last_sequence_ = edit.last_sequence_;

    for (const auto& [level, fnum] : edit.deleted_files_) {
      if (level >= 0 && level < recovered->NumLevels()) {
        auto& vec = recovered->MutableFiles(level);
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [fnum](const FileMetadata& m) {
                                   return m.file_number == fnum;
                                 }),
                  vec.end());
      }
    }

    for (const auto& [level, meta] : edit.new_files_) {
      if (level < 0 || level >= recovered->NumLevels()) {
        return Status::InvalidArgument("max_levels is too small for this MANIFEST");
      }
      ParsedInternalKey first, last;
      if (!ParseInternalKey(meta.smallest, &first) || !ParseInternalKey(meta.largest, &last) ||
          InternalKeyComparator::Compare(meta.smallest, meta.largest) > 0) {
        return Status::Corruption("Invalid SSTable key range in MANIFEST");
      }
      recovered->MutableFiles(level).push_back(meta);
      if (meta.file_number >= max_file_num) max_file_num = meta.file_number + 1;
    }
  }
  if (!reader.status().ok()) return reader.status();
  if (!has_snapshot || last_sequence_ > kMaxSequenceNumber) {
    return Status::Corruption("Missing or invalid MANIFEST snapshot");
  }
  if (next_file_number_ < max_file_num) next_file_number_ = max_file_num;

  // Open all live SSTables referenced in the recovered Version.
  for (int l = 0; l < recovered->NumLevels(); ++l) {
    auto& files = recovered->MutableFiles(l);
    if (l == 0) {
      std::sort(files.begin(), files.end(),
                [](const FileMetadata& a, const FileMetadata& b) {
                  return a.file_number < b.file_number;
                });
    } else {
      std::sort(files.begin(), files.end(),
                [](const FileMetadata& a, const FileMetadata& b) {
                  return InternalKeyComparator::Compare(a.smallest, b.smallest) < 0;
                });
    }
    for (auto& f : files) {
      s = Table::Open(options_, f.file_number,
                      TableFileName(db_path_, f.file_number), block_cache_,
                      &f.table);
      if (!s.ok()) return s;
      if (f.table->FileSize() != f.file_size) {
        return Status::Corruption("SSTable size differs from MANIFEST");
      }
    }
  }

  current_ = std::move(recovered);
  return Status::OK();
}

Status VersionSet::StartManifest() {
  Status s;

  // Start a fresh compacted MANIFEST file so manifest never grows unboundedly.
  manifest_file_number_ = NewFileNumber();
  manifest_writer_ = std::make_unique<wal::Writer>();
  s = manifest_writer_->Open(ManifestFileName(db_path_, manifest_file_number_));
  if (!s.ok()) return s;
  s = WriteSnapshotToManifest(manifest_writer_.get());
  if (!s.ok()) return s;
  s = manifest_writer_->Sync();
  if (!s.ok()) return s;

  std::string new_current = "MANIFEST-" + FormatNumber(manifest_file_number_) + "\n";
  return env::AtomicWriteFile(env::NativePath(CurrentFileName(db_path_)), new_current);
}

Status VersionSet::WriteSnapshotToManifest(wal::Writer* log) {
  VersionEdit edit;
  edit.SetLogNumber(log_number_);
  edit.SetNextFileNumber(next_file_number_);
  edit.SetLastSequence(last_sequence_);
  for (int l = 0; l < current_->NumLevels(); ++l) {
    for (const auto& f : current_->Files(l)) {
      edit.AddFile(l, f);
    }
  }
  std::string record;
  edit.EncodeTo(&record);
  return log->AddRecord(record);
}

Status VersionSet::LogAndApply(VersionEdit* edit) {
  if (!edit->has_log_number_) edit->SetLogNumber(log_number_);
  edit->SetNextFileNumber(next_file_number_);
  if (!edit->has_last_sequence_) edit->SetLastSequence(last_sequence_);

  // Build next Version copy-on-write.
  auto next = std::make_shared<Version>(options_.max_levels);
  for (int l = 0; l < current_->NumLevels(); ++l) {
    auto& dst = next->MutableFiles(l);
    for (const auto& f : current_->Files(l)) {
      if (edit->deleted_files_.count({l, f.file_number}) == 0) {
        dst.push_back(f);
      }
    }
  }

  for (auto& [level, meta] : edit->new_files_) {
    if (!meta.table) {
      Status s = Table::Open(options_, meta.file_number,
                             TableFileName(db_path_, meta.file_number),
                             block_cache_, &meta.table);
      if (!s.ok()) return s;
    }
    next->MutableFiles(level).push_back(meta);
  }

  // Maintain level invariants.
  auto& l0 = next->MutableFiles(0);
  std::sort(l0.begin(), l0.end(),
            [](const FileMetadata& a, const FileMetadata& b) {
              return a.file_number < b.file_number;
            });
  for (int l = 1; l < next->NumLevels(); ++l) {
    auto& files = next->MutableFiles(l);
    std::sort(files.begin(), files.end(),
              [](const FileMetadata& a, const FileMetadata& b) {
                return InternalKeyComparator::Compare(a.smallest, b.smallest) < 0;
              });
  }

  // Persist edit to MANIFEST before publishing.
  std::string record;
  edit->EncodeTo(&record);
  Status s = manifest_writer_->AddRecord(record);
  if (!s.ok()) return s;
  s = manifest_writer_->Sync();
  if (!s.ok()) return s;

  log_number_ = edit->log_number_;
  last_sequence_ = edit->last_sequence_;
  current_ = std::move(next);
  return Status::OK();
}

uint64_t VersionSet::MaxBytesForLevel(int level) const noexcept {
  uint64_t result = options_.l1_max_bytes;
  while (level > 1) {
    if (result > UINT64_MAX / 10) return UINT64_MAX;
    result *= 10;
    --level;
  }
  return result;
}

bool VersionSet::NeedsCompaction() const noexcept {
  if (static_cast<int>(current_->Files(0).size()) >= options_.l0_compaction_trigger) {
    return true;
  }
  for (int l = 1; l < current_->NumLevels() - 1; ++l) {
    if (current_->LevelBytes(l) > MaxBytesForLevel(l)) {
      return true;
    }
  }
  return false;
}

std::unique_ptr<CompactionTask> VersionSet::PickCompactionForLevel(int level) const {
  if (level < 0 || level >= current_->NumLevels() - 1) return nullptr;
  const auto& files = current_->Files(level);
  if (files.empty()) return nullptr;

  auto task = std::make_unique<CompactionTask>();
  task->level = level;
  task->input_version = current_;

  if (level == 0) {
    // Compact all L0 files together (or overlapping cluster starting from oldest).
    task->inputs[0] = files;
  } else {
    // Pick the largest file at this level to push down into level + 1.
    auto best = std::max_element(
        files.begin(), files.end(),
        [](const FileMetadata& a, const FileMetadata& b) {
          return a.file_size < b.file_size;
        });
    task->inputs[0].push_back(*best);
  }

  std::string min_ukey = ExtractUserKey(task->inputs[0][0].smallest).ToString();
  std::string max_ukey = ExtractUserKey(task->inputs[0][0].largest).ToString();
  for (const auto& f : task->inputs[0]) {
    Slice s = ExtractUserKey(f.smallest);
    Slice e = ExtractUserKey(f.largest);
    if (s.compare(Slice(min_ukey)) < 0) min_ukey = s.ToString();
    if (e.compare(Slice(max_ukey)) > 0) max_ukey = e.ToString();
  }

  // Find all overlapping files at level + 1.
  current_->GetOverlappingInputs(level + 1, Slice(min_ukey), Slice(max_ukey),
                                 &task->inputs[1]);

  // Recompute full range including level + 1 files for bottommost tombstone check.
  for (const auto& f : task->inputs[1]) {
    Slice s = ExtractUserKey(f.smallest);
    Slice e = ExtractUserKey(f.largest);
    if (s.compare(Slice(min_ukey)) < 0) min_ukey = s.ToString();
    if (e.compare(Slice(max_ukey)) > 0) max_ukey = e.ToString();
  }

  task->is_bottommost =
      !current_->OverlapInLowerLevels(level + 1, Slice(min_ukey), Slice(max_ukey));
  return task;
}

std::unique_ptr<CompactionTask> VersionSet::PickCompaction() const {
  if (static_cast<int>(current_->Files(0).size()) >= options_.l0_compaction_trigger) {
    return PickCompactionForLevel(0);
  }

  int best_level = -1;
  double best_score = 1.0;
  for (int l = 1; l < current_->NumLevels() - 1; ++l) {
    const double score =
        static_cast<double>(current_->LevelBytes(l)) /
        static_cast<double>(MaxBytesForLevel(l));
    if (score > best_score) {
      best_score = score;
      best_level = l;
    }
  }
  if (best_level >= 1) {
    return PickCompactionForLevel(best_level);
  }
  return nullptr;
}

std::set<uint64_t> VersionSet::LiveFileNumbers() const {
  std::set<uint64_t> live;
  for (int l = 0; l < current_->NumLevels(); ++l) {
    for (const auto& f : current_->Files(l)) {
      live.insert(f.file_number);
    }
  }
  return live;
}

}  // namespace kestreldb
