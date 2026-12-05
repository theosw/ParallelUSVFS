/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
FastUSVFS runtime acceleration additions (C) 2026 FastUSVFS contributors.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/
#pragma once

#include "hookcallcontext.h"
#include "hookcontext.h"
#include <ntdll_declarations.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace usvfs
{

inline bool isFastRuntimeDisabled()
{
  static const bool disabled = []() {
    wchar_t buf[8]{};
    DWORD n = ::GetEnvironmentVariableW(L"USVFS_NO_FAST_RUNTIME", buf, 8);
    return n > 0 && buf[0] == L'1';
  }();
  return disabled;
}

inline bool isStatCacheDisabled()
{
  static const bool disabled = []() {
    if (isFastRuntimeDisabled()) {
      return true;
    }
    wchar_t buf[8]{};
    DWORD n = ::GetEnvironmentVariableW(L"USVFS_NO_STAT_CACHE", buf, 8);
    return n > 0 && buf[0] == L'1';
  }();
  return disabled;
}

inline unsigned char toLowerAsciiByte(unsigned char c) noexcept
{
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline bool isPureAscii(std::string_view s) noexcept
{
  for (char ch : s) {
    if (static_cast<unsigned char>(ch) >= 0x80u) {
      return false;
    }
  }
  return true;
}

inline std::string toLowerAsciiString(std::string_view s)
{
  std::string out(s.size(), '\0');
  for (std::size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<char>(toLowerAsciiByte(static_cast<unsigned char>(s[i])));
  }
  return out;
}

inline std::wstring toLowerWideString(std::wstring_view s)
{
  std::wstring out(s.begin(), s.end());
  if (!out.empty()) {
    ::CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
  }
  return out;
}

inline std::string wideToUtf8FastRuntime(const wchar_t* s, std::size_t wlen)
{
  if (!s || wlen == 0) {
    return {};
  }
  bool ascii = true;
  for (std::size_t i = 0; i < wlen; ++i) {
    if (s[i] > 0x7F) {
      ascii = false;
      break;
    }
  }
  if (ascii) {
    std::string out(wlen, '\0');
    for (std::size_t i = 0; i < wlen; ++i) {
      out[i] = static_cast<char>(s[i]);
    }
    return out;
  }
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(wlen),
                                           nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(wlen), out.data(), needed,
                        nullptr, nullptr);
  return out;
}

// Fast path canonicalization for normal drive-letter paths without "." or ".." components.
// Returns false if the path needs boost::filesystem::path::lexically_normal fallback.
inline bool fastCanonicalizePathW(const wchar_t* inPath, std::wstring& outW,
                                  std::string& outUtf8)
{
  if (!inPath || !inPath[0]) {
    return false;
  }
  bool hadExtendedPrefix = false;
  if ((inPath[0] == L'\\' && inPath[1] == L'\\' && inPath[2] == L'?' &&
       inPath[3] == L'\\') ||
      (inPath[0] == L'\\' && inPath[1] == L'?' && inPath[2] == L'?' &&
       inPath[3] == L'\\')) {
    inPath += 4;
    hadExtendedPrefix = true;
  }
  const auto isAsciiDriveLetter = [](wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
  };
  if (hadExtendedPrefix) {
    // Reject \\?\UNC\..., \\?\Volume{...}\..., \\?\GLOBALROOT\... -> fallback.
    if (!isAsciiDriveLetter(inPath[0]) || inPath[1] != L':' ||
        (inPath[2] != L'\\' && inPath[2] != L'/')) {
      return false;
    }
  }
  const wchar_t* p = inPath;
  std::wstring joined;
  if (!(isAsciiDriveLetter(p[0]) && p[1] == L':')) {
    if (p[0] == L'\\' || p[0] == L'/') {
      return false;  // UNC or drive-relative root -> fallback
    }
    WCHAR cwd[MAX_PATH];
    DWORD n = ::GetCurrentDirectoryW(MAX_PATH, cwd);
    if (n == 0 || n >= MAX_PATH) {
      return false;
    }
    joined.reserve(n + 1 + ::wcslen(p));
    joined.append(cwd, n);
    if (joined.back() != L'\\' && joined.back() != L'/') {
      joined.push_back(L'\\');
    }
    joined.append(p);
    p = joined.c_str();
    if (!(isAsciiDriveLetter(p[0]) && p[1] == L':')) {
      return false;
    }
  }
  if (p[2] != L'\\' && p[2] != L'/') {
    return false;  // drive-relative like C:foo -> fallback
  }

  // Scan and normalize slashes; bail to fallback on "." or ".." path components.
  const std::size_t rawLen = ::wcslen(p);
  outW.clear();
  outW.reserve(rawLen);
  bool ascii = true;

  std::size_t i = 0;
  while (i < rawLen) {
    wchar_t c = p[i];
    if (c == L'/' || c == L'\\') {
      if (outW.empty() || outW.back() != L'\\') {
        outW.push_back(L'\\');
      }
      ++i;
      continue;
    }
    // Check for "." or ".." component starting right after a separator
    if (c == L'.' && !outW.empty() && outW.back() == L'\\') {
      const wchar_t n1 = (i + 1 < rawLen) ? p[i + 1] : L'\0';
      const wchar_t n2 = (i + 2 < rawLen) ? p[i + 2] : L'\0';
      if (n1 == L'\0' || n1 == L'\\' || n1 == L'/') {
        return false;
      }
      if (n1 == L'.' && (n2 == L'\0' || n2 == L'\\' || n2 == L'/')) {
        return false;
      }
    }
    if (c > 0x7F) {
      ascii = false;
    }
    outW.push_back(c);
    ++i;
  }

  // Strip trailing slash unless it's "X:\"
  while (outW.size() > 3 && outW.back() == L'\\') {
    outW.pop_back();
  }

  if (ascii) {
    outUtf8.resize(outW.size());
    for (std::size_t k = 0; k < outW.size(); ++k) {
      outUtf8[k] = static_cast<char>(outW[k]);
    }
  } else {
    outUtf8 = wideToUtf8FastRuntime(outW.c_str(), outW.size());
  }
  return true;
}

struct TransparentStringHash
{
  using is_transparent = void;
  std::size_t operator()(std::string_view sv) const noexcept
  {
    return std::hash<std::string_view>{}(sv);
  }
};

struct TransparentStringEqual
{
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept
  {
    return a == b;
  }
};

using TransparentStringSet =
    std::unordered_set<std::string, TransparentStringHash, TransparentStringEqual>;

inline wchar_t toLowerAsciiW(wchar_t c) noexcept
{
  return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// Convert a \??\X:\... NT path into a stack ASCII buffer (without \??\), normalizing
// '/' -> '\' and rejecting non-ASCII, '~' (8.3 short names), '.', '..' components, or long paths.
inline bool wideNtToAsciiUtf8Stack(const wchar_t* ntBuf, std::size_t ntWlen,
                                   char* outBuf, std::size_t outCap,
                                   std::size_t& outLen, bool& origEndsWithSlash) noexcept
{
  if (!ntBuf || ntWlen <= 6 || outCap < 16) {
    return false;
  }
  if (!(ntBuf[0] == L'\\' && ntBuf[1] == L'?' && ntBuf[2] == L'?' &&
        ntBuf[3] == L'\\')) {
    return false;
  }
  const wchar_t* p = ntBuf + 4;
  std::size_t n    = ntWlen - 4;
  while (n > 0 && p[n - 1] == L'\0') {
    --n;
  }
  if (n < 3 || p[1] != L':' || (p[2] != L'\\' && p[2] != L'/')) {
    return false;
  }
  origEndsWithSlash = (p[n - 1] == L'\\' || p[n - 1] == L'/');

  std::size_t o = 0;
  for (std::size_t i = 0; i < n; ++i) {
    wchar_t c = p[i];
    if (c == 0 || c > 0x7F || c == L'~') {
      return false;
    }
    if (c == L'/' || c == L'\\') {
      if (o == 0 || outBuf[o - 1] != '\\') {
        if (o + 1 >= outCap) {
          return false;
        }
        outBuf[o++] = '\\';
      }
      continue;
    }
    if (c == L'.' && o > 0 && outBuf[o - 1] == '\\') {
      const wchar_t n1 = (i + 1 < n) ? p[i + 1] : L'\0';
      const wchar_t n2 = (i + 2 < n) ? p[i + 2] : L'\0';
      if (n1 == L'\0' || n1 == L'\\' || n1 == L'/') {
        return false;
      }
      if (n1 == L'.' && (n2 == L'\0' || n2 == L'\\' || n2 == L'/')) {
        return false;
      }
    }
    if (o + 1 >= outCap) {
      return false;
    }
    outBuf[o++] = static_cast<char>(c);
  }
  outBuf[o] = '\0';
  outLen    = o;
  return o >= 3;
}

// Format a UTF-8 VFS target path as \??\<target> into a stack wchar_t buffer for ASCII targets.
inline bool asciiTargetToNtWideStack(std::string_view targetUtf8, bool origEndsWithSlash,
                                     wchar_t* outW, std::size_t outCap,
                                     std::size_t& outWlen) noexcept
{
  if (targetUtf8.empty() || targetUtf8.size() + 6 >= outCap) {
    return false;
  }
  // Reject UNC/device-like paths that need special handling
  if (targetUtf8.size() > 1 && (targetUtf8[1] == '\\' || targetUtf8[1] == '/')) {
    return false;
  }
  std::size_t len = targetUtf8.size();
  if (!origEndsWithSlash && len > 3 &&
      (targetUtf8[len - 1] == '\\' || targetUtf8[len - 1] == '/')) {
    --len;
  }
  outW[0] = L'\\';
  outW[1] = L'?';
  outW[2] = L'?';
  outW[3] = L'\\';
  for (std::size_t i = 0; i < len; ++i) {
    const unsigned char c = static_cast<unsigned char>(targetUtf8[i]);
    if (c == 0 || c > 0x7F) {
      return false;
    }
    outW[4 + i] = (c == '/') ? L'\\' : static_cast<wchar_t>(c);
  }
  outWlen       = 4 + len;
  outW[outWlen] = L'\0';
  return true;
}

// Lock-free per-generation root prefix filter: lets Nt* hooks skip SHM locks and
// allocations for paths provably outside every mapped VFS subtree.
// Conservatively returns true (fallback to tree lookup) on non-ASCII, 8.3 '~', or '..' paths.
class VfsRootFilter
{
public:
  struct Snapshot
  {
    std::uint64_t gen            = 0;
    std::uint64_t structureEpoch = 0;
    std::uint32_t driveMask      = 0;
    bool hasNonAsciiRoot         = false;
    std::vector<std::wstring> rootsLower;  // e.g. L"e:\\...\\game" (no trailing \)
  };

  static VfsRootFilter& instance()
  {
    static VfsRootFilter inst;
    return inst;
  }

  static bool isDeviceNtPath(const UNICODE_STRING* objName) noexcept
  {
    if (!objName || !objName->Buffer) {
      return false;
    }
    const std::size_t wlen = objName->Length / sizeof(WCHAR);
    const wchar_t* buf     = objName->Buffer;
    return wlen >= 8 && buf[0] == L'\\' && toLowerAsciiW(buf[1]) == L'd' &&
           toLowerAsciiW(buf[2]) == L'e' && toLowerAsciiW(buf[3]) == L'v' &&
           toLowerAsciiW(buf[4]) == L'i' && toLowerAsciiW(buf[5]) == L'c' &&
           toLowerAsciiW(buf[6]) == L'e' && buf[7] == L'\\';
  }

  void ensureInitialized(const HookContext::ConstPtr& ctx, std::uint64_t structureEpoch)
  {
    if (isFastRuntimeDisabled()) {
      return;
    }
    const std::uint64_t gen = HookContext::generation();
    {
      std::shared_lock lk(m_snapMutex);
      if (m_snap && m_snap->gen == gen && m_snap->structureEpoch == structureEpoch) {
        return;
      }
    }
    auto next            = std::make_shared<Snapshot>();
    next->gen            = gen;
    next->structureEpoch = structureEpoch;
    collectMappedRoots(ctx->redirectionTable().get(), L"", *next);
    std::unique_lock lk(m_snapMutex);
    if (m_snap && m_snap->gen == gen && m_snap->structureEpoch == structureEpoch) {
      return;
    }
    m_snap = std::move(next);
  }

  // Returns false ONLY when ntPath is provably outside every mapped VFS root and not
  // an ancestor of any mapped VFS root for the given (generation, structureEpoch).
  bool couldMatchNtPath(const UNICODE_STRING* objName,
                        std::uint64_t structureEpoch) const noexcept
  {
    if (isFastRuntimeDisabled() || !objName || !objName->Buffer) {
      return true;
    }
    if (isDeviceNtPath(objName)) {
      return false;
    }
    std::shared_ptr<const Snapshot> s;
    {
      std::shared_lock lk(m_snapMutex);
      s = m_snap;
    }
    if (!s || s->gen != HookContext::generation() ||
        s->structureEpoch != structureEpoch || s->rootsLower.empty() ||
        s->hasNonAsciiRoot) {
      return true;
    }
    const std::size_t wlen = objName->Length / sizeof(WCHAR);
    const wchar_t* buf     = objName->Buffer;
    if (wlen < 6 ||
        !(buf[0] == L'\\' && buf[1] == L'?' && buf[2] == L'?' && buf[3] == L'\\') ||
        buf[5] != L':') {
      return true;
    }
    const wchar_t dl = toLowerAsciiW(buf[4]);
    if (dl < L'a' || dl > L'z') {
      return true;
    }
    if ((s->driveMask & (1u << static_cast<unsigned>(dl - L'a'))) == 0) {
      return false;
    }
    const wchar_t* p = buf + 4;
    std::size_t n    = wlen - 4;
    while (n > 0 && p[n - 1] == L'\0') {
      --n;
    }
    // Conservatively bail on "..", 8.3 short names ('~'), or non-ASCII characters.
    for (std::size_t i = 0; i < n; ++i) {
      const wchar_t ch = p[i];
      if (ch > 0x7F || ch == L'~') {
        return true;
      }
      if (ch == L'.' && i + 1 < n && p[i + 1] == L'.') {
        return true;
      }
    }
    for (const auto& root : s->rootsLower) {
      std::size_t pi = 0;
      std::size_t ri = 0;
      bool mismatch  = false;
      while (pi < n && ri < root.size()) {
        wchar_t pc = p[pi];
        if (pc == L'/') {
          pc = L'\\';
        }
        if (pc == L'\\' && pi > 0 && (p[pi - 1] == L'\\' || p[pi - 1] == L'/')) {
          ++pi;
          continue;
        }
        if (toLowerAsciiW(pc) != root[ri]) {
          mismatch = true;
          break;
        }
        ++pi;
        ++ri;
      }
      if (mismatch) {
        continue;
      }
      if (ri == root.size()) {
        if (pi == n || p[pi] == L'\\' || p[pi] == L'/') {
          return true;  // equal to or under root
        }
      } else {
        // pi == n: path ended before root; check if path is a strict ancestor of root
        if (root[ri] == L'\\' || (ri > 0 && root[ri - 1] == L'\\')) {
          return true;
        }
      }
    }
    return false;
  }

private:
  static void collectMappedRoots(const RedirectionTree::NodeT* node,
                                 const std::wstring& curPath, Snapshot& out)
  {
    if (!node) {
      return;
    }
    for (auto it = node->filesBegin(); it != node->filesEnd(); ++it) {
      const RedirectionTree::NodeT* child = it->second.get().get();
      if (!child) {
        continue;
      }
      const std::string& nm = it->second->name();
      std::wstring wnm = shared::string_cast<std::wstring>(nm, shared::CodePage::UTF8);
      for (auto& ch : wnm) {
        if (ch > 0x7F) {
          out.hasNonAsciiRoot = true;
        }
        if (ch == L'/')
          ch = L'\\';
        ch = toLowerAsciiW(ch);
      }
      std::wstring nextPath = curPath.empty() ? wnm : (curPath + L"\\" + wnm);
      if (child->isDirectory() && !child->hasFlag(shared::FLAG_CREATETARGET) &&
          child->data().linkTarget.empty() && child->numNodes() == 1) {
        collectMappedRoots(child, nextPath, out);
      } else {
        while (nextPath.size() > 2 && nextPath.back() == L'\\') {
          nextPath.pop_back();
        }
        if (nextPath.size() >= 2 && nextPath[1] == L':' && nextPath[0] >= L'a' &&
            nextPath[0] <= L'z') {
          out.driveMask |= (1u << static_cast<unsigned>(nextPath[0] - L'a'));
        }
        out.rootsLower.push_back(std::move(nextPath));
      }
    }
  }

  mutable std::shared_mutex m_snapMutex;
  std::shared_ptr<const Snapshot> m_snap;
};

// Physical snapshot of mapped destination roots (e.g. Data\) so negative loose-file
// probes that miss the VFS tree can return NOT_FOUND without kernel syscalls.
// Synchronized across processes via TreeMeta::physRootEpoch; skips roots with reparse
// points or non-ASCII paths conservatively.
class PhysicalRootCache
{
public:
  struct RootEntry
  {
    std::string prefixLower;  // e.g. "e:\\...\\game\\data\\"
    TransparentStringSet relEntriesLower;
    std::atomic<bool> dirty{false};

    RootEntry() = default;
    RootEntry(RootEntry&& o) noexcept
        : prefixLower(std::move(o.prefixLower)),
          relEntriesLower(std::move(o.relEntriesLower)),
          dirty(o.dirty.load(std::memory_order_relaxed))
    {}
  };

  static PhysicalRootCache& instance()
  {
    static PhysicalRootCache inst;
    return inst;
  }

  void ensureInitialized(const HookContext::ConstPtr& ctx)
  {
    if (isFastRuntimeDisabled()) {
      return;
    }
    const std::uint64_t gen   = HookContext::generation();
    const std::uint64_t epoch = ctx->redirectionTable().physRootEpoch();
    if (m_initGen.load(std::memory_order_acquire) == gen) {
      if (m_initEpoch.load(std::memory_order_acquire) != epoch) {
        invalidateAll();
      }
      return;
    }
    // Collect FLAG_CREATETARGET directories under ctx, then scan disk outside m_mutex.
    std::vector<std::wstring> targetRoots;
    collectCreateTargets(ctx->redirectionTable().get(), L"", targetRoots);

    std::vector<RootEntry> builtRoots;
    {
      FunctionGroupLock hookGuard(MutExHookGroup::ALL_GROUPS);
      for (const auto& rootW : targetRoots) {
        std::wstring cleanW = rootW;
        while (cleanW.size() > 3 &&
               (cleanW.back() == L'\\' || cleanW.back() == L'/')) {
          cleanW.pop_back();
        }
        const DWORD rootAttr = ::GetFileAttributesW(cleanW.c_str());
        if (rootAttr == INVALID_FILE_ATTRIBUTES ||
            (rootAttr & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (rootAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
          continue;
        }
        std::string rootU8 = wideToUtf8FastRuntime(cleanW.c_str(), cleanW.size());
        if (rootU8.empty() || !isPureAscii(rootU8)) {
          continue;
        }
        RootEntry entry;
        entry.prefixLower = toLowerAsciiString(rootU8);
        if (entry.prefixLower.back() != '\\') {
          entry.prefixLower.push_back('\\');
        }
        bool abortScan = false;
        scanPhysicalDir(cleanW, "", entry.relEntriesLower, abortScan, 4096);
        if (!abortScan) {
          if (auto log = spdlog::get("usvfs")) {
            log->info("fast runtime: physical root snapshot '{}' ({} entries)",
                      entry.prefixLower, entry.relEntriesLower.size());
          }
          builtRoots.push_back(std::move(entry));
        }
      }
    }

    std::unique_lock lk(m_mutex);
    if (m_initGen.load(std::memory_order_relaxed) == gen) {
      return;
    }
    m_roots = std::move(builtRoots);
    // If another process bumped physRootEpoch while we scanned, mark roots dirty.
    if (ctx->redirectionTable().physRootEpoch() != epoch) {
      for (auto& root : m_roots) {
        root.dirty.store(true, std::memory_order_release);
      }
    }
    m_initEpoch.store(epoch, std::memory_order_release);
    m_initGen.store(gen, std::memory_order_release);
  }

  // Returns true iff canonicalPathUtf8 is strictly inside a tracked non-dirty physical
  // root AND does not physically exist on disk.
  // Also sets parentPhysicallyExists if the parent dir exists physically.
  bool isKnownAbsent(const HookContext::ConstPtr& ctx, std::string_view canonicalPathUtf8,
                     bool& parentPhysicallyExists)
  {
    parentPhysicallyExists = false;
    if (isFastRuntimeDisabled() || canonicalPathUtf8.empty() ||
        !isPureAscii(canonicalPathUtf8)) {
      return false;
    }
    // Reject 8.3 short names conservatively
    if (canonicalPathUtf8.find('~') != std::string_view::npos) {
      return false;
    }
    ensureInitialized(ctx);
    const std::uint64_t epoch = ctx->redirectionTable().physRootEpoch();
    if (m_initEpoch.load(std::memory_order_acquire) != epoch) {
      invalidateAll();
      return false;
    }
    std::shared_lock lk(m_mutex);
    if (m_roots.empty()) {
      return false;
    }
    char stackBuf[1024];
    std::string heapLower;
    std::string_view lower;
    if (canonicalPathUtf8.size() < sizeof(stackBuf)) {
      std::size_t n = canonicalPathUtf8.size();
      for (std::size_t i = 0; i < n; ++i) {
        stackBuf[i] = static_cast<char>(
            toLowerAsciiByte(static_cast<unsigned char>(canonicalPathUtf8[i])));
      }
      while (n > 3 && stackBuf[n - 1] == '\\') {
        --n;
      }
      lower = std::string_view(stackBuf, n);
    } else {
      heapLower = toLowerAsciiString(canonicalPathUtf8);
      while (heapLower.size() > 3 && heapLower.back() == '\\') {
        heapLower.pop_back();
      }
      lower = heapLower;
    }
    for (const auto& root : m_roots) {
      if (root.dirty.load(std::memory_order_acquire)) {
        continue;
      }
      if (lower.size() <= root.prefixLower.size()) {
        continue;
      }
      if (std::memcmp(lower.data(), root.prefixLower.data(), root.prefixLower.size()) !=
          0) {
        continue;
      }
      const std::string_view rel = lower.substr(root.prefixLower.size());
      if (root.relEntriesLower.find(rel) != root.relEntriesLower.end()) {
        return false;  // physically exists!
      }
      const std::size_t slash = rel.rfind('\\');
      if (slash == std::string_view::npos) {
        parentPhysicallyExists = true;  // direct child of root (e.g. Data\foo)
      } else {
        const std::string_view parentRel = rel.substr(0, slash);
        parentPhysicallyExists =
            (root.relEntriesLower.find(parentRel) != root.relEntriesLower.end());
      }
      return true;
    }
    return false;
  }

  void invalidateIfUnder(const wchar_t* pathW)
  {
    if (!pathW || !pathW[0] || m_initGen.load(std::memory_order_acquire) == 0) {
      return;
    }
    std::wstring tmpW;
    std::string tmpU8;
    if (!fastCanonicalizePathW(pathW, tmpW, tmpU8)) {
      invalidateAll();
      return;
    }
    invalidateIfUnderUtf8(tmpU8);
  }

  void invalidateIfUnderUtf8(std::string_view pathU8)
  {
    if (pathU8.empty() || m_initGen.load(std::memory_order_acquire) == 0) {
      return;
    }
    std::shared_lock lk(m_mutex);
    if (m_roots.empty()) {
      return;
    }
    std::string lower = toLowerAsciiString(pathU8);
    for (auto& root : m_roots) {
      if (root.dirty.load(std::memory_order_relaxed)) {
        continue;
      }
      if (lower.size() >= root.prefixLower.size() &&
          std::memcmp(lower.data(), root.prefixLower.data(), root.prefixLower.size()) ==
              0) {
        root.dirty.store(true, std::memory_order_release);
      }
    }
  }

  void invalidateAll()
  {
    if (m_initGen.load(std::memory_order_acquire) == 0) {
      return;
    }
    std::shared_lock lk(m_mutex);
    for (auto& root : m_roots) {
      root.dirty.store(true, std::memory_order_release);
    }
  }

private:
  static void collectCreateTargets(const RedirectionTree::NodeT* node,
                                   const std::wstring& curPath,
                                   std::vector<std::wstring>& out)
  {
    if (!node) {
      return;
    }
    if (node->hasFlag(shared::FLAG_CREATETARGET) && !curPath.empty()) {
      out.push_back(curPath);
      return;  // don't recurse below a create target
    }
    for (auto it = node->filesBegin(); it != node->filesEnd(); ++it) {
      const RedirectionTree::NodeT* child = it->second.get().get();
      if (!child || !child->isDirectory()) {
        continue;
      }
      const std::string& nm = it->second->name();
      std::wstring wnm = shared::string_cast<std::wstring>(nm, shared::CodePage::UTF8);
      std::wstring nextPath = curPath.empty() ? wnm : (curPath + L"\\" + wnm);
      collectCreateTargets(child, nextPath, out);
    }
  }

  static void scanPhysicalDir(const std::wstring& dirW, const std::string& relPrefix,
                              TransparentStringSet& out, bool& abortScan,
                              std::size_t maxEntries, int depth = 0)
  {
    if (abortScan || depth > 32) {
      abortScan = true;
      return;
    }
    std::wstring pat = dirW + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd,
                                  FindExSearchNameMatch, nullptr,
                                  FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_FILE_NOT_FOUND) {
        abortScan = true;
      }
      return;
    }
    do {
      const wchar_t* fn = fd.cFileName;
      if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
        continue;
      }
      // Bail on symlinks/junctions so external targets (e.g. RootBuilder) are never hidden.
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        abortScan = true;
        break;
      }
      if (out.size() >= maxEntries) {
        abortScan = true;
        break;
      }
      std::string nameU8 = wideToUtf8FastRuntime(fn, ::wcslen(fn));
      if (!isPureAscii(nameU8)) {
        abortScan = true;
        break;
      }
      std::string nameLower = toLowerAsciiString(nameU8);
      std::string rel       = relPrefix.empty() ? nameLower : (relPrefix + "\\" + nameLower);
      out.insert(rel);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        scanPhysicalDir(dirW + L"\\" + fn, rel, out, abortScan, maxEntries, depth + 1);
      }
    } while (!abortScan && ::FindNextFileW(h, &fd));
    if (!abortScan && ::GetLastError() != ERROR_NO_MORE_FILES) {
      abortScan = true;
    }
    ::FindClose(h);
  }

  mutable std::shared_mutex m_mutex;
  std::atomic<std::uint64_t> m_initGen{0};
  std::atomic<std::uint64_t> m_initEpoch{0};
  std::vector<RootEntry> m_roots;
};

