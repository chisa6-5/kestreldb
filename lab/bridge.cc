// Browser adapter for the same C++ library linked by kestreldb-cli.
// Emscripten's MEMFS is per module. No records leave this tab.
#include <emscripten/bind.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "kestreldb/db.h"

namespace {

using namespace kestreldb;
using emscripten::val;
constexpr char kStore[] = "/sensors";
constexpr char kTrial[] = "/recovery";

Options Settings() {
  Options options;
  options.enable_background_compaction = false;
  options.max_levels = 3;
  options.block_size = 512;
  options.max_file_size = 1740;
  return options;
}

std::string Key(int id) {
  char key[16];
  std::snprintf(key, sizeof key, "sensor/%04d", id);
  return key;
}

std::string Reading(int id, int generation) {
  int tenths = 180 + (id * 37 + generation * 53) % 150;
  return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " °C";
}

val Error(const Status& s) {
  auto out = val::object();
  out.set("error", s.ToString());
  return out;
}

struct Workbench {
  std::unique_ptr<DB> db;
  const Snapshot* snapshot = nullptr;
  std::vector<int> buffered_ids;  // For the write strip only. Reads always call DB::Get.
  int generation = 0;

  void Release() {
    if (snapshot) db->ReleaseSnapshot(snapshot);
    snapshot = nullptr;
  }

  Status Flush() {
    Status s = db->Flush();
    if (s.ok()) buffered_ids.clear();
    return s;
  }

  Status Batch(int start, int stride, int count, bool flush) {
    ++generation;
    WriteBatch batch;
    std::vector<int> ids;
    for (int i = 0; i < count; ++i) {
      int id = (start + i * stride) % 1000;
      batch.Put(Key(id), Reading(id, generation));
      ids.push_back(id);
    }
    Status s = db->Write({}, batch);
    if (!s.ok()) return s;
    buffered_ids.insert(buffered_ids.end(), ids.begin(), ids.end());
    return flush ? Flush() : Status::OK();
  }

  Status Reset() {
    Release();
    db.reset();
    buffered_ids.clear();
    generation = 0;
    Status s = DB::DestroyDB(kStore);
    if (s.ok()) s = DB::Open(Settings(), kStore, &db);
    // Populate the base level, then pin it before two generations of updates.
    if (s.ok()) s = Batch(0, 2, 500, true);
    if (s.ok()) s = db->CompactLevel(0);
    while (s.ok() && db->GetStats().levels[1].num_files) s = db->CompactLevel(1);
    if (!s.ok()) return s;
    snapshot = db->GetSnapshot();
    s = Batch(82, 4, 211, true);
    if (s.ok()) s = db->CompactLevel(0);
    if (s.ok()) s = Batch(56, 12, 43, true);
    if (s.ok()) s = Batch(356, 14, 38, true);
    if (s.ok()) s = Batch(676, 8, 37, true);
    if (s.ok()) s = Batch(33, 47, 48, false);
    if (s.ok()) s = db->Delete({}, Key(612));
    if (s.ok()) buffered_ids.push_back(612);
    return s;
  }

