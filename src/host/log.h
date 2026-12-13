#pragma once
#include <string>

// beampt.log beside the layer DLL; thread safe, flushed per line.
namespace beampt {
void log(const char *format, ...);
// The directory holding the layer DLL (no trailing slash), UTF-16.
const std::wstring &moduleDir();
// Environment switch: unset -> fallback; "0"/"false" -> false; anything else -> true.
bool envFlag(const char *name, bool fallback);
} // namespace beampt
