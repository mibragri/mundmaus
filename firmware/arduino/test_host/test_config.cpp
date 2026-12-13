// Host tests for the REAL src/config.cpp, compiled unchanged by run.sh against stubs/ and fakes.cpp.
#include <Arduino.h>
#include "config.h"
#include "fakes.h"

// A9: a failed NVS write must reach the caller, so the settings page can show it.
int main() {
  std::printf("A9 Speichern der Einstellungen meldet Fehler\n");
  resetFakes();
  Config::PUFF_RAW_THRESHOLD = Config::PUFF_RAW_THRESHOLD + 1000;  // differs from the default -> gets written
  g_nvsWritesFail = true;
  const bool okWhenFull = Config::save();
  CHECK(!okWhenFull, "NVS-Schreibfehler wird gemeldet");

  g_nvsWritesFail = false;
  CHECK(Config::save(), "Kontrolle: gelungenes Speichern meldet Erfolg");
  CHECK(g_nvs["settings"].size() == 1, "Kontrolle: genau der geaenderte Wert steht im NVS");

  std::printf("F3 Ohne Fernwerte gelten die Standardwerte\n");
  Config::reset();
  Config::update("DEADZONE", 200);
  Config::update("PUFF_COOLDOWN_MS", 500);
  auto& saved = g_nvs["settings"];
  CHECK(Config::save() && saved.size() == 2 && saved.count("DEADZONE") && saved.at("DEADZONE") == "200" &&
        saved.count("PUFF_CD_MS") && saved.at("PUFF_CD_MS") == "500", "nur geaenderte Werte unter den bisherigen NVS-Namen");
  Config::update("DEADZONE", Config::DEFAULT_DEADZONE);
  CHECK(Config::save() && !saved.count("DEADZONE"), "Standardwert entfernt die lokale Einstellung");

  std::printf("F3 Speichern einer anderen Einstellung laesst Fernwerte frei\n");
  Config::reset();
  JsonDocument remote;
  remote["NAV_THRESHOLD"] = 400;
  CHECK(Config::applyRemote(remote) == 1 && Config::NAV_THRESHOLD == 400, "Fernwert aktiv");
  Config::update("DEADZONE", 200);
  CHECK(Config::save() && saved.count("DEADZONE") && !saved.count("NAV_THRESHOLD"),
        "nur die lokale Aenderung wird gespeichert");
  remote["NAV_THRESHOLD"] = 420;
  CHECK(Config::applyRemote(remote) == 1 && Config::NAV_THRESHOLD == 420, "neuer Fernwert kommt an");

  std::printf("F3 Vorschau verwerfen und Einstellungen zuruecksetzen\n");
  Config::reset();
  remote["NAV_THRESHOLD"] = 400;
  Config::applyRemote(remote);
  Config::update("NAV_THRESHOLD", 550);
  Config::load();
  CHECK(Config::NAV_THRESHOLD == 400, "Laden stellt Fernwert wieder her");
  Config::reset();
  CHECK(Config::NAV_THRESHOLD == 400, "Reset behaelt Fernwert");

  std::printf("F3 Auch der Standardwert kann eine lokale Anpassung sein\n");
  Config::update("NAV_THRESHOLD", 450);
  CHECK(Config::save() && saved.count("NAV_THRESHOLD") && saved.at("NAV_THRESHOLD") == "450",
        "450 statt 400 lokal gespeichert");
  remote["NAV_THRESHOLD"] = 420;
  CHECK(Config::applyRemote(remote) == 0 && Config::NAV_THRESHOLD == 450, "NVS hat Vorrang");
  Config::load();
  CHECK(Config::NAV_THRESHOLD == 450, "Laden beachtet NVS vor Fernwert");
  Config::reset();
  CHECK(saved.empty() && Config::NAV_THRESHOLD == 420, "Reset uebernimmt letzten verdeckten Fernwert");

  std::printf("F3 Bereichsgrenzen und Teilaktualisierungen\n");
  Config::update("PUFF_RAW_THRESHOLD", 60000);
  CHECK(Config::save(), "lokale Puff-Schwelle gespeichert");
  JsonDocument puff;
  puff["PUFF_RAW_THRESHOLD"] = 1;
  CHECK(Config::applyRemote(puff) == 0 && Config::PUFF_RAW_THRESHOLD == 60000, "Kurzname in NVS geschuetzt");
  Config::update("PUFF_RAW_THRESHOLD", 10000);
  CHECK(Config::save() && saved.empty(), "Rueckkehr zum begrenzten Fernwert entfernt den NVS-Eintrag");
  Config::load();
  CHECK(Config::PUFF_RAW_THRESHOLD == 10000 && Config::NAV_THRESHOLD == 420, "beide Fernwerte bleiben erhalten");

  std::printf("F3 Fernwerte und Mindestabstand zur Deadzone\n");
  Config::update("NAV_THRESHOLD", 450);
  CHECK(Config::save(), "lokale Schwelle gespeichert");
  remote["DEADZONE"] = 410;
  CHECK(Config::applyRemote(remote) == 1 && Config::NAV_THRESHOLD == 510 && saved.at("NAV_THRESHOLD") == "450",
        "Fernwert fuer Deadzone hebt die lokale Schwelle nur im RAM ueber den Mindestabstand");
  Config::reset();
  CHECK(Config::NAV_THRESHOLD == 510 && Config::save() && saved.empty(),
        "Abstand zum Fernwert der Deadzone bleibt auch nach Reset erhalten");
  JsonDocument zone;
  zone["DEADZONE"] = 150;
  CHECK(Config::applyRemote(zone) == 1 && Config::NAV_THRESHOLD == 420 && Config::save() && saved.empty(),
        "kleinere Deadzone gibt die bisherige Fernschwelle wieder frei");

  std::printf("F3 Lokale Schwelle kehrt zurueck, wenn die Fern-Deadzone sinkt\n");
  Config::update("NAV_THRESHOLD", 300);
  CHECK(Config::save() && saved.at("NAV_THRESHOLD") == "300", "lokale Schwelle 300 gespeichert");
  JsonDocument wide;
  wide["DEADZONE"] = 400;
  CHECK(Config::applyRemote(wide) == 1 && Config::NAV_THRESHOLD == 500, "Schwelle nie innerhalb der Deadzone");
  JsonDocument narrow;
  narrow["DEADZONE"] = 150;
  CHECK(Config::applyRemote(narrow) == 1 && Config::NAV_THRESHOLD == 300 && saved.at("NAV_THRESHOLD") == "300",
        "danach gilt wieder der gespeicherte lokale Wert");

  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
