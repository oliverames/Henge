# Review instructions

Failure in this repo means broken build/patch application (`Makefile` or `ci/` scripts) or binary/signing regressions. Those are always Important.

- Every claim about behavior needs a file path and line number as evidence.
- If a bug is part of a pattern, name the pattern so every call site gets fixed.
- Check patch cleanliness (`ci/stikjit-high-address.patch`) and non-zero exit codes in shell scripts.
- Skip build outputs and anything `make` already verifies.
- Style and naming are a Nit. Report five of those at most.
