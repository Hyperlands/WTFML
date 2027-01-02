id: frame-rate
when: The player says the game is slow or stutters and wants it faster; measure the running game, find the cause, change something, measure again.
version: 2

Work on the locked instance. Measure first: a change you cannot measure is a guess, and you report it as one.

## 1. Measure before you change anything

Three reads, all on the running game; send the independent ones in one round.

- `game.perf` returns frame times the game recorded itself over the last `seconds` (default 10, at most 60): average, 95th percentile and longest frame, how many frames took longer than 50 ms, and a per-second series. It needs the in-game-questions mod of a version that knows this query; when it answers that the mod is too old, ask the player for the number they see (F3 or an FPS overlay) instead.
- `perf.sample` reads the game process from outside: processor share of all logical cores, GPU utilisation of that process, working set and private memory. It cannot see frames.
- `instance.context`, `settings.get`, `mods.list` and `logs.search` give what neither of those can: memory, Java, extra JVM arguments, process priority, the rendering stack, renderer and driver lines.

Measure while the player does what feels slow: walking, turning, standing in a crowded place. A sample taken at the title screen says nothing about gameplay.

## 2. Read the numbers together

| What the reads show | What it usually means | Next |
| --- | --- | --- |
| GPU close to 100% | the GPU is the limit | only cheaper rendering helps; say so |
| GPU well under 80%, long frames, processor not saturated | one side waits for the other between frames | search for known causes, see section 3 |
| Processor near 100% of all cores | the processor is the limit | look at mods, chunk loading, entity counts and the log |
| Working set near the heap limit and still growing | memory pressure | compare `memory.xmx` with `instance.context`; raising the heap is a change, not a diagnosis |
| Frame times fine, but the processor works hard in a busy area | work that produces nothing | record exceptions with `perf.jfr`, see section 4 |

Never turn one reading into a cause. Repeat a read when the first looks odd.

## 3. Name the cause from sources, not from memory

- Do not name a mod, a version or a setting as the cause from memory. Search: put the game version, the loader, the renderer and the GPU vendor in the query, in Chinese and in English, and read two or three independent pages.
- If the sources disagree, say who says what and which one you trust.
- Check that what they recommend exists for this instance: `resources.search` for a mod or shader, `fs.read` for a config file under `config/`.
- A fix that exists only on a release page outside Modrinth or CurseForge, or that needs an arbitrary download, a driver change or a different render backend, cannot be applied from here: call `workflow.reportBlocked` with the reason and stop that path.

## 4. When the processor works for nothing

Some mod combinations throw and swallow thousands of exceptions per frame; the picture is correct and nothing is logged, but each one costs processor time.

- `perf.jfr` records the running game for `seconds` and counts only `jdk.JavaExceptionThrow`: how many were thrown, which classes, and which code positions threw them. It needs the setting that allows diagnostic commands, a Java runtime that ships `jcmd` and `jfr`, and the player's approval every time.
- Compare its exceptions per second with the frames from `game.perf` to get exceptions per frame. A handful per second is normal; thousands per frame is a defect.
- The fix is usually one side of the pair; search for the pair and the exception site before proposing anything.

## 5. Change it

- Install a mod, resource pack or shader with `resources.install`. It needs no repair transaction; undo with `backup.restore` and the `backupId` it returns.
- Edit a config file or launcher settings inside a repair transaction: load the `repair-plan` skill first, then `repair.begin`, `fs.write` or `settings.set`, `repair.diff`, `repair.verify`, `repair.finish`.
- Never write outside the instance, never open the source save, and never disable a mod to make a number look better.

## 6. Measure again and report

- Repeat `game.perf` and `perf.sample` the same way after the change. Report before and after side by side, or say plainly that you could not measure.
- `instance.testLaunch` and `repair.verify` show that the game still starts; they do not measure speed. Report a performance change as unverified until a second reading exists.

## 7. Server sessions

- Start with `server.overview`: server type and version, memory, the performance keys of the server properties file, mod and plugin counts, and how often the log reports falling behind.
- Read the falling-behind lines with `logs.search` before proposing anything.
- Server settings are changed on the server settings page, not from here: say what to change and why.
