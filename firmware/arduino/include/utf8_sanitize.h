#pragma once
#include <WString.h>

/// For display only. Replace each invalid byte with U+FFFD.
String sanitizeUtf8(const String& in);
