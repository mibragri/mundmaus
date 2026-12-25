// Host tests for the REAL src/updater.cpp, compiled unchanged by run.sh against stubs/ and fakes.cpp.
// The build sets MUNDMAUS_FW_VERSION=4214, so in every test the running image is 4214.
#include <Arduino.h>
#include <thread>
#include "config.h"
#include "updater.h"
#include "fakes.h"

static const std::string BASE = Config::OTA_BASE_URL;
static const std::string MANIFEST_URL = BASE + "/manifest.json";

// One manifest entry and the bytes the server delivers under its name.
struct Served { std::string name; int version; std::string body; bool firmware = false; };

static std::string entryJson(const Served& f) {
  std::string e = "\"" + f.name + "\":{\"version\":" + std::to_string(f.version) +
                  ",\"file_sha256\":\"" + sha256Hex(f.body) + "\",\"file_size\":" + std::to_string(f.body.size());
  if (f.firmware) e += ",\"firmware\":true";
  return e + "}";
}
// Serves a manifest listing these files, its signature and the files themselves; signatures count
// as valid until a test sets g_sigOk = false.
static void serveFiles(const std::vector<Served>& files) {
  std::string m = "{\"files\":{";
  for (size_t i = 0; i < files.size(); ++i) {
    m += (i ? "," : "") + entryJson(files[i]);
    g_http[BASE + "/" + files[i].name] = {200, files[i].body};
  }
  g_http[MANIFEST_URL] = {200, m + "}}"};
  g_http[MANIFEST_URL + ".sig"] = {200, "c2ln"};
  g_sigOk = true;
}
static void serveManifest(int fw) {
  serveFiles({{"www/chess.html.gz", 3, "chess-v3"}, {"www/memo.html.gz", 2, "memo-v2"},
              {"firmware.bin", fw, "firmware-" + std::to_string(fw), true}});
}
static void nvsKnowsVersions(int fw) {
  g_nvs["ota_ver"]["schema_version"] = "1";
  g_nvs["ota_ver"]["json"] = R"({"www/chess.html.gz":3,"www/memo.html.gz":2,"firmware.bin":)" + std::to_string(fw) + "}";
}
static const Updater::UpdateFile* offered(const Updater::CheckResult& r, const char* name) {
  for (const auto& f : r.available) if (f.name == name) return &f;
  return nullptr;
}

// Boots the device n times; before each boot the previous reset had reason `why`.
// Returns the boot number that rolled back to the other partition, or 0.
static int bootLoop(int n, esp_reset_reason_t why, bool ranPast60s = false) {
  for (int boot = 1; boot <= n; ++boot) {
    g_resetReason = (boot == 1) ? ESP_RST_POWERON : why;
    try {
      Updater::checkBootCrashLoop();
    } catch (const Restart&) {
      return boot;
    }
    if (ranPast60s) Updater::bootCrashCounterReset();
  }
  return 0;
}
static void twoValidImages() { g_running = &g_ota1; g_state[&g_ota0] = ESP_OTA_IMG_VALID; g_state[&g_ota1] = ESP_OTA_IMG_VALID; }

// --- A1: a reformatted LittleFS must get its game files back ------------------------------
static void a1() {
  std::printf("A1 LittleFS formatiert, NVS kennt die Versionen noch\n");
  resetFakes(); serveManifest(4214); nvsKnowsVersions(4214);  // LittleFS empty
  auto r = Updater::checkManifest();
  const auto* chess = offered(r, "www/chess.html.gz");
  CHECK(chess && offered(r, "www/memo.html.gz"), "fehlende Spieldateien werden wieder angeboten");
  CHECK(chess && chess->localVer == 0, "eine fehlende Datei gilt als Version 0");

  resetFakes(); serveManifest(4214); nvsKnowsVersions(4214);
  g_files = {"/www/memo.html.gz"};
  r = Updater::checkManifest();
  CHECK(offered(r, "www/chess.html.gz") && !offered(r, "www/memo.html.gz"), "eine einzeln verlorene Datei wird angeboten, die vorhandene nicht");

  resetFakes(); serveManifest(4214); nvsKnowsVersions(4214);
  g_files = {"/www/chess.html.gz", "/www/memo.html.gz"};
  CHECK(Updater::checkManifest().available.empty(), "Kontrolle: Normalbetrieb bietet nichts an");

  resetFakes(); serveManifest(4214);  // fresh flash: NVS empty, files present
  g_files = {"/www/chess.html.gz", "/www/memo.html.gz"};
  CHECK(Updater::checkManifest().available.empty(), "Kontrolle: frisch geflasht, Dateien da -> nichts angeboten");
}

