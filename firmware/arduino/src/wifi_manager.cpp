// wifi_manager.cpp -- WiFi station/AP management with NVS credential persistence

#include "wifi_manager.h"
#include "utf8_sanitize.h"
#include "config.h"
#include "wifi_log.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <algorithm>

// ============================================================
// MUTEX (Bug 4: protect credential string lifetime)
// ============================================================

// Lazy init: the test-and-set looks like a race but is safe in practice —
// every caller (loadCreds/saveCreds/setCreds/connectStation/...) is invoked
// from setup() before any FreeRTOS task is spawned, so the first _ensureMutex
// call has no concurrent siblings. Do NOT call _ensureMutex from a task
// callback without first ensuring setup() has already run.
void WiFiManager::_ensureMutex() {
    if (_credMutex == nullptr) {
        _credMutex = xSemaphoreCreateMutex();
    }
    if (_scanMutex == nullptr) {
        _scanMutex = xSemaphoreCreateMutex();
    }
}

// ============================================================
// CREDENTIALS (NVS namespace "wifi")
// ============================================================

bool WiFiManager::loadCredentials() {
    _ensureMutex();

    Preferences prefs;
    prefs.begin("wifi", true);  // read-only

    String loadedSsid = prefs.getString("ssid", "");
    String loadedPw   = prefs.getString("password", "");
    prefs.end();

    loadedSsid.trim();
    loadedPw.trim();

    // Publish under lock so any concurrent reader sees a consistent snapshot.
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    ssid     = loadedSsid;
    password = loadedPw;
    xSemaphoreGive(_credMutex);

    // Log from the local copy — reading ssid.c_str() here without the lock
    // would re-introduce the use-after-free class of bug we just fixed.
    if (loadedSsid.length() > 0) {
        Serial.printf("  Gespeicherte SSID: '%s'\n", loadedSsid.c_str());
        return true;
    }
    Serial.println("  Keine WLAN-Daten gespeichert");
    return false;
}

bool WiFiManager::saveCredentials(const String& newSsid, const String& newPassword) {
    // BLOCKER 2: Verify every step of the NVS write. If the write fails (e.g.
    // flash wear, corrupted namespace), the in-RAM state must NOT be updated —
    // otherwise we'd try to connect with credentials that would be lost on the
    // next reboot, leaving the device unreachable after the scheduled restart.
    _ensureMutex();

    String trimmedSsid = newSsid;
    String trimmedPw = newPassword;
    trimmedSsid.trim();
    trimmedPw.trim();

    // NVS I/O happens outside the credential mutex — Preferences has its own
    // synchronization and NVS writes are slow enough that blocking
    // connectStation() on them would be wasteful.
    Preferences prefs;
    if (!prefs.begin("wifi", false)) {
        Serial.println("  ERROR: Failed to open NVS wifi namespace");
        return false;
    }
    size_t ssidWritten = prefs.putString("ssid", trimmedSsid);
    size_t pwWritten = prefs.putString("password", trimmedPw);
    prefs.end();

    if (ssidWritten != trimmedSsid.length() || pwWritten != trimmedPw.length()) {
        Serial.printf("  ERROR: NVS write incomplete (ssid: %u/%u, pw: %u/%u)\n",
                      (unsigned)ssidWritten, (unsigned)trimmedSsid.length(),
                      (unsigned)pwWritten, (unsigned)trimmedPw.length());
        return false;
    }

    // Bug 4: publish in-RAM state under the mutex so another task calling
    // connectStation() cannot observe a freed String buffer.
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    ssid = trimmedSsid;
    password = trimmedPw;
    xSemaphoreGive(_credMutex);

    // Credentials changed — invalidate the cached BSSID so the next boot
    // does not waste a cached-attempt timeout on an AP from the old network.
    _clearLastBssid();

    Serial.printf("  Credentials gespeichert: '%s'\n", trimmedSsid.c_str());
    return true;
}

