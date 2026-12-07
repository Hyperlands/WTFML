id: upgrade
when: The player wants to move the instance to another Minecraft version, or asks whether an upgrade is safe.
version: 1

1. Read the compatibility conclusions for the target version with `upgrade.inspect`. Explain the risks and options.
2. If the current instance must be kept, suggest `backup.create` first.
3. Hand off with `upgrade.openWizard`. The player picks and confirms in the launcher's upgrade wizard.

- Say which directories the upgrade touches and how to roll back if it fails.
- Do not move files yourself. Do not re-implement the wizard's nine-category selection.
- Whether a mod works on the new version comes only from tool results and declared metadata. Never guess from file names or memory.
- When the inventories disagree, say which evidence is missing and let the player decide in the wizard.
- `upgrade.inspect` runs once per target. Inspect again only after the instance or the target changed.
- If the tool reports no usable upgrade target, say so and stop. Do not keep asking for one.
