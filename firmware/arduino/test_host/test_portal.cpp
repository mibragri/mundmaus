// Host tests for the REAL src/portal.cpp: the page the device delivers.
#include "portal.h"
#include "config.h"
#include "fakes.h"

static std::string deliver(const PortalPage& page, size_t chunk) {
  std::string out;
  std::string buf(chunk, '\0');
  while (const size_t n = page.read(reinterpret_cast<uint8_t*>(&buf[0]), chunk, out.size())) out.append(buf, 0, n);
  return out;
}
static bool has(const std::string& page, const char* text) { return page.find(text) != std::string::npos; }

int main() {
  resetFakes();
  g_files = {"/www/solitaire.html.gz", "/www/chess.html.gz", "/www/chess.html", "/www/vier-gewinnt.html.gz",
             "/www/settings.html.gz", "/www/device-link.js.gz", "/other/x.html"};

  std::printf("Portal: Seite in Stuecken\n");
  const PortalPage ready(true);
  const std::string page = deliver(ready, 100000);
  CHECK(ready.complete() && page.size() == ready.length(), "angekuendigte Laenge stimmt");
  CHECK(page.rfind("<!DOCTYPE html>", 0) == 0 && page.substr(page.size() - 7) == "</html>", "von Anfang bis Ende");
  bool same = true;
  for (const size_t chunk : {1, 7, 536, 1436, 5000}) same &= deliver(ready, chunk) == page;
  CHECK(same, "in jeder Stueckelung dieselbe Seite");
  CHECK(has(page, Config::VERSION) && has(page, "id=\"upd-btn\"") && has(page, "/www/conn-guard.js"), "Version, Update-Knopf, Verbindungswaechter");

  std::printf("Portal: Spiele\n");
  const size_t chess = page.find("<a href=\"/www/chess.html\" class=\"g\">Chess</a>");
  const size_t solitaire = page.find("<a href=\"/www/solitaire.html\" class=\"g\">Solitaer</a>");
  CHECK(chess != std::string::npos && solitaire != std::string::npos && chess < solitaire, "Knoepfe nach Namen sortiert");
  CHECK(page.find("/www/chess.html", chess + 20) == std::string::npos, "jedes Spiel nur einmal");
  CHECK(!has(page, "settings.html\" class=\"g\"") && !has(page, "/www/device-link") && !has(page, "x.html"), "keine anderen Dateien");

  std::printf("Portal: Hinweis zum Drucksensor steht schon in der Seite\n");
  const std::string dead = deliver(PortalPage(false), 1436);
  CHECK(has(dead, "<div id=\"puff-alert\" role=\"alert\" style=") && has(dead, "Pusten wird gerade nicht erkannt"), "sichtbar ohne Sensor");
  CHECK(has(page, "<div id=\"puff-alert\" role=\"alert\" hidden style=") && has(page, "Pusten wird gerade nicht erkannt"), "verborgen mit Sensor");

  std::printf("Portal: Ersatzseite\n");
  const std::string busy = PORTAL_BUSY;
  CHECK(busy.size() == PORTAL_BUSY_LEN && has(busy, "http-equiv=\"refresh\"") && has(busy, "</html>"), "laedt sich selbst neu");

  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
