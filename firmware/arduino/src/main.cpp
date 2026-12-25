// main.cpp -- MundMaus ESP32 Firmware (Arduino)
// Phases 1-7: Boot + WiFi + HTTP/WS + Sensors + LittleFS + Config + OTA

#include <Arduino.h>
#include <WiFi.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <atomic>

#include "config.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "sensors.h"
#include "updater.h"
#include "wifi_log.h"

// Globals (must outlive setup)
static WiFiManager wifi;
static MundMausServer* server = nullptr;
static CalibratedJoystick* joystick = nullptr;
static PuffSensor* puffSensor = nullptr;

// Heartbeat timestamp for WDT (written by sensor task, read by loop)
static volatile unsigned long sensorHeartbeat = 0;

// Core-0 liveness heartbeat. A blocked or deadlocked AsyncTCP handler is caught
// by the task watchdog AsyncTCP subscribes its own task to (library default
// CONFIG_ASYNC_TCP_USE_WDT=1; verified on the bench, test A3 in
// tests/e2e/bench.spec.ts). This covers the other case: Core 0 not scheduling
// at all, because something there spins. A tiny 1 Hz task pinned to Core 0
// bumps this; loop() stops feeding the WDT once it goes stale, exactly like the
// sensor heartbeat. A low-priority 1 Hz task only fails to run for 30 s if
// Core 0 genuinely cannot schedule it, so this does not false-trigger during
// normal (millisecond) AsyncTCP activity.
static volatile unsigned long core0Heartbeat = 0;

