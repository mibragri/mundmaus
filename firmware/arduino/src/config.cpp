// config.cpp -- MundMaus runtime configuration (NVS-backed)

#include "config.h"
#include <Preferences.h>

namespace Config {

// ============================================================
// GLOBALS (runtime-adjustable, initialized to defaults)
// ============================================================

volatile int DEADZONE         = DEFAULT_DEADZONE;
volatile int NAV_THRESHOLD    = DEFAULT_NAV_THRESHOLD;
volatile int NAV_REPEAT_MS    = DEFAULT_NAV_REPEAT_MS;
volatile int NAV_COOLDOWN_MS  = DEFAULT_NAV_COOLDOWN_MS;
volatile int PUFF_COOLDOWN_MS  = DEFAULT_PUFF_COOLDOWN_MS;
volatile int PUFF_RAW_THRESHOLD = DEFAULT_PUFF_RAW_THRESHOLD;
volatile int SENSOR_POLL_MS    = DEFAULT_SENSOR_POLL_MS;

// ============================================================
// KEY TABLES
// ============================================================

// Public names — used in the JSON API, the settings page and remote settings.
const char* CONFIGURABLE_KEYS[NUM_CONFIGURABLE] = {
    "DEADZONE",
    "NAV_THRESHOLD",
    "NAV_REPEAT_MS",
    "NAV_COOLDOWN_MS",
    "PUFF_COOLDOWN_MS",
    "PUFF_RAW_THRESHOLD",
    "SENSOR_POLL_MS",
};

// Storage names — NVS keys are capped at 15 chars + NUL
// (NVS_KEY_NAME_MAX_SIZE == 16). Preferences::putInt() REJECTS a longer key and
// returns 0 without throwing, so the value silently never persists and isKey()
// stays false forever — which also disables the "don't overwrite a locally
// tuned value" guard in applyRemote(). That is how PUFF_COOLDOWN_MS (16 chars)
// and PUFF_RAW_THRESHOLD (18) could never be saved: a carer tuned the patient's
// puff sensitivity, it worked until the next reboot or 3-hour settings poll,
// and then he lost his only means of clicking.
//
// The [16] element type is the guard: a key longer than 15 chars fails to
// compile ("initializer-string for array of chars is too long"), so this class
// of bug cannot come back. Only the two over-long keys were shortened; the
// others keep their names so values already stored on devices survive.
static const char NVS_KEYS[NUM_CONFIGURABLE][16] = {
    "DEADZONE",
    "NAV_THRESHOLD",
    "NAV_REPEAT_MS",
    "NAV_COOLDOWN_MS",
    "PUFF_CD_MS",
    "PUFF_RAW_TH",
    "SENSOR_POLL_MS",
};

const Range RANGES[NUM_CONFIGURABLE] = {
    {  10,   1000 },   // DEADZONE
    { 100,   2000 },   // NAV_THRESHOLD
    {  50,   2000 },   // NAV_REPEAT_MS
    {  50,   3000 },   // NAV_COOLDOWN_MS
    {  50,   5000 },   // PUFF_COOLDOWN_MS
    { 10000, 200000 }, // PUFF_RAW_THRESHOLD
    {   5,    500 },   // SENSOR_POLL_MS
};

// ============================================================
// HELPERS
// ============================================================

/// Map key index to the corresponding global variable pointer
static volatile int* _globalPtr(int idx) {
    switch (idx) {
        case 0: return &DEADZONE;
        case 1: return &NAV_THRESHOLD;
        case 2: return &NAV_REPEAT_MS;
        case 3: return &NAV_COOLDOWN_MS;
        case 4: return &PUFF_COOLDOWN_MS;
        case 5: return &PUFF_RAW_THRESHOLD;
        case 6: return &SENSOR_POLL_MS;
        default: return nullptr;
    }
}

static int _defaultVal(int idx) {
    switch (idx) {
        case 0: return DEFAULT_DEADZONE;
        case 1: return DEFAULT_NAV_THRESHOLD;
        case 2: return DEFAULT_NAV_REPEAT_MS;
        case 3: return DEFAULT_NAV_COOLDOWN_MS;
        case 4: return DEFAULT_PUFF_COOLDOWN_MS;
        case 5: return DEFAULT_PUFF_RAW_THRESHOLD;
        case 6: return DEFAULT_SENSOR_POLL_MS;
        default: return 0;
    }
}

// Keep the last delivery for each key, even while a local override hides it.
// Only local overrides go to NVS.
struct RemoteSetting {
    int value;
    bool known;
};
static RemoteSetting _remote[NUM_CONFIGURABLE] = {};
static constexpr int DEADZONE_IDX = 0;
static constexpr int NAV_THRESHOLD_IDX = 1;

static int _clamp(int idx, int value) {
    return constrain(value, RANGES[idx].min, RANGES[idx].max);
}

static int _validatedThreshold(int threshold, int deadzone) {
    return threshold <= deadzone + 50 ? deadzone + 100 : threshold;
}

static int _referenceVal(int idx) {
    if (!_remote[idx].known) return _defaultVal(idx);
    const int value = _remote[idx].value;
    // Validate the remote pair independently of any local preview.
    if (idx == NAV_THRESHOLD_IDX) {
        const auto& deadzone = _remote[DEADZONE_IDX];
        return _validatedThreshold(value, deadzone.known ? deadzone.value : DEFAULT_DEADZONE);
    }
    return value;
}

/// Find index of key, or -1 if not found
static int _findKey(const char* key) {
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        if (strcmp(key, CONFIGURABLE_KEYS[i]) == 0) return i;
    }
    return -1;
}