// Exact Win32-compatible read-through INI cache for GetPrivateProfileStringA/W.
// Synchronized across processes via TreeMeta::iniEpoch and invalidated on any write/move/copy/delete.
class FastIniCache
{
public:
  struct ParsedIni
  {
    bool exists = false;
    bool bypass = false;
    // sectionLower -> (keyLower -> valueBytes)
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
        sections;
  };

  static FastIniCache& instance()
  {
    static FastIniCache inst;
    return inst;
  }

  static bool isAbsDrivePathA(LPCSTR p) noexcept
  {
    if (!p) {
      return false;
    }
    return ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
           p[1] == ':' && (p[2] == '\\' || p[2] == '/');
  }

  static bool isAbsDrivePathW(LPCWSTR p) noexcept
  {
    if (!p) {
      return false;
    }
    return ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) &&
           p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
  }

  void syncEpoch(std::uint64_t gen, std::uint64_t shmIniEpoch)
  {
    if (m_cachedGen.load(std::memory_order_acquire) == gen &&
        m_cachedEpoch.load(std::memory_order_acquire) == shmIniEpoch) {
      return;
    }
    std::unique_lock lk(m_mutex);
    if (m_cachedGen.load(std::memory_order_relaxed) != gen ||
        m_cachedEpoch.load(std::memory_order_relaxed) != shmIniEpoch) {
      m_files.clear();
      m_rerouteCache.clear();
      m_entryCount.store(0, std::memory_order_release);
      m_localClearSeq.fetch_add(1, std::memory_order_release);
      m_cachedGen.store(gen, std::memory_order_release);
      m_cachedEpoch.store(shmIniEpoch, std::memory_order_release);
    }
  }

  void invalidateAll()
  {
    std::unique_lock lk(m_mutex);
    m_files.clear();
    m_rerouteCache.clear();
    m_entryCount.store(0, std::memory_order_release);
    m_localClearSeq.fetch_add(1, std::memory_order_release);
  }

  void invalidatePath(const wchar_t* pathW)
  {
    if (!pathW || !pathW[0]) {
      return;
    }
    if (m_entryCount.load(std::memory_order_acquire) == 0) {
      m_localClearSeq.fetch_add(1, std::memory_order_release);
      return;
    }
    std::unique_lock lk(m_mutex);
    m_files.clear();
    m_rerouteCache.clear();
    m_entryCount.store(0, std::memory_order_release);
    m_localClearSeq.fetch_add(1, std::memory_order_release);
  }

  // Returns true if answered from cache (result written to outLen), false to fall back to Win32.
  bool queryA(const std::wstring& reroutedPathW, LPCSTR lpAppName, LPCSTR lpKeyName,
              LPCSTR lpDefault, LPSTR lpReturnedString, DWORD nSize, DWORD& outLen)
  {
    if (isFastRuntimeDisabled() || !lpAppName || !lpKeyName || !lpReturnedString ||
        nSize == 0) {
      return false;
    }
    if (!isAsciiStr(lpAppName) || !isAsciiStr(lpKeyName)) {
      return false;
    }
    const std::wstring keyPath = toLowerWideString(reroutedPathW);
    if (keyPath.empty()) {
      return false;
    }

    auto parsed = getOrLoad(reroutedPathW, keyPath);
    if (!parsed || parsed->bypass) {
      return false;
    }

    std::string secLower = trimAndLower(lpAppName);
    std::string keyLower = trimAndLower(lpKeyName);
    std::string_view val;
    bool found = false;
    if (parsed->exists) {
      auto sit = parsed->sections.find(secLower);
      if (sit != parsed->sections.end()) {
        auto kit = sit->second.find(keyLower);
        if (kit != sit->second.end()) {
          val   = kit->second;
          found = true;
        }
      }
    }

    std::string defBuf;
    if (!found) {
      if (lpDefault) {
        defBuf = lpDefault;
        while (!defBuf.empty() && defBuf.back() == ' ') {
          defBuf.pop_back();
        }
      }
      val = defBuf;
    }

    const std::size_t maxCopy = static_cast<std::size_t>(nSize - 1);
    const std::size_t toCopy  = std::min(val.size(), maxCopy);
    if (toCopy > 0) {
      std::memcpy(lpReturnedString, val.data(), toCopy);
    }
    lpReturnedString[toCopy] = '\0';
    outLen                   = static_cast<DWORD>(toCopy);
    if (!parsed->exists) {
      ::SetLastError(ERROR_FILE_NOT_FOUND);
    }
    return true;
  }

  bool queryW(const std::wstring& reroutedPathW, LPCWSTR lpAppName, LPCWSTR lpKeyName,
              LPCWSTR lpDefault, LPWSTR lpReturnedString, DWORD nSize, DWORD& outLen)
  {
    if (isFastRuntimeDisabled() || !lpAppName || !lpKeyName || !lpReturnedString ||
        nSize == 0) {
      return false;
    }
    std::string appA, keyA;
    if (!wideToAsciiOnly(lpAppName, appA) || !wideToAsciiOnly(lpKeyName, keyA)) {
      return false;
    }
    const std::wstring keyPath = toLowerWideString(reroutedPathW);
    if (keyPath.empty()) {
      return false;
    }
    auto parsed = getOrLoad(reroutedPathW, keyPath);
    if (!parsed || parsed->bypass) {
      return false;
    }

    std::string secLower = trimAndLower(appA.c_str());
    std::string keyLower = trimAndLower(keyA.c_str());
    bool found           = false;
    std::wstring valW;
    if (parsed->exists) {
      auto sit = parsed->sections.find(secLower);
      if (sit != parsed->sections.end()) {
        auto kit = sit->second.find(keyLower);
        if (kit != sit->second.end()) {
          const std::string& raw = kit->second;
          if (!raw.empty()) {
            int wn = ::MultiByteToWideChar(CP_ACP, 0, raw.data(),
                                           static_cast<int>(raw.size()), nullptr, 0);
            if (wn > 0) {
              valW.resize(static_cast<std::size_t>(wn));
              ::MultiByteToWideChar(CP_ACP, 0, raw.data(),
                                    static_cast<int>(raw.size()), valW.data(), wn);
            }
          }
          found = true;
        }
      }
    }
    if (!found && lpDefault) {
      valW = lpDefault;
      while (!valW.empty() && valW.back() == L' ') {
        valW.pop_back();
      }
    }

    const std::size_t maxCopy = static_cast<std::size_t>(nSize - 1);
    const std::size_t toCopy  = std::min(valW.size(), maxCopy);
    if (toCopy > 0) {
      std::memcpy(lpReturnedString, valW.data(), toCopy * sizeof(wchar_t));
    }
    lpReturnedString[toCopy] = L'\0';
    outLen                   = static_cast<DWORD>(toCopy);
    if (!parsed->exists) {
      ::SetLastError(ERROR_FILE_NOT_FOUND);
    }
    return true;
  }

  bool lookupReroute(const std::wstring& inputPath, std::wstring& outRerouted)
  {
    if (isFastRuntimeDisabled()) {
      return false;
    }
    std::shared_lock lk(m_mutex);
    auto it = m_rerouteCache.find(inputPath);
    if (it != m_rerouteCache.end()) {
      outRerouted = it->second;
      return true;
    }
    return false;
  }

  void storeReroute(const std::wstring& inputPath, const std::wstring& rerouted)
  {
    if (isFastRuntimeDisabled()) {
      return;
    }
    std::unique_lock lk(m_mutex);
    if (m_rerouteCache.size() > 512) {
      m_rerouteCache.clear();
    }
    m_rerouteCache.emplace(inputPath, rerouted);
    m_entryCount.fetch_add(1, std::memory_order_release);
  }

