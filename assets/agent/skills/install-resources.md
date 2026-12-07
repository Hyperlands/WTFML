id: install-resources
when: The player wants to add a mod, resource pack, or shader to the locked instance.
version: 1

1. Search with `resources.search`.
2. Tell the player which project you picked.
3. Install it by `projectId` with `resources.install`.

- `resources.install` does not need a repair transaction or a plan. Do not submit a repair plan just to install resources.
- Required dependencies are installed with the resource. Do not install them separately.
- `resources.install` only adds new files. It never replaces an installed version. If it returns `already_installed`, tell the player which file is already there.
- To replace or update a mod during a repair, or to switch versions, use `mods.installFix` inside a repair transaction instead (see the `repair-plan` skill).
- To undo an install, call `backup.restore` with the `backupId` that `resources.install` returned.