// ============================================================
// PUBLIC API
// ============================================================

void load() {
    Preferences prefs;
    prefs.begin("settings", true);  // read-only

    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        volatile int* ptr = _globalPtr(i);
        if (ptr) {
            // P2-1: Clamp to the valid range. Corrupt or legacy NVS values
            // (e.g. a PUFF_RAW_THRESHOLD of 0 from an older firmware schema)
            // could leave the device in a broken state that the patient
            // cannot recover from without keyboard access.
            int val = prefs.getInt(NVS_KEYS[i], _referenceVal(i));
            *ptr = _clamp(i, val);
        }
    }

    prefs.end();
}

bool save() {
    Preferences prefs;
    if (!prefs.begin("settings", false)) {  // read-write
        Serial.println("  FEHLER: NVS-Bereich settings nicht zu oeffnen");
        return false;
    }

    bool ok = true;
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        const volatile int* ptr = _globalPtr(i);
        if (!ptr) continue;

        const int value = *ptr;
        if (value != _referenceVal(i)) {
            if (prefs.putInt(NVS_KEYS[i], value) == 0) {
                Serial.printf("  FEHLER: NVS-Schreiben fuer %s fehlgeschlagen\n",
                              CONFIGURABLE_KEYS[i]);
                ok = false;
            }
        } else if (prefs.isKey(NVS_KEYS[i]) && !prefs.remove(NVS_KEYS[i])) {
            Serial.printf("  FEHLER: NVS-Loeschen fuer %s fehlgeschlagen\n", CONFIGURABLE_KEYS[i]);
            ok = false;
        }
    }

    prefs.end();
    return ok;
}

void reset() {
    // Discard local changes, retaining the remote values for this boot.
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        volatile int* ptr = _globalPtr(i);
        if (ptr) *ptr = _referenceVal(i);
    }

    // Clear NVS namespace
    Preferences prefs;
    prefs.begin("settings", false);
    prefs.clear();
    prefs.end();
}

bool update(const char* key, int value) {
    int idx = _findKey(key);
    if (idx < 0) return false;

    volatile int* ptr = _globalPtr(idx);
    if (!ptr) return false;

    *ptr = _clamp(idx, value);
    NAV_THRESHOLD = _validatedThreshold(NAV_THRESHOLD, DEADZONE);

    return true;
}

void getAll(JsonDocument& doc) {
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        const volatile int* ptr = _globalPtr(i);
        if (ptr) doc[CONFIGURABLE_KEYS[i]] = *ptr;
    }
}

void getDefaults(JsonDocument& doc) {
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        doc[CONFIGURABLE_KEYS[i]] = _defaultVal(i);
    }
}

void getSaved(JsonDocument& doc) {
    Preferences prefs;
    prefs.begin("settings", true);

    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        // Check if key exists in NVS (isKey returns true only if stored)
        if (prefs.isKey(NVS_KEYS[i])) {
            doc[CONFIGURABLE_KEYS[i]] = prefs.getInt(NVS_KEYS[i], _defaultVal(i));
        }
    }

    prefs.end();
}

int applyRemote(const JsonDocument& remote) {
    // Only apply keys that are NOT locally customized (not in NVS)
    Preferences prefs;
    prefs.begin("settings", true);  // read-only

    // A partial delivery can change the minimum threshold in either direction.
    const bool followsReference = NAV_THRESHOLD == _referenceVal(NAV_THRESHOLD_IDX);
    int applied = 0;
    for (JsonPairConst kv : remote.as<JsonObjectConst>()) {
        const char* key = kv.key().c_str();
        int idx = _findKey(key);
        if (idx < 0) continue;

        const int value = _clamp(idx, kv.value().as<int>());
        _remote[idx] = {value, true};

        // Skip if locally customized. Must look up the STORAGE key, not the
        // public one — they differ for the two shortened keys.
        if (prefs.isKey(NVS_KEYS[idx])) continue;

        *_globalPtr(idx) = value;
        applied++;
        Serial.printf("  Remote setting: %s=%d\n", key, value);
    }

    // Validate once after both keys have arrived. A locally saved threshold
    // is the base again (it may have been raised in RAM by an earlier, wider
    // remote DEADZONE); the stored value itself is never touched here.
    if (applied) {
        int threshold = NAV_THRESHOLD;
        if (prefs.isKey(NVS_KEYS[NAV_THRESHOLD_IDX])) {
            threshold = _clamp(NAV_THRESHOLD_IDX, prefs.getInt(NVS_KEYS[NAV_THRESHOLD_IDX], NAV_THRESHOLD));
        } else if (followsReference) {
            threshold = _referenceVal(NAV_THRESHOLD_IDX);
        }
        NAV_THRESHOLD = _validatedThreshold(threshold, DEADZONE);
    }

    prefs.end();
    return applied;
}

}  // namespace Config
