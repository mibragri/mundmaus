// web_server.cpp -- HTTP + WebSocket server (mirrors MicroPython server.py)

#include "web_server.h"
#include "portal.h"
#include "config.h"
#include "sensors.h"
#include "utf8_sanitize.h"
#include "updater.h"
#include "wifi_log.h"
#include <LittleFS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <algorithm>
#include <memory>

static const char WLAN_NOT_IN_SCAN[] = "WLAN nicht gefunden. Bitte neu scannen und den Namen aus der Liste wählen.";

// ============================================================
// CONSTRUCTOR
// ============================================================

MundMausServer::MundMausServer(WiFiManager& wifi)
    : _httpServer(Config::HTTP_PORT)
    , _wsHttpServer(Config::WS_PORT)
    , _ws("/")
    , _wifi(wifi)
    , _pendingReboot(0)
    , _sensorQueue(xQueueCreate(32, sizeof(SensorEvent)))  // M1: increased from 20 for OTA events
{
    if (!_sensorQueue) {
        Serial.println("  ERROR: Failed to create sensor queue!");
    }
    // P1-2: Mutex protects _updateResult against concurrent access from
    // AsyncTCP handlers (Core 0), the OTA install task, and the periodic
    // check task. Created before start() so it is ready for any first access.
    _updateResultMutex = xSemaphoreCreateMutex();
    if (!_updateResultMutex) {
        Serial.println("  ERROR: Failed to create update result mutex!");
    }
}

// ============================================================
// SENSOR + OTA SETTERS
// ============================================================

void MundMausServer::setSensors(CalibratedJoystick* joy, PuffSensor* puff) {
    _joystick = joy;
    _puffSensor = puff;
}

void MundMausServer::setUpdateResult(const Updater::CheckResult& result) {
    // P1-2: Take the mutex so callers (main.cpp periodic check, OTA task)
    // can write without manual locking. 100ms is plenty — every holder of
    // this mutex does a short copy, never blocking I/O.
    if (_updateResultMutex && xSemaphoreTake(_updateResultMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _updateResult = result;
        xSemaphoreGive(_updateResultMutex);
    }
}

// ============================================================
// START
// ============================================================

void MundMausServer::start() {
    // Initialize LittleFS for static file serving
    if (!LittleFS.begin(true)) {
        Serial.println("  LittleFS mount failed");
    }

    // Bug 5: Remove orphan OTA temp files (.new / .old) from interrupted
    // downloads. Over months of updates these would otherwise accumulate,
    // fill LittleFS and brick subsequent OTA attempts.
    _cleanupOrphans();

    _setupHttpRoutes();
    _setupWsRoutes();

    _httpServer.begin();
    _wsHttpServer.begin();

    Serial.printf("  HTTP  :%d\n", Config::HTTP_PORT);
    Serial.printf("  WS    :%d\n", Config::WS_PORT);
}

void MundMausServer::_cleanupOrphans() {
    File dir = LittleFS.open(Config::WWW_DIR);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }
    int removed = 0;
    File entry = dir.openNextFile();
    while (entry) {
        // VFSFileImpl::name() returns the base name only (e.g. "solitaire.html.gz"),
        // path() returns the full path. We use path() for LittleFS.remove() so we
        // are robust against name() implementations that return something else.
        bool isDir = entry.isDirectory();
        String fullPath = entry.path();
        String baseName = entry.name();
        entry.close();  // must close before removing the underlying file

        if (!isDir && (baseName.endsWith(".new") || baseName.endsWith(".old"))) {
            Serial.printf("  Cleanup orphan: %s\n", fullPath.c_str());
            if (LittleFS.remove(fullPath)) removed++;
        }
        entry = dir.openNextFile();
    }
    dir.close();
    if (removed > 0) {
        Serial.printf("  Removed %d orphan OTA files\n", removed);
    }
}

// ============================================================
// HTTP ROUTES
// ============================================================

