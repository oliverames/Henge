# Worktree disposition inventory — 2026-12-10

Read-only inventory only. No worktree, branch, or remote was created, edited,
deleted, or pruned for this sheet, and no fetch, build, commit, or push was run.

- Inventory date: 2026-12-10
- Main checkout: `/Users/oliverames/Developer/Projects/henge/henge`
- Main (`main` and local `origin/main`): `d75492f0d684432af31937eca5c5be0899b9d099`
  ("Trim documentation", 2026-12-08)
- Upstream `Leviidev/Henge@main` as locally known (`upstream/main`, no fetch
  performed for this inventory, so this ref may be stale):
  `7b557301195f130f900b1b4cd105c9ecf0fbc109` ("feat: cosmetic info (#205)", 2026-11-15)
- Worktrees: 14 registered in total (main checkout + 13 under
  `../henge-worktrees/`). All 13 worktree branches are clean in their worktree
  and 0/0 against their local `origin/<branch>` tracking ref
  (`rev-list --left-right --count <branch>...origin/<branch>` = `0 0`).
  Other directories under `../henge-worktrees/` are not git worktrees and are
  out of scope here.
- Placement: `docs/` top level, alongside `architecture.md` and
  `display-corners.md`, rather than `docs/research/` (research notes), because
  this is a repo inventory sheet, not research findings.

## How to read the counts

- "vs main" is `only-in-main / only-in-branch`:
  `git rev-list --count <branch>..main` / `git rev-list --count main..<branch>`.
- "cherry" is `git cherry main <branch>`: `+` commits whose patch is not in
  main, `-` commits already patch-equivalent in main. Merges are excluded by
  `git cherry`, so cherry totals can be smaller than "only-in-branch".
- "vs upstream/main" is `branch-only / upstream-only`:
  `git rev-list --count upstream/main..<branch>` /
  `git rev-list --count <branch>..upstream/main`, using the locally known
  `upstream/main` above (possibly stale, no fetch).
- Tip date is the committer/author date shown by
  `git log -1 --date=iso-strict` for the branch tip, date part only.
- Every recommendation below is a recommendation only. Deleting or keeping
  anything requires owner OK, row by row.

## Worktree branches (13)

| Branch (tip) | Tip date | vs main (only-in-main / only-in-branch) | cherry (`+` / `-`) | vs upstream/main (branch-only / upstream-only) | Disposition recommendation |
|---|---|---|---|---|---|
| `disk-grow-recovery-move` (`323fdc3`) | 2026-11-27 | 144 / 3 | 2 / 0 | 3 / 0 | Contains unique commits — keep; owner OK required |
| `upstream-display` (`c3efa0f`) | 2026-11-27 | 144 / 18 | 9 / 8 | 18 / 0 | Contains unique commits — keep; tip needs human diff against main Retina `7befb73` (see notes); owner OK required |
| `upstream-display-corners` (`0a4391e`) | 2026-11-14 | 145 / 2 | 1 / 1 | 2 / 1 | Contains unique commits — keep (1 `+` commit `8af9695`; tip itself is patch-equivalent, `-`); owner OK required |
| `upstream-dt-fixup-safety` (`bdaf148`) | 2026-11-27 | 144 / 2 | 1 / 1 | 2 / 0 | Contains unique commits — keep until unique test-link commit `bdaf148` lands elsewhere (see notes); owner OK required |
| `upstream-engine-ring` (`72e2c2f`) | 2026-11-13 | 145 / 4 | 3 / 1 | 4 / 1 | Contains unique commits — keep; owner OK required |
| `upstream-input` (`09b7aef`) | 2026-11-14 | 145 / 11 | 7 / 0 | 11 / 1 | Contains unique commits — keep; owner OK required |
| `upstream-ipsw-read-build` (`aaecd6a`) | 2026-11-27 | 144 / 2 | 1 / 0 | 2 / 0 | Contains unique commits — keep (1 `+` commit `0724dc9`); owner OK required |
| `upstream-jit-script` (`a32d4ba`) | 2026-11-27 | 141 / 4 | 1 / 0 | 7 / 0 | Contains unique commits — keep (1 `+` commit `217952d`); owner OK required |
| `upstream-jit-setup` (`4e6fde5`) | 2026-11-14 | 145 / 10 | 0 / 6 | 10 / 1 | Patch-equivalent to main (0+/6-) — owner may delete worktree+branch; owner OK required |
| `upstream-native-speed` (`b7e0e08`) | 2026-11-27 | 144 / 18 | 3 / 14 | 18 / 0 | Contains unique commits — keep (3 `+` commits, 14 patch-equivalent); owner OK required |
| `upstream-pvg-metal-tasks` (`0a29e0e`) | 2026-11-14 | 145 / 6 | 1 / 3 | 6 / 1 | Contains unique commits — keep (1 `+` commit `ca8a27b`); owner OK required |
| `upstream-pvg-surfaces` (`6f8d90a`) | 2026-11-14 | 145 / 4 | 1 / 1 | 4 / 1 | Contains unique commits — keep (1 `+` commit `eafc5d3`); owner OK required |
| `upstream-tlb-profiling` (`58cddf3`) | 2026-11-12 | 145 / 6 | 0 / 6 | 6 / 1 | Patch-equivalent to main (0+/6-) — owner may delete worktree+branch; owner OK required |

