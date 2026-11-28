# Henge Worklog

Tracking issue: `oliverames/Henge#21` ([Testing still needed for open upstream PRs](https://github.com/oliverames/Henge/issues/21))
Latest status log: [docs/status-2026-11-13.md](docs/status-2026-11-13.md)

## 2026-11-27 - Upstream sync, every open PR updated and tagged, iPad Retina fix

**What changed**
- Merged upstream main (#205, About This Mac device identity) into fork main as 36f8f41. Conflicts in Makefile, Machines.swift, henge-vm.h and SessionView.swift kept both sides; `test_vm_lifecycle` also needed `dt_fixup.o` on its link line (upstream's Makefile has the same gap). `make test` passes.
- Fixed oliverames/Henge#26: a zoomed iPad asked macOS for 3176x2384 because the live resize used `UIScreen.scale` instead of `nativeScale`. New `RetinaSize.swift` with `make test-retina-size`; on main as 7befb73 and on upstream #190 as c3efa0f. Replied on #26; not tried on an iPad.
- Upstream PRs: merged main into #139, #157, #178, #189 and #190; #139 now grows to 64/128/256/512 GiB to match #127 (323fdc3), as agreed with hazerbvisor. All 20 open PRs are MERGEABLE and each has a comment tagging @Leviidev in Oliver's voice. Removed tool-attribution lines from the bodies of #134, #139, #141, #142 and #144.
- Deleted 9 local and 18 fork branches for closed PRs; SHAs in `henge-worktrees/deleted-branches-2026-11-27.txt`.

**Decisions made**
- Tag the maintainer on every open PR (Oliver's request). Agent comments were replaced, not edited, so the mention notifies.

**Left off at**
- Resolved this session: oliverames/Henge#27, two security problems in upstream #205's device-tree fixup. Fixed on main in 6bc9158 (header read once into `HvDtbHeader`, scan thread joined in `hv_vm_destroy` and before a new start) and sent upstream as Leviidev/Henge#232 (branch `upstream-dt-fixup-safety`, which also links `dt_fixup.o` into upstream's `test_vm_lifecycle`). Upstream has no SECURITY.md and private reporting is off, so a public PR was the route. Verified: `test_dt_fixup` clean under ASan; an old-code control hit heap-use-after-free, and `test_vm_lifecycle` segfaulted (rc 139) on the old code and passes now; `make test` passes on fork main and on upstream main.
- Still open: oliverames/Henge#21 device testing for the open upstream PRs.

**Open questions**
- Branches for #165, #171, #175 and #182 were deleted on content matching rather than patch-id matching; check the restore list if anything seems missing.

---

## 2026-11-14 (later) - Research notes upstream

**What changed**
- Distilled the local research (profiles, TLB and JIT A/B folders, GPU and panic logs, fork scan, JIT and mouse logs) into `docs/research/` and added it to upstream docs PR #193, now titled as the research-notes PR. The same notes are on fork main.
- Posted comments linking the notes on upstream issues #102 (AGX crash and #188), #120 (performance), #131 (sound and #191), #160 and #47 (LiveContainer JIT and #192).
- Corrected #188's body. Its 420 to 550 ms per-pipeline figure came from DXMT's notes, not a measurement on the Duo. Henge's log shows 0 to 2 ms per compiled pipeline, and the measured win is the archive hit rate (527 from the archive against 15 compiled).

**Decisions made**
- Notes were scrubbed of device names, UDIDs, team IDs, local paths and family names. Raw logs stay local in `henge-worktrees/`.
- No new comment on #73, since the existing thread already covers the research.

**Open questions**
- `docs/status-2026-11-13.md` says "33 evictions averaging 250 ms", which matches no saved log. Treat it as unverified.
- The TLB size A/B (#134) was never run: only the three builds exist.

## 2026-11-14 - Upstream PR consolidation, duplicate cleanup, branch pruning

**What changed**
- Consolidated 30 overlapping upstream PRs into 7 topic PRs on current upstream main, each passing `make test`: #186 engine (#132 #145 #175 #177), #187 PVG surfaces (#143 #172), #188 PVG Metal tasks (#133 #152), #189 JIT script (#128 #153), #190 display (#135 #136 #154 #155 #156 #165 #179 #182), #191 input and audio (#138 #151 #180 #181), #192 JIT setup (#146-#149). Closed the replaced PRs with links.
- Closed #171 in favor of #121 and #140 in favor of #166 after a diff comparison. Posted comments on #166, #127, #161, #82 and #72 (texts in `henge-worktrees/upstream-comment-drafts-2026-11-14.md`).
- Opened #193 with the corner research docs, including the Eraserhead SVGs and the 2026-11-12 Duo results, at Oliver's choice.
- Rebased #134 and #157 onto upstream main. Marked untested PRs as drafts.
- Deleted 29 fork branches whose work was on main or replaced by an open PR. SHAs are in `henge-worktrees/deleted-branches-2026-11-14.txt`.
- Rewrote `henge-worktrees/HANDOFF.md` and archived the 2026-11-12 version. Added a PR number map to oliverames/Henge#21.

**Decisions made**
- A topic PR stays a draft while any part of it is on #21's untested list.
- #191 leaves out the HID++ `0x53`/`0x56` USB routing, which stays fork-only.

**Left off at**
- Nothing pushed is pending. Next is Duo testing against the new PR numbers, then marking PRs ready.

## 2026-11-13 - Session wrap-up: fork main consolidation, Henge.ipa rebuild, and upstream PR submission (#128-#182)

**What changed**
- Merged remaining ready fork branches onto `origin/main` through `520b228`: `duo-retina` (`c3a218c`), `ipsw-read-build` (`b6b3853`), `tl_bundle.m` linking / `tl_cf_main_bundle` guard / `CFBundleGetMainBundle` test (`cacdb57`), and `.gitignore` `.DS_Store` + `docs/duo/safari-notes.md` (`520b228`).
- Fixed `Makefile:100` (`f7070a0`) so `$(B)/test_vm_lifecycle` links `$(B)/fault_bench.o`, and carried the same fix into PR `#157` (`413ac91`).
- Added the remaining standalone AssistiveTouch/GameController diagnostics (`a0f5801`, `363f4ef`) to `ios/Henge/Hardware.swift` in PR `#181` (`220232b`).
- Removed the temporary `pr-prep` and `verify-pr` worktrees so only `/Users/oliverames/Developer/Projects/henge/henge` remains.
- Rebuilt `/Users/oliverames/Developer/Projects/henge/henge/Henge.ipa` (`9.4M`, `HengeBuildCommit = 520b2288a4de`, untracked) from fork `main` (`Makefile:100` and doc commits followed without affecting the IPA).
- Submitted and verified all remaining fork fixes as clean, `MERGEABLE` upstream PRs on `Leviidev/Henge` (`#171`–`#182`, joining `#128`–`#165` for 40 open `MERGEABLE` PRs total), including standalone splits for `#180` (`upstream-docked-usb-mouse-shortcuts`, `35bee9d`), `#181` (`upstream-iphone-assistivetouch-mouse`, `220232b`), and `#182` (`upstream-docked-display`, `9ca77d3`). Note: `#128` and `#153` overlap in `henge-jit.js`, `#132`/`#145`/`#175`/`#177` overlap in engine files, and `#143`/`#172`/`#182` overlap in `devices/pvg_metal.m` so merging one will require conflict resolution in siblings.
- Updated `docs/status-2026-11-13.md`, created `WORKLOG.md`, updated `oliverames/Henge#21`, and verified `make -j8 test`, `make test-vm-lifecycle`, `build/test_dns_lifecycle`, `build/test_pvg_lifecycle`, `make -C tl test`, `make test-tl-glue`, `test-display-routing`, `test-download-storage`, `test-jit-advice`, `test-remote-pairing-choice`, `test-disk-growth`, `test-jit-script`, `ios/scripts/check_display.sh`, plus an iOS Swift compile check on PR `#181`.

**Decisions made**
- Kept `Makefile:172` `-O3 -mcpu=apple-m4` on `$(IB)/tl/%.o` fork-only rather than adding it to PR `#176` so upstream iOS builds remain portable to older Apple Silicon SoCs.
- Split docked display (`#182` on `#154`), iPhone pointer/BLE external lock (`#181` on `#151`), and xHCI USB mouse + Mac shortcuts (`#180` on `upstream/main`) into clean upstream PRs without cross-PR build dependencies, leaving the combined `#151` + `#180` `HIDPPMouse` `0x53`/`0x56` USB routing and `#128` + `#153` / `ipsw-read-build` + `#115` integrations on fork `main`.
- Left `device-build` (`3ff3bea` = external PR `Leviidev/Henge#121`) local-only and left `jit-duotest-*` (`DUO TEST ONLY`) and archival/split branches (`baseline-*`, `duo-*`, `held-test*`, `integration/2026-11-13`, `fork-picks`, `upstream-*`) unmerged on `main`.
- Upstreaming proceeded regardless of device test state as requested, with known bugs (`UIScreen.screens.count > 1` in `ios/Henge/SessionView.swift:755` and `width >= 2560` in `devices/pvg_lite.c:276, 327, 873`) explicitly documented on `#182`, `docs/status-2026-11-13.md`, and `oliverames/Henge#21`.

**Left off at**
- **Status: Ready for next session to resume on-device Duo Chickadee testing and corner/performance fixes** (`fork main` and `Henge.ipa` built and synced; zero uncommitted work; 40 upstream PRs `MERGEABLE`).
- Immediate next fixes before re-testing Duo Retina & corners on Chickadee (`00008160-00100CA20260000A`, via `xcrun devicectl` + Xcode, SSH only once macOS boots):
  1. Remove `UIScreen.screens.count > 1` from `docked` detection in `ios/Henge/SessionView.swift:755`.
  2. Remove the `(size >> 32) >= 2560` / `(cur >> 32) >= 2560` external heuristic in `devices/pvg_lite.c:276, 327, 873` so Retina (`2848x2000`) stays built-in unless `HV_PVG_EXTERNAL=1`.
  3. Solve the corner/menu-bar clipping issue cleanly without black bars or bands (respecting Oliver's explicit constraint).
- Clear stale Chickadee UserDefaults (`henge.perf.superblocks`, `henge.perf.wfiSpin`) before running clean `main` Speedometer 3.1 benchmarks and A/B profiling (`HV_PROF_IOS=2`, `HV_TLB_BITS`, `HV_EL0_WINDOW=36`, `-mcpu=apple-m4`, `HV_SHARED_KEEP=2`).

**Open questions**
- `NEW`: How should macOS menu bar items and screen content avoid Chickadee's 59 pt rounded corners without black bars or bands, given `docs/duo/corner-radius-readers.md` showed macOS WindowServer/CoreUI/AppKit ignores `display-corner-radius` and caps `SLSMenuBarPrivacyIndicatorInset` at 12 pt?
- `NEW`: How does current `main` (`#175`–`#177`, `c3a218c`) score on clean Speedometer 3.1 on Chickadee (`HV_SUPERBLOCKS=0 HV_WFI_SPIN=0`), and why does the 1.5 GB code cache refill rapidly?
- `Still open` (`oliverames/Henge#21`): Hardware verification for external docked display HiDPI/4K/shortcuts/BLE lock and untested PRs (`#128`, `#129`, `#134`, `#138`, `#139`, `#146`–`#149`, `#151`+`#181`, `#171`–`#174`, `#178`–`#182`).
