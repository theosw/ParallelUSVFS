/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.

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
  std::uint64_t creationTime   = 0;
  std::uint64_t lastAccessTime = 0;
  std::uint64_t lastWriteTime  = 0;
  std::uint64_t endOfFile      = 0;
  std::uint32_t attributes     = 0;
  std::atomic<std::uint32_t> valid{0};

  CachedFileStat() noexcept = default;

  CachedFileStat(const CachedFileStat& o) noexcept
      : creationTime(o.creationTime), lastAccessTime(o.lastAccessTime),
        lastWriteTime(o.lastWriteTime), endOfFile(o.endOfFile),
        attributes(o.attributes), valid(o.valid.load(std::memory_order_acquire))
  {}

  CachedFileStat& operator=(const CachedFileStat& o) noexcept
  {
    if (this != &o) {
      valid.store(0u, std::memory_order_release);
      creationTime   = o.creationTime;
      lastAccessTime = o.lastAccessTime;
      lastWriteTime  = o.lastWriteTime;
      endOfFile      = o.endOfFile;
      attributes     = o.attributes;
      valid.store(o.valid.load(std::memory_order_acquire), std::memory_order_release);
    }
    return *this;
  }

  bool isValid() const noexcept
  {
    return valid.load(std::memory_order_acquire) != 0;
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
