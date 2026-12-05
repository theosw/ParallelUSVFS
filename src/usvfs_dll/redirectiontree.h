/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
Modified by FastUSVFS contributors (2026): ShmStr linkTarget and seqlock-guarded CachedFileStat.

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

#include <directory_tree.h>

namespace usvfs
{

// typedef boost::interprocess::basic_string<char, std::char_traits<char>,
// shared::CharAllocatorT> StringT;

namespace shared
{
  static const TreeFlags FLAG_CREATETARGET = FLAG_FIRSTUSERFLAG + 0x00;
}

struct CachedFileStat
{
  // valid state machine: 0 = invalid, 1 = valid, 2 = updating (seqlock writer active)
  std::uint64_t creationTime   = 0;
  std::uint64_t lastAccessTime = 0;
  std::uint64_t lastWriteTime  = 0;
  std::uint64_t endOfFile      = 0;
  std::uint32_t attributes     = 0;
  std::atomic<std::uint32_t> valid{0};

  CachedFileStat() noexcept = default;

  CachedFileStat(const CachedFileStat& o) noexcept
  {
    (void)o.tryRead(*this);
  }

  CachedFileStat& operator=(const CachedFileStat& o) noexcept
  {
    if (this != &o) {
      CachedFileStat tmp;
      const bool ok = o.tryRead(tmp);
      valid.store(2u, std::memory_order_release);
      std::atomic_thread_fence(std::memory_order_release);
      creationTime   = tmp.creationTime;
      lastAccessTime = tmp.lastAccessTime;
      lastWriteTime  = tmp.lastWriteTime;
      endOfFile      = tmp.endOfFile;
      attributes     = tmp.attributes;
      valid.store(ok ? 1u : 0u, std::memory_order_release);
    }
    return *this;
  }

  bool tryRead(CachedFileStat& out) const noexcept
  {
    const std::uint32_t v1 = valid.load(std::memory_order_acquire);
    if (v1 != 1u) {
      out.valid.store(0u, std::memory_order_relaxed);
      return false;
    }
    const std::uint64_t c = creationTime;
    const std::uint64_t a = lastAccessTime;
    const std::uint64_t w = lastWriteTime;
    const std::uint64_t e = endOfFile;
    const std::uint32_t t = attributes;
    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint32_t v2 = valid.load(std::memory_order_acquire);
    if (v2 != 1u) {
      out.valid.store(0u, std::memory_order_relaxed);
      return false;
    }
    out.creationTime   = c;
    out.lastAccessTime = a;
    out.lastWriteTime  = w;
    out.endOfFile      = e;
    out.attributes     = t;
    out.valid.store(1u, std::memory_order_release);
    return true;
  }

  bool isValid() const noexcept
  {
    return valid.load(std::memory_order_acquire) == 1u;
  }

  void setValid(bool v) noexcept
  {
    valid.store(v ? 1u : 0u, std::memory_order_release);
  }

  void invalidate() noexcept { valid.store(0u, std::memory_order_release); }
};
static_assert(sizeof(CachedFileStat) == 40,
              "CachedFileStat must be 40 bytes on both x86 and x64");
static_assert(alignof(CachedFileStat) == 8,
              "CachedFileStat must be 8-byte aligned on both x86 and x64");

struct RedirectionDataLocal
{

  RedirectionDataLocal(const char* target) : linkTarget(target) {}

  RedirectionDataLocal(const std::string& target) : linkTarget(target) {}

  std::string linkTarget;
};

struct RedirectionData
{

  RedirectionData(const RedirectionData& reference,
                  const shared::VoidAllocatorT& allocator)
      : linkTarget(reference.linkTarget.c_str(), allocator), stat(reference.stat)
  {}

  RedirectionData(const RedirectionDataLocal& reference,
                  const shared::VoidAllocatorT& allocator)
      : linkTarget(reference.linkTarget.c_str(), allocator)
  {}

  RedirectionData(const char* target, const shared::VoidAllocatorT& allocator)
      : linkTarget(target, allocator)
  {}

  RedirectionData(std::string_view target, const shared::VoidAllocatorT& allocator)
      : linkTarget(target.data(), target.size(), allocator)
  {}

  RedirectionData(char* bulkBuf, std::string_view target,
                  shared::SegmentManagerT* mgr) noexcept
      : linkTarget(bulkBuf, target, mgr)
  {}

  RedirectionData(const RedirectionData&)            = default;
  RedirectionData(RedirectionData&&)                 = default;
  RedirectionData& operator=(const RedirectionData&) = default;
  RedirectionData& operator=(RedirectionData&&)      = default;

  shared::ShmStr linkTarget;
  CachedFileStat stat{};
};
static_assert(sizeof(RedirectionData) == 64,
              "RedirectionData must be 64 bytes on both x86 and x64");
static_assert(alignof(RedirectionData) == 8,
              "RedirectionData must be 8-byte aligned on both x86 and x64");

std::ostream& operator<<(std::ostream& stream, const RedirectionData& data);

template <>
inline void shared::dataAssign<RedirectionData>(RedirectionData& destination,
                                                const RedirectionData& source)
{
  destination.stat.invalidate();
  destination.linkTarget.assign(source.linkTarget.c_str());
  destination.stat = source.stat;
}

template <>
inline void shared::dataAssignView<RedirectionData>(RedirectionData& destination,
                                                    std::string_view source)
{
  destination.stat.invalidate();
  destination.linkTarget.assign(source.data(), source.size());
}

template <>
inline RedirectionData
shared::createDataEmpty<RedirectionData>(const VoidAllocatorT& allocator)
{
  return RedirectionData("", allocator);
}

template <typename T>
struct shared::SHMDataCreator<RedirectionData, T>
{
  static RedirectionData create(T source, const VoidAllocatorT& allocator)
  {
    return RedirectionData(source, allocator);
  }
};

template <>
struct shared::SHMDataCreator<RedirectionData, RedirectionData>
{
  static RedirectionData create(const RedirectionData& source,
                                const VoidAllocatorT& allocator)
  {
    return RedirectionData(source, allocator);
  }
};

using RedirectionTree          = shared::DirectoryTree<RedirectionData>;
using RedirectionTreeContainer = shared::TreeContainer<RedirectionTree>;

}  // namespace usvfs
