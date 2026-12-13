#include "host/log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace beampt {

const std::wstring &moduleDir() {
  static const std::wstring dir = [] {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&moduleDir), &self);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p = path;
    return p.substr(0, p.find_last_of(L"\\/"));
  }();
  return dir;
}

void log(const char *format, ...) {
  static std::mutex lock;
  static FILE *file = [] {
    FILE *f = _wfopen((moduleDir() + L"\\beampt.log").c_str(), L"w");
    return f;
  }();
  char line[2048];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::lock_guard<std::mutex> guard(lock);
  if (file) {
    std::fprintf(file, "%02d:%02d:%02d.%03d [%5lu] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                 GetCurrentThreadId(), line);
    std::fflush(file);
  }
  OutputDebugStringA(line);
  OutputDebugStringA("\n");
}

bool envFlag(const char *name, bool fallback) {
  char value[16];
  const DWORD n = GetEnvironmentVariableA(name, value, sizeof(value));
  if (n == 0 || n >= sizeof(value))
    return fallback;
  return !(value[0] == '0' || _stricmp(value, "false") == 0 || _stricmp(value, "off") == 0);
}

} // namespace beampt