private:
  static bool isAsciiStr(const char* s) noexcept
  {
    for (; *s; ++s) {
      if (static_cast<unsigned char>(*s) >= 0x80) {
        return false;
      }
    }
    return true;
  }

  static bool wideToAsciiOnly(const wchar_t* s, std::string& out)
  {
    out.clear();
    for (; *s; ++s) {
      if (*s > 0x7F) {
        return false;
      }
      out.push_back(static_cast<char>(*s));
    }
    return true;
  }

  static std::string trimAndLower(std::string_view sv)
  {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
      sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
      sv.remove_suffix(1);
    }
    return toLowerAsciiString(sv);
  }

  static std::string_view trimSpacesTabs(std::string_view sv) noexcept
  {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
      sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
      sv.remove_suffix(1);
    }
    return sv;
  }

  std::shared_ptr<ParsedIni> getOrLoad(const std::wstring& pathW,
                                       const std::wstring& keyPath)
  {
    const std::uint64_t clearSeqBefore = m_localClearSeq.load(std::memory_order_acquire);
    const std::uint64_t epochBefore    = m_cachedEpoch.load(std::memory_order_acquire);
    const std::uint64_t genBefore      = m_cachedGen.load(std::memory_order_acquire);
    {
      std::shared_lock lk(m_mutex);
      auto it = m_files.find(keyPath);
      if (it != m_files.end()) {
        return it->second;
      }
    }

    auto parsed = std::make_shared<ParsedIni>();
    {
      FunctionGroupLock hookGuard(MutExHookGroup::ALL_GROUPS);
      HANDLE h = ::CreateFileW(pathW.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
          parsed->exists = false;
        } else {
          parsed->bypass = true;
        }
      } else {
        LARGE_INTEGER fsz{};
        if (!::GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0 ||
            fsz.QuadPart > 2 * 1024 * 1024) {
          parsed->bypass = true;
        } else {
          parsed->exists = true;
          std::string data(static_cast<std::size_t>(fsz.QuadPart), '\0');
          DWORD totalRead = 0;
          while (totalRead < data.size()) {
            DWORD got = 0;
            if (!::ReadFile(h, data.data() + totalRead,
                            static_cast<DWORD>(data.size() - totalRead), &got,
                            nullptr) ||
                got == 0) {
              break;
            }
            totalRead += got;
          }
          data.resize(totalRead);
          parseIniBuffer(data, *parsed);
        }
        ::CloseHandle(h);
      }
    }

    std::unique_lock lk(m_mutex);
    if (m_localClearSeq.load(std::memory_order_acquire) != clearSeqBefore ||
        m_cachedEpoch.load(std::memory_order_acquire) != epochBefore ||
        m_cachedGen.load(std::memory_order_acquire) != genBefore) {
      // Cache was invalidated while reading disk; return result without caching stale data.
      return parsed;
    }
    if (m_files.size() > 512) {
      m_files.clear();
    }
    auto [it, inserted] = m_files.emplace(keyPath, parsed);
    m_entryCount.fetch_add(1, std::memory_order_release);
    return it->second;
  }

  static void parseIniBuffer(const std::string& data, ParsedIni& out)
  {
    // Bypass UTF-16 BOM or UTF-8 BOM or embedded NUL bytes
    if (data.size() >= 2 &&
        ((static_cast<unsigned char>(data[0]) == 0xFF &&
          static_cast<unsigned char>(data[1]) == 0xFE) ||
         (static_cast<unsigned char>(data[0]) == 0xFE &&
          static_cast<unsigned char>(data[1]) == 0xFF))) {
      out.bypass = true;
      return;
    }
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF) {
      out.bypass = true;
      return;
    }

    std::unordered_map<std::string, std::string>* curSection = nullptr;
    std::size_t pos                                          = 0;
    const std::size_t n                                      = data.size();

    while (pos < n) {
      std::size_t eol = pos;
      while (eol < n && data[eol] != '\r' && data[eol] != '\n') {
        if (data[eol] == '\0') {
          out.bypass = true;
          return;
        }
        ++eol;
      }
      std::string_view line(data.data() + pos, eol - pos);
      pos = eol;
      if (pos < n && data[pos] == '\r')
        ++pos;
      if (pos < n && data[pos] == '\n')
        ++pos;

      // Trim leading spaces/tabs
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
      }
      if (line.empty() || line.front() == ';') {
        continue;
      }
      if (line.front() == '[') {
        const std::size_t close = line.find(']', 1);
        if (close != std::string_view::npos) {
          std::string_view secRaw = trimSpacesTabs(line.substr(1, close - 1));
          for (char ch : secRaw) {
            if (static_cast<unsigned char>(ch) >= 0x80) {
              out.bypass = true;
              return;
            }
          }
          std::string secLower = toLowerAsciiString(secRaw);
          // Exact Win32 quirk: only the FIRST [Section] header with a given name is searched.
          auto [sit, inserted] = out.sections.emplace(
              std::move(secLower), std::unordered_map<std::string, std::string>{});
          curSection = inserted ? &sit->second : nullptr;
        }
        continue;
      }
      if (!curSection) {
        continue;
      }
      const std::size_t eq = line.find('=');
      if (eq == std::string_view::npos) {
        continue;
      }
      std::string_view keyRaw = trimSpacesTabs(line.substr(0, eq));
      for (char ch : keyRaw) {
        if (static_cast<unsigned char>(ch) >= 0x80) {
          out.bypass = true;
          return;
        }
      }
      std::string_view valRaw = trimSpacesTabs(line.substr(eq + 1));
      if (valRaw.size() >= 2 &&
          ((valRaw.front() == '"' && valRaw.back() == '"') ||
           (valRaw.front() == '\'' && valRaw.back() == '\''))) {
        valRaw.remove_prefix(1);
        valRaw.remove_suffix(1);
      }
      std::string keyLower = toLowerAsciiString(keyRaw);
      // Exact Win32 quirk: first key occurrence wins.
      curSection->emplace(std::move(keyLower), std::string(valRaw));
    }
  }

  mutable std::shared_mutex m_mutex;
  std::atomic<std::size_t> m_entryCount{0};
  std::atomic<std::uint64_t> m_localClearSeq{0};
  std::atomic<std::uint64_t> m_cachedGen{0};
  std::atomic<std::uint64_t> m_cachedEpoch{0};
  std::unordered_map<std::wstring, std::shared_ptr<ParsedIni>> m_files;
  std::unordered_map<std::wstring, std::wstring> m_rerouteCache;
};

