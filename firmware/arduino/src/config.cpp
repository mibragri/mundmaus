// config.cpp -- MundMaus runtime configuration (NVS-backed)

#include "config.h"
#include <Preferences.h>
#include <algorithm>
#include <iterator>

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
// Local overrides live in the NVS namespace "settings", the last delivery in "remote", so that
// a boot without internet runs the same values as the one before.
struct RemoteSetting {
    int value;
    bool known;
};
static RemoteSetting _remote[NUM_CONFIGURABLE] = {};
static constexpr int DEADZONE_IDX = 0;
static constexpr int NAV_THRESHOLD_IDX = 1;

// The threshold as set by default, remote or carer. NAV_THRESHOLD is derived from it: raised
// while DEADZONE comes too close, and back to this value once DEADZONE shrinks again.
static int _thresholdBase = DEFAULT_NAV_THRESHOLD;

static int _clamp(int idx, int value) {
    return constrain(value, RANGES[idx].min, RANGES[idx].max);
}

static int _validatedThreshold(int threshold, int deadzone) {
    return threshold <= deadzone + 50 ? deadzone + 100 : threshold;
}

static void _set(int idx, int value) {
    if (idx == NAV_THRESHOLD_IDX) _thresholdBase = value;
    else *_globalPtr(idx) = value;
}

/// The value as set, before NAV_THRESHOLD is raised.
static int _get(int idx) {
    return idx == NAV_THRESHOLD_IDX ? _thresholdBase : *_globalPtr(idx);
}

static void _applyThreshold() {
    NAV_THRESHOLD = _validatedThreshold(_thresholdBase, DEADZONE);
}

/// The value without a local override.
static int _referenceVal(int idx) {
    return _remote[idx].known ? _remote[idx].value : _defaultVal(idx);
}

/// The local override if there is one, else the reference. Clamped: corrupt or legacy NVS
/// values (e.g. a PUFF_RAW_THRESHOLD of 0 from an older firmware schema) could leave the
/// device in a broken state that the patient cannot recover from without keyboard access.
static int _storedVal(Preferences& settings, int idx) {
    return _clamp(idx, settings.getInt(NVS_KEYS[idx], _referenceVal(idx)));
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
    prefs.begin("remote", true);  // read-only
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        // A delivery since boot is at least as new as the stored one.
        if (!_remote[i].known && prefs.isKey(NVS_KEYS[i])) {
            _remote[i] = {_clamp(i, prefs.getInt(NVS_KEYS[i], _defaultVal(i))), true};
        }
    }
    prefs.end();

    prefs.begin("settings", true);
    for (int i = 0; i < NUM_CONFIGURABLE; i++) _set(i, _storedVal(prefs, i));
    prefs.end();
    _applyThreshold();
}

bool save() {
    Preferences prefs;
    if (!prefs.begin("settings", false)) {  // read-write
        Serial.println("  FEHLER: NVS-Bereich settings nicht zu oeffnen");
        return false;
    }

    bool ok = true;
    for (int i = 0; i < NUM_CONFIGURABLE; i++) {
        const int value = _get(i);
        if (value != _referenceVal(i)) {
            if (prefs.putInt(NVS_KEYS[i], value) == 0) {
                Serial.printf("  FEHLER: NVS-Schreiben fuer %s fehlgeschlagen\n",
                              CONFIGURABLE_KEYS[i]);
                ok = false;
            }
        } else if (!prefs.isKey(NVS_KEYS[i]) ||
                   (!_remote[i].known && prefs.getInt(NVS_KEYS[i], value) == value)) {
            // Nothing stored, or an untouched override that only looks redundant because no
            // remote value has ever arrived to differ from it.
            continue;
        } else if (!prefs.remove(NVS_KEYS[i])) {
            Serial.printf("  FEHLER: NVS-Loeschen fuer %s fehlgeschlagen\n", CONFIGURABLE_KEYS[i]);
            ok = false;
        }
    }

    prefs.end();
    return ok;
}