void MundMausServer::_setupHttpRoutes() {
    // --- GET / --- Portal HTML
    _httpServer.on("/", HTTP_GET, [this](AsyncWebServerRequest* req) {
        // Sent piece by piece: a page held as one String fails to build when the heap is short,
        // and an empty String went out as an empty page.
        const auto page = std::make_shared<const PortalPage>(_puffSensor && _puffSensor->ready());
        if (!page->complete()) {
            req->send(503, "text/html; charset=utf-8", reinterpret_cast<const uint8_t*>(PORTAL_BUSY), PORTAL_BUSY_LEN);
            return;
        }
        req->send(req->beginResponse("text/html; charset=utf-8", page->length(),
                                     [page](uint8_t* buf, size_t maxLen, size_t index) {
                                         return page->read(buf, maxLen, index);
                                     }));
    });

    // --- GET /api/info ---
    _httpServer.on("/api/info", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["version"]  = Config::VERSION;
        doc["board"]    = BOARD_NAME;
        doc["ip"]       = _wifi.ip;
        doc["mode"]     = _wifi.mode;
        doc["mem_free"]  = ESP.getFreeHeap();
        doc["mem_block"] = ESP.getMaxAllocHeap();  // largest contiguous block — fragmentation shows here before mem_free does
        _sendJson200(req, doc);
    });

    // --- GET /api/sensor --- Live sensor values for caregiver-independent
    // diagnosis (e.g. did the patient's puff actually reach the threshold?
    // is the joystick centered or stuck?). Plain HTTP poll, no WebSocket
    // needed — we want this usable from `curl` from the AP-fallback hotspot
    // when nobody is in front of the device.
    _httpServer.on("/api/sensor", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        if (_puffSensor) {
            // Health flags for remote diagnosis, reported in every state:
            //   calibrated=false, stale=true   never answered since boot
            //   calibrated=false, stale=false  delivers readings, resting pressure not settled yet
            //   calibrated=true,  stale=true   worked, then dropped out (cable or power lost)
            // off_baseline = sitting outside the tracking window, rebases = how often the
            // baseline had to be re-adopted after a sustained drift.
            const bool ready = _puffSensor->ready();
            doc["puff"]["ready"]          = ready;
            doc["puff"]["calibrated"]     = _puffSensor->calibrated();
            doc["puff"]["stale"]          = _puffSensor->stale();
            doc["puff"]["raw"]            = _puffSensor->lastRaw();
            doc["puff"]["threshold"]      = _puffSensor->rawThreshold();
            doc["puff"]["level"]          = _puffSensor->getLevel();
            doc["puff"]["off_baseline"]   = _puffSensor->offBaseline();
            doc["puff"]["rebases"]        = _puffSensor->rebaseCount();
            if (_puffSensor->calibrated()) doc["puff"]["baseline"] = _puffSensor->baseline;
            if (ready) {
                const int32_t delta = _puffSensor->lastRaw() - _puffSensor->baseline;
                doc["puff"]["delta"]          = delta;
                doc["puff"]["over_threshold"] = abs(delta) > _puffSensor->rawThreshold();
            }
        } else {
            doc["puff"]["error"] = "no puff sensor";
        }
        if (_joystick) {
            doc["joystick"]["raw_x"]    = _joystick->rawX;
            doc["joystick"]["raw_y"]    = _joystick->rawY;
            doc["joystick"]["center_x"] = _joystick->centerX;
            doc["joystick"]["center_y"] = _joystick->centerY;
            doc["joystick"]["dx"]        = _joystick->rawX - _joystick->centerX;
            doc["joystick"]["dy"]        = _joystick->rawY - _joystick->centerY;
            doc["joystick"]["recenters"] = _joystick->recenterCount();  // auto-recenter count: nonzero = calibration had drifted
        } else {
            doc["joystick"]["error"] = "no joystick";
        }
        _sendJson200(req, doc);
    });

    // --- GET /api/wifi-log --- Persistent WiFi event log (plain text)
    // No auth: this is intra-LAN diagnostics for caregivers/dev. CRITICAL
    // that this also resolves in AP-fallback mode — that is exactly when the
    // log is needed to figure out why station mode failed. Registered
    // BEFORE /api/wifi (GET) because the underlying matcher treats /api/wifi
    // as a prefix and would otherwise swallow /api/wifi-log.
    _httpServer.on("/api/wifi-log", HTTP_GET, [](AsyncWebServerRequest* req) {
        // Stream the log chunk-by-chunk into the response — avoids building
        // a 16 KB String in the AsyncTCP heap, which could silently truncate
        // under heap pressure (concurrent OTA, large scan buffers, etc.).
        AsyncResponseStream* resp = req->beginResponseStream("text/plain; charset=utf-8");
        WifiLog::stream(*resp);
        req->send(resp);
    });

    // --- GET /api/wifi-status --- Compact JSON snapshot for diagnostics
    _httpServer.on("/api/wifi-status", HTTP_GET, [this](AsyncWebServerRequest* req) {
        // Start from the wifi manager's status (mode, ssid, ip, rssi, ...).
        // It snapshots ssid under _credMutex, so we avoid touching _wifi.ssid
        // directly here.
        JsonDocument doc;
        _wifi.getStatus(doc);
        doc["version"]    = Config::VERSION;
        doc["boot_count"] = WifiLog::bootCount();
        if (_wifi.mode == "station" && WiFi.isConnected()) {
            doc["bssid"]   = WiFi.BSSIDstr();
            doc["channel"] = WiFi.channel();
        } else {
            doc["bssid"]   = "";
            doc["channel"] = 0;
        }
        doc["uptime_s"]       = (unsigned long)(millis() / 1000);
        doc["ntp_synced"]     = WifiLog::ntpSynced();
        doc["tx_level"]       = _wifi.txLevel();
        doc["brownout_total"] = _wifi.brownoutTotal();
        doc["health_hint"]    = _wifi.powerHealthHint();
        _sendJson200(req, doc);
    });

    // --- POST /api/debug/tx-level?n=0..4 --- Force TX power level (test only)
    // Writes tx_level into the NVS "wifi" namespace and applies immediately via
    // WiFi.setTxPower(). Intended for verifying connect viability at each
    // adaptive step (15 / 13 / 11 / 8.5 / 7 dBm) before rolling out a lower
    // floor to a patient site that we can't re-flash over USB.
    _httpServer.on("/api/debug/tx-level", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json",
                      "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        if (!req->hasParam("n")) {
            req->send(400, "text/plain", "missing ?n=0..4\n");
            return;
        }
        int n = req->getParam("n")->value().toInt();
        if (n < 0 || n > 4) {
            req->send(400, "text/plain", "n out of range (0..4)\n");
            return;
        }
        static const wifi_power_t levels[] = {
            WIFI_POWER_15dBm, WIFI_POWER_13dBm, WIFI_POWER_11dBm,
            WIFI_POWER_8_5dBm, WIFI_POWER_7dBm
        };
        static const char* names[] = {"15dBm","13dBm","11dBm","8.5dBm","7dBm"};
        Preferences prefs;
        bool nvsOk = prefs.begin("wifi", false);
        if (!nvsOk) {
            req->send(500, "text/plain", "nvs open failed\n");
            return;
        }
        prefs.putUChar("tx_level", (uint8_t)n);
        prefs.end();
        WiFi.setTxPower(levels[n]);
        String body = String("{\"tx_level\":") + n + ",\"dbm\":\"" + names[n] +
                      "\",\"applied\":true,\"note\":\"reboot to re-run adaptive logic\"}\n";
        req->send(200, "application/json", body);
    });

    // --- POST /api/wifi/reset --- Clear saved WiFi credentials and reboot
    // BLOCKER 5: Caregivers at the patient's home need an escape hatch when
    // the WiFi password has changed or the router is replaced. This route
    // wipes the NVS credentials so the device comes back up in AP mode and
    // can be re-provisioned via the captive portal.
    //
    // NOTE: MUST be registered BEFORE the /api/wifi handlers. ESPAsyncWebServer
    // matches in registration order, and because its URI matching is not strict
    // exact-match for GET handlers, `/api/wifi` matches `/api/wifi/reset` and
    // steals the request. Registering this handler first ensures first-match
    // wins and the reset route works correctly.
    _httpServer.on("/api/wifi/reset", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json",
                      "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        Serial.println("  WiFi credentials cleared via API");
        _wifi.deleteCredentials();
        JsonDocument doc;
        doc["ok"] = true;
        doc["message"] = "Geloescht. Neustart...";
        _sendJson(req, 200, doc);
        _pendingReboot = millis() | 1;
    });

    // --- GET /api/wifi ---
    _httpServer.on("/api/wifi", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        _wifi.getStatus(doc);
        _sendJson200(req, doc);
    });

    // --- POST /api/wifi --- Save credentials + reboot
    _httpServer.on("/api/wifi", HTTP_POST,
        // Request handler (called after body is fully received)
        [this](AsyncWebServerRequest* req) {},
        // Upload handler (unused)
        nullptr,
        // Body handler
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            // Accumulate body (single chunk for small JSON).
            //
            // The framework frees _tempObject with free() (WebRequest.cpp), so
            // the previous `new String()` was a mismatched deallocation that
            // also leaked the String's own heap buffer on every aborted
            // request. A calloc'd char buffer is what free() expects.
            //
            // The size is bounded too: `Content-Length: -1` parses into a
            // size_t of SIZE_MAX, which makes `index + len >= total`
            // unreachable, so a remote client on the patient's LAN could stream
            // indefinitely and grow the allocation until AsyncTCP can no longer
            // allocate — at which point ports 80 AND 81 die together and the
            // patient loses both the games and the WebSocket that drives them.
            constexpr size_t MAX_BODY = 1024;
            if (index == 0) {
                // Same-origin gate: this is the HTTP twin of the WS wifi_config
                // message. A text/plain POST is CORS-safelisted (no preflight),
                // so without this any LAN page could overwrite the credentials
                // and reboot the device onto a network that does not exist.
                if (!_sameOriginOk(req)) {
                    req->send(403, "application/json",
                              "{\"ok\":false,\"error\":\"fremde Origin\"}");
                    return;
                }
                if (total == 0 || total > MAX_BODY) {
                    req->send(413, "application/json",
                              "{\"ok\":false,\"error\":\"Body zu gross\"}");
                    return;
                }
                req->_tempObject = calloc(1, total + 1);
            }
            char* body = static_cast<char*>(req->_tempObject);
            if (!body || index + len > total) return;
            memcpy(body + index, data, len);

            if (index + len >= total) {
                // Full body received, parse and respond
                JsonDocument input;
                DeserializationError err = deserializeJson(input, body);
                free(body);
                req->_tempObject = nullptr;

                if (err) {
                    JsonDocument doc;
                    doc["ok"]    = false;
                    doc["error"] = "JSON parse error";
                    _sendJson(req, 400, doc);
                    return;
                }

                const char* ssid = input["ssid"] | "";
                const char* pw   = input["password"] | "";

                if (strlen(ssid) == 0) {
                    JsonDocument doc;
                    doc["ok"]    = false;
                    doc["error"] = "SSID leer";
                    _sendJson(req, 400, doc);
                    return;
                }

                // BLOCKER 2: surface NVS write errors to the caller. A silent
                // failure here would reboot into unconfigured AP mode and the
                // user would assume success.
                String realSsid;
                if (!_wifi.resolveSsid(ssid, realSsid)) {
                    JsonDocument doc;
                    doc["ok"]    = false;
                    doc["error"] = WLAN_NOT_IN_SCAN;
                    _sendJson(req, 400, doc);
                    return;
                }
                if (!_wifi.saveCredentials(realSsid, String(pw))) {
                    JsonDocument doc;
                    doc["ok"]    = false;
                    doc["error"] = "NVS Schreibfehler";
                    _sendJson(req, 500, doc);
                    return;
                }

                // Notify WS clients
                const String displaySsid = sanitizeUtf8(ssid);
                JsonDocument wsMsg;
                wsMsg["type"]    = "wifi_status";
                wsMsg["status"]  = "saved";
                wsMsg["ssid"]    = displaySsid;
                wsMsg["message"] = "Gespeichert. Neustart...";
                String wsBuf;
                serializeJson(wsMsg, wsBuf);
                _broadcastText(wsBuf);

                // Send HTTP response
                JsonDocument doc;
                doc["ok"]      = true;
                doc["ssid"]    = displaySsid;
                String msg = String("'") + displaySsid + "' gespeichert. Neustart...";
                doc["message"] = msg;
                _sendJson200(req, doc);

                _pendingReboot = millis() | 1;  // I3: ensure nonzero
            }
        }
    );

    // --- POST /api/scan ---
    // P1-4: WiFi.scanNetworks() blocks the caller for 2-5 seconds. If we run
    // it inline here we stall the AsyncTCP task on Core 0 — that starves WS
    // sensor traffic for the patient and may drop in-flight HTTP requests.
    // Spawn a one-shot task that performs the blocking scan off-thread, then
    // broadcasts results via WS so both the portal and any WS clients see
    // them. The HTTP caller gets an immediate "scan_started" acknowledgment.
    //
    // POST plus the same-origin gate, same as /api/reboot. A GET is fired by
    // <img src>, and a request with neither Origin nor Referer is allowed on
    // purpose (curl, e2e). The settings page does not use this route; it sends
    // the WebSocket message wifi_scan.
    _httpServer.on("/api/scan", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json",
                      "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        _startAsyncScan();
        JsonDocument doc;
        doc["ok"]      = true;
        doc["status"]  = "scan_started";
        doc["message"] = "Scan laeuft, Ergebnis per WebSocket";
        _sendJson200(req, doc);
    });

    // --- GET /api/settings ---
    _httpServer.on("/api/settings", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        JsonObject current  = doc["current"].to<JsonObject>();
        JsonObject defaults = doc["defaults"].to<JsonObject>();
        JsonObject saved    = doc["saved"].to<JsonObject>();

        // Use temporary docs to populate nested objects
        JsonDocument curDoc;
        Config::getAll(curDoc);
        for (JsonPair kv : curDoc.as<JsonObject>()) {
            current[kv.key()] = kv.value();
        }

        JsonDocument defDoc;
        Config::getDefaults(defDoc);
        for (JsonPair kv : defDoc.as<JsonObject>()) {
            defaults[kv.key()] = kv.value();
        }

        JsonDocument savDoc;
        Config::getSaved(savDoc);
        for (JsonPair kv : savDoc.as<JsonObject>()) {
            saved[kv.key()] = kv.value();
        }

        JsonDocument refDoc;
        Config::getReference(refDoc);
        doc["reference"] = refDoc;

        _sendJson200(req, doc);
    });

    // --- POST /api/settings/preview ---
    // Used by the settings page to synchronously revert live-preview values
    // before navigating away. HTTP gives us an explicit success/failure point
    // that a best-effort WS send cannot guarantee during page unload.
    _httpServer.on("/api/settings/preview", HTTP_POST,
        [this](AsyncWebServerRequest* req) {},
        nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            // Same as /api/wifi above: free()-compatible allocation and a hard
            // size bound, so a bogus Content-Length cannot grow this forever.
            constexpr size_t MAX_BODY = 1024;
            if (index == 0) {
                // Same-origin gate: a foreign LAN page must not push live config
                // previews (nav thresholds, cooldowns) into the patient's game.
                if (!_sameOriginOk(req)) {
                    req->send(403, "application/json",
                              "{\"ok\":false,\"error\":\"fremde Origin\"}");
                    return;
                }
                if (total == 0 || total > MAX_BODY) {
                    req->send(413, "application/json",
                              "{\"ok\":false,\"error\":\"Body zu gross\"}");
                    return;
                }
                req->_tempObject = calloc(1, total + 1);
            }
            char* body = static_cast<char*>(req->_tempObject);
            if (!body || index + len > total) return;
            memcpy(body + index, data, len);

            if (index + len < total) {
                return;
            }

            JsonDocument input;
            DeserializationError err = deserializeJson(input, body);
            free(body);
            req->_tempObject = nullptr;

            if (err) {
                JsonDocument doc;
                doc["ok"]    = false;
                doc["error"] = "JSON parse error";
                _sendJson(req, 400, doc);
                return;
            }

            int applied = 0;
            if (input["values"].is<JsonObjectConst>()) {
                applied = _applyConfigValues(input["values"].as<JsonObjectConst>());
            } else {
                const char* key = input["key"] | "";
                if (strlen(key) > 0 && (input["value"].is<int>() || input["value"].is<float>())) {
                    applied = Config::update(key, (int)input["value"].as<float>()) ? 1 : 0;
                }
            }
            // Arm the auto-revert. This HTTP endpoint is the OTHER live-preview
            // path (the WS config_preview handlers are the first); a preview
            // applied here that is never saved must also revert if the settings
            // tab dies. Arming on a cancel-revert (which posts the saved values
            // here too) is harmless — the later Config::load() reloads the same
            // saved set.
            if (applied > 0) { _previewActive = true; _lastPreviewMs = millis(); }

            JsonDocument doc;
            doc["ok"]      = (applied > 0);
            doc["applied"] = applied;
            if (applied <= 0) {
                doc["error"] = "Keine gueltigen Werte";
                _sendJson(req, 400, doc);
                return;
            }

            JsonDocument resp;
            resp["type"] = "config_values";
            JsonDocument curDoc;
            Config::getAll(curDoc);
            resp["current"] = curDoc;
            String buf;
            serializeJson(resp, buf);
            _broadcastText(buf);

            _sendJson200(req, doc);
        }
    );

    // --- GET /api/reboot ---
    // POST, not GET. A state-changing GET needs no preflight and no readable
    // response, so `<img src="http://<ip>/api/reboot">` on any page a browser
    // on the patient's LAN loads was enough to reboot the device — on a timer,
    // his game restarting every few seconds. The read-only diagnostic endpoints
    // stay open by design (documented above); only the destructive ones are
    // gated.
    _httpServer.on("/api/reboot", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json",
                      "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        JsonDocument doc;
        doc["ok"] = true;
        _sendJson200(req, doc);
        _pendingReboot = millis() | 1;  // I3: ensure nonzero
    });

    // --- GET /api/updates ---
    _httpServer.on("/api/updates", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        _buildUpdateJson(doc);
        _sendJson200(req, doc);
    });

    // --- POST /api/updates/check --- Fresh manifest check (non-blocking background task)
    _httpServer.on("/api/updates/check", HTTP_POST, [this](AsyncWebServerRequest* req) {
        // Same-origin gate. Missed when its siblings were gated: a foreign page
        // cannot flash or reboot through this (install and reboot are gated) but
        // could force outbound manifest polls and mutate the broadcast update
        // state. Completeness is the control, so gate it too.
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json", "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        JsonDocument doc;
        doc["ok"]      = true;
        doc["message"] = "Pruefe...";
        _sendJson200(req, doc);

        // Spawn one-shot task to re-check manifest and broadcast result
        bool expected = false;
        if (!_checkRunning.compare_exchange_strong(expected, true)) {
            return;  // check already in progress
        }
        // Same reasoning as the other two spawn sites: only the task body clears
        // the flag, so an unchecked failure disables update checks for good.
        // 16 KB like ota_check: a certificate failure verifies an ECDSA signature here too.
        if (xTaskCreate([](void* param) {
            auto* srv = static_cast<MundMausServer*>(param);
            Updater::CheckResult result = Updater::checkManifest();
            srv->setUpdateResult(result);
            SensorEvent ev;
            ev.type = SensorEvent::UPDATE_RESULT;
            ev.data[0] = '\0';
            xQueueSend(srv->sensorQueue(), &ev, 0);
            srv->_checkRunning = false;
            Serial.printf("  OTA: %s Stack-Reserve %u Bytes\n", pcTaskGetName(nullptr),
                          (unsigned)uxTaskGetStackHighWaterMark(nullptr));
            vTaskDelete(nullptr);
        }, "upd_check", 16384, this, 1, nullptr) != pdPASS) {
            Serial.println("  FEHLER: Task upd_check nicht erstellbar");
            _checkRunning = false;
        }
    });

    // --- POST /api/update/start --- I5: spawn FreeRTOS task (non-blocking)
    _httpServer.on("/api/update/start", HTTP_POST, [this](AsyncWebServerRequest* req) {
        // Same-origin gate: a foreign LAN page must not be able to start a
        // firmware flash on the patient's device.
        if (!_sameOriginOk(req)) {
            req->send(403, "application/json", "{\"ok\":false,\"error\":\"fremde Origin\"}");
            return;
        }
        // Atomic test-and-set: prevents TOCTOU race on concurrent requests
        bool expected = false;
        if (!_updateRunning.compare_exchange_strong(expected, true)) {
            JsonDocument doc;
            doc["ok"]    = false;
            doc["error"] = "Update laeuft bereits";
            _sendJson200(req, doc);
            return;
        }
        // P1-2: Snapshot _updateResult under the mutex so we decide based on
        // a consistent view. Reading .available.empty() and .offline without
        // the mutex races with the periodic check task's writer.
        bool hasUpdates = false;
        if (_updateResultMutex && xSemaphoreTake(_updateResultMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            hasUpdates = !_updateResult.available.empty() && !_updateResult.offline;
            xSemaphoreGive(_updateResultMutex);
        }
        if (!hasUpdates) {
            _updateRunning = false;  // release the flag
            JsonDocument doc;
            doc["ok"]    = false;
            doc["error"] = "Keine Updates verfuegbar";
            _sendJson200(req, doc);
            return;
        }

        // Send immediate response
        JsonDocument doc;
        doc["ok"]      = true;
        doc["message"] = "Update gestartet...";
        _sendJson200(req, doc);

        // Spawn one-shot task for blocking HTTPS downloads (16KB stack for TLS+JSON+buffer)
        //
        // The return value must be checked: _updateRunning is already latched
        // true above, and only the task body clears it. A failed spawn (no
        // 16 KB contiguous block — plausible after days of fragmentation) would
        // wedge the flag permanently, and checkReboot() defers every reboot
        // while it is set. That kills /api/reboot, /api/wifi/reset AND the
        // reboot after saving new WiFi credentials — the carers' entire way of
        // getting the device back onto a network.
        if (xTaskCreate(_updateTaskWrapper, "ota_install", 16384, this, 1, nullptr) != pdPASS) {
            Serial.println("  FEHLER: Task ota_install nicht erstellbar");
            _updateRunning = false;
        }
    });

    // --- OTA update task wrapper (I5: runs blocking downloads off async context) ---
    // (static method defined below, declared in header)

    // --- Static files from LittleFS /www/ ---
    _httpServer.serveStatic("/www/", LittleFS, "/www/")
        .setCacheControl("no-cache");

    // --- GET /favicon.ico --- 204
    _httpServer.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->send(204);
    });

