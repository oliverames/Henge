---
name: verify
description: Verify henge changes with the tests on GitHub's macOS runners. Use before committing, when asked to verify or check a change, or before handoff in henge (virtual Mac engine in core/ and host/, iOS app glue, translation layer, CI scripts).
---

# Verify henge

Tests and builds run on GitHub's macOS runners, not on Oliver's Macs. Don't run `swift test`, `xcodebuild test`, `make test` or the check script on a local Mac.

## Steps

1. Commit on a branch, push it and open a pull request. `tests.yml` runs the checks on macOS 27 with the newest Xcode GitHub offers:
   ```bash
   gh pr create --repo oliverames/Henge --fill
   gh pr checks --repo oliverames/Henge --watch
   ```
   For a branch without a pull request, use `gh workflow run tests.yml --repo oliverames/Henge --ref <branch>`.
2. When a check fails, read it with `gh run view <run-id> --repo oliverames/Henge --log-failed`, fix it and push again.
3. When `ci/build-stikjit.sh` or `ci/stikjit-high-address.patch` changes, confirm the patch still applies to the pinned StikJIT tag without running the full archive in that script:
   ```bash
   git clone -q --depth 1 --branch 1.9.0 https://github.com/StikDebug/StikJIT.git /tmp/stikjit-check
   git -C /tmp/stikjit-check apply --check "$PWD/ci/stikjit-high-address.patch"
   rm -rf /tmp/stikjit-check
   ```
   Run the whole `ci/build-stikjit.sh` only when you need the rebuilt framework.
4. For a change to the iOS libraries or the app, run `build-henge.yml` on the branch. It builds an unsigned IPA.
5. `tests.yml` runs `scripts/check.sh` in full, `make test-vm-lifecycle` and `make test-tl-glue`. Add a new test target there in the same pull request.
6. Report the run link, its result and the test counts.
