# Upstream PR plan

This document outlines how to upstream FastUSVFS into `ModOrganizer2/usvfs` and how to replace the temporary MO2 2.5.2 binary patches with clean native C++ changes in `ModOrganizer2/modorganizer`.

## Part 1: `ModOrganizer2/usvfs` PR stack (from `upstream/fast-usvfs`)

Branch `upstream/fast-usvfs` is based directly on upstream PR #99 (`bd4bfc6`) and contains zero MO2 binary patches and zero game-specific code. It should be split into four focused PRs so maintainers can review and benchmark each layer independently.

### PR 1: Compact shared-memory tree and cross-process concurrency hardening
- **Files:** `src/shared/shared_memory.h`, `src/shared/directory_tree.h`, `src/shared/tree_container.h`, `src/usvfs_dll/redirectiontree.h`, `src/usvfs_dll/hookcontext.cpp`, `src/usvfs_dll/maptracker.h`
- **Scope:**
  - Replace Boost `interprocess::map` and `shared_ptr` per node with `SortedNodeVec`, 8-byte `IntrusiveNodePtr`, 24-byte `ShmStr`, and 40-byte seqlock-protected `CachedFileStat` (verified identical layout and alignment on both x86 and x64 via `static_assert`).
  - Version the SHM header as `FastMeta_v1` with `magic` and `layoutVersion`.
  - Add bounded cross-process RW spinlock in `TreeMeta` wired into `HookContext::readAccess` and `HookContext::writeAccess`, with clean lock handoff across SHM growth and `WRITE_CONTEXT()` on `removeMapping()`.
  - Add 3-slab bulk allocation (`beginBulkNodes`/`endBulkNodes`) and `ensureMinSize()` with parallel page prefaulting.
  - Migrate `TreeContainer::clear()` to a fresh SHM segment whenever `referenceCount > 1` so other hooked processes never hit freed slab memory.
- **Verification:** `shared_test_x64`, `shared_test_x86`, `usvfs_test_runner_x64` (4/4 cross-bitness x64/x86 scenarios), and 12 consecutive `clear()` + rebuild cycles.

### PR 2: Deferred parallel bulk directory linking
- **Files:** `src/usvfs_dll/bulk_scan.h`, `src/usvfs_dll/usvfs.cpp`
- **Scope:**
  - Batch `usvfsVirtualLinkDirectoryStatic` calls and flush automatically on `usvfsCreateProcessHooked`, `usvfsCreateVFSDump`, `usvfsGetCurrentVFSName`, or other read/sync entry points.
  - Parallel `FindFirstFileExW(..., FindExInfoBasic, ..., FIND_FIRST_EX_LARGE_FETCH)` scanning with reparse-point cycle detection and error propagation.
  - Sharded RAM pre-merge and sort for consecutive directory links sharing a destination, emitting into SHM in sorted order while preserving all overridden `.dll`/`.exe` inverse mappings and exact file-overwrites-directory semantics.
  - Runtime opt-out via `USVFS_NO_PARALLEL_LINK=1`.
- **Verification:** Byte-for-byte identical `usvfsCreateVFSDump` output against `USVFS_NO_PARALLEL_LINK=1` on both synthetic fixtures (Unicode/emoji, case collisions, skip lists, `LINKFLAG_CREATETARGET`) and a 3,792-mod / 569,628-entry real modlist.

### PR 3: Win32 TLS hook stack and zero-allocation `Nt*` fast path
- **Files:** `src/usvfs_dll/hookcallcontext.cpp`, `src/usvfs_dll/fast_runtime.h`, `src/usvfs_dll/hooks/ntdll.cpp`, `src/usvfs_dll/hooks/kernel32.cpp`, `src/usvfs_dll/hooks/directory_scan.cpp`
- **Scope:**
  - Replace the hook re-entrancy stack with a 32-bit bitmask in a Win32 `TlsAlloc()` slot preserving `GetLastError()` (safe on threads created prior to injection).
  - Add `VfsRootFilter` (updated via `TreeMeta::structureEpoch`), `PhysicalRootCache` (with reparse-point/junction safety and cross-process `physRootEpoch`), `StatDirtyCache` + `MappedSourceRootFilter` (`physicalWriteStatEpoch`), and `FastIniCache` (absolute drive paths only, exact Win32 quirks, cross-process `iniEpoch`).
  - Synthesize directory records from valid `CachedFileStat` entries in `VirtualEntryReader::fill` while `statDirtyEpoch` is unchanged.
  - Runtime opt-outs via `USVFS_NO_FAST_RUNTIME=1` and `USVFS_NO_STAT_CACHE=1`.