// Tracks any path mutated during the session (write, create, delete, rename, SetFileAttributes)
// so CachedFileStat hits can be served lock-free while m_dirtyCount == 0, and fall back to OS
// syscalls for any path that was mutated. Paired with atomic SHM CachedFileStat::invalidate()
// and TreeMeta::statDirtyEpoch for cross-process invalidation.
class StatDirtyCache
{
public:
  static StatDirtyCache& instance()
  {
    static StatDirtyCache inst;
    return inst;
  }

  void markDirtyUtf8(std::string_view path)
  {
    if (path.empty() || m_overflowAllDirty.load(std::memory_order_acquire)) {
      return;
    }
    std::string key = normalizeKeyUtf8(path);
    if (key.empty()) {
      return;
    }
    std::unique_lock lk(m_mutex);
    if (m_overflowAllDirty.load(std::memory_order_relaxed)) {
      return;
    }
    if (m_dirty.size() >= kMaxDirtyEntries) {
      m_dirty.clear();
      m_overflowAllDirty.store(true, std::memory_order_release);
      m_dirtyCount.fetch_add(1, std::memory_order_release);
      return;
    }
    if (m_dirty.emplace(std::move(key)).second) {
      m_dirtyCount.fetch_add(1, std::memory_order_release);
    }
  }

