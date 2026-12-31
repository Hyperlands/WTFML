id: upgrade
when: The player wants to move the instance to another Minecraft version, or asks whether an upgrade is safe.
version: 4

1. Read the compatibility conclusions with `upgrade.inspect`. `targets[]` lists existing local instances only; `recentAttempts[]` lists this instance's recent upgrade targets (including failed in-place upgrades). Explain the risks and options.
2. Run `upgrade.preflight` before anything else. For a local target from `targets[]`, pass `targetId`. For an in-place version upgrade (such as a target named in `recentAttempts[]` or in the failed upgrade handoff text, e.g. `Minecraft 26.2 / fabric`), pass `gameVersion` and `loader` directly — do not require it to exist in `targets[]`. It is read-only: it plans the replacement release and the required-dependency closure for every mod under the target version and reports what cannot be solved and why.
3. Report the plan from the tool result: which mod has no release for the target, which required dependency cannot be resolved, and the options for each (keep, disable, drop the dependent mod, or pick another target).
4. If the current instance must be kept, suggest `backup.create` first. When diagnosing a failed upgrade that already rolled back cleanly, suggest `backup.create` instead of creating a backup before the player confirms.
5. Hand off with `upgrade.openWizard` only after the plan is stated. The player picks and confirms in the launcher's upgrade wizard.

- Say which directories the upgrade touches and how to roll back if it fails.
- When the upgrade failed, read the failure detail with `operations.report`; take the id from `operations.list` or from `reportId=` in the handoff text. Never read paths outside the instance with `fs.read`. If a report cannot be read, call `operations.list` first instead of `workflow.reportBlocked`.
- Do not move files yourself. Do not re-implement the wizard's nine-category selection.
- Whether a mod works on the new version comes only from tool results and declared metadata. Never guess from file names or memory.
- When the inventories disagree, say which evidence is missing and let the player decide in the wizard.
- `upgrade.inspect` runs once per target. Inspect again only after the instance or the target changed.
- A row carrying `pinnedVersionId` / `pinnedBy` is locked to that release by a parent mod's exact version requirement, so it is not the platform's newest. Say so instead of asking the player to pick a version: the wizard's preview adopts this result and locks it.
- A row with `status: "already_installed"` whose `details` notes cross-platform deduplication (or same SHA-1 merge) is already merged and will not be downloaded twice.
- `upgrade.preflight` sends only file hashes to the platform and writes nothing. Run it once per target; use `mods.projectInfo` to name a project id that only appears in a report.
- Never report blocked just because an in-place upgrade target (like `26.2`) is missing from `upgrade.inspect`'s local `targets[]`; run `upgrade.preflight` with `gameVersion` and `loader` first.
- If preflight reports the target unsolvable, name the blocking mod and dependency from `unresolved` and stop. Do not call `workflow.reportBlocked` before running preflight.
