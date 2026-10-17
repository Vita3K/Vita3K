# Copilot Journal

Short repository-wide continuity notes. Keep one chapter per work area; record only the goal, verified findings, current status, and next step.

## Chapter 1: Trophy HLE / Shell compatibility

### Goal

Make HLE `SceNpTrophy` progress files readable by the LLE Vita Shell, without changing trophy sync behavior. Trophy configuration compatibility is in place; progress-file interoperability is the focus.

### Implemented and verified

- Compare plaintext, not host PFS bytes; use `pfsmgr::Layer` to read `TRPTITLE.DAT` and `TRPTRANS.DAT`. Shell samples are 13,168 and 26,032 bytes after decryption. Observed Shell magics are `0x17E69B72` and `0x3E318FBA`; these differ from constants in the Shoui source snapshot.
- The HLE encoder/decoder now uses the Shell record layout and preserves the 51-trophy set, unlock IDs/grades/flags, account ID, server tag, and transaction state in the compared samples.
- The 03:10 HLE capture confirms three tick rules: modified ticks stay at installation time, the registration slot uses installation ticks, and journal commits use the latest unlock ticks.
- Runtime compatibility is now confirmed both ways: the Shell/game recognized HLE progress and accepted a further unlock; the latest LLE-to-HLE test retained already-unlocked trophies without trying to unlock them again. The repeated `_BK` behavior also stopped after correcting record field order and removing the incorrect trophy-count field; do not treat backup cleanup as an open issue unless it returns.
- Revision/sequence generation is now traced. Shoui initializes the transaction journal sequence from one RTC read; the title journal sequence and progress revision come from two separate reads. The loaded Shell ELF makes three tick reads during fresh title-file creation; Ghidra traces the static revision at `+0x10` and section `0x600` revision to independent values. Each journal adds one to its sequence at transaction begin and one at commit (`+2` per transaction). The loaded Shell ELF and Shoui source snapshot differ in static-field mapping, so the ELF is the authority for these captures.
- HLE also samples these values independently. Vita3K RTC ticks have microsecond resolution, so separate reads can coincide; observed Shell deltas of 34 or 18,516 are sample values, not constants. Do not force artificial offsets.
- The existing captures have already been compared: HLE files last written at 03:10 and Shell files at 01:49. Their decrypted file sizes match (13,168-byte `TRPTITLE.DAT`, 26,032-byte `TRPTRANS.DAT`) and their decoded trophy/transaction state agrees. The 83 differing title-file byte positions and 43 transaction-file positions all map to RTC-derived revisions, journal sequences/commit ticks, or install/modify/unlock/registration ticks; trophy metadata/state, flags, counts, Account ID, and server tag match. Because the captures are from different runs, these time-derived fields are expected to differ. No new capture is needed for the completed comparison.
- `np` and `modules` built successfully after these changes. Shell files are encrypted in PFS, so compare decoded fields rather than raw host bytes.

### Remaining work

1. **Optional: add an encoder/decoder regression test** if the NP test setup permits it. This is test coverage, not a known runtime or format blocker; no dedicated NP serialization test is currently registered.

### Relevant code

`vita3k/np/src/trophy/{context.cpp,progress_files.cpp}`, `vita3k/rtc/src/rtc.cpp`; Shoui reference: `vsh/app/shell/src/np/trophy/{nptrophy_data_files.cpp,nptrophy_storage.cpp}`; comparator and sample files are in the session artifacts, not the repository.

## Chapter 2: SDL keyboard input / TeamViewer responsiveness

### Goal

Make keyboard controls reliable when events arrive through TeamViewer, especially brief presses and held arrow keys, without regressing ImGui input.

### Root cause and changes (2026-11-30)

- The active SDL event implementation is `vita3k/sdl/src/event.cpp` (registered in `vita3k/sdl/CMakeLists.txt`); `sdl_event.cpp` is not part of that target. Keep future SDL event fixes in the compiled path.
- The session loop in `vita3k/sdl-frontend/src/session.cpp` used to drain `SDL_PollEvent` and then sleep another 16 ms. It now waits with `SDL_WaitEventTimeout(..., 16)`, which wakes on incoming events, and no longer adds a second delay after processing them.
- Remote keyboard events may have an unknown scancode but a usable keycode. Conversion now falls back to `SDL_GetScancodeFromKey` in that case.
- Controller reads sample keyboard state, so a short remote key-down/key-up pair could be missed between samples. `CtrlState` now latches newly pressed buttons and axes for 50 ms, and `apply_keyboard` includes that latch in `SceCtrl` reads. Held state remains immediate; focus-loss and runtime-reset paths clear the latch.