void WiFiManager::deleteCredentials() {
    _ensureMutex();

    Preferences prefs;
    prefs.begin("wifi", false);
    prefs.clear();
    prefs.end();

    xSemaphoreTake(_credMutex, portMAX_DELAY);
    ssid     = "";
    password = "";
    xSemaphoreGive(_credMutex);
}

// ============================================================
// LAST-KNOWN-GOOD BSSID CACHE (NVS namespace "wifi")
// ============================================================

bool WiFiManager::_loadLastBssid(uint8_t bssid[6], uint8_t& channel) {
    Preferences prefs;
    if (!prefs.begin("wifi", true)) return false;
    size_t n   = prefs.getBytes("last_bssid", bssid, 6);
    channel    = prefs.getUChar("last_chan", 0);
    prefs.end();
    if (n != 6 || channel == 0) return false;
    // Reject all-zero / all-FF BSSIDs — either means the blob was never
    // written or was wiped; we treat both as "no cache".
    bool allZero = true, allFF = true;
    for (int i = 0; i < 6; i++) {
        if (bssid[i] != 0x00) allZero = false;
        if (bssid[i] != 0xFF) allFF = false;
    }
    return !allZero && !allFF;
}

void WiFiManager::_saveLastBssid(const uint8_t bssid[6], uint8_t channel) {
    Preferences prefs;
    if (!prefs.begin("wifi", false)) return;
    prefs.putBytes("last_bssid", bssid, 6);
    prefs.putUChar("last_chan", channel);
    prefs.end();
}

void WiFiManager::_clearLastBssid() {
    Preferences prefs;
    if (!prefs.begin("wifi", false)) return;
    prefs.remove("last_bssid");
    prefs.remove("last_chan");
    prefs.end();
}

// ============================================================
// ADAPTIVE TX POWER (steps down on brownout, persists in NVS)
// ============================================================

// Ordered from strongest to weakest. Index 0 (15 dBm) is the default —
// well below the 19.5 dBm maximum, already reducing the worst-case TX
// current peak by ~30% vs stock.
static const wifi_power_t TX_LEVELS[] = {
    WIFI_POWER_15dBm,
    WIFI_POWER_13dBm,
    WIFI_POWER_11dBm,
    WIFI_POWER_8_5dBm,
    WIFI_POWER_7dBm,
};
static constexpr int NUM_TX_LEVELS = sizeof(TX_LEVELS) / sizeof(TX_LEVELS[0]);

static const char* _txLabel(wifi_power_t p) {
    switch (p) {
        case WIFI_POWER_15dBm:  return "15dBm";
        case WIFI_POWER_13dBm:  return "13dBm";
        case WIFI_POWER_11dBm:  return "11dBm";
        case WIFI_POWER_8_5dBm: return "8.5dBm";
        case WIFI_POWER_7dBm:   return "7dBm";
        default:                return "?dBm";
    }
}

uint8_t WiFiManager::txLevel() {
    Preferences prefs;
    if (!prefs.begin("wifi", true)) return 0;
    uint8_t level = prefs.getUChar("tx_level", 0);
    prefs.end();
    return (level < NUM_TX_LEVELS) ? level : (NUM_TX_LEVELS - 1);
}

uint32_t WiFiManager::brownoutTotal() {
    Preferences prefs;
    if (!prefs.begin("wifi", true)) return 0;
    uint32_t total = prefs.getUInt("bo_total", 0);
    prefs.end();
    return total;
}

