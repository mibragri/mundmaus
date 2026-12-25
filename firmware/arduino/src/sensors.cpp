// sensors.cpp -- CalibratedJoystick + PuffSensor (HX710B 24-bit)
// Direct port of MicroPython sensors.py to Arduino/ESP32.

#include "sensors.h"
#include "config.h"

// ============================================================
// CalibratedJoystick
// ============================================================

CalibratedJoystick::CalibratedJoystick(int pinX, int pinY, int pinSW)
    : centerX(2048)
    , centerY(2048)
    , _pinX(pinX)
    , _pinY(pinY)
    , _pinSW(pinSW)
    , _lastDir(nullptr)
    , _lastNavTime(0)
    , _navRepeating(false)
    , _dirLostTime(0)
    , _swLast(1)
    , _swDebounceTime(0)
{
    pinMode(_pinSW, INPUT_PULLUP);
    // Arduino-ESP32 3.x only accepts per-pin attenuation changes after the
    // pin has been attached to the ADC bus. A first analogRead performs that
    // registration and avoids noisy boot-time "not configured as analog channel"
    // errors on otherwise valid ADC pins.
    analogRead(_pinX);
    analogRead(_pinY);
    analogSetPinAttenuation(_pinX, ADC_11db);
    analogSetPinAttenuation(_pinY, ADC_11db);
    calibrate();
}

void CalibratedJoystick::calibrate(int samples) {
    if (samples <= 0) {
        samples = Config::DEFAULT_CALIBRATION_SAMPLES;
    }
    Serial.println("  Joystick Kalibrierung...");

    // 10 warmup reads (5ms each)
    for (int i = 0; i < 10; i++) {
        analogRead(_pinX);
        analogRead(_pinY);
        delay(5);
    }

    // Collect samples and track min/max to detect movement during calibration
    long sx = 0, sy = 0;
    int minX = 4095, maxX = 0, minY = 4095, maxY = 0;
    for (int i = 0; i < samples; i++) {
        int x = analogRead(_pinX);
        int y = analogRead(_pinY);
        sx += x;
        sy += y;
        if (x < minX) minX = x;
        if (x > maxX) maxX = x;
        if (y < minY) minY = y;
        if (y > maxY) maxY = y;
        delay(10);
    }

    int newCenterX = (int)(sx / samples);
    int newCenterY = (int)(sy / samples);
    int spreadX = maxX - minX;
    int spreadY = maxY - minY;

    // Reject calibration if samples vary too much (joystick was moved)
    // or if center is outside plausible range (200-3900 for 12-bit ADC)
    bool valid = true;
    if (spreadX > 300 || spreadY > 300) {
        Serial.printf("  Kalibrierung VERWORFEN: Spread=(%d,%d) > 300 (Stick bewegt?)\n",
                      spreadX, spreadY);
        valid = false;
    }
    if (newCenterX < 200 || newCenterX > 3900 || newCenterY < 200 || newCenterY > 3900) {
        Serial.printf("  Kalibrierung VERWORFEN: Center=(%d,%d) ausserhalb 200-3900\n",
                      newCenterX, newCenterY);
        valid = false;
    }

    if (valid) {
        centerX = newCenterX;
        centerY = newCenterY;
        Serial.printf("  Center=(%d,%d) spread=(%d,%d) dz=+/-%d\n",
                      centerX, centerY, spreadX, spreadY, Config::DEADZONE);
    } else {
        // Use raw center values even if "invalid" — a stuck pin at 0 or 4095
        // with center=2048 (default) would produce permanent nav_hold, which
        // is worse than accepting an edge center. The deadzone + threshold
        // prevent navigation if the pin is truly stuck (no movement = no nav).
        centerX = newCenterX;
        centerY = newCenterY;
        Serial.printf("  Center ERZWUNGEN=(%d,%d) (ungueltig, aber besser als 2048)\n",
                      centerX, centerY);
    }
}

void CalibratedJoystick::sampleRaw() {
    rawX = analogRead(_pinX);
    rawY = analogRead(_pinY);
}

void CalibratedJoystick::_readCentered(int& dx, int& dy) {
    // Uses cached rawX/rawY from sampleRaw() -- one ADC read per iteration
    dx = rawX - centerX;
    dy = rawY - centerY;
    if (abs(dx) < Config::DEADZONE) dx = 0;
    if (abs(dy) < Config::DEADZONE) dy = 0;
}

// Axis hysteresis: once an axis becomes dominant, it must stay dominant
// by at least HYSTERESIS_FACTOR (1.4x) to give up dominance. This prevents
// rapid X/Y flipping on diagonal joystick holds due to ADC noise.
static constexpr float HYSTERESIS_FACTOR = 1.15f;