### Validation and follow-up

- `cmake --build build --config RelWithDebInfo --target vita3k` succeeded; output: `build/bin/RelWithDebInfo/Vita3K.exe`.
- The user tested through TeamViewer and reported a substantial improvement, with missed presses no longer occurring. If latency is reported again, distinguish initial key-down response, key-repeat cadence, and release delay before changing the latch duration.
- Relevant code: `vita3k/sdl-frontend/src/session.cpp`, `vita3k/sdl/src/event.cpp`, `vita3k/ctrl/src/ctrl.cpp`, and `vita3k/ctrl/include/ctrl/state.h`.

## Chapter 3: Secondary AVC imports / Video thumbnails

### Goal

Investigate the `non-isolated HLE import` warnings in the runtime log and the missing thumbnails for newly added videos.

### Implemented and verified (2026-11-30)

- The reported warning was `sceAvcdecRegisterCallbackInternal` (`0x8FA94451`) on a secondary thread. The callback registration already checked that both the decoder and callback belonged to the calling process, but it dereferenced the guest decoder structure before validating its full range.
- Registration and unregistration now receive the decoder as a guest `Ptr` and read it through `read_guest_memory` using the calling thread's memory. Their NIDs (`0x8FA94451` and `0x24E905BF`) are now explicitly allowed in `secondary_import_allowed`; this is limited to these audited callback operations, not a blanket suppression of non-isolated warnings.
- `cmake --build build --config RelWithDebInfo --target vita3k` succeeded. Runtime confirmation still requires restarting the rebuilt emulator; the existing log predates this build. The log contains other non-isolated imports that have not been individually audited or allowlisted.

### Video-thumbnail investigation (secondary-process isolation; runtime confirmed)

- The user confirmed that thumbnails are created when the video app is launched directly, but not when launched through the Shell. This isolates the failure to the secondary-process path rather than thumbnail generation in general.
- The runtime log reaches the internal AVC decoder and reports an output surface, so the earlier cache-directory hypothesis was not supported. The log also shows AVCH explicitly removing `ux0:/video/temp/avch/`; creating that directory at startup was speculative and has been reverted. `.m4t` files are subtitle sidecars, not evidence of thumbnail files.
- The shell-launched runtime log confirms that the video app calls `sceVideodecSetConfigInternal`, queries and creates its internal AVC decoder in secondary process 3, and submits AVC NAL data. One AVC output surface is produced, then `sceAvcencCsc` fails with `SCE_AVCENC_ERROR_INVALID_POINTER` while converting it; the trace shows the call is immediately after the output surface. Earlier input also exposed an invalid length-prefixed NAL; the parser now tolerates an all-zero trailing alignment tail and reports the exact malformed offset if it recurs. An `ES_BUFFER_FULL` return remains visible.
- AVC/Videodec exports that accept guest structures use `Ptr<>` parameters with their original argument names and access the calling thread's `MemState`; decoder state and AVC mode are process-owned. M4V exports previously resolved their guest pointers through `emuenv.mem`; they now use the calling thread's memory throughout create, decode, CSC, delete, and memory-query paths.
- `sceAvcencCsc` previously checked secondary-process picture buffers against `emuenv.mem`, causing the confirmed invalid-pointer failure. It now receives `Ptr<>` structures, reads them through the calling thread's `MemState`, and validates/converts both surfaces in that memory. Its NID and the M4V query/create/decode/flush/stop/delete NIDs observed in the log are explicitly allowed after auditing their caller-memory access.
- The next Shell-launched run crashed in the JPEG thumbnail encoder: `sceJpegEncoderCsc` attempted to resolve secondary-process input/output buffers through `emuenv.mem` and raised an access violation at `0x461D00000`. JPEG context/parameter pointers and CSC/encode buffers now use the calling thread's `MemState` with guest-range validation; the implemented JPEG encoder NIDs are allowlisted after audit.
- After rebuilding with the JPEG memory fix, the user relaunched the video app through the Shell and shared a screenshot showing multiple populated thumbnails in Vita3K.
- `SceVideoProfiler` still reports `module_start` result `0x4`; there is not yet evidence that this causes the thumbnail failure.
- The RelWithDebInfo `vita3k` target builds after both CSC and JPEG memory fixes. Shell-launched thumbnails are confirmed in Vita3K. The log showed an `ES_BUFFER_FULL` earlier in decoding, but it did not prevent the observed thumbnails.