void reset() {
    // Discard local changes, retaining the remote values.
    for (int i = 0; i < NUM_CONFIGURABLE; i++) _set(i, _referenceVal(i));
    _applyThreshold();

    // Clear NVS namespace
    Preferences prefs;
    prefs.begin("settings", false);
    prefs.clear();
    prefs.end();
}

bool update(const char* key, int value) {
    int idx = _findKey(key);
    if (idx < 0) return false;

    _set(idx, _clamp(idx, value));
    _applyThreshold();
    return true;
}

bool restore(const char* key, int value) {
    if (_findKey(key) == NAV_THRESHOLD_IDX) {
        Preferences prefs;
        prefs.begin("settings", true);
        const int stored = _storedVal(prefs, NAV_THRESHOLD_IDX);
        prefs.end();
        if (value == _validatedThreshold(stored, DEADZONE)) value = stored;
    }
    return update(key, value);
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

void getReference(JsonDocument& doc) {
    Preferences prefs;
    prefs.begin("settings", true);
    for (int i = 0; i < NUM_CONFIGURABLE; i++) doc[CONFIGURABLE_KEYS[i]] = _storedVal(prefs, i);
    doc[CONFIGURABLE_KEYS[NAV_THRESHOLD_IDX]] =
        _validatedThreshold(_storedVal(prefs, NAV_THRESHOLD_IDX), _storedVal(prefs, DEADZONE_IDX));
    prefs.end();
}

/// Mirror one delivery into NVS. A key it no longer carries is dropped, so that a setting
/// withdrawn on the server ends with the next boot.
static void _persistRemote(const bool (&delivered)[NUM_CONFIGURABLE]) {
    Preferences prefs;
    bool ok = prefs.begin("remote", false);
    for (int i = 0; ok && i < NUM_CONFIGURABLE; i++) {
        const bool stored = prefs.isKey(NVS_KEYS[i]);
        const int value = _remote[i].value;
        if (!delivered[i]) {
            if (stored) ok = prefs.remove(NVS_KEYS[i]);
        } else if (!stored || prefs.getInt(NVS_KEYS[i], value) != value) {
            ok = prefs.putInt(NVS_KEYS[i], value) != 0;
        }
    }
    prefs.end();
    if (!ok) Serial.println("  FEHLER: Fernwerte nicht im NVS gesichert, sie gelten nur bis zum Neustart");
}

int applyRemote(const JsonDocument& remote) {
    // Only apply keys that are NOT locally customized (not in NVS)
    Preferences prefs;
    prefs.begin("settings", false);

    // Firmware up to 4.2.18 stored remote values among the local ones, where they would block
    // every later change on the server. The first delivery this firmware sees clears them out.
    const bool first = std::none_of(std::begin(_remote), std::end(_remote),
                                    [](const RemoteSetting& r) { return r.known; });

    int applied = 0;
    bool delivered[NUM_CONFIGURABLE] = {};
    for (JsonPairConst kv : remote.as<JsonObjectConst>()) {
        const char* key = kv.key().c_str();
        int idx = _findKey(key);
        if (idx < 0) continue;

        // null, "" or 60.000 would read as 0 or 60 and end at the limit of the range.
        if (!kv.value().is<int>()) {
            Serial.printf("  Remote setting: %s ist keine ganze Zahl, ignoriert\n", key);
            delivered[idx] = _remote[idx].known;  // the previous value stays
            continue;
        }

        const int value = _clamp(idx, kv.value().as<int>());
        _remote[idx] = {value, true};
        delivered[idx] = true;
        if (first && prefs.isKey(NVS_KEYS[idx]) && prefs.getInt(NVS_KEYS[idx], value) == value) {
            prefs.remove(NVS_KEYS[idx]);
        }

        // Skip if locally customized. Must look up the STORAGE key, not the
        // public one — they differ for the two shortened keys.
        if (prefs.isKey(NVS_KEYS[idx])) continue;

        _set(idx, value);
        applied++;
        Serial.printf("  Remote setting: %s=%d\n", key, value);
    }
    prefs.end();

    // Once both keys have arrived.
    _applyThreshold();
    _persistRemote(delivered);
    return applied;
}

}  // namespace Config
