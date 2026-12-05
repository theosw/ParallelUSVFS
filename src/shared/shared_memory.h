/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
Modified by FastUSVFS contributors (2026): ShmStr compact SHM string.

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

#include <cstdint>
#include <cstring>
#include <ostream>
#include <stdexcept>
#include <string_view>

namespace bi = boost::interprocess;
namespace bc = boost::container;

namespace usvfs::shared
{

template <typename T>
using OffsetPtrT = bi::offset_ptr<T, std::int32_t, std::uint64_t>;

using VoidPointerT = OffsetPtrT<void>;

// important: the windows shared memory mechanism, unlike other implementations,
// automatically removes the SHM object when there are no more "subscribers".
// MO currently depends on that feature!

// managed_windows_shared_memory apparently doesn't support sharing between
// 64bit and 32bit processes
using managed_windows_shared_memory = bi::basic_managed_windows_shared_memory<
    char, bi::rbtree_best_fit<bi::mutex_family, VoidPointerT, 8>, bi::iset_index>;

using SharedMemoryT   = managed_windows_shared_memory;
using SegmentManagerT = SharedMemoryT::segment_manager;

using VoidAllocatorT = boost::container::scoped_allocator_adaptor<
    boost::interprocess::allocator<void, SegmentManagerT>>;
using CharAllocatorT = VoidAllocatorT::rebind<char>::other;

using StringT = bc::basic_string<char, std::char_traits<char>, CharAllocatorT>;

// Compact 24-byte SHM string supporting zero-malloc bump allocation from a BulkStrSlab
// while remaining compatible with dynamic SHM mutation/copy/destruction across x86/x64 processes.
class ShmStr
{
public:
  static constexpr std::uint32_t kBulkOwnedFlag = 0x80000000u;
  static constexpr std::uint32_t kCapMask       = 0x7FFFFFFFu;

  explicit ShmStr(const VoidAllocatorT& alloc) noexcept
      : m_Mgr(alloc.get_segment_manager()), m_Ptr(nullptr), m_Len(0), m_CapAndFlags(0)
  {}

  ShmStr(const char* s, const VoidAllocatorT& alloc)
      : ShmStr(s ? std::string_view(s) : std::string_view(), alloc)
  {}

  ShmStr(const char* s, std::size_t n, const VoidAllocatorT& alloc)
      : ShmStr(std::string_view(s, n), alloc)
  {}

  ShmStr(std::string_view sv, const VoidAllocatorT& alloc)
      : m_Mgr(alloc.get_segment_manager()), m_Ptr(nullptr), m_Len(0), m_CapAndFlags(0)
  {
    assign(sv.data(), sv.size());
  }

  // Zero-malloc bulk-arena constructor: caller supplies a pre-allocated buffer of size >= sv.size()+1
  ShmStr(char* bulkBuf, std::string_view sv, SegmentManagerT* mgr) noexcept
      : m_Mgr(mgr), m_Ptr(bulkBuf), m_Len(static_cast<std::uint32_t>(sv.size())),
        m_CapAndFlags(kBulkOwnedFlag |
                      static_cast<std::uint32_t>(sv.size() & kCapMask))
  {
    if (bulkBuf) {
      if (!sv.empty()) {
        std::memcpy(bulkBuf, sv.data(), sv.size());
      }
      bulkBuf[sv.size()] = '\0';
    }
  }

  ShmStr(const ShmStr& o)
      : m_Mgr(o.m_Mgr), m_Ptr(nullptr), m_Len(0), m_CapAndFlags(0)
  {
    assign(o.c_str(), o.size());
  }

  ShmStr(ShmStr&& o) noexcept
      : m_Mgr(o.m_Mgr), m_Ptr(o.m_Ptr), m_Len(o.m_Len), m_CapAndFlags(o.m_CapAndFlags)
  {
    o.m_Ptr         = nullptr;
    o.m_Len         = 0;
    o.m_CapAndFlags = 0;
  }

