# FastUSVFS

FastUSVFS is a performance fork of [ModOrganizer2/usvfs](https://github.com/ModOrganizer2/usvfs), built on top of upstream PR #99 (commit `bd4bfc6`). It speeds up virtual filesystem setup and runtime file hooking for large Mod Organizer 2 modlists without changing VFS semantics.

On a 3,792-mod Skyrim SE list (Nolvus Awakening 6.0.22, 569,628 virtual entries), FastUSVFS cuts offline VFS linking to 0.90 s with byte-for-byte identical VFS dumps (SHA-256 `2a888662da44c6c5431eeb6e07a8f11ef0a024a3767a353eafdbbfdb85fc930c`), cuts MO2 startup and linking time from 22 to 24 s down to 5.8 to 6.5 s (with the optional MO2 2.5.2 accelerator enabled), and cuts runtime USVFS CPU inside `SkyrimSE.exe` below 1 s.

## Repository layout and branches

FastUSVFS separates portable USVFS improvements from optional MO2 2.5.2-specific accelerators:

- `upstream/fast-usvfs`: portable changes for upstream `ModOrganizer2/usvfs`. Zero MO2 binary patches, zero game-specific code. Builds cleanly for both x64 and x86.
- `fastusvfs-mo2-2.5.2`: rebased on `upstream/fast-usvfs`. Adds `src/usvfs_dll/mo2_252_accel.h` and `src/usvfs_dll/mo2_252_accel.cpp`, gated behind the CMake option `USVFS_ENABLE_MO2_252_ACCEL` (default `OFF`, x64-only).

## What changed

### Portable core (`upstream/fast-usvfs`)

1. **Compact shared-memory tree (`src/shared/directory_tree.h`, `src/shared/tree_container.h`, `src/usvfs_dll/redirectiontree.h`)**
   - Replaces Boost `interprocess::map` red-black trees and `shared_ptr` control blocks with a sorted contiguous vector (`SortedNodeVec`), intrusive 8-byte pointers (`IntrusiveNodePtr`), compact 24-byte `ShmStr`, and an embedded 40-byte `CachedFileStat` guarded by a 3-state seqlock.
   - Pre-sizes and prefaults shared memory (`ensureMinSize`) in parallel before bulk insertion, allocating nodes, child vectors, and strings from three contiguous slabs instead of millions of individual `rbtree_best_fit` allocations.
   - Versions the shared-memory metadata header as `FastMeta_v1` (`magic = 0x46555356`, `layoutVersion = 1`) so mixing incompatible DLLs fails cleanly instead of corrupting memory.
   - Protects cross-process tree mutations with a bounded RW spinlock in `TreeMeta` wired into `HookContext::readAccess` and `HookContext::writeAccess`, and migrates `TreeContainer::clear()` to a fresh shared-memory segment when other processes still hold references to bulk slabs.

2. **Deferred parallel bulk linking (`src/usvfs_dll/usvfs.cpp`, `src/usvfs_dll/bulk_scan.h`)**
   - Batches consecutive `VirtualLinkDirectoryStatic` calls and scans mod folders in parallel with `FindFirstFileExW(..., FindExInfoBasic, ..., FIND_FIRST_EX_LARGE_FETCH)`, with reparse-point cycle detection and exact skip-directory/skip-suffix handling.
   - Pre-merges and sorts consecutive directory links targeting the same destination in RAM across sharded worker threads before emitting into shared memory in sorted order (`O(1)` append per entry), preserving all overridden `.dll`/`.exe` inverse mappings.
   - Defers freeing temporary merge structures off the critical path on a pinned background thread.

3. **Runtime hook caches (`src/usvfs_dll/fast_runtime.h`, `src/usvfs_dll/hooks/ntdll.cpp`, `src/usvfs_dll/hooks/kernel32.cpp`, `src/usvfs_dll/hooks/directory_scan.cpp`, `src/usvfs_dll/hookcallcontext.cpp`)**
   - Replaces the hook re-entrancy stack with a 32-bit bitmask stored in an explicit Win32 `TlsAlloc()` slot that preserves `GetLastError()`.
   - Adds a zero-allocation `Nt*` fast path (`tryFastNtReroute`), a mapped-root prefix filter (`VfsRootFilter`), and a physical-root snapshot (`PhysicalRootCache`) that short-circuits negative probes on unmapped loose files without kernel syscalls while automatically skipping roots with reparse points or junctions.
   - Serves `GetFileAttributesW`, `GetFileAttributesExW`, `NtQueryAttributesFile`, `NtQueryFullAttributesFile`, and `NtQueryDirectoryFile` from cached `CachedFileStat` entries with cross-process epoch invalidation (`statDirtyEpoch`, `physicalWriteStatEpoch` via `MappedSourceRootFilter`, `physRootEpoch`, `iniEpoch`, `structureEpoch`).
   - Adds a Win32-compatible read-through INI cache (`FastIniCache`) for absolute drive-letter `GetPrivateProfileStringA/W` calls, invalidated across processes on any write, move, copy, or delete.

### Optional MO2 2.5.2 and launch accelerators (`fastusvfs-mo2-2.5.2`, `USVFS_ENABLE_MO2_252_ACCEL=ON`)

All code in `src/usvfs_dll/mo2_252_accel.cpp` verifies exact PE `TimeDateStamp`, `SizeOfImage`, and function prologue bytes before installing any patch, pins the DLL in memory, uses `PAGE_EXECUTE_READ` trampolines (no RWX), and runs live parity checks that auto-disable on any mismatch.

- **MO2 2.5.2 (`ModOrganizer.exe`, timestamp `0x66af392b`, image size `0x4d0000`):**
  - `Mo2PollYield`: replaces MO2's 1 ms `sleep_for` spin-poll in `DirectoryRefresher` with `SwitchToThread` plus a short `NtDelayExecution` wait.
  - `Mo2FastMeta`: pre-scans mod `meta.ini` files in parallel at startup (matching both `[INI Tweaks]` and Qt6-escaped `[INI%20Tweaks]`) to skip redundant `QSettings` opens for mods without INI tweaks.
  - `PreScan` and `Mo2FastDirRefresh`: scans mod folders once in the background at startup and replays that scan into MO2's initial `DirectoryRefresher` pass. Reuse during VFS linking expires after 15 seconds, invalidates on any parity mismatch, and checks each mod root directory's `LastWriteTime`.
- **SkyrimSE (`SkyrimSE.exe`):**
  - `ReShadePebFastCheck`: on matching ReShade `dxgi.dll` (timestamp `0x66e5a620`, image size `0x493000`), confirms via the PEB loader list when no delayed-hook DLLs are loaded, falling back on non-ASCII, 8.3 short names, or `..` paths.
  - `SkseDllPrefetch`: prefetches SKSE plugin DLLs, plugin configs, `Skyrim - Shaders.bsa` (resolved through the VFS), and `enbcache` on background threads.

## Benchmarks

Measured on Nolvus Awakening 6.0.22 (3,792 enabled mods, 569,628 VFS entries, Windows 11 26300, SATA SSD):

| Metric | Stock USVFS 0.5.6.1 | FastUSVFS | Notes |
|---|---:|---:|---|
| Offline 3,792-mod VFS build (`verify_vfs.py`) | ~11 to 14 s | 0.90 s | Exact SHA-256 dump match (`569,628` lines, `102,965,095` bytes) |
| MO2 startup + VFS link (`mo2` phase, warm) | 22.1 to 24.5 s | 5.8 to 6.5 s | Measured with `USVFS_ENABLE_MO2_252_ACCEL=ON` on MO2 2.5.2 |
| Pure USVFS CPU inside `SkyrimSE.exe` launch | ~6 to 8 s | 0.75 to 0.97 s | 10 ms stack sampler across full launch to main menu |

## Installation and rollback

Install both `usvfs_x64.dll` and `usvfs_x86.dll` together. FastUSVFS changes the shared-memory tree layout (`FastMeta_v1`), so mixing FastUSVFS `usvfs_x64.dll` with a stock `usvfs_x86.dll` will break 32-bit executables launched through MO2.

1. Close Mod Organizer 2 and any running games or modding tools.
2. Open your Mod Organizer 2 folder (next to `ModOrganizer.exe`).
3. Back up the four stock files: `usvfs_x64.dll`, `usvfs_x86.dll`, `usvfs_proxy_x64.exe`, and `usvfs_proxy_x86.exe`.
4. Copy the four replacement files from the release archive into the Mod Organizer 2 folder.
5. To roll back, close Mod Organizer 2, delete the four FastUSVFS files, and restore your backups.

## Runtime kill-switches

Set any of these environment variables to `1` to disable individual features without reinstalling:

| Variable | Effect |
|---|---|
| `USVFS_NO_PARALLEL_LINK=1` | Disables deferred parallel bulk linking and falls back to synchronous linking |
| `USVFS_NO_FAST_RUNTIME=1` | Disables all runtime hook caches (`VfsRootFilter`, `PhysicalRootCache`, `CachedFileStat`, `FastIniCache`) |
| `USVFS_NO_STAT_CACHE=1` | Disables `CachedFileStat` shortcuts only |
| `USVFS_NO_MO2_ACCEL=1` | Disables all MO2 2.5.2, ReShade, and Skyrim launch accelerators |
| `USVFS_NO_MO2_POLL_YIELD=1` | Disables the MO2 2.5.2 1 ms spin-poll patch |
| `USVFS_NO_MO2_FAST_META=1` | Disables parallel `meta.ini` / INI-tweak skipping |
| `USVFS_NO_MO2_FAST_DIR=1` | Disables startup `DirectoryRefresher` replay |
| `USVFS_NO_MO2_PRESCAN=1` | Disables background mod pre-scanning |
| `USVFS_NO_RESHADE_FASTCHECK=1` | Disables ReShade PEB fast check |
| `USVFS_NO_SKSE_PREFETCH=1` | Disables SkyrimSE SKSE DLL/config prefetch |

## Building from source

Requirements: Visual Studio 2022 (MSVC v143), CMake 3.20+, and vcpkg (`VCPKG_ROOT` set).

Portable build (x64 and x86, no MO2 binary patches):

```powershell
cmake -S . -B build64 -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md `
  -DBUILD_TESTING=ON
cmake --build build64 --config Release --parallel

cmake -S . -B build32 -G "Visual Studio 17 2022" -A Win32 `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x86-windows-static-md `
  -DBUILD_TESTING=ON
cmake --build build32 --config Release --parallel
```

MO2 2.5.2 accelerated x64 build (on branch `fastusvfs-mo2-2.5.2`):

```powershell
cmake -S . -B build64 -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md `
  -DUSVFS_ENABLE_MO2_252_ACCEL=ON `
  -DBUILD_TESTING=ON
cmake --build build64 --config Release --parallel
```

Built outputs land in `lib/usvfs_x64.dll`, `lib/usvfs_x86.dll`, `bin/usvfs_proxy_x64.exe`, and `bin/usvfs_proxy_x86.exe`.

## Verification

Run the upstream tests and the FastUSVFS regression suite after building both x64 and x86:

```powershell
.\test\bin\shared_test_x64.exe
.\test\bin\shared_test_x86.exe
.\test\bin\thooklib_test_x64.exe
.\test\bin\tinjectlib_test_x64.exe
.\test\bin\usvfs_global_test_runner_x64.exe
.\test\bin\usvfs_global_test_runner_x86.exe
.\test\bin\usvfs_test_runner_x64.exe
python scripts\test_fastusvfs_regression.py
```

Note on `tvfs_test_x64.exe`: 181 of 182 tests pass on Windows 11 build 26300. The single failure (`NtQueryDirectoryFileMatchesVirtualEntriesLikeNtdll`, wildcard `<` against `.hidden`) is a pre-existing upstream PR #99 discrepancy on Windows 11 26300 and reproduces identically with `USVFS_NO_FAST_RUNTIME=1`.

## License and attribution

FastUSVFS is derived from [ModOrganizer2/usvfs](https://github.com/ModOrganizer2/usvfs) (original author Sebastian Herbord and the Mod Organizer 2 team, including the directory enumeration rewrite in upstream PR #99 commit `bd4bfc6`).

It is licensed under the **GNU General Public License v3.0 or later** with the **GPLv3 Section 7 linking exception** preserved verbatim from upstream. See `LICENSE` and `licenses/` for full license texts.