// --- A2: only crashes may count toward the boot-loop rollback ------------------------------
static void a2BootLoop() {
  std::printf("A2 Boot-Crash-Waechter\n");
  resetFakes(); twoValidImages();
  CHECK(bootLoop(8, ESP_RST_BROWNOUT) == 0, "Brownout-Schleife fuehrt nicht zum Rueckfall");
  resetFakes(); twoValidImages();
  CHECK(bootLoop(8, ESP_RST_POWERON) == 0, "schnelles Aus- und Einschalten fuehrt nicht zum Rueckfall");
  resetFakes(); twoValidImages();
  CHECK(bootLoop(8, ESP_RST_SW) == 0, "gewollte Neustarts fuehren nicht zum Rueckfall");
  resetFakes(); twoValidImages();
  int rb = bootLoop(8, ESP_RST_PANIC);
  CHECK(rb > 0 && g_bootSet == &g_ota0, "Kontrolle: Absturz-Schleife faellt auf das gute Image zurueck");
  CHECK(rb == 6, "Kontrolle: Rueckfall beim Boot nach dem fuenften Absturz");
  resetFakes(); twoValidImages();
  CHECK(bootLoop(8, ESP_RST_TASK_WDT) == 6, "Kontrolle: Task-Watchdog-Schleife faellt ebenfalls zurueck");
  resetFakes(); twoValidImages();
  CHECK(bootLoop(8, ESP_RST_PANIC, /*ranPast60s=*/true) == 0, "Kontrolle: Abstuerze nach jeweils ueber 60 s sind keine Schleife");
  resetFakes(); twoValidImages();
  // Crash loop interrupted by brownouts: brownouts neither count nor clear the crash count.
  int boot = 0; bool rolled = false;
  esp_reset_reason_t seq[] = {ESP_RST_POWERON, ESP_RST_PANIC, ESP_RST_BROWNOUT, ESP_RST_PANIC, ESP_RST_PANIC,
                              ESP_RST_BROWNOUT, ESP_RST_PANIC, ESP_RST_PANIC};
  for (auto why : seq) {
    ++boot; g_resetReason = why;
    try { Updater::checkBootCrashLoop(); } catch (const Restart&) { rolled = true; break; }
  }
  CHECK(rolled && boot == 8, "Kontrolle: fuenf Abstuerze mit Brownouts dazwischen fallen trotzdem zurueck");
}

// --- A2: after a rollback the lost firmware must be offered again ---------------------------
static void a2Version() {
  std::printf("A2 Versionsabgleich nach einem Rueckfall (laufendes Image 4214)\n");
  resetFakes(); serveManifest(4215); nvsKnowsVersions(4215);  // NVS still claims the lost 4215
  g_files = {"/www/chess.html.gz", "/www/memo.html.gz"};
  const auto r = Updater::checkManifest();
  const auto* fw = offered(r, "firmware.bin");
  CHECK(fw != nullptr, "die verlorene 4215 wird wieder angeboten");
  CHECK(fw && fw->localVer == 4214, "installiert gilt die tatsaechlich laufende 4214");

  resetFakes(); serveManifest(4214); nvsKnowsVersions(4213);
  g_files = {"/www/chess.html.gz", "/www/memo.html.gz"};
  CHECK(Updater::checkManifest().available.empty(), "Kontrolle: veraltetes NVS nach USB-Flash -> kein Update auf sich selbst");

  resetFakes(); serveManifest(4213); nvsKnowsVersions(4214);
  g_files = {"/www/chess.html.gz", "/www/memo.html.gz"};
  CHECK(Updater::checkManifest().available.empty(), "Kontrolle: aeltere Firmware auf dem Server wird nicht angeboten");
}