const char* CalibratedJoystick::_getDirection() {
    int dx, dy;
    _readCentered(dx, dy);

    // Apply hysteresis to dominant axis selection
    bool xDominant;
    if (_lastAxis == 'x') {
        xDominant = abs(dx) * HYSTERESIS_FACTOR >= abs(dy);
    } else if (_lastAxis == 'y') {
        xDominant = abs(dx) >= abs(dy) * HYSTERESIS_FACTOR;
    } else {
        xDominant = abs(dx) > abs(dy);
    }

    if (xDominant) {
        if (dx < -Config::NAV_THRESHOLD) { _lastAxis = 'x'; return "left"; }
        if (dx >  Config::NAV_THRESHOLD) { _lastAxis = 'x'; return "right"; }
    } else {
        if (dy < -Config::NAV_THRESHOLD) { _lastAxis = 'y'; return "up"; }
        if (dy >  Config::NAV_THRESHOLD) { _lastAxis = 'y'; return "down"; }
    }
    // No direction detected — clear axis lock so next direction starts fresh
    _lastAxis = 0;
    return nullptr;
}

const char* CalibratedJoystick::getState(float& outIntensity) {
    int dx, dy;
    _readCentered(dx, dy);

    // Apply same hysteresis as _getDirection
    bool xDominant;
    if (_lastAxis == 'x') {
        xDominant = abs(dx) * HYSTERESIS_FACTOR >= abs(dy);
    } else if (_lastAxis == 'y') {
        xDominant = abs(dx) >= abs(dy) * HYSTERESIS_FACTOR;
    } else {
        xDominant = abs(dx) > abs(dy);
    }

    const char* dir = nullptr;
    int dominant = 0;

    if (xDominant) {
        if (dx < -Config::NAV_THRESHOLD) { dir = "left";  dominant = dx; _lastAxis = 'x'; }
        else if (dx > Config::NAV_THRESHOLD) { dir = "right"; dominant = dx; _lastAxis = 'x'; }
    } else {
        if (dy < -Config::NAV_THRESHOLD) { dir = "up";    dominant = dy; _lastAxis = 'y'; }
        else if (dy > Config::NAV_THRESHOLD) { dir = "down";  dominant = dy; _lastAxis = 'y'; }
    }

    if (dir) {
        // Auto-recenter: a direction that reads continuously without ever
        // releasing is not a hold, it is a miscalibrated center (the patient's
        // mouth was on the stick at boot). After JOY_RECENTER_MS of the SAME
        // unbroken direction, adopt the current raw position as the new center
        // so he is not locked out of navigating until a human recalibrates.
        unsigned long now = millis();
        if (dir == _stuckDir) {
            if (_stuckSince != 0 && now - _stuckSince > Config::JOY_RECENTER_MS) {
                centerX = rawX;
                centerY = rawY;
                _recenterCount++;
                _stuckDir = nullptr;
                _stuckSince = 0;
                _lastAxis = 0;
                _lastIntensity = 0;
                outIntensity = 0;
                Serial.printf("  Joystick: Center neu uebernommen (%d,%d, #%u) "
                              "nach %lus Dauerausschlag\n",
                              centerX, centerY, (unsigned)_recenterCount,
                              Config::JOY_RECENTER_MS / 1000);
                return nullptr;  // current position is now neutral
            }
        } else {
            _stuckDir = dir;
            _stuckSince = now;
        }

        int maxTravel = 0;
        if (xDominant) {
            maxTravel = (dominant > 0) ? (4095 - centerX) : centerX;
        } else {
            maxTravel = (dominant > 0) ? (4095 - centerY) : centerY;
        }
        int usableRange = maxTravel - Config::NAV_THRESHOLD;
        if (usableRange < 1) {
            usableRange = 1;
        }
        float intensity = float(abs(dominant) - Config::NAV_THRESHOLD) / float(usableRange);
        intensity = constrain(intensity, 0.0f, 1.0f);
        _lastIntensity = intensity;
        outIntensity = intensity;
        return dir;
    }

    // No direction detected — clear axis lock so next direction starts fresh,
    // and reset the stuck-hold tracker (the stick returned to neutral).
    _lastAxis = 0;
    _lastIntensity = 0;
    _stuckDir = nullptr;
    _stuckSince = 0;
    outIntensity = 0;
    return nullptr;
}

