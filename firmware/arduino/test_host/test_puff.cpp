// Exercise the real HX710B reader and puff detection against clocked samples.
#include "sensors.h"
#include "fakes.h"

static constexpr int32_t REST = 500000;

static bool sample(PuffSensor& sensor, int32_t raw) {
  queueHxSample(raw);
  sensor.poll();
  return sensor.detectPuff();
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
  CHECK(!sample(sensor, REST) && !sensor.ready(), "nach Ausfall beginnt die Wartezeit erneut");
  delay(100);
  CHECK(!sample(sensor, 0), "Nullmessung unterbricht die Kalibrierung ohne Klick");
  delay(100);
  quiet = !sample(sensor, REST);
  for (unsigned long t = 0; t < Config::PUFF_REBASE_MS; t += 100) {
    delay(100);
    const bool last = t + 100 == Config::PUFF_REBASE_MS;
    if (sample(sensor, last ? -REST : REST) || (!last && sensor.ready())) quiet = false;
  }
  CHECK(quiet && sensor.ready() && sensor.baseline == -REST,
        "auch ein grosser Sprung bei der Uebernahme erzeugt keinen Klick");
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
  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
