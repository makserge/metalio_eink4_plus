#pragma once

// Host stub of HalStorage/HalFile on top of std::filesystem / stdio, with the subset Fb2 uses.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

class HalFile {
 public:
  HalFile() = default;
  HalFile(HalFile&& o) noexcept : f_(o.f_) { o.f_ = nullptr; }
  HalFile& operator=(HalFile&& o) noexcept {
    if (this != &o) {
      close();
      f_ = o.f_;
      o.f_ = nullptr;
    }
    return *this;
  }
  HalFile(const HalFile&) = delete;
  HalFile& operator=(const HalFile&) = delete;
  ~HalFile() { close(); }

  size_t size() {
    if (!f_) return 0;
    const long cur = std::ftell(f_);
    std::fseek(f_, 0, SEEK_END);
    const long end = std::ftell(f_);
    std::fseek(f_, cur, SEEK_SET);
    return static_cast<size_t>(end);
  }
  bool seek(size_t pos) { return f_ && std::fseek(f_, static_cast<long>(pos), SEEK_SET) == 0; }
  int available() {
    if (!f_) return 0;
    return static_cast<int>(size() - static_cast<size_t>(std::ftell(f_)));
  }
  int read(void* buf, size_t n) { return f_ ? static_cast<int>(std::fread(buf, 1, n, f_)) : -1; }
  size_t write(const void* buf, size_t n) { return f_ ? std::fwrite(buf, 1, n, f_) : 0; }
  bool close() {
    if (f_) std::fclose(f_);
    f_ = nullptr;
    return true;
  }
  explicit operator bool() const { return f_ != nullptr; }

 private:
  friend class HalStorage;
  FILE* f_ = nullptr;
};

class HalStorage {
 public:
  static HalStorage& getInstance() {
    static HalStorage s;
    return s;
  }
  bool openFileForRead(const char*, const std::string& path, HalFile& file) {
    file.close();
    file.f_ = std::fopen(path.c_str(), "rb");
    return file.f_ != nullptr;
  }
  bool openFileForWrite(const char*, const std::string& path, HalFile& file) {
    file.close();
    file.f_ = std::fopen(path.c_str(), "wb");
    return file.f_ != nullptr;
  }
  bool exists(const char* path) { return std::filesystem::exists(path); }
  bool mkdir(const char* path, bool = true) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
  }
  bool removeDir(const char* path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    return !ec;
  }
  bool remove(const char* path) {
    std::error_code ec;
    return std::filesystem::remove(path, ec);
  }
  bool rename(const char* a, const char* b) {
    std::error_code ec;
    std::filesystem::remove(b, ec);
    std::filesystem::rename(a, b, ec);
    return !ec;
  }
};

#define Storage HalStorage::getInstance()