#ifdef MUNDMAUS_TEST_HOOKS
    // Bench only (env:esp32_testhooks, never deployed). Blocks the AsyncTCP task
    // forever, the way a deadlocked handler would, to prove that its task
    // watchdog reboots the device instead of leaving HTTP and WS dead.
    _httpServer.on("/api/test/wedge-asynctcp", HTTP_POST, [](AsyncWebServerRequest*) {
        Serial.println("[TEST] AsyncTCP-Task absichtlich blockiert");
        vTaskDelay(portMAX_DELAY);
    });
#endif

    // --- Default handler --- 404
    _httpServer.onNotFound([](AsyncWebServerRequest* req) {
        req->send(404, "text/plain", "404 Not Found");
    });

    // CORS headers for all responses
    DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
}

// ============================================================
// WEBSOCKET
// ============================================================

void MundMausServer::_setupWsRoutes() {
    _ws.onEvent([this](AsyncWebSocket* server, AsyncWebSocketClient* client,
                       AwsEventType type, const void* arg, uint8_t* data, size_t len) {
        _onWsEvent(server, client, type, arg, data, len);
    });
    // Reject cross-origin WebSocket handshakes.
    //
    // WebSockets are exempt from the same-origin policy, so any page a browser
    // on the patient's LAN happens to load could open ws://<device>:81/ and
    // send {"type":"wifi_config",...}. That saves credentials and schedules a
    // reboot: the device comes up on a network that does not exist, falls back
    // to its hotspot, and the patient has no games until someone on site
    // re-provisions it through a captive portal. {"type":"calibrate"} is the
    // same class — it re-centres the joystick wherever his mouth happens to be.
    //
    // Pages served by the device itself send their own address as Origin. A
    // missing or opaque ("null") Origin is allowed on purpose: non-browser
    // clients (curl, the diagnostics in tests/e2e) send none, and rejecting
    // them would cost more than it buys. Known gap: a sandboxed iframe on a
    // hostile page also produces "null", so this stops the drive-by case, not a
    // determined attacker already running code in the browser.
    // Same rule as the state-changing HTTP endpoints (a WS carries the opening
    // PAGE's origin, i.e. http://<ip> on port 80, not :81). Unified so the two
    // cannot drift apart again — they had different, both-flawed logic before.
    _ws.handleHandshake([this](AsyncWebServerRequest* request) -> bool {
        return _sameOriginOk(request);
    });

    _wsHttpServer.addHandler(&_ws);
}