const char* CalibratedJoystick::pollNavigation() {
    unsigned long now = millis();
    const char* d = _getDirection();

    if (d == nullptr) {
        // Hold direction for 100ms to absorb joystick jitter at 50Hz
        if (_lastDir && _dirLostTime == 0) {
            _dirLostTime = now;
        } else if (_lastDir && (now - _dirLostTime) > 100) {
            _lastDir = nullptr;
            _navRepeating = false;
        }
        return nullptr;
    }

    _dirLostTime = 0;

    if (d != _lastDir) {
        // New direction -- fire immediately, start initial delay
        _lastDir = d;
        _lastNavTime = now;
        _navRepeating = false;
        return d;
    }

    // Same direction held -- initial delay then repeat
    unsigned long repeatDelay = _navRepeating
        ? (unsigned long)Config::NAV_REPEAT_MS
        : (unsigned long)(Config::NAV_REPEAT_MS * 3 / 2);  // 1.5x for initial

    if ((now - _lastNavTime) > repeatDelay) {
        _lastNavTime = now;
        _navRepeating = true;
        return d;
    }

    return nullptr;
}

bool CalibratedJoystick::pollButton() {
    unsigned long now = millis();
    int val = digitalRead(_pinSW);

    if (val == 0 && _swLast == 1) {
        if ((now - _swDebounceTime) > 200) {
            _swDebounceTime = now;
            _swLast = val;
            return true;
        }
    }
    _swLast = val;
    return false;
}

// ============================================================
// PuffSensor (HX710B 24-bit ADC)
// ============================================================

PuffSensor::PuffSensor(int dataPin, int clkPin)
    : baseline(0)
    , _dataPin(dataPin)
    , _clkPin(clkPin)
    , _maxRange(1)
    , _lastPuffTime(0)
    , _previousRaw(0)
    , _lastRaw(0)
    , _offBaselineSince(0)
    , _rebaseCount(0)
    , _lastRawMs(0)
{
    pinMode(_dataPin, INPUT_PULLDOWN);
    pinMode(_clkPin, OUTPUT);
    digitalWrite(_clkPin, LOW);

    delay(100);
    calibrateBaseline();
}

int32_t PuffSensor::_readRaw() {
    // Disable interrupts during bit-bang (WiFi/AsyncTCP can corrupt timing)
    portDISABLE_INTERRUPTS();

    int32_t value = 0;
    for (int i = 0; i < 24; i++) {
        digitalWrite(_clkPin, HIGH);
        digitalWrite(_clkPin, LOW);
        value = (value << 1) | digitalRead(_dataPin);
    }

    // 25th clock pulse: select next conversion (gain 128)
    digitalWrite(_clkPin, HIGH);
    digitalWrite(_clkPin, LOW);

    portENABLE_INTERRUPTS();

    // Sign extension: 24-bit two's complement
    if (value > 0x7FFFFF) {
        value -= 0x1000000;
    }

    return value;
}

int32_t PuffSensor::_readRawBlocking() {
    // Wait up to ~10ms for DATA to go LOW (sensor ready)
    int timeout = 0;
    while (digitalRead(_dataPin) == HIGH) {
        timeout++;
        if (timeout > 10000) return 0;
        delayMicroseconds(1);
    }
    return _readRaw();
}

void PuffSensor::_adoptBaseline(int32_t level) {
    baseline = level;
    _maxRange = abs(level) / 2;
    if (_maxRange == 0) _maxRange = 100000;
    _previousRaw = level;
    _offBaselineSince = 0;
    _calibrated = true;
}

// The patient may puff all the time while this runs, and his click stays dead until it ends, so it
// needs an upper limit. Readings are grouped into levels for PUFF_REBASE_MS. A puff raises the
// pressure and every puff differs in strength, so the resting pressure is the lowest level that
// holds a fair share of the readings. Calibration ends on the next reading at that level, never in
// the middle of a puff, whose release would then count as a click.
void PuffSensor::_trackInitialBaseline(int32_t raw, unsigned long now) {
    const int32_t near = Config::PUFF_RAW_THRESHOLD / 2;
    if (_runReadings == 0) {
        _runSince = now;
        _levelCount = 0;
        _restFound = false;
    }
    _runReadings++;

    if (!_restFound) {
        _countLevel(raw, near);
        if (now - _runSince < Config::PUFF_REBASE_MS) return;
        const Level* rest = nullptr;
        const Level* most = &_levels[0];
        for (int i = 0; i < _levelCount; i++) {
            const Level& level = _levels[i];
            if (level.readings > most->readings) most = &level;
            if (level.readings * 4 >= _runReadings && (!rest || level.mean < rest->mean)) rest = &level;
        }
        _rest = (rest ? rest : most)->mean;
        _restFound = true;
    }

    if (abs(raw - _rest) < near) {
        _adoptBaseline(_rest);
        Serial.printf("  Drucksensor: erkannt, Baseline=%d\n", (int)baseline);
    } else if (now - _runSince >= 2 * Config::PUFF_REBASE_MS) {
        _runReadings = 0;  // the pressure has left that level for good: measure again
    }
}