String WiFiManager::powerHealthHint() {
    uint8_t level = txLevel();
    uint32_t brownouts = brownoutTotal();
    // Fresh device, no brownouts seen, still at full default level: healthy.
    if (level == 0 && brownouts == 0) return "";
    if (level == 0 && brownouts > 0) {
        return String("Einzelne Spannungsabfälle beobachtet (") + brownouts +
               "). Kabel im Auge behalten.";
    }
    if (level == 1) {
        return "USB-Spannung wackelig – kürzeres/dickeres Kabel empfohlen.";
    }
    if (level == 2) {
        return "USB-Versorgung grenzwertig – Kabel oder Netzteil tauschen.";
    }
    if (level == 3) {
        return "USB-Versorgung kritisch – Kabel/Netzteil jetzt tauschen.";
    }
    // level == 4 (floor)
    return "USB-Versorgung am Limit (7 dBm Floor). Kabel und Netzteil müssen getauscht werden.";
}

int WiFiManager::_adaptiveTxPower() {
    Preferences prefs;
    if (!prefs.begin("wifi", false)) {
        // NVS unavailable — fall back to default level without state.
        return (int)TX_LEVELS[0];
    }
    uint8_t level = prefs.getUChar("tx_level", 0);
    if (level >= NUM_TX_LEVELS) level = NUM_TX_LEVELS - 1;

    // Step down one notch per brownout boot. We use esp_reset_reason() which
    // returns the reason for *this* boot — if it is ESP_RST_BROWNOUT, the
    // previous boot's TX activity drew too much current, so the next attempt
    // at the current level would likely brown out again.
    esp_reset_reason_t reason = esp_reset_reason();
    // Counter is incremented in WifiLog::init() — here we just read for log.
    uint32_t total = prefs.getUInt("bo_total", 0);

    if (reason == ESP_RST_BROWNOUT) {
        prefs.putUChar("stable_cnt", 0);
        if (level < NUM_TX_LEVELS - 1) {
            level++;
            prefs.putUChar("tx_level", level);
            WifiLog::log(String("event=tx_adapt level=") + _txLabel(TX_LEVELS[level]) +
                         " reason=brownout total=" + total);
        } else {
            // Brownout but already at floor — hardware fix is required.
            WifiLog::log(String("event=tx_floor level=") + _txLabel(TX_LEVELS[level]) +
                         " total=" + total);
        }
    } else {
        // Non-brownout boot — increment stable counter. After 3 stable boots
        // step UP one notch (recover from a previous brownout-driven stepdown
        // when the supply has settled). Hysteresis: down is immediate at first
        // brownout, up takes 3 stable boots — so we recover but don't oscillate.
        uint8_t stable = prefs.getUChar("stable_cnt", 0) + 1;
        if (stable >= 3 && level > 0) {
            level--;
            prefs.putUChar("tx_level", level);
            prefs.putUChar("stable_cnt", 0);
            WifiLog::log(String("event=tx_recover level=") + _txLabel(TX_LEVELS[level]) +
                         " after_stable=" + stable);
        } else {
            prefs.putUChar("stable_cnt", stable);
            WifiLog::log(String("event=tx_level level=") + _txLabel(TX_LEVELS[level]) +
                         " stable=" + stable);
        }
    }
    prefs.end();
    return (int)TX_LEVELS[level];
}

// ============================================================
// STATION MODE
// ============================================================