### Relevant code

`vita3k/modules/SceVideodec/SceVideodecUser.cpp` and `vita3k/modules/include/modules/secondary_imports.h`; runtime evidence: `build/bin/RelWithDebInfo/vita3k.log`.

## Chapter 4: AppMgr / SharedFB - suspended-app LiveArea preview

### Scope and current understanding

- This concerns the LiveArea preview gate for suspended apps in general; it is not specific to the Video app or its thumbnail-generation path.
- The user clarified that a black gate which does not display the last frame while an app is suspended is normal behavior. This display path is associated with AppMgr and SharedFB, an area previously investigated separately.
- Do not conflate this expected suspended-app preview behavior with the Video app's generated media thumbnails or the secondary-process JPEG fix in Chapter 3. Revisit only when working on AppMgr/SharedFB preview behavior itself.

## Chapter 5: Secondary-process event-flag cancellation

### `sceKernelCancelEventFlag` (`0x2A12D9B7`)

- The runtime reported this import executing on a secondary thread. Its event-flag object is kernel-owned; the optional waiter-count output belongs to the calling process.
- The public and internal export signatures now retain the output as `Ptr<SceUInt32>`. The implementation resolves it through the caller thread's `MemState` and rejects an invalid non-null pointer before cancelling waiters. The audited NID is now allowed for secondary imports.
- The RelWithDebInfo `vita3k` target now builds successfully with this change. Runtime verification of the warning on the rebuilt emulator is still pending.

## Chapter 6: Secondary-process registry region query

### `sceRegMgrSrvGetRegion` (`0xBEC3F77A`)

- The runtime reported this import on a secondary thread. In shoui520/psp2, the service returns the region number from RegMgr's `/REGISTRY/region_no`; it does not read the emulator configuration.
- Vita3K reads `/REGISTRY/region_no` and validates its type/value. When global settings apply a changed console region, the settings path updates that key; unrelated settings and repeated reads do not write it. Lookup/write failures are logged explicitly.
- The RelWithDebInfo `vita3k` target builds successfully with the table-based region lookup and settings-only registry update. The earlier link attempt was blocked while the emulator was open; after it closed, the final executable linked successfully. Runtime verification of the new imports and changed-region write remains pending.

### `sceRegMgrSrvGetRegionStr` (`0xBC3FE639`)

- Near also calls this service. The shoui520/psp2 implementation writes the configured region's three-character product-region name (`J1`, `UC2`, `CEK`, etc.) and returns the positive RegMgr region number.
- Vita3K reads `/REGISTRY/region_no`, looks up the matching entry in the exact ordered table from `regMgrGetRegionName` (`BAS`, `J1`, `UC2`, `AU3`, `CEK`, `CEL`, `KR2`, `E12`, `TW1`, `RU3`, `MX2`, `TOL`, `BR2`, `CN9`), validates the output pointer and minimum four-byte buffer, and copies to the calling thread's memory. Its NID is allowed for secondary-process imports after auditing this caller-memory access.
- The RelWithDebInfo `modules` target compiles successfully. Linking the full `vita3k` target was blocked because the running emulator holds `Vita3K.exe`; runtime verification is pending.

## Chapter 7: Near secondary-thread kernel imports (2026-11-30)

### `sceKernelSetTimerEvent` (`0x621D293B`) and `sceKernelLockMutex` (`0x1D8D7945`)

