#pragma once
#include <Arduino.h>
extern bool g_updateEnded;  // Update.end() was called: the new image would boot next
struct UpdateClass { bool begin(size_t) { return true; } size_t write(uint8_t*, size_t n) { return n; } bool end(bool = false) { g_updateEnded = true; return true; } void abort() {} const char* errorString() { return ""; } };
extern UpdateClass Update;
