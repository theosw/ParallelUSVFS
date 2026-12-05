/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
Modified by FastUSVFS contributors (2026): lock-free Win32 TLS bitmask hook stack.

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
#include "hookcallcontext.h"
#include "hookcontext.h"
#include <cstdint>
#include <logging.h>

namespace usvfs
{

namespace
{
// Explicit Win32 TLS slot allocated at DLL load: safe on pre-existing threads when
// injected mid-process (unlike implicit C++ thread_local), zero heap allocation, and
// preserves GetLastError() across TlsGetValue/TlsSetValue.
const DWORD s_hookStackSlot = ::TlsAlloc();

inline std::uint32_t getHookMask() noexcept
{
  if (s_hookStackSlot == TLS_OUT_OF_INDEXES) {
    return 0;
  }
  const DWORD savedErr = ::GetLastError();
  const auto val       = reinterpret_cast<std::uintptr_t>(::TlsGetValue(s_hookStackSlot));
  ::SetLastError(savedErr);
  return static_cast<std::uint32_t>(val);
}

inline void setHookMask(std::uint32_t mask) noexcept
{
  if (s_hookStackSlot == TLS_OUT_OF_INDEXES) {
    return;
  }
  const DWORD savedErr = ::GetLastError();
  ::TlsSetValue(s_hookStackSlot,
                reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(mask)));
  ::SetLastError(savedErr);
}

inline bool setHookGroup(MutExHookGroup group) noexcept
{
  const std::uint32_t bit = 1u << static_cast<unsigned>(group);
  constexpr std::uint32_t kAll =
      1u << static_cast<unsigned>(MutExHookGroup::ALL_GROUPS);
  const std::uint32_t activeMask = getHookMask();
  if ((activeMask & (bit | kAll)) != 0) {
    return false;
  }
  setHookMask(activeMask | bit);
  return true;
}

inline void unsetHookGroup(MutExHookGroup group) noexcept
{
  const std::uint32_t activeMask = getHookMask();
  setHookMask(activeMask & ~(1u << static_cast<unsigned>(group)));
}
}  // namespace

HookCallContext::HookCallContext() : m_Active(true), m_Group(MutExHookGroup::NO_GROUP)
{
  updateLastError();
}

HookCallContext::HookCallContext(MutExHookGroup group)
    : m_Active(setHookGroup(group)), m_Group(group)
{
  updateLastError();
}

HookCallContext::~HookCallContext()
{
  if (m_Active && (m_Group != MutExHookGroup::NO_GROUP)) {
    unsetHookGroup(m_Group);
  }
  SetLastError(m_LastError);
}

void HookCallContext::restoreLastError()
{
  SetLastError(m_LastError);
}

void HookCallContext::updateLastError(DWORD lastError)
{
  m_LastError = lastError;
}

bool HookCallContext::active() const
{
  return m_Active;
}

FunctionGroupLock::FunctionGroupLock(MutExHookGroup group) : m_Group(group)
{
  m_Active = setHookGroup(m_Group);
}

FunctionGroupLock::~FunctionGroupLock()
{
  if (m_Active) {
    unsetHookGroup(m_Group);
  }
}

}  // namespace usvfs
