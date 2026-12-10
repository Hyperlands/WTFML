id: mod-maintenance
when: Mod conflicts, missing dependencies, broken or duplicate mods, bisecting mods, changing the loader, or corrupted core game files.
version: 1

Mod changes run inside a repair transaction; follow the `repair-plan` skill for the steps.

## Check the mods

1. Start from the inventory with `mods.list`.
2. Use `mods.analyzeCompatibility` to check local declarations for loader mismatch, version incompatibility, missing dependencies, duplicates, and corruption.
3. Use `mods.verifyFiles` for per-file structure and hash checks. Use `mods.dependencyGraph` / `mods.listIssues` only when you need deeper detail.

- Dependencies and compatibility come only from declarations, tool results, and platform records the player approved. Never from file names or memory.
- `mods.analyzeCompatibility` runs once per unchanged state. Run it again only after the mods or the loader changed.

## Replace a broken or incompatible mod

1. Open a transaction with `repair.begin`.
2. Fetch the platform-verified version into the workspace with `mods.installFix`. Required dependencies come with it. If the platform has no match, stop the whole batch; do not install a partial set.
3. Check `repair.diff`, then verify with `repair.verify` or `instance.testLaunch`.
4. Call `repair.finish` with `commit` only after verification passes. On failure or doubt, `repair.finish` with `rollback`.

- Prefer updating to a compatible version over disabling a mod.
- Toggle mods only with `mods.setEnabled`. Disabling is a fallback. Report every mod left disabled.

## Bisect

When static analysis cannot isolate the bad combination, run `mods.bisect` in the transaction workspace. Pass suspects from `diagnostics.crashSnapshot` as `prioritizedCandidates`.

- It resets `config/` and `options.txt`, clears logs, and restores the baseline itself.
- Report the result exactly as `single` / `pair` / `set` / `not_found` / `not_reproducible` / `inconclusive`.
- `not_found` and `inconclusive` did not identify a culprit. Never claim they did.

## Loader

1. Inspect with `loader.listVersions` and `loader.inspect`.
2. Apply with `loader.install`, `loader.attach`, or `loader.rollback`.
3. Check the result with `loader.verify`.

## Core game files

For a corrupted client JAR, libraries, or asset index, use `instance.repairCore` (not during an open transaction). Shared libraries keep no old copy; say so clearly in your report.

If an operation you need has no tool, call `workflow.reportBlocked` with the capability you need and stop retrying.
