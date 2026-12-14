#include "db/compaction.h"

#include <memory>
#include <string>

#include "table/merger.h"
#include "table/table_builder.h"

namespace kestreldb {

Status ExecuteCompaction(const Options& options, const std::string& db_path,
                         const CompactionTask& task,
                         SequenceNumber smallest_snapshot,
                         const std::function<uint64_t()>& alloc_file_number,
                         CompactionResult* result) {
  result->outputs.clear();
  result->bytes_written = 0;
  result->entries_written = 0;
  result->entries_dropped = 0;

  ReadOptions ro;
  ro.verify_checksums = options.paranoid_checks;
  ro.fill_cache = false;  // Avoid polluting hot block cache during compaction scans.

  std::vector<std::unique_ptr<Iterator>> children;
  if (task.level == 0) {
    for (const auto& f : task.inputs[0]) {
      children.push_back(f.table->NewIterator(ro));
    }
  } else if (!task.inputs[0].empty()) {
    children.push_back(NewLevelFileIterator(ro, task.inputs[0]));
  }
  if (!task.inputs[1].empty()) {
    children.push_back(NewLevelFileIterator(ro, task.inputs[1]));
  }

  if (children.empty()) return Status::OK();

  auto input = NewMergingIterator(std::move(children));
  input->SeekToFirst();

  std::unique_ptr<TableBuilder> builder;
  uint64_t current_fnum = 0;
  Status status;

  auto finish_current_output = [&]() -> Status {
    if (!builder) return Status::OK();
    Status s = builder->Finish();
    if (s.ok() && builder->NumEntries() > 0) {
      FileMetadata meta;
      meta.file_number = current_fnum;
      meta.file_size = builder->FileSize();
      meta.smallest = builder->SmallestKey();
      meta.largest = builder->LargestKey();
      result->bytes_written += meta.file_size;
      result->outputs.push_back(std::move(meta));
    }
    builder.reset();
    return s;
  };

  std::string current_user_key;
  bool has_current_user_key = false;
  SequenceNumber last_seq_for_key = kMaxSequenceNumber;
  std::string last_written_user_key;

  for (; input->Valid(); input->Next()) {
    Slice ikey = input->key();
    ParsedInternalKey parsed;
    if (!ParseInternalKey(ikey, &parsed)) {
      status = Status::Corruption("Invalid internal key during compaction");
      break;
    }

    if (!has_current_user_key || parsed.user_key != Slice(current_user_key)) {
      current_user_key = parsed.user_key.ToString();
      has_current_user_key = true;
      last_seq_for_key = kMaxSequenceNumber;
    }

    bool drop = false;
    if (last_seq_for_key <= smallest_snapshot) {
      // Hidden by a newer entry already visible to all active snapshots.
      drop = true;
    } else if (parsed.type == kTypeDeletion &&
               parsed.sequence <= smallest_snapshot && task.is_bottommost) {
      // Safe to garbage-collect tombstone at bottommost level.
      drop = true;
    }

    last_seq_for_key = parsed.sequence;

    if (drop) {
      ++result->entries_dropped;
      continue;
    }

    // Rotate output SSTable once target size is reached, NEVER splitting a user_key
    // across two SSTables so L1+ user-key ranges remain strictly non-overlapping.
    if (builder && builder->FileSize() >= options.max_file_size &&
        parsed.user_key != Slice(last_written_user_key)) {
      status = finish_current_output();
      if (!status.ok()) break;
    }

    if (!builder) {
      current_fnum = alloc_file_number();
      builder = std::make_unique<TableBuilder>(
          options, TableFileName(db_path, current_fnum));
      if (!builder->status().ok()) {
        status = builder->status();
        break;
      }
    }

    builder->Add(ikey, input->value());
    last_written_user_key = parsed.user_key.ToString();
    ++result->entries_written;
    if (!builder->status().ok()) {
      status = builder->status();
      break;
    }
  }

  if (status.ok() && !input->status().ok()) {
    status = input->status();
  }
  if (status.ok()) {
    status = finish_current_output();
  } else if (builder) {
    builder->Abandon();
  }

  return status;
}

}  // namespace kestreldb