static void core0HeartbeatTask(void*) {
    for (;;) {
        core0Heartbeat = millis();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// Timestamp of the last station-recovery probe while in AP fallback. File scope
// so the reconnect task can stamp it the moment the fallback engages: otherwise
// it stayed 0, the "> 5 min" test was already true when the fallback happened
// (t ~ 372 s), and the very first thing a carer got after the hotspot appeared
// was another connect attempt cycling the radio out from under them.
static std::atomic<unsigned long> lastApRetry{0};

// Sensor health snapshot for the OTA manifest poll. The OTA server's access
// log records the query string so we can diagnose patient devices remotely
// (no usage data — just calibration + idle sensor state).
//
// Thread-safety: rawX/rawY are written by the sensor task on Core 1 at 50 Hz;
// this function is called from the OTA boot/periodic tasks (Core 0 or 1).
// Individual int reads are atomic on Xtensa (aligned 32-bit), but the four
// reads here are not a consistent snapshot. That is acceptable: telemetry is
// for offline diagnostics, not control flow — a torn pair just shows a
// transient state that the next 3h poll will smooth out.
static String _otaTelemetry() {
    String t;
    if (joystick) {
        t  = "jx=" + String(joystick->rawX);
        t += "&jy=" + String(joystick->rawY);
        t += "&cx=" + String(joystick->centerX);
        t += "&cy=" + String(joystick->centerY);
    }
    if (t.length()) t += "&";
    if (!puffSensor) return t + "p=na";
    if (puffSensor->ready()) {
        // Percent, not the bare 0.0-1.0 float: (int)getLevel() truncated every
        // reading below 1.0 to "0", so a sensor latched at 25 % looked exactly
        // like a healthy idle one. That is why the patient's dead click was
        // invisible here and only surfaced when he reported it.
        // baseline/raw/rebases make a stuck baseline diagnosable remotely.
        t += "p="    + String((int)(puffSensor->getLevel() * 100.0f));
    } else {
        t += "p=na";
    }
    // Without p: pb present = worked and dropped out, only pr nonzero = still calibrating,
    // pr=0 without pb = never answered since boot.
    if (puffSensor->calibrated()) t += "&pb=" + String((int)puffSensor->baseline);
    t += "&pr="  + String((int)puffSensor->lastRaw());
    t += "&prb=" + String((unsigned)puffSensor->rebaseCount());
    return t;
}

// ============================================================
// SENSOR TASK (FreeRTOS, Core 1, 50Hz)
// ============================================================

static void sensorTask(void* param) {
    (void)param;

    unsigned long lastPuffSend = 0;

    for (;;) {
        unsigned long now = millis();
        const char* holdState = nullptr;

        // Sample ADC once per iteration -- all joystick methods use cached values
        if (joystick) joystick->sampleRaw();

        // -- I3: Handle calibrate request from WS handler (non-blocking) --
        if (server && server->calibrateRequested) {
            server->calibrateRequested = false;
            Serial.println("  Calibrating (from WS request)...");

            if (joystick) {
                joystick->calibrate();
            }
            if (puffSensor->ready()) {
                puffSensor->calibrateBaseline();
            }

            // C1: Send calibrate_done with correct JSON keys (match MicroPython)
            SensorEvent ev;
            ev.type = SensorEvent::CALIBRATE_DONE;
            ev.value = 0;
            ev.intVal  = joystick ? joystick->centerX : 0;
            ev.intVal2 = joystick ? joystick->centerY : 0;
            ev.intVal3 = puffSensor->ready() ? puffSensor->baseline : 0;
            xQueueSend(server->sensorQueue(), &ev, 0);
        }

        // -- Joystick navigation --
        // Defensive null-check: server is set in setup() before this task is
        // spawned, but guarding here means future restructuring (e.g. starting
        // the sensor task earlier for WDT keep-alive) cannot silently crash.
        if (joystick && server) {
            const char* nav = joystick->pollNavigation();
            if (nav) {
                server->sendNav(nav);
            }

            // -- Joystick button --
            if (joystick->pollButton()) {
                server->sendAction("press");
            }
        }

        // -- Continuous nav state for charge-based games --
        if (joystick) {
            static bool wasNavigating = false;
            static unsigned long releaseStart = 0;
            float holdIntensity = 0.0f;
            holdState = joystick->getState(holdIntensity);
            if (holdState) {
                static unsigned long lastHoldSend = 0;
                releaseStart = 0;  // cancel any pending release
                // Throttle nav_hold to ~10Hz (every 100ms)
                if ((now - lastHoldSend) >= 100) {
                    server->sendNavHold(holdState, holdIntensity);
                    lastHoldSend = now;
                }
                wasNavigating = true;
            } else if (wasNavigating) {
                // 100ms release debounce -- prevents brief deadzone crossings
                // (joystick jitter) from firing premature nav_release events
                if (releaseStart == 0) {
                    releaseStart = now;
                } else if ((now - releaseStart) > 50) {
                    server->sendNavRelease();
                    wasNavigating = false;
                    releaseStart = 0;
                }
            }
        }

        // -- Debug joystick stream (5Hz, toggled via WS "debug_joy") --
        if (joystick && server && server->debugJoystick) {
            static unsigned long lastDebug = 0;
            if ((now - lastDebug) >= 200) {
                lastDebug = now;
                int dx = joystick->rawX - joystick->centerX;
                int dy = joystick->rawY - joystick->centerY;
                SensorEvent ev;
                ev.type = SensorEvent::DEBUG_JOYSTICK;
                ev.intVal  = joystick->rawX;
                ev.intVal2 = joystick->rawY;
                ev.intVal3 = dx;
                // Pack dy, direction, axis into data string
                snprintf(ev.data, sizeof(ev.data), "%d,%s,%c",
                    dy,
                    holdState ? holdState : "none",
                    joystick->lastAxis() ? joystick->lastAxis() : '-');
                xQueueSend(server->sensorQueue(), &ev, 0);
            }
        }

        // Keep polling even before calibration so a reconnected sensor recovers.
        puffSensor->poll();

        // Broadcast puff level periodically
        if ((now - lastPuffSend) > (unsigned long)Config::DEFAULT_PUFF_SEND_INTERVAL_MS) {
            float level = puffSensor->getLevel();
            static bool wasActive = false;
            if (level > 0.02f) {
                server->sendPuffLevel(level);
                wasActive = true;
            } else if (wasActive) {
                server->sendPuffLevel(0.0f);  // reset bar to zero
                wasActive = false;
            }
            lastPuffSend = now;
        }

        // Detect puff event
        if (puffSensor->detectPuff()) {
            server->sendAction("puff");
        }

        // Update heartbeat for WDT check in loop()
        sensorHeartbeat = now;

        vTaskDelay(pdMS_TO_TICKS(Config::SENSOR_POLL_MS));
    }
}

// ============================================================
// SETUP
// ============================================================

// Arduino-ESP32 3.3.7 confirms a new OTA image inside initArduino(), before
// setup() runs (cores/esp32/esp32-hal-misc.c). Its verifyOta() returns true
// unless verifyRollbackLater() says to wait. Measured on the bench: an image
// that restarted before markBootOk() was marked VALID and looped, because the
// core had already cancelled the bootloader rollback. Returning true leaves
// the image PENDING_VERIFY until a certificate-checked manifest fetch returns
// HTTP 200. markBootOk() is that confirmation. A fetch that never succeeds
// rolls back to the previous firmware, which can still update.
extern "C" bool verifyRollbackLater() {
    return true;
}

static bool _imagePendingVerify() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (running == nullptr) return false;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) return false;
    return state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void _rollbackUnconfirmed() {
    Serial.println("  OTA: Manifest nicht geprueft, Rueckfall");
    const esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    Serial.printf("  OTA: Rueckfall fehlgeschlagen (%d)\n", (int)err);
}

// cppcheck-suppress unusedFunction -- the Arduino core calls it (cores/esp32/main.cpp, core 3.3.7)
void setup() {
    Serial.begin(115200);
    while (!Serial && millis() < 2000) { delay(10); }

    // Hardware watchdog (30s timeout)
    const esp_task_wdt_config_t wdtCfg = {
        .timeout_ms       = 30000,
        .idle_core_mask   = 0,       // don't watch idle tasks
        .trigger_panic    = true,
    };
    esp_task_wdt_reconfigure(&wdtCfg);
    esp_task_wdt_add(nullptr);

    // Boot-crash-loop guard — FIRST, before any crash-prone init. If a freshly
    // OTA'd image keeps crashing after setup() (where markBootOk cancels the
    // bootloader rollback), this rolls back to the last known-good partition so
    // the device self-heals instead of needing an on-site re-flash.
    Updater::checkBootCrashLoop();

    // Load saved settings from NVS
    Config::load();

    // WiFi diagnostic log: persistent boot counter + LittleFS rotating log.
    // Must come BEFORE wifi.startup() so connectStation() can log events.
    WifiLog::init();
    WifiLog::log(String("event=boot version=") + Config::VERSION +
                 " reset_reason=" + (int)esp_reset_reason());

    // Banner
    Serial.println();
    Serial.println("==========================================");
    Serial.printf( "  MUNDMAUS v%s (boot #%u)\n", Config::VERSION, (unsigned)WifiLog::bootCount());
    Serial.printf( "  Board: %s\n", BOARD_NAME);
    Serial.println("==========================================");

    // WiFi — serial provisioning if no credentials saved
    Serial.println("\n[Netzwerk]");
    if (!wifi.loadCredentials()) {
        Serial.println("  Keine WLAN-Daten. Serial-Provisioning (5s):");
        Serial.println("  Format: SSID:PASSWORD");
        // Rollover-safe form (millis()-start), though at boot millis() is tiny
        // and the additive form was harmless here — keeps the codebase free of
        // the unsafe `millis() + x` pattern.
        unsigned long start = millis();
        while (millis() - start < 5000) {
            if (Serial.available()) {
                String line = Serial.readStringUntil('\n');
                line.trim();
                int sep = line.indexOf(':');
                if (sep > 0) {
                    String ssid = line.substring(0, sep);
                    String pass = line.substring(sep + 1);
                    if (wifi.saveCredentials(ssid, pass)) {
                        Serial.printf("  WiFi gespeichert: %s\n", ssid.c_str());
                    } else {
                        Serial.println("  FEHLER: WiFi-Speichern fehlgeschlagen (NVS)");
                    }
                    break;
                }
            }
            delay(50);
            esp_task_wdt_reset();
        }
    }
    auto [ip, wifiMode] = wifi.startup();

    Serial.println();
    Serial.println("  ======================================");
    if (wifiMode == "ap") {
        Serial.printf("  HOTSPOT: %s / %s\n", Config::AP_SSID, Config::AP_PASS);
    } else {
        Serial.printf("  WLAN: %s\n", wifi.ssid.c_str());
    }
    Serial.printf("  IP: %s\n", ip.c_str());
    Serial.printf("  http://%s\n", ip.c_str());
    Serial.println("  ======================================");

    // Feed WDT after WiFi (may have taken a few seconds)
    esp_task_wdt_reset();

    // -- Sensors --
    Serial.println("\n[Sensoren]");

    // Joystick (always initialized)
    joystick = new CalibratedJoystick(PIN_VRX, PIN_VRY, PIN_SW);
    bool joystickOk = (joystick->centerX > 200 && joystick->centerX < 3900 &&
                       joystick->centerY > 200 && joystick->centerY < 3900);
    if (joystickOk) {
        Serial.println("  Joystick: OK");
    } else {
        Serial.printf("  Joystick: WARNUNG Center=(%d,%d) ausserhalb 200-3900\n",
                      joystick->centerX, joystick->centerY);
    }

    esp_task_wdt_reset();

    // Keep the sensor even if the first calibration got no readings.
    puffSensor = new PuffSensor(PIN_PUFF_DATA, PIN_PUFF_CLK);
    if (puffSensor->ready()) {
        Serial.println("  Drucksensor: OK");
    } else {
        Serial.println("  Drucksensor: Bitte Schlauch und Kabel prüfen. Erkennung läuft weiter.");
    }

    esp_task_wdt_reset();

    // HTTP + WebSocket server
    Serial.println("\n[Server]");
    server = new MundMausServer(wifi);
    server->setSensors(joystick, puffSensor);
    server->start();

    // Start sensor task on Core 1, priority 2, 8KB stack (I7: increased from 4KB)
    sensorHeartbeat = millis();
    xTaskCreatePinnedToCore(
        sensorTask,
        "sensors",
        8192,
        nullptr,
        2,              // priority (above loop's 1)
        nullptr,
        1               // Core 1 (WiFi/AsyncTCP on Core 0)
    );
    Serial.println("\n[Sensor-Task] gestartet (Core 1, 50Hz)");

    // Core-0 liveness watch: 1 Hz, low priority, pinned to Core 0. See the note
    // on core0Heartbeat. Started with a fresh stamp so the first loop() checks
    // do not see it stale.
    core0Heartbeat = millis();
    if (xTaskCreatePinnedToCore(core0HeartbeatTask, "core0hb", 1536, nullptr,
                                1, nullptr, 0) != pdPASS) {
        Serial.println("  WARNUNG: core0hb-Task nicht erstellbar");
        core0Heartbeat = 0;  // 0 = disabled, loop() won't gate on it
    }

    Serial.printf("\n[Start] Heap frei: %lu bytes\n", (unsigned long)ESP.getFreeHeap());
    Serial.println("Bereit.\n");

    // An image that is already valid is confirmed here. A newly OTA'd image
    // stays PENDING_VERIFY until the boot task below gets a certificate-checked
    // manifest (HTTP 200), with Config::OTA_CONFIRM_ATTEMPTS tries. That window
    // is the boot fetch, about a minute at most, not minutes of uptime: a power
    // cut inside it rolls back, which is the point. An image that survives this
    // and crashes later is Updater::checkBootCrashLoop()'s job.
    const bool pendingConfirm = _imagePendingVerify();
    if (!pendingConfirm) {
        Updater::markBootOk();
    } else if (wifiMode != "station") {
        _rollbackUnconfirmed();
    } else {
        Serial.println("  OTA: neue Firmware, Bestaetigung erst nach geprueftem Manifest");
    }

    // OTA check (only in station mode with internet).
    //
    // Runs in a detached task pinned to Core 1 instead of synchronously in
    // setup(): each of checkManifest() and fetchRemoteSettings() can block
    // up to ~23 s on slow DNS/TLS handshakes, and running both sequentially
    // in setup() could exceed the 30 s WDT window on the subscribed main
    // task, silently resetting the device after WiFi was already up. The
    // task runs without WDT subscription and does not block boot.
    if (wifiMode == "station") {
        Serial.println("[OTA] Boot-Check im Hintergrund-Task...");
        xTaskCreatePinnedToCore(
            [](void* param) {
                auto* s = static_cast<MundMausServer*>(param);
                const bool confirming = _imagePendingVerify();
                Updater::CheckResult otaResult = confirming
                    ? Updater::checkManifestVerified(_otaTelemetry(), Config::OTA_CONFIRM_ATTEMPTS,
                                                     Config::OTA_CONFIRM_PAUSE_MS)
                    : Updater::checkManifest(_otaTelemetry());
                if (confirming) {
                    if (otaResult.verified) {
                        Updater::markBootOk();
                        Serial.println("  OTA: Manifest geprueft, Firmware bestaetigt");
                    } else {
                        _rollbackUnconfirmed();
                    }
                }
                s->setUpdateResult(otaResult);
                if (!otaResult.offline) {
                    Serial.printf("[OTA] %d Updates verfuegbar\n", otaResult.available.size());
                } else {
                    Serial.println("[OTA] Offline (Server nicht erreichbar)");
                }
                int applied = Updater::fetchRemoteSettings();
                if (applied > 0) {
                    Serial.printf("[OTA] %d Remote-Settings angewendet\n", applied);
                }
                // Apply pending game/asset files at boot — the least disruptive
                // moment there is, since nobody is mid-game yet. Firmware is
                // excluded inside and stays a deliberate act.
                //
                // Strictly AFTER fetchRemoteSettings(): the install task opens
                // its own TLS connection, and two concurrent handshakes cost
                // ~30-40 KB of heap each. Started before this line, the first
                // download died with HTTP -1 while the settings fetch still held
                // its socket, and that one game stayed stale until the next
                // check (measured on the bench, 2026-09-21).
                s->startAutoGameUpdate();
                Serial.printf("  OTA: %s Stack-Reserve %u Bytes\n", pcTaskGetName(nullptr),
                              (unsigned)uxTaskGetStackHighWaterMark(nullptr));
                vTaskDelete(nullptr);
            },
            "ota_boot", 16384, server, 1, nullptr, 1);
    }
}

// ============================================================
// LOOP
// ============================================================

// cppcheck-suppress unusedFunction -- the Arduino core calls it (cores/esp32/main.cpp, core 3.3.7)
void loop() {
    // N6: Only feed WDT if the sensor task is alive...
    if (millis() - sensorHeartbeat > 30000) {
        Serial.println("  WDT: sensor task hung, NOT feeding");
        return;  // Let WDT reset the device
    }
    // ...and Core 0 (AsyncTCP + WiFi) is alive. A wedged Core 0 kills HTTP+WS —
    // the patient's whole input path — while this Core-1 loop keeps running, so
    // without this the WDT would never fire. core0Heartbeat==0 means the watch
    // task could not start; skip the gate then rather than reboot-loop.
    if (core0Heartbeat != 0 && millis() - core0Heartbeat > 30000) {
        Serial.println("  WDT: Core 0 (AsyncTCP) haengt, NOT feeding");
        return;  // Let WDT reset the device
    }
    esp_task_wdt_reset();

    if (server) {
        // I1: Process sensor events on main core (thread-safe WS broadcast)
        server->processSensorQueue();

        // Self-heal: revert an abandoned settings preview, watch the heap, then
        // service any pending reboot.
        server->checkPreviewTimeout();
        server->checkHeapHealth();
        server->checkReboot();
    }

    // Once the image has run for 60 s it has cleared setup() and is stable in
    // loop() — clear the boot-crash counter: crashes with a stable minute in
    // between are not a boot loop.
    static bool crashCounterCleared = false;
    if (!crashCounterCleared && millis() > 60000) {
        crashCounterCleared = true;
        Updater::bootCrashCounterReset();
    }

    // I6: WiFi reconnect (check every 30s, non-blocking background task)
    // connectStation() can block up to 49s (3x15s + backoff) which exceeds
    // the 30s WDT timeout. Running it in a background task prevents WDT panic.
    //
    // BLOCKER 4: After 3 consecutive reconnect failures, fall back to AP mode
    // so the patient's caregivers can reach the device (e.g. router down,
    // password changed at patient's home). Without this fallback the device
    // loops forever in disconnected STA mode with no usable interface.
    static unsigned long lastWifiCheck = 0;
    static std::atomic<bool> wifiReconnecting{false};
    static std::atomic<int> wifiFailCount{0};
    if (millis() - lastWifiCheck > 30000 && !wifiReconnecting) {
        lastWifiCheck = millis();
        if (wifi.mode == "station" && WiFi.status() != WL_CONNECTED) {
            wifiReconnecting = true;
            WifiLog::log(String("event=disconnected uptime_s=") + (unsigned long)(millis() / 1000));
            if (xTaskCreate([](void* param) {
                Serial.println("  WiFi lost, reconnecting...");
                WiFiManager* w = static_cast<WiFiManager*>(param);
                unsigned long reconStart = millis();
                String ip = w->connectStation();
                if (ip.length() > 0) {
                    wifiFailCount = 0;  // success — reset counter
                    WifiLog::log(String("event=reconnected ms=") +
                                 (unsigned long)(millis() - reconStart));
                } else {
                    int c = wifiFailCount.fetch_add(1) + 1;
                    Serial.printf("  WiFi reconnect failed (%d/3)\n", c);
                    if (c >= 3) {
                        Serial.println("  Max reconnect failures — falling back to AP mode");
                        WifiLog::log("event=ap_fallback attempts_failed=15 trigger=reconnect_loop");
                        w->startAP();
                        wifiFailCount = 0;
                        // Give carers the full hotspot window before the first
                        // recovery probe takes the radio again.
                        lastApRetry = millis();
                    }
                }
                wifiReconnecting = false;
                vTaskDelete(nullptr);
            }, "wifi_recon", 6144, &wifi, 1, nullptr) != pdPASS) {
                // A failed task creation used to leave wifiReconnecting latched
                // true, which silently disabled reconnect, AP fallback AND the
                // recovery probe below — the device would sit unreachable until
                // someone power-cycled it, and the carers cannot diagnose that.
                Serial.println("  FEHLER: Task wifi_recon nicht erstellbar");
                WifiLog::log("event=task_create_failed task=wifi_recon");
                wifiReconnecting = false;
            }
        } else if (wifi.mode == "station" && WiFi.status() == WL_CONNECTED) {
            wifiFailCount = 0;  // connection is fine
        }
    }

    // BLOCKER 4 (recovery): the AP fallback above is a one-way latch — once
    // mode is "ap" the station-reconnect branch never runs again, so a
    // transient router outage (reboot / brief power cut at the patient's home)
    // would strand the device on its hotspot until someone power-cycles it, and
    // the caregivers there cannot re-provision. Keep probing station in the
    // background so it self-heals. Slower cadence than the 30s health check:
    // each attempt briefly cycles the radio, so we accept a short hotspot blip
    // every few minutes rather than every 30s. connectStation() restores
    // mode="station"+ip on success; on failure it leaves the radio without the
    // AP, so we re-assert the hotspot to keep the caregiver interface up. Gated
    // on stored credentials — an unprovisioned device is meant to stay in AP.
    if (wifi.mode == "ap" && !wifiReconnecting && wifi.ssid.length() > 0 &&
        millis() - lastApRetry > 5UL * 60 * 1000) {
        lastApRetry = millis();
        wifiReconnecting = true;
        WifiLog::log("event=ap_recovery_probe");
        if (xTaskCreate([](void* param) {
            WiFiManager* w = static_cast<WiFiManager*>(param);
            // Only 2 attempts (not the cold-boot 5): this fires every 5 min while
            // the caretaker is on the hotspot, and the full cascade tied up the
            // radio for ~100 s each time. The scan still runs, so a router back
            // on a new BSSID is still found; it just recovers over a couple of
            // probes instead of hammering on the first.
            String ip = w->connectStation(15000, 2);
            if (ip.length() > 0) {
                Serial.printf("  AP-Recovery: Station wieder verbunden (%s)\n", ip.c_str());
                WifiLog::log(String("event=ap_recovery_ok ip=") + ip);
                // connectStation() already restored mode="station" + ip.
            } else {
                Serial.println("  AP-Recovery: weiterhin Hotspot");
                WifiLog::log("event=ap_recovery_fail");
                w->startAP();  // re-assert hotspot until the next probe
            }
            wifiReconnecting = false;
            vTaskDelete(nullptr);
        }, "ap_recover", 6144, &wifi, 1, nullptr) != pdPASS) {
            Serial.println("  FEHLER: Task ap_recover nicht erstellbar");
            WifiLog::log("event=task_create_failed task=ap_recover");
            wifiReconnecting = false;
        }
    }

    // AP-down retry, INDEPENDENT of credentials. The probe above is gated on
    // stored credentials, and startAP() sets mode="ap" even when softAP() failed
    // and the IP is 0.0.0.0. So an UNPROVISIONED device whose hotspot failed to
    // come up has no interface and nothing retries it — a dead device needing a
    // power-cycle. Re-assert the AP whenever we are in AP mode with no AP IP.
    static unsigned long lastApDownCheck = 0;
    if (wifi.mode == "ap" && !wifiReconnecting &&
        millis() - lastApDownCheck > 30000 &&
        WiFi.softAPIP().toString() == "0.0.0.0") {
        lastApDownCheck = millis();
        Serial.println("  AP ist unten (IP 0.0.0.0) — Hotspot neu starten");
        WifiLog::log("event=ap_down_retry");
        wifi.startAP();
    }

    // Periodic OTA check (every 3 hours, non-blocking)
    static unsigned long lastOtaCheck = 0;
    static std::atomic<bool> otaCheckRunning{false};
    if (wifi.mode == "station" && !otaCheckRunning &&
        (millis() - lastOtaCheck > 3UL * 60 * 60 * 1000)) {
        lastOtaCheck = millis();
        otaCheckRunning = true;
        if (xTaskCreate([](void* param) {
            Serial.println("[OTA] Periodische Pruefung...");
            Updater::CheckResult result = Updater::checkManifest(_otaTelemetry());
            if (!result.offline) {
                Serial.printf("[OTA] %d Updates verfuegbar\n", result.available.size());
            }
            int applied = Updater::fetchRemoteSettings();
            if (applied > 0) {
                Serial.printf("[OTA] %d Remote-Settings angewendet\n", applied);
            }
            MundMausServer* srv = static_cast<MundMausServer*>(param);
            srv->setUpdateResult(result);
            // Apply game/asset updates by ourselves. They used to sit here
            // announced but uninstalled until a human POSTed /api/update/start —
            // which, on a device meant to need no handling and whose carers
            // cannot do it, meant never. Firmware is excluded inside; that stays
            // a deliberate act. Runs in its own 16 KB task (TLS needs the stack).
            // This task is 16 KB too: a certificate failure verifies an ECDSA
            // signature here, and 8 KB was no longer enough for that on top of TLS.
            srv->startAutoGameUpdate();
            // Push WS notification to connected clients
            SensorEvent ev;
            ev.type = SensorEvent::UPDATE_RESULT;
            ev.data[0] = '\0';
            xQueueSend(srv->sensorQueue(), &ev, 0);
            otaCheckRunning = false;
            Serial.printf("  OTA: %s Stack-Reserve %u Bytes\n", pcTaskGetName(nullptr),
                          (unsigned)uxTaskGetStackHighWaterMark(nullptr));
            vTaskDelete(nullptr);
        }, "ota_check", 16384, server, 1, nullptr) != pdPASS) {
            // Latching this one shut would block the only route by which a fix
            // ever reaches the patient's device.
            Serial.println("  FEHLER: Task ota_check nicht erstellbar");
            otaCheckRunning = false;
        }
    }

    delay(10);
}
