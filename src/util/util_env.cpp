/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#include "util_string.hpp"
#include <array>
#include <cstdlib>
#include <numeric>
#include <filesystem>

#ifdef __linux__
#include <unistd.h>
#include <limits.h>
#endif

#ifdef MULLION_NATIVE
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CFString.h>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <new>
#include <string_view>
#endif

#include "util_env.hpp"
#include <cstring>
#include "unknwn.h"

namespace mullion::env {

#ifdef MULLION_NATIVE
static std::mutex executable_path_mutex;
static std::string executable_path;

int32_t setExecutablePath(const char *path) {
  const std::string_view value = path ? path : "";
  if (!value.empty()) {
    const auto separator = value.find_last_of("/\\");
    const auto name = separator == value.npos ? value : value.substr(separator + 1);
    if (name.empty() || name == "." || name == ".." ||
        name.find_first_of("\r\n") != name.npos)
      return -1;
    CFStringRef utf8 = CFStringCreateWithCString(nullptr, path, kCFStringEncodingUTF8);
    if (!utf8)
      return -1;
    CFRelease(utf8);
  }
  try {
    std::lock_guard lock(executable_path_mutex);
    executable_path = value;
    return 0;
  } catch (const std::bad_alloc &) {
    return -1;
  }
}
#endif

std::string getEnvVar(const char *name) {
#ifdef _WIN32
  std::vector<WCHAR> result;
  result.resize(MAX_PATH + 1);

  DWORD len = ::GetEnvironmentVariableW(str::tows(name).c_str(), result.data(),
                                        MAX_PATH);
  result.resize(len);

  std::string value = str::fromws(result.data());
#else
  const char *result = std::getenv(name);
  std::string value = result ? result : "";
#endif
  // a variable that had DXMT's name still answers to it
  if (value.empty() && !std::strncmp(name, "MULLION_", 8))
    return getEnvVar(("DXMT_" + std::string(name + 8)).c_str());
  return value;
}

size_t matchFileExtension(const std::string &name, const char *ext) {
  auto pos = name.find_last_of('.');

  if (pos == std::string::npos)
    return pos;

  bool matches = std::accumulate(name.begin() + pos + 1, name.end(), true,
                                 [&ext](bool current, char a) {
                                   if (a >= 'A' && a <= 'Z')
                                     a += 'a' - 'A';
                                   return current && *ext && a == *(ext++);
                                 });

  return matches ? pos : std::string::npos;
}

std::string getExeName() {
  std::string fullPath = getExePath();
#ifdef MULLION_NATIVE
  auto n = fullPath.find_last_of("/\\");
#else
  auto n = fullPath.find_last_of(env::PlatformDirSlash);
#endif

  return (n != std::string::npos) ? fullPath.substr(n + 1) : fullPath;
}

std::string getExeBaseName() {
  auto exeName = getExeName();
#ifdef _WIN32
  auto extp = matchFileExtension(exeName, "exe");

  if (extp != std::string::npos)
    exeName.erase(extp);
#endif

  return exeName;
}

std::string getExePath() {
#if defined(_WIN32)
  std::vector<WCHAR> exePath;
  exePath.resize(MAX_PATH + 1);

  DWORD len = ::GetModuleFileNameW(NULL, exePath.data(), MAX_PATH);
  exePath.resize(len);

  return str::fromws(exePath.data());
#elif defined(__linux__)
  std::array<char, PATH_MAX> exePath = {};

  size_t count = readlink("/proc/self/exe", exePath.data(), exePath.size());

  return std::string(exePath.begin(), exePath.begin() + count);
#elif defined(MULLION_NATIVE)
  std::lock_guard lock(executable_path_mutex);
  return executable_path;
#else
  return std::string(""); //TODO
#endif
}

CacheIdentity getCacheIdentity() {
  CacheIdentity id;
  std::string fullPath = getExePath();
  std::string basename;
  if (!fullPath.empty()) {
    auto last_sep = fullPath.find_last_of("/\\");
    if (last_sep == std::string::npos) {
      basename = fullPath;
    } else {
      basename = fullPath.substr(last_sep + 1);
      std::string prefix = fullPath.substr(0, last_sep);
      if (!prefix.empty() && prefix.size() <= 12) {
        bool all_digits = true;
        for (unsigned char c : prefix) {
          if (c < '0' || c > '9') {
            all_digits = false;
            break;
          }
        }
        if (all_digits)
          id.steam_app_id = std::move(prefix);
      }
    }
  }
  if (basename.empty()) {
    id.key = "default";
    id.display_name = "default";
    return id;
  }
  id.display_name = basename;
#ifdef MULLION_NATIVE
  std::string lower;
  if (CFStringRef cf = CFStringCreateWithCString(nullptr, basename.c_str(), kCFStringEncodingUTF8)) {
    if (CFMutableStringRef mut = CFStringCreateMutableCopy(nullptr, 0, cf)) {
      CFStringLowercase(mut, nullptr);
      CFIndex maxLen = CFStringGetMaximumSizeForEncoding(CFStringGetLength(mut), kCFStringEncodingUTF8) + 1;
      std::string buf(static_cast<size_t>(maxLen), '\0');
      if (CFStringGetCString(mut, buf.data(), maxLen, kCFStringEncodingUTF8))
        lower = buf.c_str();
      CFRelease(mut);
    }
    CFRelease(cf);
  }
  if (lower.empty()) {
    lower = basename;
    for (char &c : lower) {
      if (c >= 'A' && c <= 'Z')
        c = char(c + ('a' - 'A'));
    }
  }
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(lower.data(), static_cast<CC_LONG>(lower.size()), digest);
  char hex16[17];
  for (size_t i = 0; i < 8; ++i)
    std::snprintf(hex16 + i * 2, 3, "%02x", static_cast<unsigned>(digest[i]));
  hex16[16] = '\0';
  id.key = id.steam_app_id.empty()
      ? (std::string("exe-") + hex16)
      : (std::string("steam-") + id.steam_app_id + "-" + hex16);
#else
  id.key = basename;
#endif
  return id;
}

void setThreadName(const std::string &name) {
#ifdef _WIN32
  using SetThreadDescriptionProc = HRESULT(WINAPI *)(HANDLE, PCWSTR);

  static auto SetThreadDescription =
      reinterpret_cast<SetThreadDescriptionProc>(::GetProcAddress(
          ::GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"));

  if (SetThreadDescription) {
    std::array<wchar_t, 16> wideName = {};

    str::transcodeString(wideName.data(), wideName.size() - 1, name.data(),
                         name.size());

    SetThreadDescription(::GetCurrentThread(), wideName.data());
  }
#else
  std::array<char, 16> posixName = {};
  mullion::str::strlcpy(posixName.data(), name.c_str(), 16);
  ::pthread_setname_np(posixName.data());
#endif
}

bool createDirectory(const std::string &path) {
#ifdef _WIN32
  std::array<WCHAR, MAX_PATH + 1> widePath;

  size_t length = str::transcodeString(widePath.data(), widePath.size() - 1,
                                       path.data(), path.size());

  widePath[length] = L'\0';
  return !!CreateDirectoryW(widePath.data(), nullptr);
#else
  return std::filesystem::create_directories(path);
#endif
}

std::string getUnixPath(const std::string &path) {
#if defined(_WIN32)
  using GetUnixFileName = LPSTR (*CDECL)(LPCWSTR);

  static auto wine_get_unix_file_name =
      reinterpret_cast<GetUnixFileName>(::GetProcAddress(
          ::GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name"));

  if (wine_get_unix_file_name) {
    std::array<WCHAR, MAX_PATH + 1> widePath;

    size_t length = str::transcodeString(widePath.data(), widePath.size() - 1,
                                       path.data(), path.size());

    widePath[length] = L'\0';
    if (LPSTR unixPath = wine_get_unix_file_name(widePath.data()))
      return std::string(unixPath);
  }
  // without wine_get_unix_file_name (an ARM64X module through FEX finds none in kernel32): Wine's drive Z: is the
  // root of the Unix file system, and a Unix path is one already
  if (path.size() >= 2 && (path[0] == 'Z' || path[0] == 'z') && path[1] == ':') {
    std::string unixPath = path.substr(2);
    for (auto &c : unixPath)
      if (c == '\\')
        c = '/';
    return unixPath.empty() ? "/" : unixPath;
  }
  if (!path.empty() && path[0] == '/')
    return path;
  return "";
#else
  return path;
#endif
}

} // namespace mullion::env