/// Add a reading to the level it lies near, or open a new one in place of the rarest.
void PuffSensor::_countLevel(int32_t raw, int32_t near) {
    int rarest = 0;
    for (int i = 0; i < _levelCount; i++) {
        Level& level = _levels[i];
        if (abs(raw - level.mean) < near) {
            level.readings++;
            level.mean += (raw - level.mean) / (int32_t)level.readings;  // running average
            return;
        }
        if (level.readings < _levels[rarest].readings) rarest = i;
    }
    _levels[_levelCount < MAX_LEVELS ? _levelCount++ : rarest] = {raw, 1};
}

bool PuffSensor::calibrateBaseline(int samples) {
    Serial.println("  Drucksensor Kalibrierung...");

    int64_t sum = 0;
    int count = 0;
    for (int i = 0; i < samples; i++) {
        int32_t r = _readRawBlocking();
        if (r != 0) {
            sum += r;
            count++;
            _lastRawMs = millis();
        }
        delay(20);
    }

    if (count > 0) {
        _lastRaw = (int32_t)(sum / count);
        _adoptBaseline(_lastRaw);
    }

    Serial.printf("  Baseline=%d range=%d\n", (int)baseline, (int)_maxRange);
    return count > 0;
}

void PuffSensor::poll() {
    const unsigned long now = millis();
    const bool available = digitalRead(_dataPin) == LOW;
    const int32_t raw = available ? _readRaw() : 0;
    // Between conversions DATA is high. A clocked zero, however, can mean
    // a disconnected pull-down line and breaks the initial calibration run.
    const bool expired = now - _lastRawMs > Config::PUFF_STALE_MS;
    if (!_calibrated && (expired || (available && raw == 0))) {
        _runReadings = 0;
    }
    if (raw == 0) {
        // Drop the cached reading after a timeout so the bar falls to zero
        // and the portal reports the outage.
        if (_lastRaw != 0 && expired) {
            _lastRaw = 0;
            _offBaselineSince = 0;
            Serial.println("  Drucksensor: keine Daten mehr (Kabel lose? Spannung?)");
        }
        return;
    }

    // First reading after an outage: the level may have moved meanwhile, which is not a puff.
    if (stale()) _previousRaw = raw;
    _lastRaw = raw;
    _lastRawMs = now;

    if (!_calibrated) {
        _trackInitialBaseline(raw, now);
        return;
    }

    // Baseline tracking: slowly adapt to thermal drift.
    // Only adjust when the reading is close to baseline (no puff active).
    // Shift baseline by 1/256th of the delta per sample (~50Hz = full
    // correction in ~5 seconds for small drift).
    int32_t drift = raw - baseline;
    if (abs(drift) < Config::PUFF_RAW_THRESHOLD / 2) {
        int32_t step = drift / 256;
        // Integer division stalls below 256 counts; nudge by one so the
        // baseline actually converges instead of parking a small offset.
        if (step == 0 && drift != 0) step = (drift > 0) ? 1 : -1;
        baseline += step;
        _offBaselineSince = 0;
    } else {
        // Outside the tracking window the baseline used to be frozen for good,
        // so a large step (tube moved, sensor re-seated, thermal jump) left the
        // sensor permanently out of range — this is what silently cost the
        // patient his only click until a reboot. Distinguish the two cases by
        // duration: a puff is brief, a new DC level persists. Adopt the new
        // level once it has held.
        if (_offBaselineSince == 0) {
            _offBaselineSince = now;
        } else if (now - _offBaselineSince >= Config::PUFF_REBASE_MS) {
            _adoptBaseline(raw);
            _rebaseCount++;
            Serial.printf("  Drucksensor: Baseline neu uebernommen (%d, #%u)\n",
                          (int)baseline, (unsigned)_rebaseCount);
        }
    }
}

float PuffSensor::getLevel() {
    int32_t raw = _lastRaw;
    if (!ready()) return 0.0f;

    int32_t delta = abs(raw - baseline);
    float level = (float)delta / (float)_maxRange;
    return (level > 1.0f) ? 1.0f : level;
}

bool PuffSensor::detectPuff() {
    // Port of original mouthMouse hx711.py air_flow() logic:
    // - Any large delta (puff or rebound) resets the cooldown timer
    // - Only fires if cooldown has fully elapsed (sensor stable)
    // - This prevents rebounds from triggering false events.
    unsigned long now = millis();
    int32_t raw = _lastRaw;

    if (raw == 0) {
        return false;
    }

    int32_t delta = raw - _previousRaw;
    _previousRaw = raw;  // ALWAYS update
    if (!_calibrated) return false;

    bool result = false;
    if (abs(delta) > Config::PUFF_RAW_THRESHOLD) {
        // Large change detected -- only fire if cooldown elapsed
        if ((now - _lastPuffTime) >= (unsigned long)Config::PUFF_COOLDOWN_MS) {
            result = true;
        }
        // ALWAYS reset cooldown on any large delta (key to preventing rebounds)
        _lastPuffTime = now;
    }

    return result;
}
