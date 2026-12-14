#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#include "kestreldb/status.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace kestreldb::env {

inline Status SyncFile(FILE* f) {
  if (!f) return Status::InvalidArgument("Null FILE*");
  if (std::fflush(f) != 0) {
    return Status::IOError("fflush failed");
  }
#ifdef _WIN32
  if (_commit(_fileno(f)) != 0) {
    return Status::IOError("_commit failed");
  }
#else
  if (::fsync(fileno(f)) != 0) {
    return Status::IOError("fsync failed");
  }
#endif
  return Status::OK();
}

inline bool SeekFile(FILE* f, uint64_t offset) {
#ifdef _WIN32
  return _fseeki64(f, static_cast<long long>(offset), SEEK_SET) == 0;
#else
  return fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

inline Status WriteStringToFileSync(const std::filesystem::path& path,
                                    const std::string& data) {
  FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) {
    return Status::IOError("Failed to open file for writing: " + path.string());
  }
  if (!data.empty() && std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
    std::fclose(f);
    return Status::IOError("Failed to write file: " + path.string());
  }
  Status s = SyncFile(f);
  std::fclose(f);
  return s;
}

inline Status AtomicWriteFile(const std::filesystem::path& target,
                              const std::string& data) {
  std::filesystem::path tmp = target;
  tmp += ".tmp";
  Status s = WriteStringToFileSync(tmp, data);
  if (!s.ok()) return s;

#ifdef _WIN32
  if (!MoveFileExA(tmp.string().c_str(), target.string().c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return Status::IOError("MoveFileExA atomic rename failed");
  }
  return Status::OK();
#else
  std::error_code ec;
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    return Status::IOError("Atomic rename failed: " + ec.message());
  }
  return Status::OK();
#endif
}

}  // namespace kestreldb::env
