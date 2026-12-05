/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
FastUSVFS MO2 2.5.2 accelerator module (C) 2026 FastUSVFS contributors.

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

#include "bulk_scan.h"
#include "hookcontext.h"

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <string>
#include <unordered_map>

namespace usvfs::mo2accel
{

// Master runtime opt-out: USVFS_NO_MO2_ACCEL=1 disables all MO2 2.5.2 & launch patches.
// Individual opt-outs:
//   USVFS_NO_MO2_POLL_YIELD=1
//   USVFS_NO_MO2_FAST_META=1
//   USVFS_NO_MO2_PRESCAN=1
//   USVFS_NO_MO2_FAST_DIR=1
//   USVFS_NO_RESHADE_FASTCHECK=1
//   USVFS_NO_SKSE_PREFETCH=1

void onDllProcessAttach() noexcept;
void onDllProcessDetach() noexcept;
void onGameInitHooks(usvfs::HookContext* ctx, const boost::filesystem::path& exePath);

// Transfers pre-scanned mod trees (if MO2 background pre-scan ran) to flushPendingLinks
// and expires startup-only meta.ini caches so subsequent GUI edits always read fresh disk.
void takePreScannedMods(
    std::unordered_map<std::wstring, usvfs::bulk::ScannedRoot>& out,
    long long& outBgMs);

void onBulkLinkFinished(std::uint64_t preScanHits, std::uint64_t preScanMisses,
                        long long bgMs);

}  // namespace usvfs::mo2accel