// --- 8b23: OTA network calls run one at a time ---------------------------------------------
// Bench 25.10.2026: right after an update the portal's /api/updates/check fetched the manifest
// while the boot task was still on the network, and the second TLS session failed with "SSL -
// Memory allocation failed". Two threads stand in for the two FreeRTOS tasks.
static void t8b23Serial() {
  std::printf("8b23 OTA-Netzabrufe laufen nacheinander\n");
  const std::set<std::string> games = {"/www/chess.html.gz", "/www/memo.html.gz"};
  resetFakes(); serveManifest(4214); g_files = games;
  g_httpGetMs = 50;  // each connection stays open long enough for the other task to arrive
  Updater::CheckResult boot, portal;
  std::thread a([&] { boot = Updater::checkManifest(); });
  std::thread b([&] { portal = Updater::checkManifest(); });
  a.join(); b.join();
  CHECK(g_httpMaxOpen == 1, "Boot-Task und Portal-Check halten nie zugleich eine Verbindung");
  CHECK(!boot.offline && !portal.offline, "beide Abrufe kommen durch, der zweite nur spaeter");

  resetFakes(); serveManifest(4214); g_files = games;
  g_httpGetMs = 50;
  std::thread c([] { Updater::fetchRemoteSettings(); });
  std::thread d([] { Updater::checkManifest(); });
  c.join(); d.join();
  CHECK(g_httpMaxOpen == 1, "Remote-Settings und Manifest-Abruf nacheinander");

  resetFakes(); serveManifest(4214); g_files = games;
  Updater::checkManifest();
  CHECK(g_httpMaxOpen == 1 && g_httpOpen == 0, "Manifest und Signatur ueber eine einzige Verbindung, danach geschlossen");

  resetFakes(); serveManifest(4214); g_files = games;
  g_httpCertFails = true;
  CHECK(!Updater::checkManifest().offline && g_httpMaxOpen == 1 && g_httpOpen == 0, "ebenso ohne Zertifikat");

  resetFakes(); g_sigOk = true;
  g_http[BASE + "/settings.json"] = {200, "{}"};
  g_http[BASE + "/settings.json.sig"] = {200, "c2ln"};
  CHECK(Updater::fetchRemoteSettings() == 0 && g_httpMaxOpen == 1 && g_httpOpen == 0, "ebenso die Einstellungen");
}

// --- 8b23: one failed fetch must not roll a good update back ---------------------------------
// A new image confirms itself only with a certificate-checked manifest; main.cpp rolls back when
// that fails. One attempt left a transient error (lost handshake, late clock) no second chance.
static void t8b23Confirm() {
  std::printf("8b23 Bestaetigung eines neuen Images uebersteht einen gescheiterten Abruf\n");
  const std::set<std::string> games = {"/www/chess.html.gz", "/www/memo.html.gz"};
  resetFakes(); serveManifest(4214); g_files = games;
  g_httpFailNext = 2;  // first attempt: checked connection and fallback both fail
  auto r = Updater::checkManifestVerified(3, 15000);
  CHECK(r.verified, "zweiter Versuch per Zertifikat bestaetigt das Image");
  CHECK(g_httpGets == 4, "dafuer genau ein weiterer Abruf (Manifest und .sig)");

  resetFakes(); serveManifest(4214); g_files = games;
  g_httpFailNext = 1000;  // server gone for good
  const unsigned long t0 = millis();
  r = Updater::checkManifestVerified(3, 15000);
  CHECK(!r.verified, "Kontrolle: Server dauerhaft weg -> unbestaetigt, der Rueckfall bleibt");
  CHECK(g_httpGets == 6, "Kontrolle: drei Versuche, je geprueft und Rueckfall");
  CHECK(millis() - t0 == 2 * 15000, "Kontrolle: zwei Pausen zwischen drei Versuchen, keine danach");

  resetFakes(); serveManifest(4214); g_files = games;
  g_http[MANIFEST_URL + ".sig"] = {200, "c2ln"};
  g_httpCertFails = true; g_sigOk = true;  // only the signed fallback ever answers
  r = Updater::checkManifestVerified(3, 15000);
  CHECK(!r.verified && !r.offline, "Kontrolle: Manifest nur ueber den Signatur-Rueckfall -> geladen, aber nicht bestaetigt");

  resetFakes(); serveManifest(4214); g_files = games;
  r = Updater::checkManifestVerified(3, 15000);
  CHECK(r.verified && g_httpGets == 2, "Kontrolle: klappt der erste Abruf, gibt es keinen zweiten (nur Manifest und .sig)");
}

