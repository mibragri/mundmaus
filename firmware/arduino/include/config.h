#pragma once
// config.h -- MundMaus shared configuration
// Board detection via -D build flags in platformio.ini
// Runtime-adjustable values stored in ESP32 NVS (Preferences)

#include <Arduino.h>
#include <ArduinoJson.h>

// ============================================================
// BOARD NAME (derived from build flags)
// ============================================================
#if defined(BOARD_ESP32_S3)
  #define BOARD_NAME "ESP32-S3"
#elif defined(BOARD_ESP32_WROOM)
  #define BOARD_NAME "ESP32-WROOM"
#else
  #define BOARD_NAME "UNKNOWN"
#endif

// Pin defines come from -D flags in platformio.ini:
//   PIN_VRX, PIN_VRY, PIN_SW, PIN_PUFF_DATA, PIN_PUFF_CLK

namespace Config {

// ============================================================
// COMPILE-TIME CONSTANTS
// ============================================================

constexpr const char* VERSION = MUNDMAUS_VERSION;

// Network
constexpr uint16_t WS_PORT   = 81;
constexpr uint16_t HTTP_PORT = 80;

// AP Hotspot
constexpr const char* AP_SSID = "MundMaus";
constexpr const char* AP_PASS = "mundmaus1";
constexpr const char* AP_IP   = "192.168.4.1";

// Display
constexpr bool USE_DISPLAY = false;

// File serving
constexpr const char* WWW_DIR = "/www";

// OTA
constexpr const char* OTA_BASE_URL = "https://mundmaus.de/ota";
#ifdef OTA_AUTH_B64
constexpr const char* OTA_AUTH     = OTA_AUTH_B64;
#else
constexpr const char* OTA_AUTH     = "";
#endif
// A new image gets this many certificate-checked manifest fetches, this far apart, to confirm
// itself before it rolls back (main.cpp): one lost handshake or a late clock must not undo it.
constexpr int      OTA_CONFIRM_ATTEMPTS = 4;
constexpr uint32_t OTA_CONFIRM_PAUSE_MS = 15000;

// ============================================================
// RUNTIME-ADJUSTABLE VALUES (defaults + extern globals)
// ============================================================

// Joystick
// How long one direction may read continuously before the center is re-adopted.
// A miscalibrated center (the patient's mouth on the stick at boot) reads as a
// deflection that NEVER releases; a deliberate hold releases within seconds, so
// 30 s continuous cleanly means "the rest position is off" — mirror of the puff
// baseline rebase, so the patient is not locked out until someone recalibrates.
constexpr unsigned long JOY_RECENTER_MS = 30000;
constexpr int DEFAULT_DEADZONE          = 150;
constexpr int DEFAULT_NAV_THRESHOLD     = 450;
constexpr int DEFAULT_NAV_REPEAT_MS     = 400;
constexpr int DEFAULT_NAV_COOLDOWN_MS   = 1000;
constexpr int DEFAULT_CALIBRATION_SAMPLES = 50;

// Puff
constexpr int DEFAULT_PUFF_COOLDOWN_MS  = 400;
constexpr int DEFAULT_PUFF_RAW_THRESHOLD = 75000;

// How long the raw reading may sit far from the baseline before the baseline is
// re-adopted. Slow thermal tracking only runs near the baseline, so a large
// step (tube moved, sensor re-seated, thermal jump) used to latch the sensor
// out of range permanently and cost the patient his click until a reboot.
// A puff is far shorter than this, so anything holding this long is drift.
constexpr unsigned long PUFF_REBASE_MS = 15000;

// How long without a fresh sample before the cached reading is discarded.
// With INPUT_PULLDOWN a disconnected DATA line reads LOW, so a lost sensor is
// indistinguishable from "not ready yet" — and the last value used to be kept
// forever, freezing the puff bar at a plausible mid-scale reading while the
// patient's click was dead. The wiring is breadboard + DuPont with no solder
// joints, so a cable working loose is a realistic failure, not a hypothetical.
constexpr unsigned long PUFF_STALE_MS = 2000;

// Timing
constexpr int DEFAULT_PUFF_SEND_INTERVAL_MS = 100;
constexpr int DEFAULT_SENSOR_POLL_MS        = 20;

// Globals (defined in config.cpp)
// volatile: written from Core 0 (WS config_preview handler),
// read from Core 1 (sensor task). ESP32 guarantees atomic 32-bit
// aligned access; volatile prevents compiler caching across cores.
extern volatile int DEADZONE;
extern volatile int NAV_THRESHOLD;
extern volatile int NAV_REPEAT_MS;
extern volatile int NAV_COOLDOWN_MS;
extern volatile int PUFF_COOLDOWN_MS;
extern volatile int PUFF_RAW_THRESHOLD;
extern volatile int SENSOR_POLL_MS;

// ============================================================
// CONFIGURABLE KEYS (for settings UI)
// ============================================================

constexpr int NUM_CONFIGURABLE = 7;

extern const char* CONFIGURABLE_KEYS[NUM_CONFIGURABLE];

// Range validation (min, max per key)
struct Range {
    int min;
    int max;
};

extern const Range RANGES[NUM_CONFIGURABLE];

// ============================================================
// FUNCTIONS
// ============================================================

/// Load local NVS overrides over the last remote values (also kept in NVS) and defaults.
void load();

/// Save local differences from remote/default values. false if NVS could not be opened or a write
/// failed: the carer's tuning would then be lost at the next reboot.
bool save();

/// Clear local settings and restore remote values where known, otherwise defaults.
void reset();

/// Update a single key at runtime (range-clamped)
/// Returns true if key was valid and updated
bool update(const char* key, int value);

/// Put back a value the settings page displayed before a change (Cancel). As update(), except
/// that a NAV_THRESHOLD which was only raised for DEADZONE does not become a setting of its own.
/// DEADZONE has to be put back first.
bool restore(const char* key, int value);

/// Populate JsonDocument with all current configurable values
void getAll(JsonDocument& doc);

/// Populate JsonDocument with compile-time defaults
void getDefaults(JsonDocument& doc);

/// Populate JsonDocument with only NVS-persisted local values
void getSaved(JsonDocument& doc);

/// Populate JsonDocument with the values load() would put in effect: what the device runs
/// when nothing is previewed. The settings page compares against these to show "unsaved".
void getReference(JsonDocument& doc);

/// Remember remote settings, also across a reboot. Only keys without a local override go live.
/// Returns number of keys applied.
int applyRemote(const JsonDocument& remote);

}  // namespace Config
