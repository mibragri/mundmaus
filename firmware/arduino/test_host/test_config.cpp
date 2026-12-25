// Host tests for the REAL src/config.cpp, compiled unchanged by run.sh against stubs/ and fakes.cpp.
#include <Arduino.h>
#include "config.h"
#include "fakes.h"
#include <functional>
#include <sys/wait.h>
#include <unistd.h>

using Nvs = decltype(g_nvs);

// One power cycle: a child process with untouched Config globals gets the NVS contents, loads them
// as setup() does and runs `session`. Returns the NVS contents it leaves behind. Only valid while
// this process has not used Config itself.
static Nvs boot(const Nvs& nvs, const std::function<void()>& session) {
  int fd[2];
  if (pipe(fd) != 0) std::abort();
  std::fflush(stdout);
  const pid_t pid = fork();
  if (pid < 0) std::abort();
  if (pid == 0) {
    const int before = failures();
    g_nvs = nvs;
    Config::load();
    session();
    std::fflush(stdout);
    FILE* out = fdopen(fd[1], "w");
    for (const auto& [ns, keys] : g_nvs)
      for (const auto& [key, value] : keys) std::fprintf(out, "%s %s %s\n", ns.c_str(), key.c_str(), value.c_str());
    std::fclose(out);
    _exit(failures() - before);
  }
  close(fd[1]);
  Nvs left;
  FILE* in = fdopen(fd[0], "r");
  char ns[32], key[32], value[32];
  while (std::fscanf(in, "%31s %31s %31s", ns, key, value) == 3) left[ns][key] = value;
  std::fclose(in);
  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status)) { std::printf("  FAIL  Boot abgestuerzt\n"); ++failures(); }
  else failures() += WEXITSTATUS(status);
  return left;
}

static int fetch(std::initializer_list<std::pair<const char*, int>> values) {
  JsonDocument remote;
  for (const auto& [key, value] : values) remote[key] = value;
  return Config::applyRemote(remote);
}

static int reference(const char* key) {
  JsonDocument doc;
  Config::getReference(doc);
  return doc[key] | -1;
}

