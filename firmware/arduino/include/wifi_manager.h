#pragma once
// wifi_manager.h -- WiFi station/AP management with NVS credential persistence

#include <Arduino.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <vector>
#include <utility>

class WiFiManager {
public:
    WiFiManager() = default;

    /// Load SSID/password from NVS. Returns true if credentials found.
    bool loadCredentials();

    /// Save SSID/password to NVS. Returns true on success, false if the NVS
    /// write failed or was incomplete (in which case in-RAM state is NOT
    /// updated — callers must surface the error and not assume success).
    bool saveCredentials(const String& ssid, const String& password);

    /// Delete stored credentials from NVS.
    void deleteCredentials();

    /// Try connecting to saved SSID. Returns IP or empty string on failure.
    /// maxAttempts bounds the scan+connect retry cascade: the default 5 is tuned
    /// for cold boot (the patient's router often rejects the first 2-3 tries);
    /// the periodic AP-recovery probe passes a smaller value so it does not tie
    /// up the radio for ~100 s out of every 5 min while the caretaker is on the
    /// hotspot. The scan still runs, so a router that came back on a new BSSID
    /// is still found.
    String connectStation(unsigned long timeoutMs = 15000, int maxAttempts = 5);

    /// Start AP mode. Returns AP IP address.
    String startAP();

    /// Scan for visible networks. Returns UTF-8 display names sorted by RSSI, deduplicated.
    std::vector<String> scanNetworks();

    /// SSID to save for a name picked from the last scan (see findSsid). False if unknown.
    bool resolveSsid(const String& listed, String& ssid);

    /// UTF-8 snapshot of the saved SSID for JSON responses only.
    String displaySsid();

    /// Get current RSSI and quality label. Returns (dBm, label).
    std::pair<int, String> getRSSI();

    /// Populate JsonDocument with current WiFi status.
    void getStatus(JsonDocument& doc);

    /// Full startup sequence: try station, fallback to AP.
    /// Returns (ip, mode) where mode is "station" or "ap".
    std::pair<String, String> startup();

    /// Current persisted TX-power index (0 = 15 dBm default, 4 = 7 dBm floor).
    /// Read from NVS; cheap to call.
    uint8_t txLevel();

    /// Cumulative count of brownout-triggered boots since first flash. Drives
    /// the cable-health indicator on the portal.
    uint32_t brownoutTotal();

    /// Human-readable hint for the portal if the adaptive stepdown or the
    /// brownout counter suggests a hardware problem. Returns an empty string
    /// when the power supply looks healthy.
    String powerHealthHint();

    // Public state
    // NOTE: ssid and password are protected by _credMutex on all write paths
    // and on all read paths that outlive the lock scope (e.g. WiFi.begin
    // taking const char* that must not be freed mid-connect). Callers that
    // only need a snapshot for display should copy under _credMutex.
    String ssid;
    String password;
    String mode;   // "station", "ap", or ""
    String ip;

private:
    // Bug 4: Protects concurrent credential changes (saveCredentials) against
    // in-flight reads (connectStation, getStatus). Without this, reassigning
    // `ssid = trimmed` frees the String buffer while another task may still
    // hold a pointer from ssid.c_str(), causing use-after-free.
    SemaphoreHandle_t _credMutex = nullptr;

    /// SSIDs of the last scan as broadcast by the router, strongest first. Under _credMutex:
    /// written by the scan task, read by the AsyncTCP handlers.
    std::vector<String> _scannedSsids;

    /// Serialises WiFi.scanNetworks()/scanDelete(). The driver keeps ONE global
    /// result buffer, so two overlapping scans corrupt each other: the second
    /// caller gets WIFI_SCAN_RUNNING (-1) and skips its loop, but still calls
    /// scanDelete(), which clears the scanning bit so the first caller never
    /// sees SCAN_DONE and blocks for the full 60s driver timeout.
    SemaphoreHandle_t _scanMutex = nullptr;

    /// Lazily create _credMutex and _scanMutex on first use.
    void _ensureMutex();

    /// Load last-known-good BSSID/channel from NVS (namespace "wifi",
    /// keys "last_bssid"/"last_chan"). Returns true if both present and
    /// the BSSID is a valid 6-byte blob.
    bool _loadLastBssid(uint8_t bssid[6], uint8_t& channel);

    /// Persist BSSID/channel of a successful connect so the next cold-boot
    /// can skip the scan phase. Scan is a TX-burst producer and has been
    /// the root-cause window for USB-brownouts on long-cable setups.
    void _saveLastBssid(const uint8_t bssid[6], uint8_t channel);

    /// Clear the cached BSSID/channel. Called when credentials change so
    /// the next boot does not waste a 15s cached-attempt timeout on a
    /// BSSID that belongs to an unreachable network.
    void _clearLastBssid();

    /// First-call-per-boot hook: consume esp_reset_reason() and, if it was a
    /// brownout, step the persisted TX-power level down one notch. Returns
    /// the wifi_power_t to apply. Floor is 7 dBm — below that the radio
    /// reaches specified minimum and further cuts stop helping.
    int _adaptiveTxPower();

    /// Cached-BSSID fast-path used by connectStation(). Does a single
    /// WiFi.begin() against a known BSSID/channel and waits up to timeoutMs
    /// for association. Returns true on success. `outBeginMs` is set to the
    /// millis() at which WiFi.begin() was called (used for the connect-time
    /// log line in connectStation).
    bool _tryConnectWithBssid(const String& ssid, const String& pw,
                              const uint8_t bssid[6], uint8_t channel,
                              unsigned long timeoutMs,
                              unsigned long& outBeginMs);

    /// Scan-and-retry fallback used by connectStation() when the cached
    /// BSSID does not connect (or none is cached). Scans, ranks matches by
    /// RSSI, then makes up to MAX_ATTEMPTS connect attempts with exponential
    /// backoff. Returns true on success. `outBeginMs` is set to the
    /// millis() of the WiFi.begin() that finally succeeded.
    bool _scanAndConnect(const String& ssid, const String& pw,
                         unsigned long timeoutMs, int maxAttempts,
                         unsigned long& outBeginMs);
};
