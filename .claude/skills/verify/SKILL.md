---
name: verify
description: Run targeted local verification for henge changes. Use before committing, when asked to verify or check a change, or before handoff in henge (virtual Mac engine in core/ and host/, iOS app glue, translation layer, CI scripts).
---

# Verify henge

Run only the checks that cover what changed, then report them.

## Steps

`scripts/check.sh` is the pre-PR gate: it runs every fast check (on Linux too) and the cloud Stop hook runs it before a session ends.

1. Run the `make` target that covers the changed area:

   | Changed area | Command |
   |---|---|
   | CPU, JIT, memory, devices (`core/`, `devices/`) | `make test` (block-level tests, natively and through the JIT) |
   | VM lifecycle, networking, snapshots | `make test-vm-lifecycle` |
   | Display routing, external screens, scene manifest | `make test-display-routing`, `make test-retina-size` |
   | JIT setup messages, pairing choice | `make test-jit-advice`, `make test-remote-pairing-choice`, `make test-jit-script` |
   | Disk growth, download storage | `make test-disk-growth`, `make test-download-storage` |
   | Device identity rewrite | `make test-identity` |
   | Translation layer glue (`tl/`, `henge-tl.c`) | `make test-tl-glue` |
   | iOS static libraries | `make ios-lib` |

2. When `ci/build-stikjit.sh` or `ci/stikjit-high-address.patch` changes, confirm the patch still applies to the pinned StikJIT tag without running the full archive in that script:
   ```bash
   git clone -q --depth 1 --branch 1.9.0 https://github.com/StikDebug/StikJIT.git /tmp/stikjit-check
   git -C /tmp/stikjit-check apply --check "$PWD/ci/stikjit-high-address.patch"
   rm -rf /tmp/stikjit-check
   ```
   Run the whole `ci/build-stikjit.sh` only when you need the rebuilt framework.
3. Report the exact commands, exit codes, and observed output.