void MundMausServer::_onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client,
                                 AwsEventType type, const void* arg, uint8_t* data, size_t len) {
    if (type == WS_EVT_CONNECT) {
        // Drop messages instead of disconnecting when queue full.
        // Prevents patient losing joystick control during WiFi hiccups.
        client->setCloseClientOnQueueFull(false);
        Serial.printf("  WS client #%lu connected\n", (unsigned long)client->id());

        // Send wifi_status
        JsonDocument wsDoc;
        wsDoc["type"]   = "wifi_status";
        wsDoc["status"] = (_wifi.mode == "station") ? "connected" : "ap";
        const String ssid = _wifi.displaySsid();
        wsDoc["ssid"]   = ssid.length() > 0 ? ssid : sanitizeUtf8(Config::AP_SSID);
        wsDoc["ip"]     = _wifi.ip;
        wsDoc["mode"]   = _wifi.mode;
        String buf;
        serializeJson(wsDoc, buf);
        client->text(buf);

        // Send update_status
        JsonDocument updDoc;
        updDoc["type"] = "update_status";
        _buildUpdateJson(updDoc);
        String updBuf;
        serializeJson(updDoc, updBuf);
        client->text(updBuf);

        client->text(_puffStatusJson(_puffSensor && _puffSensor->ready()));

    } else if (type == WS_EVT_DISCONNECT) {
        Serial.printf("  WS client #%lu disconnected\n", (unsigned long)client->id());
        // Stop debug stream if the requesting client disconnected
        if (debugJoystick && client->id() == debugJoystickClientId) {
            debugJoystick = false;
            debugJoystickClientId = 0;
            Serial.println("  Debug joystick: OFF (client disconnected)");
        }

    } else if (type == WS_EVT_DATA) {
        const AwsFrameInfo* info = static_cast<const AwsFrameInfo*>(arg);
        if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
            // Complete text frame
            JsonDocument msg;
            DeserializationError err = deserializeJson(msg, data, len);
            if (!err) {
                _handleWsMessage(client, msg);
            }
        }
    }
    // WS_EVT_ERROR and WS_EVT_PONG ignored
}

