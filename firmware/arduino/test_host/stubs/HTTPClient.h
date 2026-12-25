#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <utility>
enum followRedirects_t { HTTPC_DISABLE_FOLLOW_REDIRECTS, HTTPC_STRICT_FOLLOW_REDIRECTS, HTTPC_FORCE_FOLLOW_REDIRECTS };
extern std::map<std::string, std::pair<int, std::string>> g_http;  // url without query -> (code, body)
// Faults and bookkeeping for the tests, defined in fakes.cpp and cleared by resetFakes().
extern std::atomic<int> g_httpFailNext;    // the next n GETs fail like an unreachable server (-1)
extern std::atomic<bool> g_httpCertFails;  // a GET on a certificate-checked connection fails (-1)
extern std::atomic<int> g_httpGetMs;       // each GET keeps its connection open this long
extern std::atomic<bool> g_httpSawQuery;   // some URL carried a query string
extern std::atomic<bool> g_httpSawChipId;  // some User-Agent carried part of the MAC of FakeESP
extern std::atomic<int> g_httpGets, g_httpOpen, g_httpMaxOpen;  // GETs made; connections open now, at most
class HTTPClient {
 public:
  ~HTTPClient() { close(); }
  void setConnectTimeout(int32_t) {} void setTimeout(uint16_t) {} void setFollowRedirects(followRedirects_t) {}
  bool begin(const String& url) { std::string u = url.c_str(); url_ = u.substr(0, u.find('?')); if (url_ != u) g_httpSawQuery = true; checked_ = false; return true; }
  bool begin(const String& url, const char*) { begin(url); checked_ = true; return true; }
  void setUserAgent(const String& ua) { if (std::string(ua.c_str()).find("332211") != std::string::npos) g_httpSawChipId = true; }
  void addHeader(const String&, const String&) {}
  int GET() {
    ++g_httpGets;
    if (!open_) {
      open_ = true;
      const int now = ++g_httpOpen;
      int most = g_httpMaxOpen;
      while (now > most && !g_httpMaxOpen.compare_exchange_weak(most, now)) {}
    }
    if (g_httpGetMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(g_httpGetMs.load()));
    int left = g_httpFailNext;
    while (left > 0 && !g_httpFailNext.compare_exchange_weak(left, left - 1)) {}
    if (left > 0 || (checked_ && g_httpCertFails)) { close(); return -1; }
    const auto it = g_http.find(url_);
    if (it == g_http.end()) return 404;
    c_.load(it->second.second);
    return it->second.first;
  }
  String getString() { const auto it = g_http.find(url_); return String(it != g_http.end() ? it->second.second.c_str() : ""); }
  void end() {}  // like the real one: a kept-alive connection stays open for reuse, with its TLS session
  int getSize() { const auto it = g_http.find(url_); return it != g_http.end() ? (int)it->second.second.size() : 0; }
  WiFiClient* getStreamPtr() { return &c_; } bool connected() { return false; }
 private: void close() { if (open_) { open_ = false; --g_httpOpen; } }
  std::string url_; bool checked_ = false; bool open_ = false; WiFiClient c_;
};