static void powerCycles() {
  std::printf("R5 Lokal gespeicherter Wert ueberlebt Neustart ohne Internet und fremdes Speichern\n");
  Nvs nvs = boot({}, [] {
    fetch({{"NAV_THRESHOLD", 400}});
    Config::update("NAV_THRESHOLD", 450);  // equals the factory default
    CHECK(Config::save(), "450 gespeichert");
  });
  nvs = boot(nvs, [] {
    CHECK(Config::NAV_THRESHOLD == 450, "450 nach Neustart");
    Config::update("PUFF_RAW_THRESHOLD", 60000);
    CHECK(Config::save(), "nur Pusten geaendert");
    fetch({{"NAV_THRESHOLD", 400}});
    CHECK(Config::NAV_THRESHOLD == 450, "450 bleibt nach dem naechsten Fernabruf");
  });

  std::printf("R5 Dasselbe, wenn noch nie ein Fernwert ankam (erster Start nach dem Update)\n");
  boot({{"settings", {{"NAV_THRESHOLD", "450"}}}}, [] {
    Config::update("PUFF_RAW_THRESHOLD", 60000);
    CHECK(Config::save() && g_nvs["settings"].count("NAV_THRESHOLD"), "450 bleibt gespeichert");
    Config::update("NAV_THRESHOLD", 500);
    Config::save();
    Config::update("NAV_THRESHOLD", 450);
    CHECK(Config::save() && !g_nvs["settings"].count("NAV_THRESHOLD"), "bewusst zurueck auf Standard entfernt ihn");
  });

  std::printf("R5 Fernwert gilt auch nach einem Neustart ohne Internet\n");
  nvs = boot({}, [] {
    fetch({{"NAV_THRESHOLD", 400}});
    Config::update("NAV_THRESHOLD", 400);
    CHECK(Config::save() && g_nvs["settings"].empty(), "Fernwert wird nicht lokal festgeschrieben");
  });
  nvs = boot(nvs, [] {
    CHECK(Config::NAV_THRESHOLD == 400, "400 ohne Internet");
    fetch({{"DEADZONE", 160}});  // NAV_THRESHOLD was withdrawn on the server
  });
  boot(nvs, [] {
    CHECK(Config::NAV_THRESHOLD == Config::DEFAULT_NAV_THRESHOLD && Config::DEADZONE == 160,
          "zurueckgezogener Fernwert faellt beim naechsten Start auf den Standard");
  });

  std::printf("R3 Mindestabstand gilt auch beim Laden\n");
  boot({{"settings", {{"NAV_THRESHOLD", "300"}}}}, [] {
    fetch({{"DEADZONE", 400}});
    Config::update("PUFF_COOLDOWN_MS", 900);  // a preview nobody saves
    Config::load();
    CHECK(Config::NAV_THRESHOLD == 500 && Config::DEADZONE == 400, "nach abgelaufener Vorschau");
    CHECK(reference("NAV_THRESHOLD") == 500, "Referenz nennt denselben Wert");
  });
  boot({{"settings", {{"DEADZONE", "500"}}}}, [] {
    CHECK(Config::NAV_THRESHOLD == 600, "nach Neustart ohne Fernwert");
  });

  std::printf("R4 Nur im RAM angehobene Schwelle wird nicht gespeichert\n");
  nvs = boot({}, [] {
    fetch({{"DEADZONE", 410}});
    CHECK(Config::NAV_THRESHOLD == 510, "Schwelle angehoben");
    Config::update("PUFF_COOLDOWN_MS", 500);
    CHECK(Config::save() && !g_nvs["settings"].count("NAV_THRESHOLD"), "Speichern laesst die Schwelle frei");
    fetch({{"DEADZONE", 150}});
    CHECK(Config::NAV_THRESHOLD == 450, "Anhebung endet mit der Deadzone");
    fetch({{"NAV_THRESHOLD", 420}});
    CHECK(Config::NAV_THRESHOLD == 420, "Fernwert kommt an");
    fetch({{"DEADZONE", 410}});
    Config::reset();
    CHECK(Config::NAV_THRESHOLD == 510, "Mindestabstand auch nach Reset");
  });
  boot({{"settings", {{"NAV_THRESHOLD", "450"}}}}, [] {
    fetch({{"DEADZONE", 410}});
    Config::update("PUFF_COOLDOWN_MS", 500);
    CHECK(Config::save() && g_nvs["settings"]["NAV_THRESHOLD"] == "450", "gespeicherte 450 wird nicht mit 510 ueberschrieben");
    // Cancel on the settings page posts the displayed values back.
    Config::update("DEADZONE", 600);
    Config::restore("DEADZONE", 410);
    Config::restore("NAV_THRESHOLD", 510);
    CHECK(Config::save() && g_nvs["settings"]["NAV_THRESHOLD"] == "450", "auch nicht nach Verwerfen");
  });

  std::printf("Z3 Getippte Schwelle wird so gespeichert, wie sie da steht\n");
  nvs = boot({}, [] {
    fetch({{"DEADZONE", 150}, {"NAV_THRESHOLD", 400}});
    for (int v : {200, 200, 250}) Config::update("NAV_THRESHOLD", v);  // "250" typed, clamped to 200 at first
    CHECK(Config::save() && g_nvs["settings"]["NAV_THRESHOLD"] == "250", "250 bei Deadzone 150");
  });
  boot({}, [] {
    fetch({{"DEADZONE", 150}, {"NAV_THRESHOLD", 350}});
    Config::update("DEADZONE", 300);
    for (int v : {200, 200, 400}) Config::update("NAV_THRESHOLD", v);
    CHECK(Config::save() && g_nvs["settings"]["NAV_THRESHOLD"] == "400", "400 bei Deadzone 300");
  });

  std::printf("Z4 Angehobene Schwelle wird auch nach einem bewegten Regler nicht gespeichert\n");
  boot({}, [] {
    fetch({{"DEADZONE", 410}, {"NAV_THRESHOLD", 400}});
    CHECK(Config::NAV_THRESHOLD == 510, "Kontrolle: angehoben");
    Config::update("DEADZONE", 244);  // joystick slider
    Config::update("NAV_THRESHOLD", 1022);
    Config::restore("DEADZONE", 410);  // Cancel
    Config::restore("NAV_THRESHOLD", 510);
    Config::update("PUFF_RAW_THRESHOLD", 60000);
    CHECK(Config::save() && !g_nvs["settings"].count("NAV_THRESHOLD"), "nach Verwerfen und Speichern von etwas anderem");
    fetch({{"DEADZONE", 150}, {"NAV_THRESHOLD", 400}});
    CHECK(Config::NAV_THRESHOLD == 400, "der Fernwert gilt weiter");
  });

  std::printf("Z6 Tippfehler in den Fernwerten\n");
  nvs = boot({}, [] {
    fetch({{"PUFF_RAW_THRESHOLD", 60000}, {"DEADZONE", 160}});
    JsonDocument typo;
    CHECK(!deserializeJson(typo, R"({"PUFF_RAW_THRESHOLD": 60.000, "NAV_REPEAT_MS": null, "NAV_COOLDOWN_MS": "", "DEADZONE": 170})"),
          "Kontrolle: gueltiges JSON");
    CHECK(Config::applyRemote(typo) == 1 && Config::DEADZONE == 170, "der richtige Wert daneben gilt");
    CHECK(Config::PUFF_RAW_THRESHOLD == 60000, "60.000 aendert die Pusteschwelle nicht");
    CHECK(Config::NAV_REPEAT_MS == Config::DEFAULT_NAV_REPEAT_MS && Config::NAV_COOLDOWN_MS == Config::DEFAULT_NAV_COOLDOWN_MS,
          "null und leerer Text aendern nichts");
  });
  boot(nvs, [] {
    CHECK(Config::PUFF_RAW_THRESHOLD == 60000 && Config::DEADZONE == 170, "auch nach einem Neustart");
    CHECK(!g_nvs["remote"].count("NAV_REPEAT_MS"), "nichts Falsches gespeichert");
  });

  std::printf("Z13 Frueher lokal gespeicherte Fernwerte blockieren den Server nicht mehr\n");
  nvs = boot({{"settings", {{"NAV_THRESHOLD", "400"}, {"PUFF_RAW_TH", "60000"}}}}, [] {
    fetch({{"NAV_THRESHOLD", 400}, {"PUFF_RAW_THRESHOLD", 75000}});
    CHECK(!g_nvs["settings"].count("NAV_THRESHOLD"), "gleicher Wert wird beim ersten Abruf entfernt");
    CHECK(g_nvs["settings"]["PUFF_RAW_TH"] == "60000" && Config::PUFF_RAW_THRESHOLD == 60000, "abweichender Wert der Pflege bleibt");
    fetch({{"NAV_THRESHOLD", 600}, {"PUFF_RAW_THRESHOLD", 75000}});
    CHECK(Config::NAV_THRESHOLD == 600, "eine Aenderung auf dem Server kommt an");
  });
  boot(nvs, [] {
    Config::update("NAV_THRESHOLD", 550);
    Config::save();
    fetch({{"NAV_THRESHOLD", 550}});
    CHECK(g_nvs["settings"].count("NAV_THRESHOLD"), "Kontrolle: spaeter bewusst Gespeichertes bleibt bei gleichem Fernwert");
  });

  std::printf("Fernwerte stehen unter NVS-Namen, die das Geraet annimmt\n");
  nvs = boot({}, [] { fetch({{"PUFF_RAW_THRESHOLD", 60000}, {"PUFF_COOLDOWN_MS", 700}}); });
  boot(nvs, [] {
    CHECK(Config::PUFF_RAW_THRESHOLD == 60000 && Config::PUFF_COOLDOWN_MS == 700, "beide langen Namen ueberleben den Neustart");
  });

  std::printf("R7 Referenz fuer die Einstellungsseite\n");
  boot({}, [] {
    fetch({{"NAV_THRESHOLD", 400}});
    Config::update("PUFF_COOLDOWN_MS", 500);
    CHECK(reference("NAV_THRESHOLD") == 400 && reference("PUFF_COOLDOWN_MS") == Config::DEFAULT_PUFF_COOLDOWN_MS,
          "Fernwert bzw. Standard, die Vorschau zaehlt nicht");
    Config::save();
    CHECK(reference("PUFF_COOLDOWN_MS") == 500 && reference("NAV_THRESHOLD") == 400, "nach dem Speichern der lokale Wert");
    Config::reset();
    CHECK(reference("PUFF_COOLDOWN_MS") == Config::PUFF_COOLDOWN_MS && reference("NAV_THRESHOLD") == Config::NAV_THRESHOLD,
          "nach Reset stimmt sie mit den aktiven Werten ueberein");
  });
}

// A9: a failed NVS write must reach the caller, so the settings page can show it.
int main() {
  powerCycles();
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