void MundMausServer::_handleWsMessage(AsyncWebSocketClient* client, JsonDocument& msg) {
    const char* type = msg["type"] | "";

    // Early-return dispatch: each branch is self-contained, no fall-through.
    // Unknown types reach the trailing log so silent typos surface in Serial.

    if (strcmp(type, "wifi_config") == 0) {
        const char* ssid = msg["ssid"] | "";
        const char* pw   = msg["password"] | "";
        if (strlen(ssid) == 0) return;  // empty SSID: silently drop

        // BLOCKER 2: Don't schedule a reboot on NVS failure — emit an
        // error status instead so the portal can surface the problem.
        String realSsid;
        const bool known = _wifi.resolveSsid(ssid, realSsid);
        if (!known || !_wifi.saveCredentials(realSsid, String(pw))) {
            JsonDocument resp;
            resp["type"]    = "wifi_status";
            resp["status"]  = "error";
            resp["error"]   = known ? "NVS Schreibfehler" : WLAN_NOT_IN_SCAN;
            resp["message"] = "WLAN-Speichern fehlgeschlagen";
            String buf;
            serializeJson(resp, buf);
            client->text(buf);
            return;
        }

        JsonDocument resp;
        resp["type"]    = "wifi_status";
        resp["status"]  = "saved";
        resp["ssid"]    = sanitizeUtf8(ssid);
        resp["message"] = "Gespeichert. Neustart...";
        String buf;
        serializeJson(resp, buf);
        _broadcastText(buf);

        _pendingReboot = millis() | 1;  // I3: ensure nonzero
        return;
    }

    if (strcmp(type, "wifi_scan") == 0) {
        // P1-4: Never call WiFi.scanNetworks() from this handler — it runs on
        // the AsyncTCP task (Core 0) and would block WS traffic for the
        // patient for 2-5 seconds. Dispatch to a worker task; results arrive
        // later as a wifi_networks broadcast.
        _startAsyncScan();
        JsonDocument resp;
        resp["type"]    = "wifi_scan_started";
        resp["message"] = "Scan laeuft";
        String buf;
        serializeJson(resp, buf);
        client->text(buf);
        return;
    }

    if (strcmp(type, "config_preview") == 0) {
        const char* key = msg["key"] | "";
        if (strlen(key) > 0) {
            // M3: Accept both int and float values (JS may send 1.0 for 1)
            if (msg["value"].is<int>() || msg["value"].is<float>()) {
                Config::update(key, (int)msg["value"].as<float>());
                _previewActive = true; _lastPreviewMs = millis();
            }
        }
        return;
    }

    if (strcmp(type, "config_preview_bulk") == 0) {
        if (msg["values"].is<JsonObjectConst>()) {
            _applyConfigValues(msg["values"].as<JsonObjectConst>());
            _previewActive = true; _lastPreviewMs = millis();
        }
        return;
    }

    if (strcmp(type, "config_save") == 0) {
        // The settings page shows a failure instead of "Gespeichert" when ok is
        // false. A failed save does not disarm a running preview, so its
        // auto-revert brings the device back to what NVS actually holds.
        const bool saved = Config::save();
        if (saved) _previewActive = false;  // saved — nothing to auto-revert
        JsonDocument resp;
        resp["type"] = "config_saved";
        resp["ok"]   = saved;
        // NAV_THRESHOLD may differ from what the page last sent (minimum distance to DEADZONE).
        JsonDocument curDoc;
        Config::getAll(curDoc);
        resp["current"] = curDoc;
        String buf;
        serializeJson(resp, buf);
        _broadcastText(buf);
        return;
    }

    if (strcmp(type, "config_reset") == 0) {
        Config::reset();
        JsonDocument resp;
        resp["type"] = "config_values";

        JsonDocument curDoc;
        Config::getAll(curDoc);
        resp["current"] = curDoc;

        JsonDocument defDoc;
        Config::getDefaults(defDoc);
        resp["defaults"] = defDoc;

        resp["saved"] = JsonObject();

        JsonDocument refDoc;
        Config::getReference(refDoc);
        resp["reference"] = refDoc;

        String buf;
        serializeJson(resp, buf);
        _broadcastText(buf);
        return;
    }

    if (strcmp(type, "calibrate") == 0) {
        // I3: Don't block async handler -- set flag, sensor task handles it
        calibrateRequested = true;
        return;
    }

    if (strcmp(type, "debug_joy") == 0) {
        // cppcheck-suppress clarifyCondition -- ArduinoJson's operator| returns the default for a missing key; cppcheck sees no library headers
        bool enable = msg["enable"] | !debugJoystick;  // explicit or toggle
        debugJoystick = enable;
        debugJoystickClientId = enable ? client->id() : 0;
        Serial.printf("  Debug joystick: %s (client %lu)\n",
                      debugJoystick ? "ON" : "OFF", (unsigned long)debugJoystickClientId);
        return;
    }

    // Heartbeat. Every game sends {"type":"hb"} every 2s and then force-closes
    // the socket if nothing has come BACK within 10s (wsWatchdogInterval). The
    // firmware never answered, so the only thing keeping a game connected was
    // the incidental puff_level traffic at 10 Hz. Wherever that traffic is
    // absent — a device with no pressure sensor attached, or a sensor that has
    // gone stale — every game dropped and reopened its socket every 10 seconds
    // forever, which is exactly the reconnect churn that stresses the shared
    // client list. Answering makes the heartbeat two-way, as the games assume.
    if (strcmp(type, "hb") == 0) {
        if (client) client->text("{\"type\":\"hb\"}");
        return;
    }

    // Unknown type — surface in logs so typos / version mismatches don't
    // disappear silently. The empty-string default for `type` lands here too.
    Serial.printf("  WS: unknown message type '%s'\n", type);
}

// ============================================================
// OUTBOUND (sensor -> browser)
// ============================================================

void MundMausServer::sendNav(const char* direction) {
    // I1: Push to queue -- processed on main core in processSensorQueue()
    SensorEvent ev;
    ev.type = SensorEvent::NAV;
    snprintf(ev.data, sizeof(ev.data), "%s", direction);
    ev.value = 0;
    xQueueSend(_sensorQueue, &ev, 0);  // non-blocking
}

void MundMausServer::sendNavHold(const char* direction, float intensity) {
    SensorEvent ev;
    ev.type = SensorEvent::NAV_HOLD;
    snprintf(ev.data, sizeof(ev.data), "%s", direction);
    ev.value = constrain(intensity, 0.0f, 1.0f);
    xQueueSend(_sensorQueue, &ev, 0);
}

