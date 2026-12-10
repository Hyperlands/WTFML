id: inspection
when: The player asks for a health check or a read-only look at the instance, with no changes.
version: 1

Inspection is read-only: no writes, deletes, game launches, or repair transactions. Say plainly that the inspection changed nothing.

1. Start with `instance.context` and `diagnostics.startup`.
2. Then, only where it answers an open question, use `logs.search`, `logs.readRange`, `mods.list`, `instance.integrity`, and `diagnostics.crashSnapshot`.

- Collect at least one evidence item. Each check must establish a fact you do not have yet.
- Present findings as **Problem** / **Warning** / **OK**, most severe first. Each finding has an evidence id and the tool or line it came from.
- Mark anything the evidence does not settle as unconfirmed, and name the read that would settle it. Do not hide gaps behind "maybe" or "probably".
- End with concrete next steps you can carry out yourself if the player wants to go ahead.
