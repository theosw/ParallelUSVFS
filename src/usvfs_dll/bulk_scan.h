/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
FastUSVFS parallel bulk-link additions (C) 2026 FastUSVFS contributors.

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

#include "redirectiontree.h"
#include <stringutils.h>
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace usvfs::bulk
{

inline unsigned char toLowerAscii(unsigned char c) noexcept
{
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline bool iendsWithFast(std::string_view s, std::string_view suffix) noexcept
{
  if (suffix.size() > s.size()) {
    return false;
  }
  const char* a = s.data() + (s.size() - suffix.size());
  const char* b = suffix.data();
  for (std::size_t i = 0; i < suffix.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca == cb) {
      continue;
    }
    if ((ca | cb) >= 0x80) {
      return _strnicmp(a + i, b + i, suffix.size() - i) == 0;
    }
    if (toLowerAscii(ca) != toLowerAscii(cb)) {
      return false;
    }
  }
  return true;
}

inline bool iequalsFast(std::string_view a, std::string_view b) noexcept
{
  if (a.size() != b.size()) {
    return false;
  }
  return iendsWithFast(a, b);
}

inline bool skipSuffixFast(std::string_view nameU8,
                           const std::vector<std::string>& skipSuffixes) noexcept
{
  for (const auto& suf : skipSuffixes) {
    if (iendsWithFast(nameU8, suf)) {
      return true;
    }
  }
  return false;
}

inline bool skipDirFast(std::string_view nameU8,
                        const std::vector<std::string>& skipDirs) noexcept
{
  for (const auto& sd : skipDirs) {
    if (iequalsFast(nameU8, sd)) {
      return true;
    }
  }
  return false;
}

inline std::string wideToUtf8Fast(const wchar_t* s, int len = -1)
{
  if (!s || len == 0) {
    return {};
  }
  const int wlen = (len < 0) ? static_cast<int>(::wcslen(s)) : len;
  if (wlen == 0) {
    return {};
  }
  bool ascii = true;
  for (int i = 0; i < wlen; ++i) {
    if (s[i] > 0x7F) {
      ascii = false;
      break;
    }
  }
  if (ascii) {
    std::string out(static_cast<std::size_t>(wlen), '\0');
    for (int i = 0; i < wlen; ++i) {
      out[static_cast<std::size_t>(i)] = static_cast<char>(s[i]);
    }
    return out;
  }
  const int needed =
      ::WideCharToMultiByte(CP_UTF8, 0, s, wlen, nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, s, wlen, out.data(), needed, nullptr, nullptr);
  return out;
}

inline std::wstring normalizeLowerPathW(std::wstring_view p)
{
  while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) {
    p.remove_suffix(1);
  }
  std::wstring out(p.size(), L'\0');
  for (std::size_t i = 0; i < p.size(); ++i) {
    wchar_t c = p[i];
    if (c == L'/')
      c = L'\\';
    else if (c >= L'A' && c <= L'Z')
      c = static_cast<wchar_t>(c + (L'a' - L'A'));
    out[i] = c;
  }
  return out;
}