void MundMausServer::sendNavRelease() {
    SensorEvent ev;
    ev.type = SensorEvent::NAV_RELEASE;
    ev.data[0] = '\0';
    ev.value = 0;
    xQueueSend(_sensorQueue, &ev, 0);
}

void MundMausServer::sendAction(const char* kind) {
    SensorEvent ev;
    ev.type = SensorEvent::ACTION;
    snprintf(ev.data, sizeof(ev.data), "%s", kind);
    ev.value = 0;
    xQueueSend(_sensorQueue, &ev, 0);
}

void MundMausServer::sendPuffLevel(float value) {
    // N1: NaN/Inf safety + clamp
    if (isnan(value) || isinf(value)) value = 0.0f;
    value = constrain(value, 0.0f, 1.0f);

    SensorEvent ev;
    ev.type = SensorEvent::PUFF_LEVEL;
    ev.data[0] = '\0';
    ev.value = value;
    xQueueSend(_sensorQueue, &ev, 0);
}

String MundMausServer::_puffStatusJson(bool ready) {
    return ready ? "{\"type\":\"puff_status\",\"ready\":true}" : "{\"type\":\"puff_status\",\"ready\":false}";
}

// I1: Drain queue and broadcast via WS (runs on loop() task, Core 1).
// The library locks the client list that these broadcasts and cleanupClients()
// walk (AsyncWebSocket::_lock in the pinned esp32async/ESPAsyncWebServer 3.10.3),
// so any task may broadcast.
void MundMausServer::processSensorQueue() {
    _ws.cleanupClients();  // prune stale/disconnected WebSocket clients

    // Compared here instead of queued by the sensor task: a full queue would lose the change.
    // Repeated, because the library drops messages for a client that has stopped reading.
    const bool puffReady = _puffSensor && _puffSensor->ready();
    if (puffReady != _puffReadySent || millis() - _puffStatusMs >= 5000) {
        _puffReadySent = puffReady;
        _puffStatusMs = millis();
        _broadcastText(_puffStatusJson(puffReady));
    }

    SensorEvent ev;
    while (xQueueReceive(_sensorQueue, &ev, 0) == pdTRUE) {
        JsonDocument doc;
        switch (ev.type) {
        case SensorEvent::NAV:
            doc["type"] = "nav";
            doc["dir"]  = ev.data;
            break;
        case SensorEvent::NAV_HOLD:
            doc["type"]      = "nav_hold";
            doc["dir"]       = ev.data;
            doc["intensity"] = ev.value;
            break;
        case SensorEvent::NAV_RELEASE:
            doc["type"] = "nav_release";
            break;
        case SensorEvent::ACTION:
            doc["type"] = "action";
            doc["kind"] = ev.data;
            break;
        case SensorEvent::PUFF_LEVEL:
            doc["type"]  = "puff_level";
            doc["value"] = serialized(String(ev.value, 3));
            break;
        case SensorEvent::CALIBRATE_DONE: {
            // C1: Match MicroPython JSON keys exactly
            doc["type"] = "calibrate_done";
            if (ev.intVal != 0 || ev.intVal2 != 0) {
                JsonArray jc = doc["joy_center"].to<JsonArray>();
                jc.add(ev.intVal);
                jc.add(ev.intVal2);
            }
            doc["puff_ok"] = ev.value > 0;
            if (ev.value > 0) doc["puff_baseline"] = ev.intVal3;
            break;
        }
        case SensorEvent::UPDATE_PROGRESS:
            doc["type"]    = "update_progress";
            doc["current"] = ev.intVal;
            doc["total"]   = ev.intVal2;
            doc["file"]    = ev.data;
            break;
        case SensorEvent::UPDATE_COMPLETE:
            doc["type"]    = "update_complete";
            doc["message"] = ev.data;
            doc["reboot"]  = ev.intVal != 0;
            break;
        case SensorEvent::UPDATE_ERROR:
            // One field, not the same string in two. "file" suggested the
            // portal was naming the failing file; the producer only ever puts a
            // generic message in ev.data, so "✗ Fehler: Update fehlgeschlagen"
            // was all it could ever say. Which file failed is only in the serial
            // log — carrying it here would mean threading the name out of the
            // install loop, which is a larger change than this warrants.
            doc["type"]  = "update_error";
            doc["error"] = ev.data;
            break;
        case SensorEvent::DEBUG_JOYSTICK: {
            // Print to Serial for remote diagnostics (always available)
            Serial.printf("JOY %d,%d dx=%d %s\n",
                          ev.intVal, ev.intVal2, ev.intVal3, ev.data);
            // Send only to the requesting client, not broadcast
            doc["type"]  = "debug_joy";
            doc["rawX"]  = ev.intVal;
            doc["rawY"]  = ev.intVal2;
            doc["dx"]    = ev.intVal3;
            doc["info"]  = ev.data;
            String dbgBuf;
            serializeJson(doc, dbgBuf);
            AsyncWebSocketClient* dbgClient = _ws.client(debugJoystickClientId);
            if (dbgClient && dbgClient->status() == WS_CONNECTED) {
                dbgClient->text(dbgBuf);
            }
            continue;  // skip generic broadcast below
        }

        case SensorEvent::UPDATE_RESULT:
            // Result was already set by the caller (OTA task or periodic check).
            // Broadcast update_status to all WS clients so portal refreshes.
            {
                JsonDocument updDoc;
                updDoc["type"] = "update_status";
                _buildUpdateJson(updDoc);
                String updBuf;
                serializeJson(updDoc, updBuf);
                _broadcastText(updBuf);
            }
            continue;  // already broadcast, skip generic broadcast below
        }
        String buf;
        serializeJson(doc, buf);
        _broadcastText(buf);
    }
}

// ============================================================
// UNATTENDED GAME/ASSET UPDATES
// ============================================================