Summary: 13 worktree branches; 2 patch-equivalent to main (candidates for
owner-approved deletion of worktree+branch), 11 containing at least one unique
(`cherry +`) commit (keep), 0 already ancestors of main.

## Local `pr-*` branches (7, no upstream tracking, no worktree)

| Branch (tip) | Tip date | vs main (only-in-main / only-in-branch) | cherry (`+` / `-`) | vs upstream/main (branch-only / upstream-only) | Disposition recommendation |
|---|---|---|---|---|---|
| `pr-73` (`76d1917`) | 2026-11-09 | 230 / 1 | 1 / 0 | 1 / 86 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-78` (`7db7f99`) | 2026-11-09 | 230 / 1 | 1 / 0 | 1 / 86 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-80` (`777e928`) | 2026-11-09 | 230 / 1 | 1 / 0 | 1 / 86 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-81` (`fc28d26`) | 2026-11-09 | 230 / 1 | 1 / 0 | 1 / 86 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-82` (`ccc7049`) | 2026-11-09 | 230 / 1 | 1 / 0 | 1 / 86 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-121` (`3ff3bea`) | 2026-11-12 | 155 / 1 | 1 / 0 | 1 / 11 | Contains unique commit — keep; no upstream; owner OK required |
| `pr-127` (`7d680c4`) | 2026-11-12 | 155 / 1 | 1 / 0 | 1 / 11 | Contains unique commit — keep; no upstream; owner OK required |

Summary: 7 branches, each exactly 1 commit ahead of its base and 1 `cherry +`
commit against main; none is merged into main and none has an upstream.

Context row (not a `pr-*` branch, no worktree): `restore-panic-73` (`0a2803c`,
2026-11-12) is an ancestor of main — vs main 144 / 0, cherry 0 / 0,
vs upstream/main 1 / 1, synced 0/0 with `origin/restore-panic-73`.
Recommendation: merged into main — owner may delete local branch; owner OK
required. (Deleting the `origin/` branch would be a separate owner decision.)

Other local branches exist outside this sheet's scope (origin-tracked,
unmerged, no worktree): `tl-cfbundle-main-bundle`, `upstream-adt-patch`,
`upstream-aux-panic-discard`, `upstream-net-pvg-perf`,
`upstream-pointer-image-lock`. They were not inventoried here.

## Flagged rows, re-verified

- `upstream-jit-setup` and `upstream-tlb-profiling`: `git cherry main <branch>`
  is 0 `+` / 6 `-` for both, i.e. fully patch-equivalent to main. Only merges
  and patch-equivalent commits sit outside main by rev-list count.
- `upstream-dt-fixup-safety`: cherry is `- 01b8131`, `+ bdaf148`.
  `01b8131` ("Device-tree fixup: walk a header snapshot, and join the scan
  thread before RAM goes", 2026-11-27) is patch-equivalent to main's
  `6bc9158` (same subject and timestamp). `bdaf148` ("test_vm_lifecycle links
  dt_fixup.o, which vm.c needs since #205") is the one unique commit; the
  audit brief identified this branch as PR #232's branch.
- `upstream-display`: tip `c3efa0f` has the same subject and timestamp as
  main's Retina commit `7befb73` (2026-11-27, "Retina follows the panel's
  pixels, not the render scale: a zoomed iPad asked for 3176x2384 (#26)") and
  a near-identical diffstat (7 files, 91 insertions; 13 deletions on the
  branch vs 12 on main). The patches differ in the `SessionView.swift` hunk
  (`7befb73` replaces two lines with one; `c3efa0f` replaces one line with
  one), and `git cherry` marks `c3efa0f` as `+`. Human diff required before
  any disposition beyond "keep".

## Method

Read-only commands in the main checkout: `git status` (clean at `d75492f`
before starting), `git worktree list --porcelain`, and per branch
`git rev-list --count`, `git cherry`, `git log -1`, plus
`git -C <worktree> status` for each worktree. References used as-is; no fetch
was run, so `origin/*` and `upstream/*` counts are as locally known on
2026-12-10.
