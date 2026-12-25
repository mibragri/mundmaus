// updater.cpp -- OTA update: manifest check + game/firmware download

#include "updater.h"
#include "config.h"
#include "ota_ca.h"
#include "ota_sig.h"

// Declared in wifi_log.h. Not included here: that header names Print, which the
// host-test stub of Arduino.h does not provide, and this file only needs the clock.
namespace WifiLog { bool ntpSynced(); }

#include <HTTPClient.h>
#include <WiFi.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <Update.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <map>

namespace Updater {

// ============================================================
// LOCAL VERSION TRACKING (NVS-backed)
// ============================================================

// filename -> version number, persisted in Preferences namespace "ota_ver"
static std::map<String, int> _versions;

// Bug 2: replace LittleFS .ota_marker file with an NVS schema key so a
// transient LittleFS full condition (or any LittleFS corruption) cannot
// silently wipe all version tracking on the next boot.
static constexpr int SCHEMA_VERSION = 1;

// Bug 5: Serialize all access to the "ota_ver" NVS namespace and _versions.
// checkManifest() can be invoked from multiple contexts (boot task, periodic
// check task, post-install refresh, HTTP handler callback) and all paths
// mutate the same backing store. Without a mutex concurrent writers can
// observe half-written state and corrupt the JSON blob.

// Constructed eagerly, not lazily.
//
// The previous lazy _ensureMutex() rested on "loadVersions() is the first
// caller and runs from setup()". loadVersions() had ZERO call sites anywhere in
// the repo, and markBootOk() returns before reaching the mutex on every normal
// boot — so on a normal boot the handle was still null when the first real
// caller arrived. Two of those can arrive concurrently: the ota_boot task
// (main.cpp, pinned to core 1) and upd_check (spawned by POST
// /api/updates/check, which the portal fires on EVERY ws.onopen, including 3s
// reconnects). Both reach checkManifest(), so both could create their own
// mutex, leaving no mutual exclusion at all — one task clearing _versions while
// the other iterates it is a heap-corruption panic or a corrupted ota_ver blob.
//
// Global constructors run in app_main with the FreeRTOS scheduler already up,
// so creating the semaphore here is safe and removes the ordering assumption.
static SemaphoreHandle_t _versionsMutex = xSemaphoreCreateMutex();

// One OTA network call at a time. Each holds a TLS session, and two at once did not fit in the
// heap: on the bench (25.10.2026) the portal's /api/updates/check started a manifest fetch while
// the boot task was still on the network, and the second handshake failed with "SSL - Memory
// allocation failed". Right after an update the boot task's fetch is the one that confirms the new
// image, so losing it rolled the update back. checkManifest, both installs and fetchRemoteSettings
// hold it for their whole run; none of them calls another, so a plain mutex is enough.
static SemaphoreHandle_t _netMutex = xSemaphoreCreateMutex();

class NetLock {
 public:
    NetLock() {
        if (_netMutex == nullptr) return;
        if (xSemaphoreTake(_netMutex, 0) != pdTRUE) {
            Serial.println("  OTA: warte, ein anderer Abruf laeuft");
            if (xSemaphoreTake(_netMutex, portMAX_DELAY) != pdTRUE) return;
        }
        _held = true;
    }
    ~NetLock() {
        if (_held) xSemaphoreGive(_netMutex);
    }
    NetLock(const NetLock&) = delete;
    NetLock& operator=(const NetLock&) = delete;

 private:
    bool _held = false;
};

// Internal: load versions into _versions. Caller must hold _versionsMutex.
static void _loadVersionsLocked() {
    _versions.clear();

    Preferences prefs;
    prefs.begin("ota_ver", true);  // read-only
    int schema = prefs.getInt("schema_version", 0);
    prefs.end();

    if (schema != SCHEMA_VERSION) {
        // Fresh flash or schema upgrade — wipe NVS and set schema version.
        // This is the ONLY place that can clear NVS, and it only fires when
        // the schema key is missing (brand new NVS partition) or differs
        // (future migration). A transiently-full LittleFS can no longer
        // trigger this path.
        Serial.println("  OTA: fresh flash detected, cleared version tracking");
        prefs.begin("ota_ver", false);
        prefs.clear();
        prefs.putInt("schema_version", SCHEMA_VERSION);
        prefs.end();
        return;
    }

    // Normal path: load versions blob
    prefs.begin("ota_ver", true);
    String json = prefs.getString("json", "");
    prefs.end();

    if (json.length() == 0) return;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, json);
    if (err) return;

    for (JsonPairConst kv : doc.as<JsonObjectConst>()) {
        _versions[String(kv.key().c_str())] = kv.value().as<int>();
    }
}

