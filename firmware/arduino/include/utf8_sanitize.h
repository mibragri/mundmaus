#pragma once
#include <WString.h>
#include <vector>

/// For display only. Replace each invalid byte and each control character with U+FFFD.
String sanitizeUtf8(const String& in);

/// Name of a scanned WLAN as the settings page lists it.
String displayName(const String& ssid);

/// Turn a listed name back into the SSID on the air, which may contain bytes the list could only
/// show as U+FFFD, or spaces at either end that it leaves out. `scanned` holds the SSIDs of the last scan, strongest first. False if the name
/// carries a replacement character and no scanned WLAN explains it: saving it would send the
/// device to a network that does not exist.
bool findSsid(const String& listed, const std::vector<String>& scanned, String& ssid);
