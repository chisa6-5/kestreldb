#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include <kestreldb/db.h>

namespace {

void Check(kestreldb::Status status) {
  if (!status.ok()) throw std::runtime_error(status.ToString());
}

}  // namespace

// Run in a new directory. Never replace an existing database.
int main() try {
  namespace kv = kestreldb;
  const std::string dir = "kestrel-trace-demo";
  if (!std::filesystem::create_directory(dir)) {
    std::cerr << dir << " already exists. Run from a fresh working directory.\n";
    return 1;
  }
  std::unique_ptr<kv::DB> db;
  Check(kv::DB::Open({}, dir, &db));
  Check(db->Put({}, "sensor/0420", "21.0"));
  auto release = [&](const kv::Snapshot* s) { db->ReleaseSnapshot(s); };
  std::unique_ptr<const kv::Snapshot, decltype(release)> snapshot(db->GetSnapshot(), release);

  kv::WriteBatch updates;
  updates.Put("sensor/0420", "32.3");
  updates.Put("sensor/0612", "19.2");
  Check(db->Write({.sync = true}, updates));
  Check(db->Flush());
  Check(db->CompactLevel(0));

  auto read = [&](const kv::Snapshot* at) {
    kv::ReadTrace trace;
    std::string value;
    Check(db->Get({.snapshot = at, .trace = &trace}, "sensor/0420", &value));
    std::cout << "sequence " << trace.snapshot_sequence << " -> " << value << '\n';
    for (const auto& probe : trace.probes) {
      if (probe.level < 0) std::cout << "  MemTable";
      else std::cout << "  L" << probe.level << " #" << probe.file_number;
      std::cout << "  " << probe.ResultName();
      if (probe.block != kv::ReadProbe::Block::kNone) {
        std::cout << " via " << probe.BlockName();
      }
      std::cout << '\n';
    }
    return value;
  };

  const auto before = read(snapshot.get());
  const auto now = read(nullptr);
  snapshot.reset();
  db.reset();
  Check(kv::DB::DestroyDB(dir));
  return before == "21.0" && now == "32.3" ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