- Near called both imports from a secondary thread. The timer operation now restricts handles to timers owned by the caller's process (or explicitly openable timers), and reads its interval from that thread's memory. The mutex operation resolves the caller's process-owned mutex and copies the optional timeout through the caller's memory.
- The audited NIDs are allowed for secondary imports; the RelWithDebInfo `modules` target compiles successfully and `git diff --check` passes for the code changes.
- Runtime confirmation is pending. The same log shows missing `near.db-journal` stat/remove attempts; these were not changed as part of the HLE isolation fix.

### Latest Near runtime log

- The log registers process 3 as `vs0:app/NPXS10000` and later unloads `SceNear`; there is no crash/exception trace in the teardown shown. The log alone does not establish whether the user closed it.
- `SceDbsl_near.db` is not found as an openable named mutex, but the same lookup pattern appears for other system databases. Near then opens `vs0:vsh/common/mms/db_template/near.db`, acquires its file lock, checks for `near.db-journal`, and releases/closes the database successfully. A missing SQLite journal is normal when no recovery journal exists.
- `sceAppMgrGetAppParam2` and `vshSblQafMgrIsAllowNearTest` are still unimplemented HLE imports called during startup; they are functional gaps, but the log does not prove either caused the later unload.
- `sceIoRemove` and `_sceIoMkdir` return `0x80010051` shortly after the database check, but their arguments are not logged. Do not attribute these failures to `near.db-journal` without the paths; add targeted path logging if they recur.

### `sceAppMgrGetAppParam2` implementation research

- Shoui's contract is a single output pointer to a 1088-byte structure: `param[1024]`, `sourceAppName[32]`, and 8 reserved words. It is restricted to system programs and consumes an entry from the AppMgr parameter queue; an empty/already-consumed queue returns `0x80802015`.
- Vita3K's public and internal `GetAppParam2` exports are currently no-argument stubs. The paired `sceAppMgrSendParam`/`_sceAppMgrSendParam` exports are also stubs, and there is no sender-name parameter queue in `AppMgrProcesses`.
- Existing `appmgr_get_app_param` only consumes launch URI state. Forwarding `GetAppParam2` to it would not implement the sender-name queue semantics; correct support requires a shared queue and its `SendParam` producer, not just changing the export signature.

## Chapter 8: Appmeta creation ownership and icon fallback (2026-11-30)

- Added the global `auto-create-appmeta` option, enabled by default to preserve current behavior. It controls automatic creation of missing `ux0:appmeta` during application scans and supplies the default for PKG installation choices.
- Vita3K no longer creates or deletes `ur0:appmeta` caches. The Shell settings page is available in both ImGui and Qt; PKG dialogs provide a per-install checkbox initialized from the global option, and non-dialog PKG installs follow that option.
- App icon and LiveArea reads continue to prefer existing Shell-owned `ur0:appmeta`, then use `ux0:appmeta`; a missing resource falls back to the application overlay, which checks the patch before the base app.
- The updated `gui-imgui` target compiles successfully, including the final Shell settings change. The related C++ libraries and appmeta changes also compiled in the RelWithDebInfo build.
- The final `Vita3K.exe` link could not complete because an existing `Vita3K.exe` process holds the output file (`LNK1168`); close the emulator and rebuild to validate the executable.
- This build configuration does not expose a Qt target, so the Qt sources were not compiled here. `settings_dialog.ui` was successfully parsed as XML.
- The configured patch overlay is translucent and uses the patch source for `app0:/`, so missing patch resources fall through to the base application.

## Chapter 9: Secondary GXM context lock / CommonDialog boot (2026-11-30)

- The debugger stopped at `process_lock.lock()` in `GxmContextAccess` while the Shell's CommonDialog path was using secondary-process GXM. `sceGxmBeginScene` already held `process_states_mutex`, then called `sceGxmSetDefaultRegionClipAndViewport` via `CALL_EXPORT`; that export tried to acquire the same non-recursive mutex again.
- Extracted `set_default_region_clip_and_viewport` as an internal helper and call it directly from both `sceGxmBeginScene` and the public export, preserving the viewport/region-clip setup without nested export dispatch or recursive locking.
- The full build succeeded and `git diff --check` passed. The user confirmed the runtime crash was fixed after rebuilding.
