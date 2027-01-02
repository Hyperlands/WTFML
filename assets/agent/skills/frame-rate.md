id: frame-rate
when: The player says the game is slow or stutters and wants it faster; measure the running game, find the cause, change something, measure again.
version: 1

Work on the locked instance. Measure first: a change you cannot measure is a guess, and you report it as one.

## 1. Measure before you change anything

- `perf.sample` reads the game process of the locked instance while it runs: processor share of all logical cores, GPU utilisation of that process, working set and private memory, plus per-second averages. Default 10 seconds, at most 60; one sample at a time.
- It cannot see the frame rate. Ask the player for the number they see (F3 or an FPS overlay) and what they were doing. Without a frame rate you can describe utilisation but not call anything slow or fast.
- Sample while the player does what feels slow: walking, turning, standing in a crowded place. A sample taken at the title screen says nothing about gameplay.
- In the same round collect what the sample cannot: `instance.context` (memory, mod count, Java), `settings.get` (memory, Java, extra JVM arguments, process priority), `mods.list` for the rendering stack, and `logs.search` for renderer and driver lines.

## 2. Read the sample

| Sample | What it usually means | Next |
| --- | --- | --- |
| GPU close to 100% | the GPU is the limit | only cheaper rendering helps; say so |
| GPU well under 80% with a low frame rate, processor not saturated | something makes one side wait for the other between frames | search for known causes, see section 3 |
| Processor near 100% of all cores | the processor is the limit | look at mods, chunk loading, entity counts and the log |
| Working set near the heap limit and still growing | memory pressure | compare `memory.xmx` with `instance.context`; raising the heap is a change, not a diagnosis |

Never turn one sample into a cause. Take a second sample when the first looks odd.

## 3. Name the cause from sources, not from memory

- Do not name a mod, a version or a setting as the cause from memory. Search: put the game version, the loader, the renderer and the GPU vendor in the query, in Chinese and in English, and read two or three independent pages.
- If the sources disagree, say who says what and which one you trust.
- Check that what they recommend exists for this instance: `resources.search` for a mod or shader, `fs.read` for a config file under `config/`.
- A fix that exists only on a release page outside Modrinth or CurseForge, or that needs an arbitrary download, a driver change or a different render backend, cannot be applied from here: call `workflow.reportBlocked` with the reason and stop that path.

## 4. Change it

- Install a mod, resource pack or shader with `resources.install`. It needs no repair transaction; undo with `backup.restore` and the `backupId` it returns.
- Edit a config file or launcher settings inside a repair transaction: load the `repair-plan` skill first, then `repair.begin`, `fs.write` or `settings.set`, `repair.diff`, `repair.verify`, `repair.finish`.
- Never write outside the instance, never open the source save, and never disable a mod to make a number look better.

## 5. Measure again and report

- Repeat `perf.sample` the same way after the change and ask the player for the frame rate again. Report before and after side by side, or say plainly that you could not measure.
- `instance.testLaunch` and `repair.verify` show that the game still starts; they do not measure speed. Report a performance change as unverified until a second sample exists.

## 6. Server sessions

- Start with `server.overview`: server type and version, memory, the performance keys of the server properties file, mod and plugin counts, and how often the log reports falling behind.
- Read the falling-behind lines with `logs.search` before proposing anything.
- Server settings are changed on the server settings page, not from here: say what to change and why.
