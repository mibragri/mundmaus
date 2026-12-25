// Exercise the real HX710B reader and puff detection against clocked samples.
#include "sensors.h"
#include "fakes.h"
#include <random>

static constexpr int32_t REST = 500000;

static bool sample(PuffSensor& sensor, int32_t raw) {
  queueHxSample(raw);
  sensor.poll();
  return sensor.detectPuff();
}

// Feeds 10 samples per second. Returns true if any of them clicked.
static bool hold(PuffSensor& sensor, int32_t raw, unsigned long ms) {
  bool clicked = false;
  for (unsigned long t = 0; t < ms; t += 100) {
    if (sample(sensor, raw)) clicked = true;
    delay(100);
  }
  return clicked;
}

static void recovery() {
  std::printf("F1 Sensor meldet sich erst nach dem Start\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  CHECK(!sensor.ready() && sensor.baseline == 0, "Start ohne Daten");

  bool quiet = true;
  for (unsigned long t = 0; t < Config::PUFF_REBASE_MS; t += 100) {
    if (sample(sensor, REST) || sensor.ready() || sensor.getLevel() != 0.0f) quiet = false;
    // At 10 Hz the normal 20 ms polls between conversions see DATA high.
    for (int i = 0; i < 4; ++i) {
      delay(20);
      sensor.poll();
      if (sensor.detectPuff() || sensor.ready()) quiet = false;
    }
    delay(20);
  }
  CHECK(quiet, "kein Klick, kein Pegel und keine vorzeitige Kalibrierung");
  CHECK(!sample(sensor, REST), "Kalibrierwert loest keinen Klick aus");
  delay(100);
  CHECK(!sample(sensor, REST), "erster Ruhewert nach Kalibrierung bleibt still");
  CHECK(sensor.ready() && sensor.baseline == REST, "Sensor selbststaendig bereit");
  CHECK(sensor.rebaseCount() == 0, "Erstkalibrierung zaehlt nicht als Drift");
  const int32_t peak = REST + 2 * Config::PUFF_RAW_THRESHOLD;
  CHECK(sample(sensor, peak) && sensor.getLevel() > 0, "Sprung loest Klick aus");
  delay(Config::PUFF_COOLDOWN_MS + 1);
  CHECK(!sample(sensor, peak), "gehaltener Wert liefert keinen zweiten Klick");
}

static void interrupted() {
  std::printf("F1 Unterbrechungen und kleine Rohwerte vor der Kalibrierung\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  bool quiet = true;
  for (unsigned long t = 0; t < Config::PUFF_REBASE_MS; t += 100) {
    if (sample(sensor, 2000) || sensor.baseline != 0) quiet = false;
    delay(100);
  }
  CHECK(quiet, "kleiner Rohwert wird nicht als Drift nachgefuehrt");
  sensor.poll();
  delay(Config::PUFF_STALE_MS + 1);
  sensor.poll();
  CHECK(!hold(sensor, 2000, Config::PUFF_REBASE_MS - 200) && !sensor.ready(), "nach Ausfall beginnt die Wartezeit erneut");
  delay(100);
  CHECK(!sample(sensor, 0), "Nullmessung unterbricht die Kalibrierung ohne Klick");
  delay(100);
  quiet = !sample(sensor, REST);
  for (unsigned long t = 0; t < Config::PUFF_REBASE_MS; t += 100) {
    delay(100);
    const bool last = t + 100 == Config::PUFF_REBASE_MS;
    if (sample(sensor, last ? -REST : REST) || sensor.ready()) quiet = false;
  }
  CHECK(quiet, "ein Ausreisser am Ende der Wartezeit wird weder Ruhedruck noch Klick");
  delay(100);
  CHECK(!sample(sensor, REST) && sensor.ready() && sensor.baseline == REST, "der naechste Ruhewert schliesst ab");
}

static void puffingWhileCalibrating() {
  std::printf("R2 Patient pustet waehrend der ersten Kalibrierung\n");
  const int32_t puff = REST + 2 * Config::PUFF_RAW_THRESHOLD;
  for (const bool startsWithPuff : {false, true}) {
    resetFakes();
    PuffSensor sensor(HX_DATA, HX_CLK);
    bool clicked = startsWithPuff && hold(sensor, puff, 1000);
    // One second of puffing in every four, and still puffing when the 15 s end.
    for (int i = 0; i < 3; ++i) clicked |= hold(sensor, REST, 3000) | hold(sensor, puff, 1000);
    clicked |= hold(sensor, REST, 2000) | hold(sensor, puff, 2000);
    CHECK(!clicked && !sensor.ready(), "kein Klick und keine Uebernahme mitten im Pusten");
    clicked = hold(sensor, REST, 2500);
    CHECK(!clicked, "Loslassen loest keinen Klick aus");
    CHECK(sensor.ready() && sensor.baseline == REST, "trotz Pusten bereit, mit dem Ruhedruck");
    CHECK(sample(sensor, puff), "der naechste Puster klickt");
  }
}

// However he puffs, his click may only stay dead for a short, bounded time.
static void anyPuffRhythm() {
  std::printf("Z1 Erstkalibrierung endet bei jedem Pusterhythmus\n");
  struct Rhythm { double on, off; };
  unsigned long longest = 0;
  bool restOk = true, clicked = false;
  for (const Rhythm r : {Rhythm{0.3, 1.0}, {0.5, 1.0}, {0.5, 0.5}, {1.0, 1.0}, {1.5, 1.0}, {2.0, 1.0}}) {
    for (int seed = 0; seed < 30; ++seed) {
      std::mt19937 rng(seed);
      std::uniform_real_distribution<double> jitter(0.8, 1.2), strength(100000, 300000);
      std::normal_distribution<double> noise(0, 1500);
      resetFakes();
      PuffSensor sensor(HX_DATA, HX_CLK);
      const unsigned long start = millis();
      bool on = false;
      double left = r.off * jitter(rng) * 1000, puff = 0, level = 0;
      while (!sensor.ready() && millis() - start < 60000) {
        level += ((on ? puff : 0) - level) * 0.7;
        if (sample(sensor, REST + int(level + noise(rng)))) clicked = true;
        delay(100);
        if ((left -= 100) <= 0) {
          on = !on;
          if (on) puff = strength(rng);
          left += (on ? r.on : r.off) * jitter(rng) * 1000;
        }
      }
      longest = std::max(longest, millis() - start);
      if (abs(sensor.baseline - REST) >= Config::PUFF_RAW_THRESHOLD / 2) restOk = false;
    }
  }
  std::printf("        laengste Wartezeit %lu ms\n", longest);
  CHECK(longest < 20000, "bereit in unter 20 s");
  CHECK(restOk, "immer mit dem Ruhedruck");
  CHECK(!clicked, "ohne Klick waehrend der Kalibrierung");
}

static void levelRisesWhileCalibrating() {
  std::printf("Z1 Druck steigt waehrend der Erstkalibrierung und bleibt oben\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  hold(sensor, REST, 10000);
  CHECK(!hold(sensor, REST + 300000, 40000), "kein Klick");
  CHECK(sensor.ready() && sensor.baseline == REST + 300000, "nach einem zweiten Durchlauf bereit");
}

static void movedDuringOutage() {
  std::printf("Z12 Ruhedruck verschiebt sich, waehrend das Kabel lose ist\n");
  resetFakes();
  for (int i = 0; i < 30; ++i) queueHxSample(REST);
  PuffSensor sensor(HX_DATA, HX_CLK);
  hold(sensor, REST, 1000);
  delay(Config::PUFF_STALE_MS + 1);
  sensor.poll();
  sensor.detectPuff();
  CHECK(sensor.stale(), "Kontrolle: Ausfall erkannt");
  const int32_t moved = REST + Config::PUFF_RAW_THRESHOLD + 20000;
  CHECK(!hold(sensor, moved, 1000), "der erste Wert danach ist kein Klick");
  CHECK(sample(sensor, moved + 2 * Config::PUFF_RAW_THRESHOLD), "der naechste Puster klickt");
}

static void calibrateReportsResult() {
  std::printf("Z2 Kalibrieren meldet, ob der Drucksensor geantwortet hat\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  CHECK(!sensor.calibrateBaseline(5) && !sensor.ready(), "stummer Sensor");
  for (int i = 0; i < 5; ++i) queueHxSample(REST);
  CHECK(sensor.calibrateBaseline(5) && sensor.ready() && sensor.baseline == REST, "antwortender Sensor ist sofort bereit");
}

static void levelMovesWhileCalibrating() {
  std::printf("R2 Ruhedruck verschiebt sich waehrend der ersten Kalibrierung\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  hold(sensor, REST, 10000);
  CHECK(!hold(sensor, -REST, 26000), "kein Klick");
  CHECK(sensor.ready() && sensor.baseline == -REST, "der neue Ruhedruck setzt sich durch");
}

static void noisyRest() {
  std::printf("R2 Rauschen wird gemittelt\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  for (int i = 0; i <= 150; ++i) {
    sample(sensor, REST + (i % 2 ? 8000 : -8000));
    delay(100);
  }
  CHECK(sensor.ready() && abs(sensor.baseline - REST) < 2000, "Ruhedruck liegt in der Mitte, nicht auf einem Einzelwert");
}

static void restNearZero() {
  std::printf("R1 Ruhedruck driftet durch null\n");
  resetFakes();
  for (int i = 0; i < 30; ++i) queueHxSample(100);
  PuffSensor sensor(HX_DATA, HX_CLK);
  bool alwaysReady = true, sawZero = false, clicksAtZero = false;
  for (int i = 0; i < 250; ++i) {
    delay(100);
    sample(sensor, -100);
    if (!sensor.ready()) alwaysReady = false;
    if (sensor.baseline == 0 && !sawZero) {
      sawZero = true;
      delay(100);
      clicksAtZero = sample(sensor, 2 * Config::PUFF_RAW_THRESHOLD);
    }
  }
  CHECK(sawZero && alwaysReady, "bleibt bereit, auch wenn die Baseline genau 0 ist");
  CHECK(clicksAtZero, "Pusten klickt auch bei Baseline 0");
  CHECK(sensor.baseline == -100, "Driftnachfuehrung laeuft ueber die Null hinweg");
}

static void diagnosis() {
  std::printf("R9 Diagnose unterscheidet nie erkannt, Kalibrierung und Ausfall\n");
  resetFakes();
  PuffSensor sensor(HX_DATA, HX_CLK);
  CHECK(!sensor.calibrated() && sensor.stale(), "nie erkannt");
  hold(sensor, REST, 1000);
  CHECK(!sensor.calibrated() && !sensor.stale() && !sensor.ready(), "kalibriert noch");
  hold(sensor, REST, 15000);
  CHECK(sensor.calibrated() && sensor.ready(), "bereit");
  delay(Config::PUFF_STALE_MS + 1);
  sensor.poll();
  CHECK(sensor.calibrated() && sensor.stale() && !sensor.ready() && sensor.baseline == REST,
        "ausgefallen, letzter Ruhedruck bleibt lesbar");
}

static void bootAndStale() {
  std::printf("F1 Kalibrierung beim Start und spaeterer Kabelverlust\n");
  resetFakes();
  for (int i = 0; i < 30; ++i) queueHxSample(REST);
  PuffSensor sensor(HX_DATA, HX_CLK);
  CHECK(sensor.ready() && sensor.baseline == REST, "sofort einsatzbereit");
  const int32_t peak = REST + 2 * Config::PUFF_RAW_THRESHOLD;
  CHECK(sample(sensor, peak), "normaler Klick nach Start");
  for (unsigned long t = 0; t < Config::PUFF_REBASE_MS; t += 100) {
    delay(100);
    sample(sensor, peak);
  }
  CHECK(sensor.baseline == peak && sensor.rebaseCount() == 1, "anhaltende Drift zaehlt weiterhin als Rebase");
  sample(sensor, REST);
  CHECK(sensor.getLevel() > 0, "Pegel vor Kabelverlust sichtbar");
  delay(Config::PUFF_STALE_MS + 1);
  sensor.poll();
  CHECK(sensor.stale() && !sensor.ready() && sensor.getLevel() == 0.0f, "keine Daten, Pegel null");
  CHECK(!sensor.detectPuff(), "Kabelverlust ist kein Klick");
}

int main() {
  recovery();
  interrupted();
  bootAndStale();
  puffingWhileCalibrating();
  levelMovesWhileCalibrating();
  noisyRest();
  anyPuffRhythm();
  levelRisesWhileCalibrating();
  movedDuringOutage();
  calibrateReportsResult();
  restNearZero();
  diagnosis();
  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