bool WiFiManager::_tryConnectWithBssid(const String& ssid, const String& pw,
                                       const uint8_t bssid[6], uint8_t channel,
                                       unsigned long timeoutMs,
                                       unsigned long& outBeginMs) {
    char cachedBuf[20];
    snprintf(cachedBuf, sizeof(cachedBuf), "%02x:%02x:%02x:%02x:%02x:%02x",
             bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
    Serial.printf("  Versuche cached BSSID %s Ch %u...\n", cachedBuf, (unsigned)channel);
    WifiLog::log(String("event=cached_try bssid=") + cachedBuf +
                 " ch=" + (int)channel);
    outBeginMs = millis();
    WiFi.begin(ssid.c_str(), pw.c_str(), (int32_t)channel, bssid);
    unsigned long start = millis();
    while (!WiFi.isConnected() && millis() - start < timeoutMs) {
        delay(250);
        esp_task_wdt_reset();
    }
    if (WiFi.isConnected()) {
        WifiLog::log("event=cached_ok");
        return true;
    }
    Serial.println("  Cached BSSID fehlgeschlagen, fallback auf scan");
    WifiLog::log("event=cached_fail");
    WiFi.disconnect(false);
    return false;
}

bool WiFiManager::_scanAndConnect(const String& ssid, const String& pw,
                                  unsigned long timeoutMs, int maxAttempts,
                                  unsigned long& outBeginMs) {
    // Scan first so the strongest matching BSSID can be pinned on each
    // attempt. Plain WiFi.begin(ssid, pw) in a Fritz-Repeater mesh lets
    // ESP32 heuristics pick an AP — sometimes a weaker one that refuses
    // the association.
    struct BssMatch {
        uint8_t bssid[6];
        int32_t channel;
        int     rssi;
    };
    std::vector<BssMatch> matches;
    // Serialise against the portal's scan: one shared driver result buffer.
    _ensureMutex();
    if (_scanMutex) xSemaphoreTake(_scanMutex, portMAX_DELAY);
    int scanCount = WiFi.scanNetworks();
    if (scanCount > 0) {
        for (int i = 0; i < scanCount; i++) {
            if (WiFi.SSID(i) == ssid) {
                BssMatch m;
                memcpy(m.bssid, WiFi.BSSID(i), 6);
                m.channel = WiFi.channel(i);
                m.rssi    = WiFi.RSSI(i);
                matches.push_back(m);
            }
        }
        std::sort(matches.begin(), matches.end(),
                  [](const BssMatch& a, const BssMatch& b) { return a.rssi > b.rssi; });
        // Cap at 5 — that is one match per retry attempt below.
        if (matches.size() > 5) matches.resize(5);
    }
    // Only free a completed scan. Calling scanDelete() on a scan that is still
    // running (n < 0) clears the driver's scanning bit and strands the caller
    // that started it.
    if (scanCount >= 0) WiFi.scanDelete();
    if (_scanMutex) xSemaphoreGive(_scanMutex);

    int totalNets = (scanCount > 0) ? scanCount : 0;
    WifiLog::log(String("event=scan_result count=") + totalNets +
                 " matches_ssid=" + (int)matches.size());
    for (size_t i = 0; i < matches.size(); i++) {
        const BssMatch& m = matches[i];
        char bssidBuf[20];
        snprintf(bssidBuf, sizeof(bssidBuf), "%02x:%02x:%02x:%02x:%02x:%02x",
                 m.bssid[0], m.bssid[1], m.bssid[2],
                 m.bssid[3], m.bssid[4], m.bssid[5]);
        WifiLog::log(String("event=scan_match rssi=") + m.rssi +
                     " ch=" + (int)m.channel +
                     " bssid=" + bssidBuf);
    }

    // Retry up to 5 times with exponential-ish backoff. Bumped from 3 to 5
    // because the patient's router occasionally rejects the first 2-3 attempts
    // after a cold boot; falling to AP mode at 3 was triggering the caregiver
    // panic-recovery flow we are trying to avoid.
    // Using disconnect(false) preserves internal WiFi storage — our NVS "wifi" namespace
    // keeps credentials persistent regardless, but we avoid wiping ESP32's internal cache.
    // Cold boot passes 5; the AP-recovery probe passes fewer to keep the radio
    // free for the caretaker's hotspot. Clamp so a bad caller cannot loop 0 or
    // spin forever.
    const int MAX_ATTEMPTS = (maxAttempts < 1) ? 1 : (maxAttempts > 5 ? 5 : maxAttempts);
    for (int attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
        int idx = attempt - 1;
        bool pinned = (idx < static_cast<int>(matches.size()));
        if (pinned) {
            const BssMatch& m = matches[idx];
            char bssidBuf[20];
            snprintf(bssidBuf, sizeof(bssidBuf), "%02x:%02x:%02x:%02x:%02x:%02x",
                     m.bssid[0], m.bssid[1], m.bssid[2],
                     m.bssid[3], m.bssid[4], m.bssid[5]);
            const int attemptCh = static_cast<int>(m.channel);
            Serial.printf("  Verbinde mit '%s' (Versuch %d/%d: BSSID %s Ch %d RSSI %d)...\n",
                          ssid.c_str(), attempt, MAX_ATTEMPTS,
                          bssidBuf, attemptCh, m.rssi);
            WifiLog::log(String("event=begin_attempt n=") + attempt +
                         " mode=pinned bssid=" + bssidBuf +
                         " ch=" + attemptCh);
            outBeginMs = millis();
            WiFi.begin(ssid.c_str(), pw.c_str(), m.channel, m.bssid);
        } else {
            Serial.printf("  Verbinde mit '%s' (Versuch %d/%d: kein BSSID, plain)...\n",
                          ssid.c_str(), attempt, MAX_ATTEMPTS);
            WifiLog::log(String("event=begin_attempt n=") + attempt + " mode=plain");
            outBeginMs = millis();
            WiFi.begin(ssid.c_str(), pw.c_str());
        }

        unsigned long start = millis();
        while (!WiFi.isConnected()) {
            if (millis() - start > timeoutMs) {
                Serial.printf("  Timeout (%lums)\n", timeoutMs);
                WiFi.disconnect(false);
                break;
            }
            delay(250);
            esp_task_wdt_reset();  // keep WDT happy during long connect attempts
        }

        if (WiFi.isConnected()) return true;

        // Decode the failure reason from WiFi.status() so the log distinguishes
        // password mistakes (auth_fail) from missing AP (no_ssid) from
        // generic timeouts. Helps narrow down patient-site issues quickly.
        const char* reason = "timeout";
        wl_status_t st = WiFi.status();
        if (st == WL_NO_SSID_AVAIL)        reason = "no_ssid";
        else if (st == WL_CONNECT_FAILED)  reason = "auth_fail";
        WifiLog::log(String("event=attempt_failed n=") + attempt + " reason=" + reason);

        if (attempt < MAX_ATTEMPTS) {
            Serial.printf("  Warte %ds vor naechstem Versuch...\n", attempt * 2);
            for (int w = 0; w < attempt * 8; w++) {
                delay(250);
                esp_task_wdt_reset();
            }
        }
    }
    return false;
}

String WiFiManager::connectStation(unsigned long timeoutMs, int maxAttempts) {
    _ensureMutex();

    // Bug 4: Copy credentials to locals under the mutex BEFORE entering the
    // retry loop. WiFi.begin() only latches the char* at the start of the
    // attempt, so a concurrent saveCredentials() reassigning `ssid` would
    // free the buffer mid-connect → use-after-free.
    String localSsid;
    String localPw;
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    localSsid = ssid;
    localPw   = password;
    xSemaphoreGive(_credMutex);

    if (localSsid.length() == 0) return "";

    // Bug 3: Preserve AP mode if it is already up. Previously this forced
    // WIFI_STA unconditionally, which tears down the softAP for ~49 seconds
    // while the station connect attempt runs — caregivers lose the
    // "MundMaus" hotspot mid-setup and panic-power-cycle the device.
    wifi_mode_t currentMode = WiFi.getMode();
    bool willKeepAp = (currentMode == WIFI_MODE_AP || currentMode == WIFI_MODE_APSTA);
    WifiLog::log(String("event=connect_start mode=") + (willKeepAp ? "ap_sta" : "station"));

    if (WiFi.isConnected()) {
        ip   = WiFi.localIP().toString();
        mode = "station";
        return ip;
    }

    // Clear any stale WiFi state before begin(). A cold boot can leave the
    // radio partially initialized from the bootloader; WiFi.begin() then
    // latches onto that state and the association silently fails.
    //
    // Only do that when no AP has to survive. WiFi.mode(WIFI_OFF) deinitialises
    // the driver and destroys the softAP netif, and nothing down this path
    // starts one again — WiFi.softAP() exists in startAP() alone. Running it
    // unconditionally made the willKeepAp branch inert and dropped the
    // "MundMaus" hotspot for the entire connect attempt, i.e. exactly the Bug 3
    // failure the comment above claims to have fixed. It went unnoticed until
    // the AP-recovery probe in main.cpp started calling this from AP mode every
    // 5 minutes, leaving carers without the hotspot for most of that window.
    if (willKeepAp) {
        WiFi.disconnect(false, false);  // drop the STA link only, keep the AP up
        WiFi.mode(WIFI_AP_STA);
        WiFi.softAP(Config::AP_SSID, Config::AP_PASS);  // no-op if already up
    } else {
        WiFi.disconnect(true, true);
        WiFi.mode(WIFI_OFF);
        delay(100);
        WiFi.mode(WIFI_STA);
    }
    esp_task_wdt_reset();

    WiFi.setHostname("mundmaus");
    WiFi.setAutoReconnect(true);
    // persistent(false): the firmware owns its credentials (loadCreds/saveCreds
    // in our own NVS "wifi" namespace) and re-supplies them on every boot via
    // connectStation(), so the driver does not need to mirror them to the RF
    // NVS partition. With persistent(true) each connect attempt rewrote that
    // partition, and during a router outage the 30s reconnect loop plus the
    // AP-recovery probe turn that into thousands of flash writes per day for no
    // benefit. autoReconnect works from the in-RAM config regardless.
    WiFi.persistent(false);

    // Adaptive TX-power: reduce peak TX current on long-cable/underpowered-PSU
    // setups to stay below the brownout threshold. First call per boot consumes
    // esp_reset_reason and steps down on each ESP_RST_BROWNOUT; subsequent calls
    // just re-apply the stored level.
    static bool txAdaptInitDone = false;
    static wifi_power_t txPowerLevel = WIFI_POWER_15dBm;
    if (!txAdaptInitDone) {
        txPowerLevel = (wifi_power_t)_adaptiveTxPower();
        txAdaptInitDone = true;
    }
    WiFi.setTxPower(txPowerLevel);

    unsigned long beginMs = 0;

    // Cached-BSSID fast-path: skip the scan if last good BSSID is known.
    // Scan is a TX-burst producer (probe requests on every channel) and the
    // main brownout trigger on underpowered setups.
    uint8_t cachedBssid[6];
    uint8_t cachedChan = 0;
    if (_loadLastBssid(cachedBssid, cachedChan)) {
        _tryConnectWithBssid(localSsid, localPw, cachedBssid, cachedChan,
                             timeoutMs, beginMs);
    }

    // Scan + retry only if the cached fast-path did not connect.
    if (!WiFi.isConnected()) {
        _scanAndConnect(localSsid, localPw, timeoutMs, maxAttempts, beginMs);
    }

    if (!WiFi.isConnected()) {
        return "";
    }

    ip   = WiFi.localIP().toString();
    mode = "station";
    WiFi.setSleep(WIFI_PS_NONE);
    Serial.printf("  Verbunden: %s\n", ip.c_str());

    // Persist BSSID+channel of this successful connect so the next cold-boot
    // can go straight to WiFi.begin() with the pinned BSSID and skip the
    // scan phase entirely.
    const uint8_t* connectedBssid = WiFi.BSSID();
    if (connectedBssid) {
        _saveLastBssid(connectedBssid, (uint8_t)WiFi.channel());
    }

    // Trigger SNTP as soon as we have an IP. Non-blocking — subsequent
    // log lines may still print boot/ms until the first sync arrives.
    WifiLog::startNtp();
    WifiLog::log(String("event=connected ip=") + ip +
                 " rssi=" + (int)WiFi.RSSI() +
                 " ms=" + (unsigned long)(millis() - beginMs));

    // mDNS: mundmaus.local
    if (MDNS.begin("mundmaus")) {
        MDNS.addService("http", "tcp", Config::HTTP_PORT);
        Serial.println("  mDNS: mundmaus.local");
    }

    return ip;
}

// ============================================================
// AP MODE
// ============================================================

String WiFiManager::startAP() {
    WiFi.disconnect(true);
    // BLOCKER 3: Keep STA enabled permanently (WIFI_AP_STA) so network scans
    // work without toggling the radio on/off. Toggling caused dropped WS
    // connections and brief outages every time the settings page scanned.
    WiFi.mode(WIFI_AP_STA);

    // Check the return and retry once. This AP is the caretakers' only way back
    // in when the router is down; softAP() ignored here meant a silent failure
    // left the device with NO usable interface until a power cycle, which they
    // cannot do meaningfully either. One re-assert of the mode + retry clears
    // the common transient (radio still tearing down a prior STA attempt).
    bool apOk = WiFi.softAP(Config::AP_SSID, Config::AP_PASS);
    if (!apOk) {
        WifiLog::log("event=ap_start_failed retry=1");
        delay(200);
        WiFi.mode(WIFI_AP_STA);
        apOk = WiFi.softAP(Config::AP_SSID, Config::AP_PASS);
    }

    // Wait for AP to become active
    unsigned long start = millis();
    while (WiFi.softAPIP().toString() == "0.0.0.0") {
        if (millis() - start > 3000) break;
        delay(100);
    }

    ip   = WiFi.softAPIP().toString();
    mode = "ap";
    if (!apOk || ip == "0.0.0.0") {
        // Fail loudly: nothing downstream can recover an AP that never came up.
        WifiLog::log("event=ap_start_failed final ip=" + ip);
        Serial.println("  FEHLER: AP konnte nicht gestartet werden");
    }

    // mDNS: mundmaus.local (also in AP mode)
    if (MDNS.begin("mundmaus")) {
        MDNS.addService("http", "tcp", Config::HTTP_PORT);
        Serial.println("  mDNS: mundmaus.local");
    }
    return ip;
}

// ============================================================
// NETWORK SCAN
// ============================================================

std::vector<String> WiFiManager::scanNetworks() {
    // BLOCKER 3: STA interface is always enabled (WIFI_AP_STA from startAP,
    // or WIFI_STA from connectStation), so no toggling is required. The old
    // enableSTA(true)/enableSTA(false) toggle around the scan was the root
    // cause of brief radio outages during scans while in AP mode.
    // Serialise against _scanAndConnect(): one shared driver result buffer.
    _ensureMutex();
    if (_scanMutex) xSemaphoreTake(_scanMutex, portMAX_DELAY);
    int n = WiFi.scanNetworks();

    // Build (rssi, ssid) pairs for sorting
    struct Entry {
        int    rssi;
        String ssid;
    };
    std::vector<Entry> entries;

    for (int i = 0; i < n; i++) {
        const String raw = WiFi.SSID(i);
        if (displayName(raw).length() == 0) continue;
        entries.push_back({WiFi.RSSI(i), raw});
    }

    // Sort by RSSI descending (strongest first)
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.rssi > b.rssi; });

    // Deduplicate
    std::vector<String> result;
    std::vector<String> ssids;
    for (const auto& e : entries) {
        const String name = displayName(e.ssid);
        const bool seen = std::find(result.begin(), result.end(), name) != result.end();
        if (!seen) {
            result.push_back(name);
            ssids.push_back(e.ssid);
            if (result.size() >= 15) break;
        }
    }

    if (n >= 0) WiFi.scanDelete();
    if (_scanMutex) xSemaphoreGive(_scanMutex);

    xSemaphoreTake(_credMutex, portMAX_DELAY);
    _scannedSsids.swap(ssids);
    xSemaphoreGive(_credMutex);

    return result;
}