  val Inspect(int id, bool historical) const {
    val out = val::object();
    ReadTrace trace;
    std::string value;
    auto s = db->Get({.snapshot = historical ? snapshot : nullptr, .trace = &trace},
                     Key(id), &value);
    if (!s.ok() && !s.IsNotFound()) return Error(s);
    out.set("found", s.ok());
    out.set("value", value);
    out.set("asOf", double(trace.snapshot_sequence));
    auto probes = val::array();
    for (const auto& p : trace.probes) {
      auto step = val::object();
      step.set("level", p.level);
      step.set("file", double(p.file_number));
      step.set("result", std::string(p.ResultName()));
      step.set("block", std::string(p.BlockName()));
      step.set("offset", double(p.block_offset));
      step.set("sequence", double(p.sequence));
      probes.call<void>("push", step);
    }
    out.set("probes", probes);
    auto files = val::array();
    for (const auto& f : db->GetLiveFiles()) {
      auto file = val::object();
      file.set("level", f.level);
      file.set("file", double(f.file_number));
      file.set("bytes", double(f.size_bytes));
      file.set("lo", std::stoi(f.smallest_key.substr(7)));
      file.set("hi", std::stoi(f.largest_key.substr(7)));
      files.call<void>("push", file);
    }
    out.set("files", files);
    const auto st = db->GetStats();
    out.set("sequence", double(st.latest_sequence));
    out.set("pinned", snapshot ? double(snapshot->sequence()) : 0.);
    out.set("wal", double(st.wal_bytes));
    out.set("entries", double(st.memtable_entries));
    out.set("writes", val::array(buffered_ids));
    out.set("compactions", double(st.compactions_completed));
    out.set("dropped", double(st.compaction_entries_dropped));
    out.set("flushes", double(st.flushes_completed));
    return out;
  }
};

val Run(std::string op, int id, std::string value, bool historical) {
  static Workbench work;
  if (id < 0 || id >= 1000) return Error(Status::InvalidArgument("Invalid sensor ID"));
  Status s;
  if (op == "reset") {
    s = work.Reset();
  } else if (!work.db) {
    return Error(Status::InvalidArgument("Reset the lab first"));
  } else if (op == "put" || op == "delete") {
    if (value.size() > 256) return Error(Status::InvalidArgument("Value too long"));
    s = op == "put" ? work.db->Put({}, Key(id), value) : work.db->Delete({}, Key(id));
    if (s.ok()) work.buffered_ids.push_back(id);
  } else if (op == "batch") {
    s = work.Batch((work.generation * 103) % 1000, 29, 64, false);
  } else if (op == "pin") {
    work.Release();
    work.snapshot = work.db->GetSnapshot();
  } else if (op == "release") {
    work.Release();
  } else if (op == "flush") {
    s = work.Flush();
  } else if (op == "compact") {
    int source = work.db->GetStats().levels[0].num_files ? 0 : 1;
    s = work.db->CompactLevel(source);
  } else if (op != "get") {
    return Error(Status::InvalidArgument("Unknown action"));
  }
  if (!s.ok()) return Error(s);
  const auto count = work.db->GetStats().memtable_entries;
  if (count < work.buffered_ids.size()) {
    work.buffered_ids.erase(work.buffered_ids.begin(), work.buffered_ids.end() - count);
  }
  return work.Inspect(id, historical);
}

// Rebuild the same complete WAL image for every cut. Each trial uses a separate
// directory and reopens it via the public recovery path, independent of the map.
val Recover(int bytes) {
  std::unique_ptr<DB> db;
  Status s = DB::DestroyDB(kTrial);
  if (s.ok()) s = DB::Open(Settings(), kTrial, &db);
  if (s.ok()) s = db->Put({.sync = true}, "mode", "standby");
  if (!s.ok()) return Error(s);
  auto prefix = db->GetStats().wal_bytes;
  WriteBatch batch;
  batch.Put("mode", "active");
  batch.Put("sample", std::string(80000, 'x'));
  batch.Put("commit", "yes");
  s = db->Write({.sync = true}, batch);
  if (!s.ok()) return Error(s);
  auto total = db->GetStats().wal_bytes;
  db.reset();

  uint64_t cut = bytes < 0 ? total : static_cast<uint64_t>(bytes);
  if (cut < prefix || cut > total) return Error(Status::InvalidArgument("Invalid WAL cut"));
  std::error_code ec;
  for (auto& file : std::filesystem::directory_iterator(kTrial)) {
    if (file.path().extension() != ".wal") continue;
    std::filesystem::resize_file(file.path(), cut, ec);
    if (ec) return Error(Status::IOError(ec.message()));
  }
  auto options = Settings();
  options.create_if_missing = false;
  s = DB::Open(options, kTrial, &db);
  if (!s.ok()) return Error(s);
  std::string mode, sample, commit;
  s = db->Get({}, "mode", &mode);
  if (!s.ok()) return Error(s);
  auto blob = db->Get({}, "sample", &sample);
  auto marker = db->Get({}, "commit", &commit);
  if (!blob.ok() && !blob.IsNotFound()) return Error(blob);
  if (!marker.ok() && !marker.IsNotFound()) return Error(marker);
  auto out = val::object();
  out.set("prefix", double(prefix));
  out.set("total", double(total));
  out.set("cut", double(cut));
  out.set("mode", mode);
  out.set("payload", double(sample.size()));
  out.set("commit", commit);
  out.set("sequence", double(db->GetStats().latest_sequence));
  return out;
}

}  // namespace

EMSCRIPTEN_BINDINGS(kestrel_lab) {
  emscripten::function("run", &Run);
  emscripten::function("recover", &Recover);
}
