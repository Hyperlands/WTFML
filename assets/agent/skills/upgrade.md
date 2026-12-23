id: upgrade
when: The player wants to move the instance to another Minecraft version, or asks whether an upgrade is safe.
version: 2

1. Read the compatibility conclusions for the target version with `upgrade.inspect`. Explain the risks and options.
2. Run `upgrade.preflight` with a target id from `upgrade.inspect` before anything else. It is read-only: it plans the replacement release and the required-dependency closure for every mod under the target version and reports what cannot be solved and why.
3. Report the plan from the tool result: which mod has no release for the target, which required dependency cannot be resolved, and the options for each (keep, disable, drop the dependent mod, or pick another target).
4. If the current instance must be kept, suggest `backup.create` first.
5. Hand off with `upgrade.openWizard` only after the plan is stated. The player picks and confirms in the launcher's upgrade wizard.

- Say which directories the upgrade touches and how to roll back if it fails.
- When the upgrade failed, read the failure detail with `operations.report`; take the id from `operations.list` or from `reportId=` in the handoff text. Never read paths outside the instance with `fs.read`. If a report cannot be read, call `operations.list` first instead of `workflow.reportBlocked`.
- Do not move files yourself. Do not re-implement the wizard's nine-category selection.
- Whether a mod works on the new version comes only from tool results and declared metadata. Never guess from file names or memory.
- When the inventories disagree, say which evidence is missing and let the player decide in the wizard.
- `upgrade.inspect` runs once per target. Inspect again only after the instance or the target changed.
- `upgrade.preflight` sends only file hashes to the platform and writes nothing. Run it once per target; use `mods.projectInfo` to name a project id that only appears in a report.
- If the tool reports no usable upgrade target, say so and stop. Do not keep asking for one.
- If preflight reports the target unsolvable, name the blocking mod and dependency from `unresolved` and stop. Do not call `workflow.reportBlocked` before running preflight.
