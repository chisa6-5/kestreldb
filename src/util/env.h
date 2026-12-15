#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#include "kestreldb/status.h"
#include "util/path.h"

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
#ifndef __EMSCRIPTEN__
#include <fcntl.h>
#include <sys/file.h>
#endif
#endif

namespace kestreldb::env {

// The file stays in place so a waiter cannot accidentally lock a new inode.
// Closing the handle also releases the lock after an abrupt process exit.
class DirectoryLock {
 public:
  DirectoryLock() = default;
  DirectoryLock(const DirectoryLock&) = delete;
  DirectoryLock& operator=(const DirectoryLock&) = delete;

  Status Acquire(const std::filesystem::path& dir) {
#ifdef __EMSCRIPTEN__
    // The lab has one handle and an isolated, per-module MEMFS.
    (void)dir;
    return Status::OK();
#else
    const auto path = dir / "LOCK";
#ifdef _WIN32
    file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ != INVALID_HANDLE_VALUE) return Status::OK();
#else
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return Status::OK();
#endif
    return Status::IOError("Cannot lock database directory: " + PathString(dir));
#endif
  }

  ~DirectoryLock() {
#ifdef _WIN32
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
#elif !defined(__EMSCRIPTEN__)
    if (fd_ >= 0) ::close(fd_);
#endif
  }

 private:
#ifdef _WIN32
  HANDLE file_ = INVALID_HANDLE_VALUE;
#elif !defined(__EMSCRIPTEN__)
  int fd_ = -1;
#endif
};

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
  FILE* f = OpenFile(path, FileMode::kWrite);
  if (!f) {
    return Status::IOError("Failed to open file for writing: " + PathString(path));
  }
  if (!data.empty() && std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
    std::fclose(f);
    return Status::IOError("Failed to write file: " + PathString(path));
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
  if (!MoveFileExW(tmp.c_str(), target.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return Status::IOError("MoveFileExW atomic rename failed");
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
