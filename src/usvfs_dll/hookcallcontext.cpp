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
#include "hookcallcontext.h"
#include "hookcontext.h"
#include <cstdint>
#include <logging.h>

namespace usvfs
{

namespace
{
struct FastHookStack
{
  std::uint32_t activeMask = 0;

  bool setGroup(MutExHookGroup group) noexcept
  {
    const std::uint32_t bit = 1u << static_cast<unsigned>(group);
    constexpr std::uint32_t kAll =
        1u << static_cast<unsigned>(MutExHookGroup::ALL_GROUPS);
    if ((activeMask & (bit | kAll)) != 0) {
      return false;
    }
    activeMask |= bit;
    return true;
  }

  void unsetGroup(MutExHookGroup group) noexcept
  {
    activeMask &= ~(1u << static_cast<unsigned>(group));
  }
};

thread_local FastHookStack t_hookStack;
}  // namespace

HookCallContext::HookCallContext() : m_Active(true), m_Group(MutExHookGroup::NO_GROUP)
{
  updateLastError();
}

HookCallContext::HookCallContext(MutExHookGroup group)
    : m_Active(t_hookStack.setGroup(group)), m_Group(group)
{
  updateLastError();
}

HookCallContext::~HookCallContext()
{
  if (m_Active && (m_Group != MutExHookGroup::NO_GROUP)) {
    t_hookStack.unsetGroup(m_Group);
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
  m_Active = t_hookStack.setGroup(m_Group);
}

FunctionGroupLock::~FunctionGroupLock()
{
  if (m_Active) {
    t_hookStack.unsetGroup(m_Group);
  }
}

}  // namespace usvfs