// --- 2dcc: every payload needs the signature, a valid certificate is transport only ----------
// Until 4.2.17 the signature was checked only when the certificate check failed. Whoever held the
// server or the DNS zone (and with it a valid certificate) could ship any game file, firmware or
// settings. Now: the manifest and settings.json need a valid .sig, and every file must match the
// hash and size the signed manifest lists for its name.
static void t2dccManifest() {
  std::printf("2dcc Manifest nur mit gueltiger Signatur, auch per Zertifikat\n");
  const std::set<std::string> games = {"/www/chess.html.gz", "/www/memo.html.gz"};
  CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "Kontrolle: SHA-256 der Testumgebung stimmt");

  resetFakes(); serveManifest(4214); g_files = games;
  g_sigOk = false;
  auto r = Updater::checkManifest();
  CHECK(r.offline && r.available.empty(), "ungueltige Signatur: Manifest abgelehnt");

  resetFakes(); serveManifest(4214); g_files = games;
  g_http.erase(MANIFEST_URL + ".sig");
  CHECK(Updater::checkManifest().offline, "fehlende Signatur: Manifest abgelehnt");

  resetFakes(); serveManifest(4214); g_files = games;
  g_http[MANIFEST_URL].second += std::string(20000, ' ');  // still valid JSON
  CHECK(Updater::checkManifest().offline, "Manifest ueber der Groessengrenze wird nicht gelesen");

  resetFakes(); serveManifest(4214); g_files = games;
  r = Updater::checkManifest();
  CHECK(!r.offline && r.verified, "Kontrolle: signiert und per Zertifikat -> geladen und bestaetigt");
  CHECK(!g_httpSawQuery, "der Abruf haengt nichts an die Adresse an, auch keine Sensorwerte");
  CHECK(!g_httpSawChipId, "der Abruf nennt keine Geraetenummer");
}

static void t2dccEntries() {
  std::printf("2dcc Manifest-Eintraege: Name, Hash, Groesse\n");
  resetFakes();
  serveFiles({{"www/chess.html.gz", 3, "chess-v3"}, {"www/../nvs.gz", 1, "x"}, {"config/a.gz", 1, "x"},
              {"www/sub/a.gz", 1, "x"}, {"www/.gz", 1, "x"}, {"www/evil.bin", 9999, "x", true}});
  auto r = Updater::checkManifest();
  CHECK(offered(r, "www/chess.html.gz"), "Kontrolle: www/<name>.gz wird angeboten");
  CHECK(!offered(r, "www/../nvs.gz") && !offered(r, "config/a.gz") && !offered(r, "www/sub/a.gz") &&
        !offered(r, "www/.gz"), "Namen ausserhalb von www/<name>.gz werden nicht angeboten");
  CHECK(!offered(r, "www/evil.bin"), "Firmware nur unter firmware.bin");

  resetFakes();
  g_http[MANIFEST_URL] = {200, R"({"files":{"www/chess.html.gz":{"version":3},)"
                               R"("www/memo.html.gz":{"version":2,"file_sha256":"00","file_size":7},)"
                               R"("www/big.html.gz":{"version":1,"file_sha256":")" + sha256Hex("x") +
                               R"(","file_size":300000}}})"};
  g_http[MANIFEST_URL + ".sig"] = {200, "c2ln"}; g_sigOk = true;
  r = Updater::checkManifest();
  CHECK(!r.offline, "Kontrolle: das Manifest selbst wird angenommen");
  CHECK(!offered(r, "www/chess.html.gz"), "Eintrag ohne Hash wird nicht angeboten");
  CHECK(!offered(r, "www/memo.html.gz"), "Eintrag mit kaputtem Hash wird nicht angeboten");
  CHECK(!offered(r, "www/big.html.gz"), "Spieldatei ueber der Groessengrenze wird nicht angeboten");
}