- **Verification:** Full `usvfs_test_runner_x64`, `usvfs_global_test_runner_x64/x86`, `tvfs_test_x64`, and `scripts/test_fastusvfs_regression.py` (multi-process write-heavy tool mutations, direct physical-alias writes, Win32 INI parity, relative INI + `chdir`, `\\?\UNC\` paths, physical junctions).

### PR 4: Packaging and regression tests
- **Files:** `CMakeLists.txt`, `scripts/test_fastusvfs_regression.py`
- **Scope:**
  - Install `LICENSE` and `licenses/` via CMake.
  - Add automated multi-process regression tests covering dump parity, slab reclamation, write-heavy tool invalidation, INI edge cases, and PE export/CRT verification.

## Part 2: `ModOrganizer2/modorganizer` native C++ PRs (retiring `mo2_252_accel.cpp`)

Every MO2 2.5.2 runtime patch in `src/usvfs_dll/mo2_252_accel.cpp` exists only because MO2 2.5.2 is already shipped as a binary. Each maps cleanly to a small native C++ change in `ModOrganizer2/modorganizer` (and `modorganizer-uibase` where applicable):

### MO2 PR 1: Replace `DirectoryRefresher` 1 ms spin-poll with a condition variable
- **Replaces:** `Mo2PollYield` (`ModOrganizer.exe+0x5DFA0`)
- **Problem in MO2 2.5.2:** `DirectoryRefresher` worker threads call `std::this_thread::sleep_for(1ms)` in a loop while waiting for a free buffer or handle from the pool. With Windows' default 15.6 ms timer tick, each 1 ms sleep stretches to ~15.6 ms, burning 3.5 to 5.0 s of idle wall time across 16 workers during startup refresh.
- **Native fix:** Replace the `sleep_for(1ms)` retry loops in `DirectoryRefresher` with a `std::mutex` + `std::condition_variable` (or `std::counting_semaphore` in C++20) signaled when a buffer/handle returns to the pool. Zero busy-waiting, zero `timeBeginPeriod(1)` needed.

### MO2 PR 2: Parallel `meta.ini` pre-read and fast `ModInfoRegular::iniTweaks()` check
- **Replaces:** `Mo2FastMeta` (`ModOrganizer.exe+0x16F360`)
- **Problem in MO2 2.5.2:** At startup, MO2 opens `meta.ini` synchronously via `QSettings` on the main thread for every installed mod (twice for many mods: once during `readMeta()` and again in `iniTweaks()`). On 3,792 mods, thousands of `QSettings` constructions stall UI startup by ~2 to 3 s.
- **Native fix:**
  - Read `meta.ini` files in parallel during mod list initialization (or cache the parsed `iniTweaks` list inside `ModInfoRegular::readMeta()` instead of re-opening `QSettings` inside `iniTweaks()`).
  - If keeping a fast-skip scan for `[INI%20Tweaks]` / `[INI Tweaks]`, read the raw file once in `readMeta()` and reuse the parsed result.

### MO2 PR 3: Reuse `DirectoryRefresher`'s scanned mod tree for USVFS linking
- **Replaces:** `PreScan` and `Mo2FastDirRefresh` (`ModOrganizer.exe+0x9F820`)
- **Problem in MO2 2.5.2:** MO2 walks every enabled mod folder once in `DirectoryRefresher` to populate its internal `DirectoryEntry` tree, then discards that filesystem metadata when launching an executable so USVFS must walk all 3,792 mod folders a second time.
- **Native fix:**
  - Add an optional USVFS API (or structured batch-link entry point) allowing MO2 to hand its already-refreshed `DirectoryEntry` tree (or pass a fresh directory-change watcher token so stale entries are rescanned) straight into USVFS bulk linking when launching an executable, avoiding duplicate disk walks altogether without any startup pre-scan race.

## What should NOT be upstreamed to MO2 or USVFS

- **`ReShadePebFastCheck`** (`dxgi.dll+0x41350`): belongs as an upstream bug/performance PR to [crosire/reshade](https://github.com/crosire/reshade) (checking the loaded module list without calling `GetModuleHandleEx` / filesystem normalization on every DLL load when the delayed-hook list is empty or already checked).
- **`SkseDllPrefetch`**: game-specific I/O warm-up for Skyrim SE; belongs in an SKSE plugin or launcher helper, not in `ModOrganizer2/usvfs`.
