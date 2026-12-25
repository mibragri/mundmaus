#include "utf8_sanitize.h"
#include "fakes.h"
#include <random>
#include <vector>

static std::string clean(const std::string& bytes) {
  const String out = sanitizeUtf8(String(bytes.data(), bytes.size()));
  return std::string(out.c_str(), out.length());
}

// Independent check: decode scalar values and verify their minimum encoding length.
static bool valid(const std::string& bytes) {
  size_t i = 0;
  while (i < bytes.size()) {
    uint8_t lead = bytes[i++];
    if (lead < 0x80) continue;
    int extra;
    if ((lead & 0xE0) == 0xC0) extra = 1;
    else if ((lead & 0xF0) == 0xE0) extra = 2;
    else if ((lead & 0xF8) == 0xF0) extra = 3;
    else return false;
    if (i + extra > bytes.size()) return false;
    uint32_t cp = lead & (0x3F >> extra);
    for (int j = 0; j < extra; ++j) {
      uint8_t next = bytes[i++];
      if ((next & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (next & 0x3F);
    }
    constexpr uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    if (cp < minimum[extra] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return false;
  }
  return true;
}

int main() {
  std::printf("W1 Gueltige Namen bleiben unveraendert\n");
  CHECK(clean("").empty(), "leer");
  CHECK(clean("WLAN 5G") == "WLAN 5G", "ASCII");
  CHECK(clean("Müller") == "Müller", "zwei Bytes");
  CHECK(clean("日本") == "日本", "drei Bytes");
  CHECK(clean("📶") == "📶", "vier Bytes");
  const std::string limits = "\xC2\x80\xDF\xBF\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80"
                             "\xEF\xBF\xBF\xF0\x90\x80\x80\xF4\x8F\xBF\xBF";
  CHECK(clean(limits) == limits, "Grenzwerte bis U+10FFFF");

  std::printf("W1 Ein Ersatzzeichen pro ungueltigem Byte\n");
  const std::string r = "\xEF\xBF\xBD";
  CHECK(clean("M\xFCller") == "M" + r + "ller", "Latin-1");
  CHECK(clean("\x80") == r, "einzelnes Folgebyte");
  CHECK(clean("ab\xE2\x82") == "ab" + r + r, "abgeschnittenes Ende");
  CHECK(clean("\xE2" "A\x80") == r + "A" + r, "ASCII nach fehlerhaftem Startbyte");
  CHECK(clean("\xC0\xAF") == r + r, "ueberlang, zwei Bytes");
  CHECK(clean("\xE0\x9F\xBF") == r + r + r, "ueberlang, drei Bytes");
  CHECK(clean("\xF0\x8F\xBF\xBF") == r + r + r + r, "ueberlang, vier Bytes");
  CHECK(clean("\xED\xA0\x80") == r + r + r, "Surrogat");
  CHECK(clean("\xF4\x90\x80\x80") == r + r + r + r, "groesser als U+10FFFF");

  std::printf("W1 Bytefolgen einschliesslich eingebetteter Nullbytes\n");
  bool singles = true;
  for (int b = 0; b < 256; ++b) {
    std::string in(1, char(b));
    const auto out = clean(in);
    if (!valid(out) || out != (b >= 0x20 && b < 0x7F ? in : r)) singles = false;
  }
  CHECK(singles, "alle 256 Einzelbytes, Steuerzeichen werden ersetzt (sie machen das JSON ungueltig)");
  std::mt19937 rng(710);
  bool allValid = true, unchanged = true;
  for (int n = 0; n < 2000; ++n) {
    std::string in(rng() % 33, '\0');
    for (char& byte : in) do byte = char(rng() & 255); while (uint8_t(byte) < 0x20 || byte == 0x7F);
    const auto out = clean(in);
    if (!valid(out)) allValid = false;
    if (valid(in) && out != in) unchanged = false;
  }
  CHECK(allValid, "2000 Ausgaben sind gueltiges UTF-8");
  CHECK(unchanged, "alle gueltigen Eingaben bleiben unveraendert");
  std::printf("R8 Angezeigter Name fuehrt zurueck zum echten WLAN\n");
  const std::vector<String> scanned = {"Heimnetz", "M\xFCller", "Caf\xE9 "};
  String raw;
  CHECK(findSsid("Heimnetz", scanned, raw) && raw == "Heimnetz", "gueltiger Name");
  CHECK(findSsid("Verstecktes WLAN", scanned, raw) && raw == "Verstecktes WLAN", "gueltiger Name ohne Scan");
  CHECK(findSsid(displayName("M\xFCller"), scanned, raw) && raw == "M\xFCller", "Latin-1-Name");
  CHECK(findSsid(displayName("Caf\xE9 "), scanned, raw) && raw == "Caf\xE9 ", "Leerzeichen am Ende");
  CHECK(!findSsid(displayName("M\xFCller"), {}, raw), "ersetzter Name ohne Scan wird abgelehnt");
  const std::vector<String> spaced = {" Heimnetz ", "Netz\x01"};
  CHECK(findSsid(displayName(" Heimnetz "), spaced, raw) && raw == " Heimnetz ", "Leerzeichen am Rand, sonst gueltiger Name");
  CHECK(findSsid(displayName("Netz\x01"), spaced, raw) && raw == "Netz\x01", "Steuerzeichen im Namen");
  const std::vector<String> genuine = {"a\xEF\xBF\xBD"};
  CHECK(findSsid("a\xEF\xBF\xBD", genuine, raw) && raw == genuine[0], "echtes U+FFFD im Namen");

  std::printf("%s: %d Fehler\n", failures() ? "ROT" : "GRUEN", failures());
  return failures() ? 1 : 0;
}
