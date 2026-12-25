#pragma once
// web_server.h -- HTTP server (port 80) + WebSocket server (port 81)
// Wraps ESPAsyncWebServer, mirrors MicroPython server.py API contract.

#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <atomic>
#include "wifi_manager.h"
#include "updater.h"

// Forward declarations (avoid pulling in full sensor headers)
class CalibratedJoystick;
class PuffSensor;

// Thread-safe event for sensor->WS bridge (I1)
//
// data[] format contract per event type:
//   NAV / NAV_HOLD            : direction string ("up"/"down"/"left"/"right")
//   NAV_RELEASE / PUFF_LEVEL  : empty ("")
//   ACTION                    : kind ("press"/"puff")
//   CALIBRATE_DONE            : empty (values live in intVal/intVal2/intVal3)
//   UPDATE_PROGRESS           : filename or short status ("Firmware...")
//   UPDATE_COMPLETE/ERROR     : human-readable status message (German)
//   DEBUG_JOYSTICK            : "<dy>,<state>,<axis>" packed via snprintf
//
// All producers MUST bound the write to sizeof(data); use snprintf(data,
// sizeof(data), ...) consistently. Strings longer than 63 bytes are
// silently truncated — keep status messages short.
struct SensorEvent {
    enum Type { NAV, NAV_HOLD, NAV_RELEASE, ACTION, PUFF_LEVEL, CALIBRATE_DONE,
                UPDATE_PROGRESS, UPDATE_COMPLETE, UPDATE_ERROR, UPDATE_RESULT,
                DEBUG_JOYSTICK } type;
    char data[64];   // see format contract above
    float value;     // for puff_level; calibrate_done: 1 if the pressure sensor was calibrated
    int intVal;      // progress current, calibrate centerX, update_complete needsReboot
    int intVal2;     // for progress total, calibrate centerY
    int intVal3;     // for calibrate_done: baseline
};

class MundMausServer {
public:
    explicit MundMausServer(WiFiManager& wifi);

    /// Start both HTTP (80) and WS (81) servers
    void start();

    /// Check pending reboot timer, call from loop()
    void checkReboot();

    /// Auto-revert an abandoned live config preview to the saved values after a
    /// timeout, so a caretaker's dead settings tab does not leave the patient's
    /// sensor thresholds mis-set until a reboot. Call from loop().
    void checkPreviewTimeout();

    /// Install pending www/game updates without anyone pressing a button.
    /// Returns true if an install task was started.
    ///
    /// Updates used to reach the patient's device only when a human POSTed
    /// /api/update/start — on a device whose whole point is that nobody has to
    /// touch it, and whose carers cannot. Game and asset files are safe to apply
    /// unattended: they are written to LittleFS, need no reboot, and a bad one
    /// costs a page, not the device.
    ///
    /// FIRMWARE IS DELIBERATELY EXCLUDED. If any pending file is firmware this
    /// does nothing at all: flashing a new image and rebooting is a decision, not
    /// a background chore, and it stays manual.
    bool startAutoGameUpdate();

    /// Reboot before the heap runs out. Call from loop(). If free heap or the
    /// largest allocatable block stays critically low for ~30s — a slow leak or
    /// fragmentation over weeks of uptime — schedule a graceful reboot so the
    /// device self-heals instead of silently failing to allocate (AsyncTCP/TLS)
    /// and stranding the patient. The reboot goes through _pendingReboot, so it
    /// still defers around an OTA, and the games reconnect on their own after.
    void checkHeapHealth();

    // -- Sensors (set by main after sensor init) --
    void setSensors(CalibratedJoystick* joy, PuffSensor* puff);

    // -- OTA update result (set by main after check) --
    void setUpdateResult(const Updater::CheckResult& result);

    // -- Outbound (thread-safe: pushes to queue, safe from any core) --
    void sendNav(const char* direction);
    void sendNavHold(const char* direction, float intensity);
    void sendNavRelease();
    void sendAction(const char* kind);
    void sendPuffLevel(float value);

