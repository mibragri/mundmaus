// Backing stores for the host stubs: NVS, LittleFS, HTTP, OTA partitions and the reset reason.
// Nothing here touches a device or the network.
#include <Arduino.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <deque>
#include <map>
#include <set>
#include <string>
#include "fakes.h"

std::map<std::string, std::map<std::string, std::string>> g_nvs;
bool g_nvsWritesFail = false;
std::set<std::string> g_files;
std::map<std::string, std::string> g_fileData;
bool g_updateEnded = false;
std::map<std::string, std::pair<int, std::string>> g_http;
std::atomic<int> g_httpFailNext{0};
std::atomic<bool> g_httpCertFails{false};
std::atomic<bool> g_httpSawQuery{false};
std::atomic<bool> g_httpSawChipId{false};
std::atomic<int> g_httpGetMs{0};
std::atomic<int> g_httpGets{0}, g_httpOpen{0}, g_httpMaxOpen{0};
bool g_sigOk = false;
FakeSerial Serial; FakeESP ESP; FakeFS LittleFS; UpdateClass Update;

static unsigned long g_ms = 0;
static unsigned long g_us = 0;
unsigned long millis() { return g_ms; }
void delay(unsigned long ms) { g_ms += ms; }
void delayMicroseconds(unsigned long us) {
  g_us += us;
  g_ms += g_us / 1000;
  g_us %= 1000;
}

// HX710B holds DATA low until the first clock, then shifts MSB first.
static std::deque<uint32_t> hxSamples;
static int hxPulse = 0;
void queueHxSample(int32_t sample) { hxSamples.push_back(sample & 0xFFFFFFu); }
void digitalWrite(int pin, int level) {
  if (pin != HX_CLK || level != HIGH || hxSamples.empty()) return;
  if (++hxPulse == 25) {
    hxSamples.pop_front();
    hxPulse = 0;
  }
}
int digitalRead(int pin) {
  if (pin != HX_DATA || hxSamples.empty()) return HIGH;
  if (hxPulse == 0) return LOW;
  return (hxSamples.front() >> (24 - hxPulse)) & 1;
}

esp_partition_t g_ota0{0x10, "app0"}, g_ota1{0x11, "app1"};
const esp_partition_t* g_running = &g_ota1;
std::map<const esp_partition_t*, esp_ota_img_states_t> g_state;
const esp_partition_t* g_bootSet = nullptr;
esp_reset_reason_t g_resetReason = ESP_RST_POWERON;

const esp_partition_t* esp_ota_get_running_partition() { return g_running; }
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t*) { return g_running == &g_ota0 ? &g_ota1 : &g_ota0; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t* p, esp_ota_img_states_t* s) { *s = g_state[p]; return ESP_OK; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p) { g_bootSet = p; return ESP_OK; }
esp_err_t esp_ota_mark_app_valid_cancel_rollback() { return ESP_OK; }
esp_reset_reason_t esp_reset_reason() { return g_resetReason; }
void esp_restart() { throw Restart{}; }

// updater.cpp waits on this before a verified TLS handshake. The host has no clock.
namespace WifiLog {
bool ntpSynced() { return true; }
}

// SHA-256 (FIPS 180-4). The device hashes with mbedtls; the host has no crypto library, and the
// tests need the real digest to tell one file's bytes from another's.
namespace {
struct Sha256 {
  uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n;
  static uint32_t ror(uint32_t x, int k) { return (x >> k) | (x << (32 - k)); }
  void reset() {
    static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(h, init, sizeof(h)); len = 0; n = 0;
  }
  void block(const uint8_t* p) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
      const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  void update(const uint8_t* p, size_t l) {
    len += l;
    while (l--) { buf[n++] = *p++; if (n == 64) { block(buf); n = 0; } }
  }
  void finish(uint8_t out[32]) {
    const uint64_t bits = len * 8;
    const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (n != 56) update(&zero, 1);
    for (int i = 7; i >= 0; --i) { const uint8_t b = (uint8_t)(bits >> (8 * i)); update(&b, 1); }
    for (int i = 0; i < 8; ++i) {
      out[4 * i] = h[i] >> 24; out[4 * i + 1] = h[i] >> 16; out[4 * i + 2] = h[i] >> 8; out[4 * i + 3] = h[i];
    }
  }
};
Sha256 g_hash;
}  // namespace

std::string sha256Hex(const std::string& data) {
  Sha256 s; s.reset(); s.update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
  uint8_t d[32]; s.finish(d);
  char hex[65];
  for (int i = 0; i < 32; ++i) std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
  return hex;
}

// Hashing is real. Signature checks run on the device (mbedtls); here they answer g_sigOk, so a
// test decides whether a .sig counts as valid.
void otaHashReset() { g_hash.reset(); }
void otaHashUpdate(const uint8_t* data, size_t len) { g_hash.update(data, len); }
bool otaHashFinish(uint8_t out[32]) { g_hash.finish(out); return true; }
bool otaSignatureOk(const uint8_t*, size_t, const char*) { return g_sigOk; }

void resetFakes() {
  g_ms = g_us = 0;
  hxSamples.clear();
  hxPulse = 0;
  g_nvs.clear(); g_nvsWritesFail = false; g_files.clear(); g_fileData.clear(); g_updateEnded = false; g_http.clear();
  g_httpFailNext = 0; g_httpCertFails = false; g_httpSawQuery = false; g_httpSawChipId = false; g_httpGetMs = 0; g_httpGets = 0; g_httpOpen = 0; g_httpMaxOpen = 0;
  g_sigOk = false;
  g_running = &g_ota1; g_state.clear(); g_bootSet = nullptr; g_resetReason = ESP_RST_POWERON;
}

// newlib provides itoa/utoa on the ESP32; glibc does not. Delegate to the core's stdlib_noniso.
extern "C" char* ltoa(long, char*, int);
extern "C" char* ultoa(unsigned long, char*, int);
extern "C" char* itoa(int v, char* s, int r) { return ltoa(v, s, r); }
extern "C" char* utoa(unsigned int v, char* s, int r) { return ultoa(v, s, r); }
