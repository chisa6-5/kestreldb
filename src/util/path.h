#pragma once

#include <cstdio>
#include <filesystem>
#include <string>

namespace kestreldb::env {

// Windows narrow stdio uses the process code page, which can differ from
// std::filesystem and cannot represent every valid directory name.
inline std::filesystem::path NativePath(const std::string& path) {
#ifdef _WIN32
  return std::filesystem::path(std::u8string(path.begin(), path.end()));
#else
  return std::filesystem::path(path);
#endif
}

inline std::string PathString(const std::filesystem::path& path) {
#ifdef _WIN32
  const auto utf8 = path.u8string();
  return std::string(utf8.begin(), utf8.end());
#else
  return path.native();
#endif
}

enum class FileMode { kRead, kWrite, kAppend };

inline FILE* OpenFile(const std::filesystem::path& path, FileMode mode) {
#ifdef _WIN32
  const wchar_t* flags = mode == FileMode::kRead ? L"rb" :
                         mode == FileMode::kWrite ? L"wb" : L"ab";
  return ::_wfopen(path.c_str(), flags);
#else
  const char* flags = mode == FileMode::kRead ? "rb" :
                      mode == FileMode::kWrite ? "wb" : "ab";
  return std::fopen(path.c_str(), flags);
#endif
}

}  // namespace kestreldb::env
