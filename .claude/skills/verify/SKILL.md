---
name: verify
description: Run targeted local verification for henge changes before committing.
---

# Verify henge

Run targeted checks for what changed before committing or handing off.

## Steps

1. Run the project checks:
   ```bash
   make
   ```
2. Run targeted checks for the modified build or CI script and verify clean exit status.
3. Report the exact commands run, exit codes, and observed output.