bool WiFiManager::resolveSsid(const String& listed, String& ssid) {
    _ensureMutex();
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    const bool found = findSsid(listed, _scannedSsids, ssid);
    xSemaphoreGive(_credMutex);
    return found;
}

// ============================================================
// RSSI
// ============================================================

std::pair<int, String> WiFiManager::getRSSI() {
    if (mode != "station" || !WiFi.isConnected()) {
        return {0, ""};
    }

    int rssi = static_cast<int>(WiFi.RSSI());  // NOLINT(bugprone-signed-char-misuse) RSSI is signed
    String label;
    if      (rssi >= -50) label = "Perfekt";
    else if (rssi >= -60) label = "Gut";
    else if (rssi >= -70) label = "Schwach";
    else                  label = "Sehr schwach";

    return {rssi, label};
}

// ============================================================
// STATUS
// ============================================================

String WiFiManager::displaySsid() {
    _ensureMutex();
    String ssidSnapshot;
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    ssidSnapshot = ssid;
    xSemaphoreGive(_credMutex);
    return sanitizeUtf8(ssidSnapshot);
}

void WiFiManager::getStatus(JsonDocument& doc) {
    auto [rssi, rssiLabel] = getRSSI();

    doc["mode"]       = mode.length() > 0 ? mode : "disconnected";
    doc["ssid"]       = displaySsid();
    doc["ip"]         = ip;
    doc["ap_ssid"]    = sanitizeUtf8(Config::AP_SSID);
    doc["connected"]  = (mode == "station" && WiFi.isConnected());
    doc["rssi"]       = rssi;
    doc["rssi_label"] = rssiLabel;
}