  void markDirtyW(const wchar_t* path)
  {
    if (!path || !path[0] || m_overflowAllDirty.load(std::memory_order_acquire)) {
      return;
    }
    std::string u8 = wideToUtf8FastRuntime(path, ::wcslen(path));
    markDirtyUtf8(u8);
  }

  bool isDirtyUtf8(std::string_view path) const noexcept
  {
    if (m_overflowAllDirty.load(std::memory_order_acquire)) {
      return true;
    }
    if (m_dirtyCount.load(std::memory_order_acquire) == 0 || path.empty()) {
      return false;
    }
    char stackBuf[1024];
    std::size_t n = 0;
    if (normalizeKeyUtf8Stack(path, stackBuf, sizeof(stackBuf), n)) {
      std::shared_lock lk(m_mutex);
      return m_overflowAllDirty.load(std::memory_order_relaxed) ||
             m_dirty.find(std::string_view(stackBuf, n)) != m_dirty.end();
    }
    std::string key = normalizeKeyUtf8(path);
    std::shared_lock lk(m_mutex);
    return m_overflowAllDirty.load(std::memory_order_relaxed) ||
           m_dirty.find(std::string_view(key)) != m_dirty.end();
  }

  bool isDirtyW(const wchar_t* path) const noexcept
  {
    if (m_overflowAllDirty.load(std::memory_order_acquire)) {
      return true;
    }
    if (m_dirtyCount.load(std::memory_order_acquire) == 0 || !path || !path[0]) {
      return false;
    }
    char stackBuf[1024];
    std::size_t n = 0;
    if (normalizeKeyWStack(path, stackBuf, sizeof(stackBuf), n)) {
      std::shared_lock lk(m_mutex);
      return m_overflowAllDirty.load(std::memory_order_relaxed) ||
             m_dirty.find(std::string_view(stackBuf, n)) != m_dirty.end();
    }
    std::string u8 = wideToUtf8FastRuntime(path, ::wcslen(path));
    return isDirtyUtf8(u8);
  }

private:
  static bool normalizeKeyUtf8Stack(std::string_view p, char* out, std::size_t cap,
                                    std::size_t& outLen) noexcept
  {
    if (p.size() >= 4 &&
        ((p[0] == '\\' && p[1] == '?' && p[2] == '?' && p[3] == '\\') ||
         (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\'))) {
      p.remove_prefix(4);
    }
    while (p.size() > 3 && (p.back() == '\\' || p.back() == '/')) {
      p.remove_suffix(1);
    }
    if (p.empty() || p.size() >= cap) {
      return false;
    }
    std::size_t o = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
      unsigned char c = static_cast<unsigned char>(p[i]);
      if (c == '/')
        c = '\\';
      if (c == '\\' && o > 0 && out[o - 1] == '\\')
        continue;
      out[o++] = static_cast<char>(toLowerAsciiByte(c));
    }
    while (o > 3 && out[o - 1] == '\\')
      --o;
    outLen = o;
    return o > 0;
  }

  static bool normalizeKeyWStack(const wchar_t* p, char* out, std::size_t cap,
                                 std::size_t& outLen) noexcept
  {
    if (!p)
      return false;
    if ((p[0] == L'\\' && p[1] == L'?' && p[2] == L'?' && p[3] == L'\\') ||
        (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\')) {
      p += 4;
    }
    std::size_t o = 0;
    for (; *p; ++p) {
      wchar_t c = *p;
      if (c > 0x7F)
        return false;
      if (c == L'/')
        c = L'\\';
      if (c == L'\\' && o > 0 && out[o - 1] == '\\')
        continue;
      if (o + 1 >= cap)
        return false;
      out[o++] = static_cast<char>(toLowerAsciiByte(static_cast<unsigned char>(c)));
    }
    while (o > 3 && out[o - 1] == '\\')
      --o;
    outLen = o;
    return o > 0;
  }

  static std::string normalizeKeyUtf8(std::string_view p)
  {
    if (p.size() >= 4 &&
        ((p[0] == '\\' && p[1] == '?' && p[2] == '?' && p[3] == '\\') ||
         (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\'))) {
      p.remove_prefix(4);
    }
    std::string out;
    out.reserve(p.size());
    for (char ch : p) {
      unsigned char c = static_cast<unsigned char>(ch);
      if (c == '/')
        c = '\\';
      if (c == '\\' && !out.empty() && out.back() == '\\')
        continue;
      out.push_back(static_cast<char>(toLowerAsciiByte(c)));
    }
    while (out.size() > 3 && out.back() == '\\')
      out.pop_back();
    return out;
  }

  static constexpr std::size_t kMaxDirtyEntries = 32768;
  mutable std::shared_mutex m_mutex;
  std::atomic<std::uint64_t> m_dirtyCount{0};
  std::atomic<bool> m_overflowAllDirty{false};
  TransparentStringSet m_dirty;
};

// Prefix-free index of physical source roots mapped into the VFS (e.g. mod folders).
// Used when a process mutates a non-rerouted physical path so writes directly into a
// mapped mod source folder bump TreeMeta::physicalWriteStatEpoch without invalidating
// stat caches on unrelated writes (game saves, logs, temp files).
class MappedSourceRootFilter
{
public:
  struct Snapshot
  {
    std::uint64_t gen            = 0;
    std::uint64_t structureEpoch = 0;
    std::uint32_t driveMask      = 0;
    bool hasNonAsciiRoot         = false;
    std::vector<std::string> rootsLower;  // sorted, prefix-free, each ends with '\'
  };

  static MappedSourceRootFilter& instance()
  {
    static MappedSourceRootFilter inst;
    return inst;
  }

  bool couldBeMappedSource(const HookContext* ctx, const wchar_t* physicalPathW)
  {
    if (!ctx || !physicalPathW || !physicalPathW[0]) {
      return false;
    }
    const std::uint64_t gen            = HookContext::generation();
    const std::uint64_t structureEpoch = ctx->redirectionTable().structureEpoch();
    std::shared_ptr<const Snapshot> snap;
    {
      std::shared_lock lk(m_mutex);
      if (m_snap && m_snap->gen == gen && m_snap->structureEpoch == structureEpoch) {
        snap = m_snap;
      }
    }
    if (!snap) {
      auto built            = std::make_shared<Snapshot>();
      built->gen            = gen;
      built->structureEpoch = structureEpoch;
      collectSourceDirs(ctx->redirectionTable().get(), *built);
      finalizeRoots(*built);
      std::unique_lock lk(m_mutex);
      if (m_snap && m_snap->gen == gen && m_snap->structureEpoch == structureEpoch) {
        snap = m_snap;
      } else {
        m_snap = built;
        snap   = std::move(built);
      }
    }
    if (snap->hasNonAsciiRoot) {
      return true;
    }
    if (snap->rootsLower.empty()) {
      return false;
    }
    std::wstring canonW;
    std::string canonU8;
    if (!fastCanonicalizePathW(physicalPathW, canonW, canonU8) ||
        !isPureAscii(canonU8) || canonU8.size() < 3) {
      return true;
    }
    const unsigned char d = toLowerAsciiByte(static_cast<unsigned char>(canonU8[0]));
    if (d < 'a' || d > 'z') {
      return true;
    }
    if ((snap->driveMask & (1u << static_cast<unsigned>(d - 'a'))) == 0) {
      return false;
    }
    std::string lower = toLowerAsciiString(canonU8);
    if (lower.back() != '\\') {
      lower.push_back('\\');
    }
    auto it = std::upper_bound(snap->rootsLower.begin(), snap->rootsLower.end(), lower);
    if (it != snap->rootsLower.begin()) {
      --it;
      if (lower.size() >= it->size() &&
          std::memcmp(lower.data(), it->data(), it->size()) == 0) {
        return true;
      }
    }
    return false;
  }

private:
  static void collectSourceDirs(const RedirectionTree::NodeT* node, Snapshot& out)
  {
    if (!node) {
      return;
    }
    const auto& lt = node->data().linkTarget;
    if (!lt.empty()) {
      std::string_view sv(lt.c_str(), lt.size());
      if (!isPureAscii(sv)) {
        out.hasNonAsciiRoot = true;
        return;
      }
      if (!node->isDirectory()) {
        const std::size_t slash = sv.find_last_of("\\/");
        if (slash != std::string_view::npos) {
          sv = sv.substr(0, slash + 1);
        }
      }
      if (!sv.empty()) {
        std::string dirLower;
        dirLower.reserve(sv.size() + 1);
        for (char ch : sv) {
          unsigned char c = static_cast<unsigned char>(ch);
          if (c == '/')
            c = '\\';
          if (c == '\\' && !dirLower.empty() && dirLower.back() == '\\')
            continue;
          dirLower.push_back(static_cast<char>(toLowerAsciiByte(c)));
        }
        if (!dirLower.empty() && dirLower.back() != '\\') {
          dirLower.push_back('\\');
        }
        if (dirLower.size() >= 3 && dirLower[1] == ':') {
          out.rootsLower.push_back(std::move(dirLower));
        }
      }
    }
    for (auto it = node->filesBegin(); it != node->filesEnd(); ++it) {
      const RedirectionTree::NodeT* child = it->second.get().get();
      if (child) {
        collectSourceDirs(child, out);
        if (out.hasNonAsciiRoot) {
          return;
        }
      }
    }
  }

  static void finalizeRoots(Snapshot& out)
  {
    if (out.hasNonAsciiRoot || out.rootsLower.empty()) {
      return;
    }
    std::sort(out.rootsLower.begin(), out.rootsLower.end());
    std::vector<std::string> minimal;
    minimal.reserve(out.rootsLower.size());
    for (auto& r : out.rootsLower) {
      if (!minimal.empty()) {
        const std::string& prev = minimal.back();
        if (r.size() >= prev.size() &&
            std::memcmp(r.data(), prev.data(), prev.size()) == 0) {
          continue;
        }
      }
      if (r.size() >= 2 && r[0] >= 'a' && r[0] <= 'z' && r[1] == ':') {
        out.driveMask |= (1u << static_cast<unsigned>(r[0] - 'a'));
      }
      minimal.push_back(std::move(r));
    }
    out.rootsLower = std::move(minimal);
  }

  mutable std::shared_mutex m_mutex;
  std::shared_ptr<const Snapshot> m_snap;
};

// Cross-process + process-local cache invalidation helper for any mutating file/dir operation.
inline void notifyPathMutated(const HookContext* ctx,
                              std::string_view virtualPathUtf8,
                              const wchar_t* physicalPathW, bool wasRerouted,
                              bool invalidateIni = true)
{
  if (!virtualPathUtf8.empty()) {
    StatDirtyCache::instance().markDirtyUtf8(virtualPathUtf8);
    if (ctx) {
      if (auto node = ctx->redirectionTable()->findNodeView(virtualPathUtf8)) {
        node->mutableData().stat.invalidate();
      }
    }
  }
  if (physicalPathW && physicalPathW[0]) {
    StatDirtyCache::instance().markDirtyW(physicalPathW);
    if (invalidateIni) {
      FastIniCache::instance().invalidatePath(physicalPathW);
    }
  }
  if (ctx) {
    ctx->redirectionTable().bumpStatDirtyEpoch();
    if (invalidateIni) {
      ctx->redirectionTable().bumpIniEpoch();
    }
    if (!wasRerouted) {
      if (!virtualPathUtf8.empty()) {
        PhysicalRootCache::instance().invalidateIfUnderUtf8(virtualPathUtf8);
      } else if (physicalPathW && physicalPathW[0]) {
        PhysicalRootCache::instance().invalidateIfUnder(physicalPathW);
      }
      ctx->redirectionTable().bumpPhysRootEpoch();
      if (physicalPathW && physicalPathW[0] &&
          MappedSourceRootFilter::instance().couldBeMappedSource(ctx, physicalPathW)) {
        ctx->redirectionTable().bumpPhysicalWriteStatEpoch();
      }
    }
  } else if (!wasRerouted && physicalPathW && physicalPathW[0]) {
    PhysicalRootCache::instance().invalidateIfUnder(physicalPathW);
  }
}

inline void fillFileBasicInfo(const CachedFileStat& st,
                              FILE_BASIC_INFORMATION& out) noexcept
{
  out.CreationTime.QuadPart   = static_cast<LONGLONG>(st.creationTime);
  out.LastAccessTime.QuadPart = static_cast<LONGLONG>(st.lastAccessTime);
  out.LastWriteTime.QuadPart  = static_cast<LONGLONG>(st.lastWriteTime);
  out.ChangeTime.QuadPart     = static_cast<LONGLONG>(st.lastWriteTime);
  out.FileAttributes          = st.attributes;
}

inline void fillFileNetworkOpenInfo(const CachedFileStat& st,
                                    FILE_NETWORK_OPEN_INFORMATION& out) noexcept
{
  out.CreationTime.QuadPart   = static_cast<LONGLONG>(st.creationTime);
  out.LastAccessTime.QuadPart = static_cast<LONGLONG>(st.lastAccessTime);
  out.LastWriteTime.QuadPart  = static_cast<LONGLONG>(st.lastWriteTime);
  out.ChangeTime.QuadPart     = static_cast<LONGLONG>(st.lastWriteTime);
  const bool isDir            = (st.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.EndOfFile.QuadPart      = isDir ? 0 : static_cast<LONGLONG>(st.endOfFile);
  out.AllocationSize.QuadPart =
      isDir ? 0 : static_cast<LONGLONG>((st.endOfFile + 4095ull) & ~4095ull);
  out.FileAttributes = st.attributes;
}

inline void fillWin32FileAttrData(const CachedFileStat& st,
                                  WIN32_FILE_ATTRIBUTE_DATA& out) noexcept
{
  out.dwFileAttributes              = st.attributes;
  out.ftCreationTime.dwLowDateTime  = static_cast<DWORD>(st.creationTime & 0xFFFFFFFFull);
  out.ftCreationTime.dwHighDateTime = static_cast<DWORD>(st.creationTime >> 32);
  out.ftLastAccessTime.dwLowDateTime =
      static_cast<DWORD>(st.lastAccessTime & 0xFFFFFFFFull);
  out.ftLastAccessTime.dwHighDateTime = static_cast<DWORD>(st.lastAccessTime >> 32);
  out.ftLastWriteTime.dwLowDateTime =
      static_cast<DWORD>(st.lastWriteTime & 0xFFFFFFFFull);
  out.ftLastWriteTime.dwHighDateTime = static_cast<DWORD>(st.lastWriteTime >> 32);
  const bool isDir                   = (st.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.nFileSizeHigh = isDir ? 0 : static_cast<DWORD>(st.endOfFile >> 32);
  out.nFileSizeLow  = isDir ? 0 : static_cast<DWORD>(st.endOfFile & 0xFFFFFFFFull);
}

}  // namespace usvfs