// Internal: save _versions to NVS. Caller must hold _versionsMutex.
static void _saveVersionsLocked() {
    JsonDocument doc;
    for (const auto& kv : _versions) {
        doc[kv.first.c_str()] = kv.second;
    }
    String json;
    serializeJson(doc, json);

    Preferences prefs;
    prefs.begin("ota_ver", false);  // read-write
    prefs.putString("json", json);
    // Keep schema version up to date — a rolled-back firmware that
    // downgraded NVS would otherwise look like a fresh flash next boot.
    prefs.putInt("schema_version", SCHEMA_VERSION);
    prefs.end();
}

void saveVersions() {
    if (xSemaphoreTake(_versionsMutex, portMAX_DELAY) != pdTRUE) return;
    _saveVersionsLocked();
    xSemaphoreGive(_versionsMutex);
}

// ============================================================
// HTTPS HELPERS
// ============================================================

/// Get chip ID as hex string (last 3 bytes of MAC).
static String _chipId() {
    uint64_t mac = ESP.getEfuseMac();
    char buf[7];
    snprintf(buf, sizeof(buf), "%02X%02X%02X",
             (uint8_t)(mac >> 24), (uint8_t)(mac >> 32), (uint8_t)(mac >> 40));
    return String(buf);
}

/// mbedTLS rejects a certificate whose notBefore is still in the future, and
/// the clock is 1970 until SNTP arrives. startNtp() does not wait. One wait
/// per boot is enough: the ota tasks are not on the WDT, and a later call
/// during the same boot finds the clock already set or the wait already spent.
static void _waitForClock() {
    static bool waited = false;
    if (WifiLog::ntpSynced() || waited) return;
    Serial.println("  OTA: warte auf die Uhr, sonst scheitert die Zertifikatspruefung");
    const unsigned long start = millis();
    while (!WifiLog::ntpSynced() && millis() - start < 20000) {
        delay(250);
    }
    waited = true;
    if (!WifiLog::ntpSynced()) {
        Serial.println("  OTA: Uhr nicht synchron");
    }
}

static void _identify(HTTPClient& http) {
    http.setUserAgent("MundMaus/" MUNDMAUS_VERSION " (ESP32; " + _chipId() + ")");
    if (strlen(Config::OTA_AUTH) > 0) {
        String auth = "Basic ";
        auth += Config::OTA_AUTH;
        http.addHeader("Authorization", auth);
    }
}

static String _otaBase() {
#ifdef MUNDMAUS_REHEARSAL_OTA_URL
    return String(MUNDMAUS_REHEARSAL_OTA_URL);
#else
    return String(Config::OTA_BASE_URL);
#endif
}

// Strip a query string so the detached signature is the one next to the file.
static String _sigUrl(const String& url) {
    const int q = url.indexOf('?');
    return (q >= 0 ? url.substring(0, q) : url) + ".sig";
}

/// Configure HTTPClient for OTA server with device identification.
static bool _beginHttps(HTTPClient& http, const String& url) {
    _waitForClock();
    http.setConnectTimeout(8000);
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

#ifdef MUNDMAUS_REHEARSAL_BAD_CA
    // Bench only: a CA the real server does not chain to, so the checked
    // connection fails and the signature fallback has to carry the fetch.
    const char* ca = "not-a-certificate";
#else
    // OTA_CA_PEM, not begin(url): the one-argument call disables verification.
    const char* ca = OTA_CA_PEM;
#endif
    if (!http.begin(url, ca)) {
        Serial.printf("  OTA: HTTP begin failed: %s\n", url.c_str());
        return false;
    }
    _identify(http);
    return true;
}

// The unchecked connection. HTTPClient::begin(url) on https calls setInsecure().
// Used after the certificate check failed.
static bool _beginInsecure(HTTPClient& http, const String& url) {
    http.setConnectTimeout(8000);
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(url)) {
        Serial.printf("  OTA: insecure begin failed: %s\n", url.c_str());
        return false;
    }
    _identify(http);
    return true;
}

// What the device trusts. A valid certificate proves only that the bytes came
// from whoever holds mundmaus.de, and the server or the DNS zone can change
// hands. So the certificate is transport, and trust comes from the signing key,
// which never leaves the build machine:
// - manifest.json and settings.json need a valid detached .sig;
// - every other file must have exactly the size and SHA-256 that the signed
//   manifest lists under its name. That also stops signed bytes of one file or
//   version from being served under another name.
// Until 4.2.17 the signature counted only when the certificate check failed, so
// whoever held the server could install anything.
static constexpr int MAX_MANIFEST_BYTES = 16 * 1024;
static constexpr int MAX_SETTINGS_BYTES = 4 * 1024;
static constexpr int MAX_SIG_BYTES      = 256;         // base64 DER ECDSA P-256: about 96
static constexpr int MAX_GAME_BYTES     = 256 * 1024;  // largest game today is about 20 KB
static constexpr int MAX_FIRMWARE_BYTES = 0x180000;    // app partition, partitions_ota.csv