bool MundMausServer::startAutoGameUpdate() {
    // Snapshot the pending list under the mutex — the periodic ota_check task
    // is what writes it.
    std::vector<Updater::UpdateFile> pending;
    bool offline = true;
    if (_updateResultMutex &&
        xSemaphoreTake(_updateResultMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        pending = _updateResult.available;
        offline = _updateResult.offline;
        xSemaphoreGive(_updateResultMutex);
    }
    if (offline || pending.empty()) return false;

    // Firmware pending: do nothing at all. Writing a new image and rebooting the
    // patient's only input device is a decision, not a background chore.
    if (std::any_of(pending.begin(), pending.end(), [](const auto& uf) { return uf.firmware; })) return false;

    // The same atomic test-and-set /api/update/start uses, so an unattended
    // install and a carer pressing "Aktualisieren" can never run at once.
    bool expected = false;
    if (!_updateRunning.compare_exchange_strong(expected, true)) return false;

    // The install task re-reads the list under the mutex. It cannot have grown a
    // firmware entry in between: only the single, serialized ota_check task ever
    // writes it, and that task is our caller.
    if (xTaskCreate(_updateTaskWrapper, "ota_install", 16384, this, 1, nullptr) != pdPASS) {
        Serial.println("  FEHLER: Task ota_install (automatisch) nicht erstellbar");
        _updateRunning = false;
        return false;
    }
    Serial.printf("  OTA: %u Spieldatei(en) werden automatisch installiert\n",
                  (unsigned)pending.size());
    return true;
}

// ============================================================
// REBOOT CHECK (call from loop)
// ============================================================

void MundMausServer::checkPreviewTimeout() {
    // Live config previews (nav thresholds, deadzone, puff cooldown) are applied
    // to the running globals immediately but not persisted; the settings page is
    // supposed to revert them on unload. If that tab dies abnormally (browser
    // crash, WiFi drop, the lid closed on the caretaker) an extreme-but-in-range
    // value stays live and the sensor task keeps using it — degraded or dead
    // input for the patient until someone reopens settings or reboots. After
    // 60 s with no save and no further preview traffic, revert to the saved set.
    if (!_previewActive) return;
    if (millis() - _lastPreviewMs < 60000) return;
    _previewActive = false;
    Config::load();  // restore local overrides over the latest remote settings
    Serial.println("  Preview abgelaufen — auf gespeicherte Werte zurueckgesetzt");
    WifiLog::log("event=preview_auto_revert");
}

void MundMausServer::checkHeapHealth() {
    // Cheap (~1/5s), so it never itself pressures the loop.
    if (millis() - _lastHeapCheck < 5000) return;
    _lastHeapCheck = millis();

    // Two signals: total free, and the largest single block. AsyncTCP and the
    // TLS handshake need a contiguous block, so fragmentation strands the device
    // even when total free still looks OK — track both. The device boots with
    // ~150 KB free and ~100 KB largest block, so these thresholds are deep in
    // the danger zone, not near normal operation.
    const uint32_t freeHeap = ESP.getFreeHeap();
    const uint32_t maxBlock = ESP.getMaxAllocHeap();
    const bool critical = (freeHeap < 15000) || (maxBlock < 8000);

    if (!critical) { _lowHeapStreak = 0; return; }

    // Require persistence (~30s of consecutive low checks) so a transient dip —
    // a large scan buffer, a burst of WS traffic — does not trigger a reboot.
    // An OTA download's buffers are excluded already: checkReboot() defers while
    // _updateRunning, and a fresh boot restores a full heap so this cannot loop.
    if (++_lowHeapStreak < 6) {
        Serial.printf("  Heap niedrig: frei=%u maxBlock=%u (Streak %u/6)\n",
                      (unsigned)freeHeap, (unsigned)maxBlock, _lowHeapStreak);
        return;
    }

    Serial.printf("  Heap kritisch (frei=%u maxBlock=%u) — geplanter Neustart "
                  "zur Selbstheilung\n", (unsigned)freeHeap, (unsigned)maxBlock);
    WifiLog::log(String("event=heap_reboot free=") + freeHeap + " maxblock=" + maxBlock);
    if (_pendingReboot == 0) _pendingReboot = millis() | 1;  // ensure nonzero
    _lowHeapStreak = 0;
}

void MundMausServer::checkReboot() {
    if (_pendingReboot > 0 && (millis() - _pendingReboot) > 2000) {
        // Bug 3: Never reboot while an OTA update is in progress. A stale
        // _pendingReboot can be left over from a save-settings handler that
        // scheduled a reboot seconds before the user clicked "Install" on
        // the updates page. Rebooting mid-download aborts Update.begin/write,
        // may half-flip the partition flag, and at best wastes an OTA cycle.
        if (_updateRunning.load()) {
            Serial.println("  Reboot deferred — OTA update in progress");
            return;
        }
        Serial.println("  Reboot...");
        ESP.restart();
    }
}

// ============================================================
// JSON HELPERS
// ============================================================

// True when the request did not come from a foreign web page.
//
// Absent Origin/Referer is allowed: curl, the diagnostics in tests/e2e and the
// captive-portal flow send neither, and rejecting them would cost more than it
// buys on a device whose read-only API is deliberately open. What this stops is
// the drive-by case — a page on the patient's LAN quietly issuing a destructive
// request from a browser, which always carries its own origin.
// True when `value` (an Origin "http://host" or a Referer "http://host/path")
// belongs to an address the device serves its OWN pages from. Boundary-matched,
// not prefix-matched: "http://<ip>.evil.example" must NOT pass, so after the
// host the next character has to be end-of-string, '/', or ':'. Any port on the
// device's own host is fine — an attacker cannot serve content there.
bool MundMausServer::_originAllowed(const String& value) {
    auto matches = [&](const String& host) -> bool {
        if (host.length() == 0) return false;
        const String base = "http://" + host;
        return value == base || value.startsWith(base + "/") || value.startsWith(base + ":");
    };
    // The page origins the device answers on: the current station/AP IP, the
    // softAP IP whenever the hotspot is up (after AP-recovery the station IP and
    // the softAP IP are BOTH live and a caretaker may still be on 192.168.4.1),
    // and the mDNS name.
    if (matches(_wifi.ip)) return true;
    if ((WiFi.getMode() & WIFI_MODE_AP) && matches(WiFi.softAPIP().toString())) return true;
    if (matches("mundmaus.local")) return true;
    return false;
}

// Same-origin gate for state-changing endpoints and the WS handshake.
//
// No Origin AND no Referer at all → allowed: curl and non-browser clients send
// neither, and the read-only diagnostics are deliberately open. But a header
// that is PRESENT and opaque ("null" or empty) is a browser deliberately hiding
// its origin — a sandboxed iframe or a data: document, which is exactly the
// drive-by CSRF case — and is rejected. Anything else must match one of the
// device's own origins exactly.
bool MundMausServer::_sameOriginOk(AsyncWebServerRequest* req) {
    String value;
    if (req->hasHeader("Origin")) {
        value = req->header("Origin");
    } else if (req->hasHeader("Referer")) {
        value = req->header("Referer");
    } else {
        return true;  // no header at all — curl / native client
    }
    if (value.length() == 0 || value == "null") {
        Serial.println("  API: opake Origin (null) abgelehnt");
        return false;
    }
    if (_originAllowed(value)) return true;

    Serial.printf("  API: fremde Origin abgelehnt: '%s'\n", value.c_str());
    return false;
}

void MundMausServer::_sendJson(AsyncWebServerRequest* req, int status, JsonDocument& doc) {
    String buf;
    serializeJson(doc, buf);
    req->send(status, "application/json", buf);
}

void MundMausServer::_sendJson200(AsyncWebServerRequest* req, JsonDocument& doc) {
    _sendJson(req, 200, doc);
}

void MundMausServer::_broadcastText(const String& msg) {
    // makeBuffer + textAll(buffer) instead of textAll(String): one allocation
    // shared by all clients rather than a copy per client, which matters on a
    // device with this little heap.
    auto buf = _ws.makeBuffer(msg.length());
    if (buf) {
        memcpy(buf->get(), msg.c_str(), msg.length());
        _ws.textAll(buf);
    }
}

int MundMausServer::_applyConfigValues(JsonObjectConst values) {
    int applied = 0;
    for (JsonPairConst kv : values) {
        const char* key = kv.key().c_str();
        if (key == nullptr || strlen(key) == 0) {
            continue;
        }
        if (!kv.value().is<int>() && !kv.value().is<float>()) {
            continue;
        }
        if (Config::restore(key, (int)kv.value().as<float>())) {
            applied++;
        }
    }
    return applied;
}

// ============================================================
// OTA JSON BUILDER
// ============================================================

void MundMausServer::_buildUpdateJson(JsonDocument& doc) {
    // P1-2: Hold the mutex during the entire iteration. This runs on the
    // AsyncTCP task (Core 0) whenever a client queries /api/updates or we
    // broadcast an update_status message, and concurrently the periodic
    // check task (Core 1) may rewrite _updateResult via setUpdateResult().
    // Without this lock std::vector::iterator can observe moved-from state.
    if (_updateResultMutex && xSemaphoreTake(_updateResultMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        doc["offline"] = _updateResult.offline;
        JsonArray arr = doc["available"].to<JsonArray>();
        for (const auto& uf : _updateResult.available) {
            // Skip .py firmware entries (MicroPython-only), but show .bin firmware updates
            if (uf.firmware && !uf.name.endsWith(".bin")) continue;
            JsonObject obj = arr.add<JsonObject>();
            obj["file"]     = uf.name;
            obj["from_ver"] = uf.localVer;
            obj["to_ver"]   = uf.remoteVer;
            if (uf.deleteFile) {
                obj["delete"] = true;
            }
        }
        xSemaphoreGive(_updateResultMutex);
    } else {
        // Mutex timeout — report offline rather than exposing stale state
        doc["offline"] = true;
        doc["available"].to<JsonArray>();
    }
}

// ============================================================
// OTA UPDATE TASK (I5: one-shot FreeRTOS task for blocking downloads)
// ============================================================

void MundMausServer::_updateTaskWrapper(void* param) {
    MundMausServer* self = static_cast<MundMausServer*>(param);
    QueueHandle_t q = self->_sensorQueue;

    // BLOCKER 1: Snapshot any pre-existing reboot request so we can detect
    // whether the OTA task itself scheduled the reboot or whether something
    // else (e.g. a WiFi save from moments earlier) did it. Clearing blindly
    // at the end of the task would clobber that prior request and the device
    // would never pick up the new WiFi credentials.
    unsigned long rebootBefore = self->_pendingReboot;

    // P1-2: Copy the update list into a local vector under the mutex, then
    // release. Downloads take tens of seconds and must not hold the mutex —
    // AsyncTCP handlers would stall waiting for _buildUpdateJson otherwise.
    std::vector<Updater::UpdateFile> availableCopy;
    if (self->_updateResultMutex &&
        xSemaphoreTake(self->_updateResultMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        availableCopy = self->_updateResult.available;
        xSemaphoreGive(self->_updateResultMutex);
    }

    // Install game files first
    bool ok = Updater::installGameUpdates(availableCopy,
        [q](const String& name, int cur, int total) {
            Serial.printf("  OTA: %s (%d/%d)\n", name.c_str(), cur, total);
            SensorEvent ev;
            ev.type = SensorEvent::UPDATE_PROGRESS;
            snprintf(ev.data, sizeof(ev.data), "%s", name.c_str());
            ev.intVal  = cur;
            ev.intVal2 = total;
            xQueueSend(q, &ev, 0);
        });

    // Install firmware update if available
    bool needsReboot = false;
    for (const auto& uf : availableCopy) {
        if (uf.firmware && !uf.deleteFile && uf.name.endsWith(".bin")) {
            Serial.printf("  OTA: firmware update %s\n", uf.name.c_str());
            {
                SensorEvent ev;
                ev.type = SensorEvent::UPDATE_PROGRESS;
                snprintf(ev.data, sizeof(ev.data), "Firmware...");
                ev.intVal = 0; ev.intVal2 = 1;
                xQueueSend(q, &ev, 0);
            }
            bool fwOk = Updater::installFirmwareUpdate(uf,
                [q](int written, int total) {
                    SensorEvent ev;
                    ev.type = SensorEvent::UPDATE_PROGRESS;
                    snprintf(ev.data, sizeof(ev.data), "Firmware");
                    ev.intVal = written / 1024;
                    ev.intVal2 = total / 1024;
                    xQueueSend(q, &ev, 0);
                });
            if (fwOk) needsReboot = true;
            else ok = false;
        }
    }

    if (!needsReboot) {
        Updater::CheckResult refreshed = Updater::checkManifest();
        if (!refreshed.offline) {
            self->setUpdateResult(refreshed);
        } else if (ok) {
            Updater::CheckResult resolved;
            resolved.offline = false;
            self->setUpdateResult(resolved);
        }
    }

    Serial.printf("  OTA install %s\n", ok ? "OK" : "FAILED");

    // Push completion event
    {
        SensorEvent ev;
        if (ok) {
            ev.type = SensorEvent::UPDATE_COMPLETE;
            ev.intVal = needsReboot;
            snprintf(ev.data, sizeof(ev.data), "%s",
                     needsReboot ? "Update OK — Neustart..." : "Update abgeschlossen");
        } else {
            ev.type = SensorEvent::UPDATE_ERROR;
            snprintf(ev.data, sizeof(ev.data), "Update fehlgeschlagen");
        }
        xQueueSend(q, &ev, 0);
    }

    // BLOCKER 1: Preserve any _pendingReboot that existed BEFORE this OTA
    // task ran (e.g. a WiFi save scheduled a reboot seconds before the user
    // clicked "Install"). The old "clear unconditionally" behaviour wiped
    // that prior request and the device silently failed to pick up the new
    // WiFi credentials. New policy:
    //   - OTA needs reboot: take it over via ESP.restart() below (sets
    //     _pendingReboot as a fallback in case restart is preempted).
    //   - OTA does not need reboot: only clear if WE were the one who set it
    //     during this task. Otherwise leave the prior request in place so
    //     checkReboot() can honour it once _updateRunning drops to false.
    if (needsReboot) {
        self->_pendingReboot = millis() | 1;  // fallback marker
        delay(3000);
        ESP.restart();
    } else {
        // Game-only install path: do not touch _pendingReboot — any value
        // currently in it belongs to an earlier request (e.g. WiFi save) and
        // must be allowed to fire once _updateRunning is released.
        (void)rebootBefore;  // retained for clarity/debug if ever needed
    }

    // I1: Push UPDATE_RESULT so main core re-checks manifest (no direct write)
    {
        SensorEvent ev;
        ev.type = SensorEvent::UPDATE_RESULT;
        ev.data[0] = '\0';
        xQueueSend(q, &ev, 0);
    }

    self->_updateRunning = false;

    Serial.printf("  OTA: %s Stack-Reserve %u Bytes\n", pcTaskGetName(nullptr),
                  (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    // Delete this one-shot task
    vTaskDelete(nullptr);
}

// ============================================================
// WIFI SCAN TASK (P1-4: off-thread blocking scan)
// ============================================================

void MundMausServer::_startAsyncScan() {
    // Atomic test-and-set: prevents TOCTOU race where two rapid requests
    // could both pass the check and spawn duplicate scan tasks.
    bool expected = false;
    if (!_wifiScanRunning.compare_exchange_strong(expected, true)) {
        return; // scan already running
    }
    // 4KB stack is enough for scanNetworks + a small JSON serialize.
    // Check the result: _wifiScanRunning is already set, and only the task body
    // clears it, so a failed spawn would disable network scanning for good.
    if (xTaskCreate(_wifiScanTaskWrapper, "wifi_scan", 4096, this, 1, nullptr) != pdPASS) {
        Serial.println("  FEHLER: Task wifi_scan nicht erstellbar");
        _wifiScanRunning = false;
    }
}

void MundMausServer::_wifiScanTaskWrapper(void* param) {
    MundMausServer* self = static_cast<MundMausServer*>(param);

    // Blocking call happens on this worker task, NOT on AsyncTCP.
    std::vector<String> networks = self->_wifi.scanNetworks();

    // Broadcast result as WS message so the portal updates regardless of
    // which transport (HTTP or WS) triggered the scan.
    JsonDocument resp;
    resp["type"] = "wifi_networks";
    JsonArray arr = resp["networks"].to<JsonArray>();
    for (const auto& n : networks) {
        arr.add(n);
    }
    String buf;
    serializeJson(resp, buf);
    self->_broadcastText(buf);

    self->_wifiScanRunning = false;
    vTaskDelete(nullptr);
}