// ============================================================
// STARTUP SEQUENCE
// ============================================================

std::pair<String, String> WiFiManager::startup() {
    // Stabilise the ip/mode buffers ONCE, before any server task can read them.
    // Both are written later by the reconnect / AP-recovery worker tasks and
    // read unlocked by AsyncTCP handlers (getStatus, the portal). Reserving here
    // — before the first assignment — pins each String's heap buffer so a write
    // never reallocates under a concurrent reader. A torn read then yields a
    // momentarily mixed but always-valid string, which the header already deems
    // acceptable for display; what it removes is the use-after-free when a
    // 15-char IP outgrows the small-string buffer and reallocates mid-read.
    // reserve() only ever grows, so the later in-place assignments are no-ops
    // for capacity. mode holds "station"/"ap"; ip holds up to "255.255.255.255".
    mode.reserve(16);
    ip.reserve(20);
    // Same treatment for the credentials: the WS-connect handler and the
    // AP-recovery gate read ssid unlocked from the AsyncTCP task, and a
    // concurrent saveCredentials()/deleteCredentials() would otherwise realloc
    // the buffer mid-read (use-after-free → crash). Reserving pins the buffer;
    // 33 covers a max-length 32-char SSID/PSK plus NUL.
    ssid.reserve(33);
    password.reserve(65);

    // Credentials are already populated in RAM by main() (via loadCredentials
    // on boot, or saveCredentials during serial provisioning). Re-reading NVS
    // here would mask a just-saved set if saveCredentials had a partial NVS
    // write failure, producing a misleading "no_credentials" ap_fallback log.
    String currentSsid;
    xSemaphoreTake(_credMutex, portMAX_DELAY);
    currentSsid = ssid;
    xSemaphoreGive(_credMutex);
    bool hasCreds = (currentSsid.length() > 0);

    if (hasCreds) {
        String stationIP = connectStation();
        if (stationIP.length() > 0) {
            return {stationIP, "station"};
        }
        Serial.println("  WLAN fehlgeschlagen -> Hotspot");
        WifiLog::log("event=ap_fallback attempts_failed=5");
    } else {
        Serial.println("  Keine Daten -> Hotspot");
        WifiLog::log("event=ap_fallback attempts_failed=0 reason=no_credentials");
    }

    String apIP = startAP();
    return {apIP, "ap"};
}
