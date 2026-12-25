#pragma once
#include <Arduino.h>
#include <map>
#include <set>
#include <string>
extern std::set<std::string> g_files;                  // existing paths on the fake LittleFS
extern std::map<std::string, std::string> g_fileData;  // what was written to them through File
class File {
 public:
  File() = default; explicit File(const std::string& path) : ok_(true), path_(path) {}
  explicit operator bool() const { return ok_; }
  size_t write(const uint8_t* b, size_t n) { g_fileData[path_].append(reinterpret_cast<const char*>(b), n); return n; }
  void close() {}
  bool isDirectory() const { return ok_ && !g_files.count(path_); }
  const char* name() const { const auto p = path_.rfind('/'); return path_.c_str() + (p == std::string::npos ? 0 : p + 1); }
  File openNextFile() {  // directories only: the files directly below path_
    const std::string dir = path_ + "/";
    for (auto it = g_files.upper_bound(last_.empty() ? dir : last_); it != g_files.end(); ++it) {
      last_ = *it;
      if (it->compare(0, dir.size(), dir) != 0) break;
      return File(*it);
    }
    return File();
  }
 private: bool ok_ = false; std::string path_, last_;
};
struct FakeFS {
  bool exists(const String& p) { return g_files.count(p.c_str()) > 0; }
  bool exists(const char* p) { return g_files.count(p) > 0; }
  bool mkdir(const String& p) { g_files.insert(p.c_str()); return true; }
  File open(const String& p, const char*) { g_files.insert(p.c_str()); g_fileData[p.c_str()].clear(); return File(p.c_str()); }
  File open(const char* p) { return File(p); }
  bool remove(const String& p) { g_fileData.erase(p.c_str()); return g_files.erase(p.c_str()) > 0; }
  bool rename(const String& a, const String& b) {
    if (!g_files.erase(a.c_str())) return false;
    g_files.insert(b.c_str());
    g_fileData[b.c_str()] = g_fileData[a.c_str()];
    g_fileData.erase(a.c_str());
    return true;
  }
};
extern FakeFS LittleFS;