inline usvfs::CachedFileStat makeCachedFileStat(const WIN32_FIND_DATAW& fd) noexcept
{
  usvfs::CachedFileStat st{};
  if (fd.dwFileAttributes == 0 ||
      (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return st;
  }
  st.creationTime =
      (static_cast<std::uint64_t>(fd.ftCreationTime.dwHighDateTime) << 32) |
      fd.ftCreationTime.dwLowDateTime;
  st.lastAccessTime =
      (static_cast<std::uint64_t>(fd.ftLastAccessTime.dwHighDateTime) << 32) |
      fd.ftLastAccessTime.dwLowDateTime;
  st.lastWriteTime =
      (static_cast<std::uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
      fd.ftLastWriteTime.dwLowDateTime;
  st.endOfFile = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                     ? 0ull
                     : ((static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) |
                        fd.nFileSizeLow);
  st.attributes = fd.dwFileAttributes;
  st.setValid(true);
  return st;
}

struct ScannedFile
{
  std::string nameU8;
  usvfs::CachedFileStat stat{};
};

struct ScannedDir
{
  std::string nameU8;
  std::string sourcePrefixU8;  // full source path + "\"
  usvfs::CachedFileStat stat{};
  std::vector<ScannedFile> files;
  std::vector<ScannedDir> subdirs;
  bool hasInverseFiles = false;
};

struct ScannedRoot
{
  bool valid       = false;
  bool fromPreScan = false;
  ScannedDir root;
  std::size_t nodeCount   = 0;
  std::size_t stringBytes = 0;
};

struct DirFileId
{
  DWORD volumeSerial = 0;
  DWORD fileIndexHi  = 0;
  DWORD fileIndexLo  = 0;

  bool operator==(const DirFileId& o) const noexcept
  {
    return volumeSerial == o.volumeSerial && fileIndexHi == o.fileIndexHi &&
           fileIndexLo == o.fileIndexLo;
  }
};

inline bool queryDirFileId(const std::wstring& dirPathW, DirFileId& out) noexcept
{
  std::wstring openPath;
  const wchar_t* pathPtr = dirPathW.c_str();
  if (dirPathW.size() >= MAX_PATH &&
      !usvfs::shared::startswith(dirPathW.c_str(), LR"(\\?\)")) {
    openPath.reserve(dirPathW.size() + 4);
    openPath.append(LR"(\\?\)");
    openPath.append(dirPathW);
    pathPtr = openPath.c_str();
  }
  HANDLE h = ::CreateFileW(pathPtr, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  BY_HANDLE_FILE_INFORMATION bhfi{};
  const bool ok = ::GetFileInformationByHandle(h, &bhfi) != 0;
  ::CloseHandle(h);
  if (!ok) {
    return false;
  }
  out.volumeSerial = bhfi.dwVolumeSerialNumber;
  out.fileIndexHi  = bhfi.nFileIndexHigh;
  out.fileIndexLo  = bhfi.nFileIndexLow;
  return true;
}

template <typename InversePred>
inline bool scanDirectoryTreeImpl(const std::wstring& dirPathW,
                                  const std::string& dirPrefixU8,
                                  const std::vector<std::string>& skipDirs,
                                  const std::vector<std::string>& skipSuffixes,
                                  InversePred&& isInverseFile, ScannedDir& out,
                                  std::size_t& nodeCount, std::size_t& stringBytes,
                                  std::vector<DirFileId>& ancestorReparseIds, int depth)
{
  constexpr int kMaxScanDepth = 64;
  out.sourcePrefixU8          = dirPrefixU8;
  ++nodeCount;
  stringBytes += out.nameU8.size() + dirPrefixU8.size();
  if (depth >= kMaxScanDepth) {
    return true;
  }

  std::wstring pattern;
  const bool needPrefix = (dirPathW.size() + 2 >= MAX_PATH) &&
                          !usvfs::shared::startswith(dirPathW.c_str(), LR"(\\?\)");
  pattern.reserve(dirPathW.size() + (needPrefix ? 6 : 2));
  if (needPrefix) {
    pattern.append(LR"(\\?\)");
  }
  pattern.append(dirPathW);
  pattern.append(L"\\*");

  WIN32_FIND_DATAW fd{};
  HANDLE h = ::FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) {
    const DWORD err = ::GetLastError();
    if (err == ERROR_FILE_NOT_FOUND) {
      return true;
    }
    return depth > 0;
  }

  bool ok = true;
  do {
    const wchar_t* fn = fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
        continue;
      }
      std::string nameU8 = wideToUtf8Fast(fn);
      if (skipDirFast(nameU8, skipDirs)) {
        continue;
      }
      std::wstring subPathW;
      subPathW.reserve(dirPathW.size() + 1 + ::wcslen(fn));
      subPathW.append(dirPathW);
      subPathW.push_back(L'\\');
      subPathW.append(fn);

      bool pushedReparseId = false;
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        DirFileId id{};
        if (queryDirFileId(subPathW, id)) {
          bool cycle = false;
          for (const auto& anc : ancestorReparseIds) {
            if (anc == id) {
              cycle = true;
              break;
            }
          }
          if (cycle) {
            continue;
          }
          ancestorReparseIds.push_back(id);
          pushedReparseId = true;
        }
      }

      ScannedDir sub;
      sub.nameU8 = std::move(nameU8);
      sub.stat   = makeCachedFileStat(fd);

      std::string subPrefixU8;
      subPrefixU8.reserve(dirPrefixU8.size() + sub.nameU8.size() + 1);
      subPrefixU8.append(dirPrefixU8);
      subPrefixU8.append(sub.nameU8);
      subPrefixU8.push_back('\\');

      if (!scanDirectoryTreeImpl(subPathW, subPrefixU8, skipDirs, skipSuffixes,
                                 isInverseFile, sub, nodeCount, stringBytes,
                                 ancestorReparseIds, depth + 1)) {
        ok = false;
      }
      if (pushedReparseId) {
        ancestorReparseIds.pop_back();
      }
      if (sub.hasInverseFiles) {
        out.hasInverseFiles = true;
      }
      out.subdirs.push_back(std::move(sub));
    } else {
      std::string nameU8 = wideToUtf8Fast(fn);
      if (skipSuffixFast(nameU8, skipSuffixes)) {
        continue;
      }
      if (isInverseFile(nameU8)) {
        out.hasInverseFiles = true;
      }
      ++nodeCount;
      stringBytes += nameU8.size() + dirPrefixU8.size() + nameU8.size();
      out.files.push_back(ScannedFile{std::move(nameU8), makeCachedFileStat(fd)});
    }
  } while (::FindNextFileW(h, &fd));

  if (::GetLastError() != ERROR_NO_MORE_FILES) {
    ok = false;
  }
  ::FindClose(h);
  return ok;
}

template <typename InversePred>
inline bool scanDirectoryTree(const std::wstring& dirPathW,
                              const std::string& dirPrefixU8,
                              const std::vector<std::string>& skipDirs,
                              const std::vector<std::string>& skipSuffixes,
                              InversePred&& isInverseFile, ScannedDir& out,
                              std::size_t& nodeCount, std::size_t& stringBytes,
                              int depth = 0)
{
  std::vector<DirFileId> ancestorReparseIds;
  return scanDirectoryTreeImpl(dirPathW, dirPrefixU8, skipDirs, skipSuffixes,
                               std::forward<InversePred>(isInverseFile), out, nodeCount,
                               stringBytes, ancestorReparseIds, depth);
}

}  // namespace usvfs::bulk