    /// Drain sensor queue and broadcast via WS (call from loop(), main core)
    void processSensorQueue();

    /// Queue handle accessor (for sensor task calibrate_done)
    QueueHandle_t sensorQueue() const { return _sensorQueue; }

    /// Set by WS handler, checked by sensor task (I3: non-blocking calibrate)
    volatile bool calibrateRequested = false;

    /// ADC debug stream — toggled via WS command "debug_joy", sends raw values at 5Hz.
    /// Data goes ONLY to the requesting client (tracked by ID) + Serial.
    volatile bool debugJoystick = false;
    volatile uint32_t debugJoystickClientId = 0;

private:
    AsyncWebServer _httpServer;
    AsyncWebServer _wsHttpServer;   // HTTP server on port 81 for WS upgrade
    AsyncWebSocket _ws;
    WiFiManager&   _wifi;
    volatile unsigned long _pendingReboot;  // 0 = none, else millis() when requested (M5: volatile)
    unsigned long _lastHeapCheck = 0;        // millis() of last heap health check
    uint8_t _lowHeapStreak = 0;              // consecutive low-heap checks (~5s each)
    bool _previewActive = false;             // an unsaved live config preview is in effect
    unsigned long _lastPreviewMs = 0;        // millis() of last preview message

    // Thread-safe sensor->WS queue (I1)
    QueueHandle_t _sensorQueue;

    // Sensor pointers (owned by main, nullable)
    CalibratedJoystick* _joystick = nullptr;
    PuffSensor*         _puffSensor = nullptr;
    bool _puffReadySent = false;       // last state broadcast as puff_status
    unsigned long _puffStatusMs = 0;   // millis() of that broadcast

    // Cached OTA check result.
    // P1-2: Written by the periodic check task (Core 1) and the OTA install
    // task, read by AsyncTCP handlers on Core 0. Every access MUST hold
    // _updateResultMutex. External writers should use setUpdateResult().
    Updater::CheckResult _updateResult;
    SemaphoreHandle_t _updateResultMutex = nullptr;

    // Bug 5: One-shot orphan cleanup at boot — removes stale .new/.old files
    // from interrupted OTA downloads before they fill the filesystem.
    void _cleanupOrphans();

    void _setupHttpRoutes();
    void _setupWsRoutes();
    void _onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client,
                    AwsEventType type, const void* arg, uint8_t* data, size_t len);
    void _handleWsMessage(AsyncWebSocketClient* client, JsonDocument& msg);
    /// True unless the request carries a foreign page's Origin/Referer.
    bool _sameOriginOk(AsyncWebServerRequest* req);
    bool _originAllowed(const String& value);

    void _sendJson(AsyncWebServerRequest* req, int status, JsonDocument& doc);
    void _sendJson200(AsyncWebServerRequest* req, JsonDocument& doc);
    int _applyConfigValues(JsonObjectConst values);

    // Broadcast to all WS clients through one shared, ref-counted buffer.
    // Callable from any task: the library locks its client list (ESPAsyncWebServer >= 3.10.3).
    void _broadcastText(const String& msg);

    /// {"type":"puff_status","ready":...}: drives the portal's cable warning.
    static String _puffStatusJson(bool ready);

    // Build JSON for update status (shared by HTTP + WS)
    void _buildUpdateJson(JsonDocument& doc);

    // I5: One-shot FreeRTOS task for blocking OTA downloads
    static void _updateTaskWrapper(void* param);
    std::atomic<bool> _updateRunning{false};

    // P1-4: Async WiFi scan — scanNetworks() blocks 2-5s, so we run it in
    // a short-lived task and broadcast the result via WS when finished.
    void _startAsyncScan();
    static void _wifiScanTaskWrapper(void* param);
    std::atomic<bool> _wifiScanRunning{false};
    std::atomic<bool> _checkRunning{false};
};
