#pragma once
// sensors.h -- CalibratedJoystick + PuffSensor (HX710B 24-bit)
// Direct port of MicroPython sensors.py to Arduino/ESP32.

#include <Arduino.h>
#include "config.h"  // rawThreshold() reports the LIVE Config::PUFF_RAW_THRESHOLD

class CalibratedJoystick {
public:
    CalibratedJoystick(int pinX, int pinY, int pinSW);

    /// Calibrate center position (blocking). samples=0 uses Config default.
    void calibrate(int samples = 0);

    /// Poll for navigation event. Returns "left","right","up","down" or nullptr.
    const char* pollNavigation();

    /// Poll button (debounced, active LOW). Returns true on press edge.
    bool pollButton();

    /// Store raw ADC readings for this frame (call once per iteration).
    /// All other methods use these cached values instead of re-reading ADC.
    void sampleRaw();

    int centerX;
    int centerY;

    /// Last sampled raw values (valid after sampleRaw())
    int rawX = 0, rawY = 0;

    /// Current dominant axis for debug ('x', 'y', or 0)
    char lastAxis() const { return _lastAxis; }

    /// Continuous state: direction + intensity (0-1). Returns nullptr if idle.
    const char* getState(float& outIntensity);

    /// How often the center had to be auto-adopted after a stuck direction.
    /// Non-zero means the joystick calibration had drifted — visible in the
    /// health snapshot so it is diagnosable without a site visit.
    uint32_t recenterCount() const { return _recenterCount; }

private:
    int _pinX, _pinY, _pinSW;
    const char* _stuckDir = nullptr;    // direction currently held, for auto-recenter
    unsigned long _stuckSince = 0;      // when the current continuous hold began
    uint32_t _recenterCount = 0;
    const char* _lastDir;
    char _lastAxis = 0;  // 'x', 'y', or 0 (for hysteresis in axis selection)
    float _lastIntensity = 0.0f;
    unsigned long _lastNavTime;
    bool _navRepeating;
    unsigned long _dirLostTime;
    int _swLast;
    unsigned long _swDebounceTime;

    void _readCentered(int& dx, int& dy);
    const char* _getDirection();
};

class PuffSensor {
public:
    PuffSensor(int dataPin, int clkPin);

    /// Calibrate baseline (blocking, ~600ms). False if the sensor gave no reading.
    bool calibrateBaseline(int samples = 30);

    /// Non-blocking read. Call every poll cycle.
    void poll();

    /// Normalized puff level 0.0-1.0 relative to baseline.
    float getLevel();

    /// Detect puff/sip as sudden delta. Includes cooldown to prevent rebounds.
    bool detectPuff();

    /// Current cached raw ADC reading (updated by poll()). For diagnostics.
    int32_t lastRaw() const { return _lastRaw; }

    /// Current absolute trigger threshold above baseline. For diagnostics.
    int32_t rawThreshold() const { return Config::PUFF_RAW_THRESHOLD; }

    /// How often the baseline had to be re-adopted after a sustained offset.
    /// Non-zero means the sensor drifted far enough to have latched before —
    /// surfaced in the health snapshot so it is visible without a site visit.
    uint32_t rebaseCount() const { return _rebaseCount; }

    /// True while the reading sits beyond the tracking window but has not yet
    /// been held long enough to count as drift.
    bool offBaseline() const { return _calibrated && _offBaselineSince != 0; }

    /// No usable sample: the sensor has never reported, or has stopped.
    /// lastRaw() reads 0 in this state, which is what the health snapshot shows.
    bool stale() const { return _lastRaw == 0; }

    /// The resting pressure has been measured since boot. Any value, including 0, can be one.
    bool calibrated() const { return _calibrated; }

    /// A working sensor needs both a baseline and a recent reading.
    bool ready() const { return _calibrated && !stale(); }

    int32_t baseline;  // valid once calibrated()

private:
    int _dataPin, _clkPin;
    int32_t _maxRange;
    unsigned long _lastPuffTime;
    int32_t _previousRaw;
    int32_t _lastRaw;
    unsigned long _offBaselineSince;  // start of sustained drift, 0 if idle
    uint32_t _rebaseCount;
    unsigned long _lastRawMs;         // when _lastRaw was last refreshed

    bool _calibrated = false;

    // First calibration of a sensor that delivered nothing at boot (_trackInitialBaseline).
    struct Level {
        int32_t mean;
        uint32_t readings;
    };
    static constexpr int MAX_LEVELS = 8;
    Level _levels[MAX_LEVELS] = {};
    int _levelCount = 0;
    uint32_t _runReadings = 0;          // readings since the run began, 0 = no run
    unsigned long _runSince = 0;
    int32_t _rest = 0;                  // valid once _restFound
    bool _restFound = false;

    void _adoptBaseline(int32_t level);

    /// Find the resting pressure although the patient may be puffing meanwhile.
    void _trackInitialBaseline(int32_t raw, unsigned long now);
    void _countLevel(int32_t raw, int32_t near);

    /// Clock out one sample after DATA goes LOW.
    int32_t _readRaw();

    /// Wait up to ~10ms for data ready, then read (for calibration).
    int32_t _readRawBlocking();
};