  ~ShmStr() { releaseBuf(); }

  ShmStr& operator=(const ShmStr& o)
  {
    if (this != &o) {
      if (!m_Mgr)
        m_Mgr = o.m_Mgr;
      assign(o.c_str(), o.size());
    }
    return *this;
  }

  ShmStr& operator=(ShmStr&& o) noexcept
  {
    if (this != &o) {
      releaseBuf();
      m_Mgr           = o.m_Mgr;
      m_Ptr           = o.m_Ptr;
      m_Len           = o.m_Len;
      m_CapAndFlags   = o.m_CapAndFlags;
      o.m_Ptr         = nullptr;
      o.m_Len         = 0;
      o.m_CapAndFlags = 0;
    }
    return *this;
  }

  void assign(const char* s) { assign(s, s ? std::strlen(s) : 0); }

  void assign(const char* s, std::size_t n)
  {
    if (n == 0 || !s) {
      if ((m_CapAndFlags & kBulkOwnedFlag) == 0 && m_Ptr) {
        m_Ptr.get()[0] = '\0';
      } else {
        m_Ptr         = nullptr;
        m_CapAndFlags = 0;
      }
      m_Len = 0;
      return;
    }
    if (n >= kBulkOwnedFlag) {
      throw std::length_error("ShmStr exceeds maximum supported length");
    }
    const bool bulkOwned    = (m_CapAndFlags & kBulkOwnedFlag) != 0;
    const std::uint32_t cap = m_CapAndFlags & kCapMask;
    if (!bulkOwned && m_Ptr && n <= cap) {
      std::memmove(m_Ptr.get(), s, n);
      m_Ptr.get()[n] = '\0';
      m_Len          = static_cast<std::uint32_t>(n);
      return;
    }
    char* newBuf =
        static_cast<char*>(m_Mgr->allocate(static_cast<std::uint32_t>(n + 1)));
    std::memcpy(newBuf, s, n);
    newBuf[n] = '\0';
    releaseBuf();
    m_Ptr         = newBuf;
    m_Len         = static_cast<std::uint32_t>(n);
    m_CapAndFlags = static_cast<std::uint32_t>(n);
  }

  const char* c_str() const noexcept { return m_Ptr ? m_Ptr.get() : ""; }
  const char* data() const noexcept { return c_str(); }
  std::size_t size() const noexcept { return m_Len; }
  std::size_t length() const noexcept { return m_Len; }
  bool empty() const noexcept { return m_Len == 0; }
  SegmentManagerT* get_segment_manager() const noexcept { return m_Mgr.get(); }

  bool operator==(const char* rhs) const noexcept
  {
    return std::strcmp(c_str(), rhs ? rhs : "") == 0;
  }
  bool operator==(const ShmStr& rhs) const noexcept
  {
    return m_Len == rhs.m_Len && std::memcmp(c_str(), rhs.c_str(), m_Len) == 0;
  }

private:
  void releaseBuf() noexcept
  {
    if (m_Ptr && (m_CapAndFlags & kBulkOwnedFlag) == 0 && m_Mgr) {
      m_Mgr->deallocate(m_Ptr.get());
    }
    m_Ptr         = nullptr;
    m_Len         = 0;
    m_CapAndFlags = 0;
  }

  OffsetPtrT<SegmentManagerT> m_Mgr;
  OffsetPtrT<char> m_Ptr;
  std::uint32_t m_Len;
  std::uint32_t m_CapAndFlags;
};

static_assert(sizeof(ShmStr) == 24, "ShmStr must be 24 bytes on both x86 and x64");
static_assert(alignof(ShmStr) == 8, "ShmStr must be 8-byte aligned on both x86 and x64");

inline std::ostream& operator<<(std::ostream& os, const ShmStr& s)
{
  return os.write(s.c_str(), static_cast<std::streamsize>(s.size()));
}

}  // namespace usvfs::shared