// On HTTP 200, leaves http positioned at the body and sets viaFallback when
// that 200 came from the unchecked connection. 404 is returned as-is: the
// certificate path reached the server and the file is absent. Any other
// result, including a failed handshake, retries once without a certificate.
static int _openGet(HTTPClient& http, const String& url, bool& viaFallback) {
    viaFallback = false;
    if (_beginHttps(http, url)) {
        const int code = http.GET();
        if (code == 200 || code == 404) return code;
        Serial.printf("  OTA: HTTP %d, ohne Zertifikat nochmal\n", code);
        http.end();
    } else {
        Serial.println("  OTA: Zertifikat abgelehnt, ohne Zertifikat nochmal");
    }
    viaFallback = true;
    if (!_beginInsecure(http, url)) return -1;
    return http.GET();
}

// Reads a small body whole, only if the server announced its length and that
// length is within maxBytes. getString() alone would read whatever arrives.
static bool _readBody(HTTPClient& http, int maxBytes, String& out) {
    const int size = http.getSize();
    if (size <= 0 || size > maxBytes) {
        Serial.printf("  OTA: Groesse %d abgelehnt (Grenze %d)\n", size, maxBytes);
        return false;
    }
    out = http.getString();
    return (int)out.length() == size;
}

// Fetches the .sig over the connection that brought the payload. HTTPClient::end() keeps a
// connection open for reuse, so a second client here meant two TLS sessions at once. That left
// about 5 KB of heap, and for those seconds the web server could not build a page.
static bool _signatureMatches(HTTPClient& http, bool insecure, const String& url, const uint8_t* msg, size_t len) {
    const String sigUrl = _sigUrl(url);
    int code = -1;
    if (!insecure) code = _openGet(http, sigUrl, insecure);
    else if (_beginInsecure(http, sigUrl)) code = http.GET();
    String sig;
    const bool read = code == 200 && _readBody(http, MAX_SIG_BYTES, sig);
    http.end();
    if (!read) {
        Serial.printf("  OTA: Signatur HTTP %d, nicht lesbar\n", code);
        return false;
    }
    sig.trim();
    if (!otaSignatureOk(msg, len, sig.c_str())) {
        Serial.println("  OTA: Signatur abgelehnt");
        return false;
    }
    Serial.println("  OTA: Signatur gueltig");
    return true;
}