static void t2dccGames() {
  std::printf("2dcc Spieldateien nur mit dem Hash aus dem Manifest\n");
  resetFakes(); serveFiles({{"www/chess.html.gz", 3, "chess-v3"}});
  auto r = Updater::checkManifest();
  g_http[BASE + "/www/chess.html.gz"].second = "memo-v2!";  // other bytes, same length
  CHECK(!Updater::installGameUpdates(r.available, nullptr) && !g_files.count("/www/chess.html.gz"),
        "Inhalt mit anderem Hash wird nicht installiert");

  resetFakes(); serveFiles({{"www/chess.html.gz", 3, "chess-v3"}});
  r = Updater::checkManifest();
  g_http[BASE + "/www/chess.html.gz"].second = "chess-v3 und mehr";
  CHECK(!Updater::installGameUpdates(r.available, nullptr) && !g_files.count("/www/chess.html.gz"),
        "Inhalt mit anderer Groesse wird nicht installiert");

  resetFakes(); serveFiles({{"www/chess.html.gz", 3, "chess-v3"}});
  r = Updater::checkManifest();
  CHECK(Updater::installGameUpdates(r.available, nullptr) && g_fileData["/www/chess.html.gz"] == "chess-v3",
        "Kontrolle: passender Inhalt wird installiert");
}

static void t2dccFirmware() {
  std::printf("2dcc Firmware nur mit dem Hash aus dem Manifest\n");
  resetFakes(); serveFiles({{"firmware.bin", 4218, "FIRMWARE-4218", true}});
  auto r = Updater::checkManifest();
  const auto* fw = offered(r, "firmware.bin");
  g_http[BASE + "/firmware.bin"].second = "FIRMWARE-EVIL";  // same length
  CHECK(fw && !Updater::installFirmwareUpdate(*fw, nullptr) && !g_updateEnded,
        "Firmware mit anderem Hash wird nicht uebernommen");

  resetFakes(); serveFiles({{"firmware.bin", 4218, "FIRMWARE-4218", true}});
  r = Updater::checkManifest();
  fw = offered(r, "firmware.bin");
  CHECK(fw && Updater::installFirmwareUpdate(*fw, nullptr) && g_updateEnded,
        "Kontrolle: passende Firmware wird uebernommen");
}

static void t2dccSettings() {
  std::printf("2dcc settings.json nur mit gueltiger Signatur\n");
  const int before = Config::DEADZONE;
  resetFakes();
  g_http[BASE + "/settings.json"] = {200, R"({"DEADZONE":222})"};
  g_http[BASE + "/settings.json.sig"] = {200, "c2ln"};
  g_sigOk = false;
  CHECK(Updater::fetchRemoteSettings() < 0 && Config::DEADZONE == before,
        "ungueltige Signatur: Einstellungen nicht angewandt");
  g_sigOk = true;
  CHECK(Updater::fetchRemoteSettings() == 1 && Config::DEADZONE == 222, "Kontrolle: signierte Einstellungen werden angewandt");
  Config::DEADZONE = before;
}

int main() {
  t2dccManifest();
  t2dccEntries();
  t2dccGames();
  t2dccFirmware();
  t2dccSettings();
  a1();
  a2BootLoop();
  a2Version();
  t8b23Serial();
  t8b23Confirm();
  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
