#include "utf8_sanitize.h"
#include <algorithm>

static const char REPLACEMENT[] = "\xEF\xBF\xBD";  // U+FFFD

// Return the length of one valid sequence, or zero at an invalid byte.
static size_t sequenceLength(const uint8_t* p, size_t remaining) {
    const uint8_t lead = p[0];
    if (lead < 0x80) return lead >= 0x20 && lead != 0x7F ? 1 : 0;  // ArduinoJson leaves control characters unescaped
    if (lead < 0xC2 || lead > 0xF4) return 0;
    const size_t length = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (remaining < length) return 0;
    for (size_t i = 1; i < length; ++i) {
        if ((p[i] & 0xC0) != 0x80) return 0;
    }

    // Restrict the second byte at the boundaries of the Unicode ranges.
    if (lead == 0xE0 && p[1] < 0xA0) return 0;  // overlong
    if (lead == 0xED && p[1] >= 0xA0) return 0; // surrogate
    if (lead == 0xF0 && p[1] < 0x90) return 0;  // overlong
    if (lead == 0xF4 && p[1] >= 0x90) return 0; // above U+10FFFF
    return length;
}

String sanitizeUtf8(const String& in) {
    String out;
    out.reserve(in.length());
    const auto* bytes = reinterpret_cast<const uint8_t*>(in.c_str());
    for (size_t i = 0; i < in.length();) {
        const size_t length = sequenceLength(bytes + i, in.length() - i);
        if (length) {
            out.concat(in.c_str() + i, length);
            i += length;
        } else {
            out += REPLACEMENT;
            ++i;
        }
    }
    return out;
}

String displayName(const String& ssid) {
    String name = sanitizeUtf8(ssid);
    name.trim();
    return name;
}

bool findSsid(const String& listed, const std::vector<String>& scanned, String& ssid) {
    const auto hit = std::find_if(scanned.begin(), scanned.end(),
                                  [&](const String& raw) { return displayName(raw) == listed; });
    ssid = hit == scanned.end() ? listed : *hit;
    return hit != scanned.end() || listed.indexOf(REPLACEMENT) < 0;
}