// Finishes the running hash and compares it with the manifest's lowercase hex.
static bool _hashMatches(const String& expectedHex) {
    uint8_t digest[32];
    if (!otaHashFinish(digest)) return false;
    char hex[65];
    for (int i = 0; i < 32; ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    if (expectedHex != hex) {
        Serial.println("  OTA: Inhalt passt nicht zum Hash im Manifest");
        return false;
    }
    return true;
}

static bool _isHexHash(const String& s) {
    if (s.length() != 64) return false;
    for (unsigned i = 0; i < s.length(); ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// The only names the device installs: firmware.bin as firmware, and
// www/<name>.gz with a plain file name. Anything else could reach other
// LittleFS paths.
static bool _isInstallableName(const String& name, bool isFirmware) {
    if (isFirmware) return name == "firmware.bin";
    if (!name.startsWith("www/") || !name.endsWith(".gz") || name.indexOf("..") >= 0) return false;
    const String base = name.substring(4, name.length() - 3);
    if (base.length() == 0) return false;
    for (unsigned i = 0; i < base.length(); ++i) {
        const char c = base[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

// ============================================================
// MANIFEST CHECK
// ============================================================

CheckResult checkManifest(const String& telemetry) {
    NetLock net;
    CheckResult result;
    result.offline = true;

    // Build manifest URL — optional telemetry as query string so the OTA
    // server's access log records sensor health (no usage data).
    String url = _otaBase() + "/manifest.json";
    if (telemetry.length() > 0) {
        url += "?";
        url += telemetry;
    }

    HTTPClient http;
    bool viaFallback = false;
    const int code = _openGet(http, url, viaFallback);
    if (code != 200) {
        Serial.printf("  OTA: manifest HTTP %d\n", code);
        http.end();
        return result;
    }

    String body;
    const bool read = _readBody(http, MAX_MANIFEST_BYTES, body);
    http.end();
    if (!read || !_signatureMatches(http, viaFallback, url, reinterpret_cast<const uint8_t*>(body.c_str()), body.length())) {
        return result;
    }
    // verified: the new image proved it can do a certificate-checked TLS
    // handshake (main.cpp confirms an update only then). The signature is
    // required either way.
    if (!viaFallback) {
        result.verified = true;
        Serial.println("  OTA: Manifest signiert, per Zertifikat geladen");
    } else {
        Serial.println("  OTA: Manifest signiert, ohne Zertifikat geladen");
    }

    JsonDocument manifest;
    DeserializationError err = deserializeJson(manifest, body);
    if (err) {
        Serial.printf("  OTA: manifest JSON error: %s\n", err.c_str());
        return result;
    }

    // Successfully fetched manifest
    result.offline = false;

    // Bug 5: Hold the versions mutex for the ENTIRE load/compare/save cycle.
    // Otherwise two concurrent manifest checks can both read the same stale
    // state, seed overlapping entries, and race on saveVersions() — the
    // JSON blob write is not atomic and the loser corrupts the namespace.
    if (xSemaphoreTake(_versionsMutex, portMAX_DELAY) != pdTRUE) {
        return result;
    }

    // Load current local versions (under the same lock)
    _loadVersionsLocked();

    // Compare remote files against local versions
    JsonObject files = manifest["files"].as<JsonObject>();

    // A response that is valid JSON but carries no "files" object is not an
    // empty manifest — it is a broken one (a server error page, a maintenance
    // stub, a truncated deploy). Treated as data it means "the server deleted
    // everything": the delete-detection loop below marks every www/ entry for
    // removal, the portal then offers N updates, and the single button a carer
    // is meant to press wipes every game off LittleFS. offline was already set
    // false above, so bail out and put that back rather than acting on it.
    if (files.isNull() || files.size() == 0) {
        Serial.println("[OTA] Manifest ohne 'files' — ignoriert");
        result.offline = true;
        xSemaphoreGive(_versionsMutex);
        return result;
    }

    for (JsonPair kv : files) {
        String fname = kv.key().c_str();
        // cppcheck-suppress badBitmaskCheck -- ArduinoJson's operator| returns the default for a missing key; cppcheck sees no library headers
        int remoteVer = kv.value()["version"] | 0;
        // cppcheck-suppress badBitmaskCheck -- ArduinoJson's operator| returns the default for a missing key; cppcheck sees no library headers
        bool isFirmware = kv.value()["firmware"] | false;
        const String fileHash = kv.value()["file_sha256"] | "";
        // cppcheck-suppress badBitmaskCheck -- ArduinoJson's operator| returns the default for a missing key; cppcheck sees no library headers
        const int fileSize = kv.value()["file_size"] | 0;
        const int maxSize = isFirmware ? MAX_FIRMWARE_BYTES : MAX_GAME_BYTES;
        if (!_isInstallableName(fname, isFirmware) || !_isHexHash(fileHash) ||
            fileSize <= 0 || fileSize > maxSize) {
            Serial.printf("  OTA: Manifest-Eintrag %s ungueltig, uebersprungen\n", fname.c_str());
            continue;
        }
        int localVer = 0;

        auto it = _versions.find(fname);
        if (it != _versions.end()) {
            localVer = it->second;
        }

        // NVS records which version was installed, LittleFS holds the file, and
        // the two can disagree. After a fresh flash the file is there but NVS
        // knows no version: seed it from the manifest instead of offering a
        // redundant re-download. After start() reformatted LittleFS, or when a
        // single file is lost, NVS (which survives a format) still knows a
        // version but the file is gone: treat it as not installed, so the server
        // offers it again and the unattended install brings it back.
        if (!isFirmware) {
            String path = "/" + fname;
            const bool present = LittleFS.exists(path);
            if (localVer == 0 && present) {
                _versions[fname] = remoteVer;
                localVer = remoteVer;
            } else if (localVer != 0 && !present) {
                localVer = 0;
            }
        }

        // Firmware version reconciliation: MUNDMAUS_FW_VERSION (build flag) is
        // the ground truth for the code currently running, in both directions.
        // Upward: NVS is stale after a USB flash over an older OTA history, and
        // the device would offer an "update to itself" forever. Downward: after
        // a boot-loop rollback the older image runs while NVS still records the
        // newer one as installed, and the lost version would never be offered
        // again.
        if (isFirmware && localVer != MUNDMAUS_FW_VERSION) {
            localVer = MUNDMAUS_FW_VERSION;
            _versions[fname] = localVer;
        }

        if (remoteVer > localVer) {
            UpdateFile uf;
            uf.name      = fname;
            uf.localVer  = localVer;
            uf.remoteVer = remoteVer;
            uf.firmware  = isFirmware;
            uf.deleteFile = false;
            uf.sha256    = fileHash;
            uf.size      = fileSize;
            result.available.push_back(uf);
        }
    }

    // Check for deleted files (in local but not in manifest)
    // Only consider www/ files — ignore stale .py entries from old manifests
    std::vector<String> staleKeys;
    for (const auto& kv : _versions) {
        if (!files[kv.first].is<JsonObject>()) {
            if (kv.first.startsWith("www/")) {
                UpdateFile uf;
                uf.name       = kv.first;
                uf.localVer   = kv.second;
                uf.remoteVer  = 0;
                uf.firmware   = false;
                uf.deleteFile = true;
                result.available.push_back(uf);
            } else {
                staleKeys.push_back(kv.first);
            }
        }
    }
    // Clean stale non-www entries from NVS
    for (const auto& key : staleKeys) {
        _versions.erase(key);
    }

    // Persist any seeded versions from fresh-flash detection
    _saveVersionsLocked();

    xSemaphoreGive(_versionsMutex);

    Serial.printf("  OTA: %d updates available\n", result.available.size());
    return result;
}

CheckResult checkManifestVerified(const String& telemetry, int attempts, uint32_t pauseMs) {
    CheckResult result;
    for (int attempt = 1; attempt <= attempts; ++attempt) {
        result = checkManifest(telemetry);
        if (result.verified || attempt == attempts) break;
        Serial.printf("  OTA: Manifest nicht per Zertifikat (Versuch %d von %d), neuer Versuch in %lu s\n",
                      attempt, attempts, (unsigned long)(pauseMs / 1000));
        delay(pauseMs);
    }
    return result;
}

// ============================================================
// GAME FILE DOWNLOAD + INSTALL
// ============================================================

bool installGameUpdates(const std::vector<UpdateFile>& files,
                        std::function<void(const String&, int, int)> progressCb) {
    if (files.empty()) return true;
    NetLock net;

    // Filter to game files only (skip firmware)
    std::vector<const UpdateFile*> games;
    std::vector<const UpdateFile*> deletes;
    for (const auto& f : files) {
        if (f.firmware) continue;
        if (f.deleteFile) {
            deletes.push_back(&f);
        } else {
            games.push_back(&f);
        }
    }

    int total = games.size() + deletes.size();
    int current = 0;
    bool allOk = true;

    // Download game files
    for (const auto* uf : games) {
        current++;
        if (progressCb) {
            progressCb(uf->name, current, total);
        }

        String url = _otaBase() + "/" + uf->name;
        HTTPClient http;

        bool viaFallback = false;
        const int code = _openGet(http, url, viaFallback);
        if (code != 200) {
            Serial.printf("  OTA: download %s HTTP %d\n", uf->name.c_str(), code);
            http.end();
            allOk = false;
            continue;
        }

        int contentLen = http.getSize();
        // The signed manifest names the exact size. A chunked response (no
        // Content-Length, -1) fails here too: this loop reads the raw TCP
        // stream, and chunk framing would end up in the file.
        if (contentLen != uf->size) {
            Serial.printf("  OTA: %s Groesse %d, Manifest sagt %d\n", uf->name.c_str(), contentLen, uf->size);
            http.end();
            allOk = false;
            continue;
        }
        otaHashReset();

        // Ensure parent directory exists on LittleFS
        String path = "/" + uf->name;
        int lastSlash = path.lastIndexOf('/');
        if (lastSlash > 0) {
            String dir = path.substring(0, lastSlash);
            if (!LittleFS.exists(dir)) {
                LittleFS.mkdir(dir);
            }
        }

        // Stream to temporary file
        String tmpPath = path + ".new";
        File outFile = LittleFS.open(tmpPath, "w");
        if (!outFile) {
            Serial.printf("  OTA: can't create %s\n", tmpPath.c_str());
            http.end();
            allOk = false;
            continue;
        }

        WiFiClient* tcpStream = http.getStreamPtr();
        if (!tcpStream) {
            Serial.printf("  OTA: no stream for %s\n", uf->name.c_str());
            outFile.close();
            LittleFS.remove(tmpPath);
            http.end();
            allOk = false;
            continue;
        }
        // P1-1: Track the original Content-Length so we can verify the full
        // payload was received. The download loop decrements contentLen as
        // bytes arrive, so we need a separate copy to compare against.
        const int expectedLen = contentLen;  // <0 means chunked/unknown
        uint8_t buf[1024];
        int written = 0;
        bool writeFailed = false;
        unsigned long lastData = millis();
        // available() as well as connected(): the server can close the socket
        // as soon as it has sent everything, leaving the last bytes buffered
        // locally. Testing connected() alone makes a complete download look
        // truncated, and the completeness check below then fails it forever.
        while ((http.connected() || tcpStream->available() > 0) &&
               (contentLen > 0 || contentLen < 0)) {
            int avail = tcpStream->available();
            if (avail <= 0) {
                if (millis() - lastData > 30000) {
                    Serial.printf("  OTA: download stalled: %s\n", uf->name.c_str());
                    break;
                }
                delay(1);
                continue;
            }
            lastData = millis();
            int toRead = (avail < (int)sizeof(buf)) ? avail : (int)sizeof(buf);
            int n = tcpStream->readBytes(buf, toRead);
            if (n <= 0) break;
            // P1-1: Check write return value — LittleFS can fail when full.
            // A short write means the file is corrupt; we must abort so we
            // don't atomic-rename a truncated file over the good one.
            if (outFile.write(buf, n) != (size_t)n) {
                Serial.printf("  OTA: %s write failed (LittleFS full?)\n", uf->name.c_str());
                writeFailed = true;
                break;
            }
            otaHashUpdate(buf, (size_t)n);
            written += n;
            if (contentLen > 0) {
                contentLen -= n;
                if (contentLen <= 0) break;
            }
        }
        outFile.close();
        http.end();

        // P1-1: Verify completeness before atomic rename.
        // A truncated file silently installed is catastrophic for the patient
        // (broken game, blank page, no recovery). Fail loud, keep the old file.
        bool downloadOk = true;
        if (writeFailed) {
            downloadOk = false;
        } else if (written == 0) {
            Serial.printf("  OTA: %s empty download\n", uf->name.c_str());
            downloadOk = false;
        } else if (written != expectedLen) {
            Serial.printf("  OTA: %s truncated: got %d/%d bytes\n",
                          uf->name.c_str(), written, expectedLen);
            downloadOk = false;
        }

        if (downloadOk && !_hashMatches(uf->sha256)) {
            downloadOk = false;
        }

        if (!downloadOk) {
            LittleFS.remove(tmpPath);
            allOk = false;
            continue;
        }

        // Atomic install with rollback: back up old -> install new -> restore on failure.
        // Previous version did `remove(path); rename(tmpPath, path);` which could lose
        // BOTH files if the rename failed, orphaning the game permanently.
        String oldBackup = path + ".old";
        bool hadOld = LittleFS.exists(path);
        if (hadOld) {
            // Clean any stale .old from a previous interrupted install before reusing the slot
            LittleFS.remove(oldBackup);
            if (!LittleFS.rename(path, oldBackup)) {
                Serial.printf("  OTA: cannot backup %s, aborting install\n", path.c_str());
                LittleFS.remove(tmpPath);
                allOk = false;
                continue;
            }
        }
        if (!LittleFS.rename(tmpPath, path)) {
            Serial.printf("  OTA: rename FAILED for %s, rolling back\n", path.c_str());
            LittleFS.remove(tmpPath);
            if (hadOld) {
                LittleFS.rename(oldBackup, path);  // restore old on best-effort basis
            }
            allOk = false;
            continue;  // do NOT update _versions
        }
        if (hadOld) {
            LittleFS.remove(oldBackup);  // cleanup backup on success
        }

        // Update version tracking (Bug 5: lock around _versions mutation)
        if (xSemaphoreTake(_versionsMutex, portMAX_DELAY) == pdTRUE) {
            _versions[uf->name] = uf->remoteVer;
            xSemaphoreGive(_versionsMutex);
        }
        Serial.printf("  OTA: installed %s v%d\n", uf->name.c_str(), uf->remoteVer);
    }

    // Delete removed files
    for (const auto* uf : deletes) {
        current++;
        if (progressCb) {
            progressCb(uf->name, current, total);
        }
        String path = "/" + uf->name;
        LittleFS.remove(path);
        // Bug 5: lock around _versions mutation
        if (xSemaphoreTake(_versionsMutex, portMAX_DELAY) == pdTRUE) {
            _versions.erase(uf->name);
            xSemaphoreGive(_versionsMutex);
        }
        Serial.printf("  OTA: deleted %s\n", uf->name.c_str());
    }

    // Persist version tracking (saveVersions() takes the mutex internally)
    saveVersions();

    return allOk;
}

// ============================================================
// FIRMWARE OTA (dual-partition)
// ============================================================

bool installFirmwareUpdate(const UpdateFile& fw,
                           std::function<void(int, int)> progressCb) {
    NetLock net;
    String url = _otaBase() + "/" + fw.name;
    Serial.printf("  OTA: downloading firmware %s\n", fw.name.c_str());

    HTTPClient http;
    bool viaFallback = false;
    const int code = _openGet(http, url, viaFallback);
    if (code != 200) {
        Serial.printf("  OTA: firmware HTTP %d\n", code);
        http.end();
        return false;
    }

    int contentLen = http.getSize();
    if (contentLen != fw.size) {
        Serial.printf("  OTA: firmware Groesse %d, Manifest sagt %d\n", contentLen, fw.size);
        http.end();
        return false;
    }
    otaHashReset();

    Serial.printf("  OTA: firmware size %d bytes\n", contentLen);

    if (!Update.begin(contentLen)) {
        Serial.printf("  OTA: Update.begin failed: %s\n", Update.errorString());
        http.end();
        return false;
    }

    WiFiClient* stream = http.getStreamPtr();
    uint8_t buf[4096];
    int written = 0;
    unsigned long lastData = millis();

    while (written < contentLen) {
        int avail = stream->available();
        if (avail <= 0) {
            if (millis() - lastData > 30000) {
                Serial.println("  OTA: firmware download stalled");
                Update.abort();
                http.end();
                return false;
            }
            delay(1);
            continue;
        }
        lastData = millis();
        int toRead = min(avail, (int)sizeof(buf));
        toRead = min(toRead, contentLen - written);
        int n = stream->readBytes(buf, toRead);
        if (n <= 0) break;

        if (Update.write(buf, n) != (size_t)n) {
            Serial.printf("  OTA: write error: %s\n", Update.errorString());
            Update.abort();
            http.end();
            return false;
        }
        otaHashUpdate(buf, (size_t)n);

        written += n;
        if (progressCb) {
            progressCb(written, contentLen);
        }
    }

    http.end();

    // P2-3: Explicit truncation check. The loop above can exit via `break`
    // on read error (n <= 0) with written < contentLen. Without this check,
    // Update.end() may succeed on a partial image and brick the device.
    if (written != contentLen) {
        Serial.printf("  OTA: firmware size mismatch: %d/%d\n", written, contentLen);
        Update.abort();
        return false;
    }

    // Checked only after the download: the image streams into the inactive
    // partition, which therefore no longer holds the previous firmware. A
    // rejected image leaves the running one untouched.
    if (!_hashMatches(fw.sha256)) {
        Update.abort();
        return false;
    }

    // Bug 1: Write pending_fw BEFORE calling Update.end(true).
    // Update.end(true) commits the partition flag flip — from that point on
    // the next boot will run the new firmware. If power is lost between
    // end(true) and the putInt() that used to follow it, the new firmware
    // boots successfully, but markBootOk() finds no pending_fw entry and
    // cannot promote the version — the manifest check then re-offers the
    // same update forever, causing an infinite update loop.
    //
    // By writing pending_fw first we guarantee the NVS entry is durable
    // before the partition flip. If Update.end(true) then fails, we remove
    // the entry again so we don't claim a pending update that never shipped.
    //
    // Context: Firmware version is NOT committed to _versions here — the
    // bootloader might still roll back. markBootOk() promotes pending_fw
    // only after the new image successfully completes its first boot.
    {
        Preferences prefs;
        prefs.begin("ota_ver", false);
        prefs.putInt("pending_fw", fw.remoteVer);
        prefs.end();
    }

    if (!Update.end(true)) {
        Serial.printf("  OTA: end failed: %s\n", Update.errorString());
        // Commit failed — remove the pending marker we just wrote, otherwise
        // next boot would try to promote a version that never installed.
        Preferences prefs;
        prefs.begin("ota_ver", false);
        prefs.remove("pending_fw");
        prefs.end();
        return false;
    }

    Serial.printf("  OTA: firmware installed (%d bytes)\n", written);
    return true;
}

// ============================================================
// REMOTE SETTINGS
// ============================================================

int fetchRemoteSettings() {
    NetLock net;
    String url = _otaBase() + "/settings.json";

    HTTPClient http;
    bool viaFallback = false;
    const int code = _openGet(http, url, viaFallback);
    if (code != 200) {
        // 404 = no remote settings file, not an error. The last delivery stays in force: to
        // withdraw values, publish a signed settings.json without them ({} withdraws all).
        if (code != 404) {
            Serial.printf("  OTA: settings HTTP %d\n", code);
        }
        http.end();
        return -1;
    }

    String body;
    const bool read = _readBody(http, MAX_SETTINGS_BYTES, body);
    http.end();
    if (!read || !_signatureMatches(http, viaFallback, url, reinterpret_cast<const uint8_t*>(body.c_str()), body.length())) {
        return -1;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err) {
        Serial.printf("  OTA: settings JSON error: %s\n", err.c_str());
        return -1;
    }

    return Config::applyRemote(doc);
}

// ============================================================
// BOOT VALIDATION
// ============================================================

// Boot-crash-loop guard. markBootOk() cancels the bootloader rollback at the end
// of setup(), so an image that survives setup() but then panics in loop() or on
// Core 0 reboots into the SAME image forever with no rollback — an on-site
// re-flash, which nobody at the patient's bedside can do. This is the second
// safety net: a persistent count of crash resets, cleared once the image proves
// it can run (bootCrashCounterReset() at ~60 s uptime). Five crashes without a
// stable minute in between mean a boot loop; if the other OTA partition holds a
// KNOWN-GOOD image, boot into it.
//
// Only resets the chip raises after a fault count: panic, the watchdogs, CPU
// lock-up. A brownout, a power cut, a carer switching the device off and on, or
// a restart the firmware asked for neither counts nor clears. At the bedside
// brownouts come in quick bursts (wifi_log.cpp), and five of them used to roll a
// healthy device back to older firmware for good. The price: an image that runs
// out of heap within a minute of every boot reboots through the heap self-heal
// (a deliberate restart) and is not rolled back. Runs before WifiLog/LittleFS,
// so Serial only.
static constexpr uint32_t BOOT_CRASH_LIMIT = 5;

static bool _resetWasCrash(esp_reset_reason_t why) {
    return why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT ||
           why == ESP_RST_WDT || why == ESP_RST_CPU_LOCKUP;
}

void checkBootCrashLoop() {
    if (!_resetWasCrash(esp_reset_reason())) return;

    Preferences prefs;
    if (!prefs.begin("sys", false)) return;
    const uint32_t crashes = prefs.getUInt("boot_crashes", 0) + 1;

    const esp_partition_t* running = esp_ota_get_running_partition();
    const bool onOta = running &&
        running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_0 &&
        running->subtype <= ESP_PARTITION_SUBTYPE_APP_OTA_15;

    if (crashes >= BOOT_CRASH_LIMIT && onOta) {
        const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
        esp_ota_img_states_t st;
        if (other && esp_ota_get_state_partition(other, &st) == ESP_OK &&
            st == ESP_OTA_IMG_VALID) {
            // Only roll back to a partition proven good before. Clear the counter
            // first so the good image does not immediately see a loop.
            Serial.printf("  BOOT-LOOP (%u Abstuerze) — Rueckfall auf %s\n",
                          (unsigned)crashes, other->label);
            prefs.putUInt("boot_crashes", 0);
            prefs.end();
            if (esp_ota_set_boot_partition(other) == ESP_OK) {
                esp_restart();
            }
            return;
        }
        Serial.printf("  BOOT-LOOP (%u Abstuerze), aber keine gueltige "
                      "Rueckfall-Partition — weiter mit aktuellem Image\n",
                      (unsigned)crashes);
    }

    // Capped, so a crash loop with nothing to fall back to cannot grow it unbounded.
    prefs.putUInt("boot_crashes", crashes < BOOT_CRASH_LIMIT ? crashes : BOOT_CRASH_LIMIT);
    prefs.end();
}

void bootCrashCounterReset() {
    Preferences prefs;
    if (!prefs.begin("sys", false)) return;
    if (prefs.getUInt("boot_crashes", 0) != 0) {
        prefs.putUInt("boot_crashes", 0);
        Serial.println("  Boot-Crash-Zaehler zurueckgesetzt (Image stabil)");
    }
    prefs.end();
}

void markBootOk() {
    // P1-5: Capture the OTA image state BEFORE marking the partition valid.
    // esp_ota_mark_app_valid_cancel_rollback() transitions the state from
    // PENDING_VERIFY to VALID, so we must snapshot it first to know whether
    // this boot is a "first boot of a freshly flashed image" (which means
    // the pending_fw version should be promoted to installed) or just a
    // regular reboot (which must NOT promote pending_fw — otherwise a
    // rollback-then-reboot cycle would falsely claim the new version is
    // running when the old firmware is actually active).
    bool isFirstBootAfterOta = false;
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running != nullptr) {
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
            isFirstBootAfterOta = (state == ESP_OTA_IMG_PENDING_VERIFY ||
                                   state == ESP_OTA_IMG_NEW);
        }
    }

    // Promote pending firmware version only after a confirmed first boot of
    // a new image. If bootloader rolled back, the OLD firmware is running
    // and its partition is already VALID, so isFirstBootAfterOta == false
    // and pending_fw stays untouched — the next manifest check correctly
    // re-offers the update.
    if (!isFirstBootAfterOta) {
        // Regular boot — mark partition valid (no-op on factory) and exit.
        esp_ota_mark_app_valid_cancel_rollback();
        return;
    }

    // First boot after OTA: promote pending_fw in _versions.
    // Bug 4: DO NOT unconditionally call _loadVersionsLocked() here. The previous
    // version re-entered the fresh-flash-detection path, which with an
    // LittleFS-based marker could wipe all NVS version tracking. Even with
    // the schema_version fix (Bug 2), re-loading is unnecessary work and
    // stomps on any entries the boot sequence already populated. Instead,
    // load ONLY if _versions has not been loaded yet this boot.
    if (xSemaphoreTake(_versionsMutex, portMAX_DELAY) != pdTRUE) {
        // Shouldn't happen — fall back to cancelling rollback and return.
        esp_ota_mark_app_valid_cancel_rollback();
        return;
    }

    int pending = 0;
    {
        Preferences prefs;
        prefs.begin("ota_ver", true);  // read-only
        pending = prefs.getInt("pending_fw", 0);
        prefs.end();
    }

    if (pending > 0) {
        if (_versions.empty()) {
            // Only load when we haven't already — avoids re-entering the
            // fresh-flash path and avoids clobbering an in-memory state
            // that may already reflect the current manifest check.
            _loadVersionsLocked();
        }
        _versions["firmware.bin"] = pending;
        _saveVersionsLocked();

        // Clear the pending marker so we don't re-promote on the next boot.
        Preferences prefs;
        prefs.begin("ota_ver", false);
        prefs.remove("pending_fw");
        prefs.end();
        Serial.printf("  OTA: firmware v%d promoted to installed\n", pending);
    }

    xSemaphoreGive(_versionsMutex);

    // Cancel rollback timer — firmware is now validated.
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.println("  OTA: boot validated, rollback cancelled");
}

}  // namespace Updater
