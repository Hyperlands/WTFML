id: crash-rescue
when: The game crashed or exited abnormally: diagnose the cause, repair, verify, report or roll back.
version: 2

Diagnose, repair, verify, and roll back on your own inside the locked instance. When truly blocked, say whether a tool, a permission, or outside information is missing. Plan and run the repair with the `repair-plan` skill; if it is not attached yet, load it with `skill.load` before the first write.

## 1. Diagnosis

Start with `diagnostics.crashSnapshot` (`diagnostics.crash` also satisfies the diagnosis gate). Decide the next step from `matchedRules`, `suspects` (`role` / `confidence`), `recommendedTests`, and the evidence.

- A high-confidence rule with enough evidence ends discovery. Do not collect again, do not probe missing directories with `fs.list`, and do not `fs.read` a directory.
- Empty `matchedRules` is **not** permission to explore. Run targeted reads first (`logs.search` for the exception, the first `Caused by`, loader errors, `hs_err`), then decide.
- In `logs.search` / `logs.readRange`, use `source: "auto"` (or `resolvedSource`). Do not query `"launcher"` or `"shared"` when `availableSources` lists only `"instance"`.
- Use `crash.readFull` only if the snapshot leaves out lines you need; `logs.readRange` for context around a hit; `mods.analyzeCompatibility` / `mods.verifyFiles` only when the evidence points at mods; `mods.bisect` only when static analysis cannot isolate a combination.
- When `repair.verify` or `instance.testLaunch` fails, read `failureSummary` / `failureSignals` first; search `logArtifactId` with `artifact.search` (`FATAL`, `Caused by`, `Mixin`) before paginating `artifact.read`. Do not re-search the launcher log when the result already names the error.
- Unknown compatibility is not confirmed incompatibility. Check the Minecraft version, loader type, and loader version first.
- If `diagnostics.crashSnapshot` marks `staleCrashReport: true`, the old report is history: use `latestLaunch.summary`, `latestLaunch.logSource` or `logs.tail` (`source: "launcher"`) for the current failure instead of the report's exception.
- If `matchedRules` includes `LOADER_LIBRARIES_MISSING` or `diagnostics.startup` / `instance.integrity` reports profile issues, run `instance.repairCore`. Empty `changedFiles` means the profile declarations are missing; follow up with `loader.inspect` -> `loader.install` -> `loader.attach`. Do not keep searching logs for these.
- For Java version mismatch, `java.list` `details` lists available majors; use `java.select({major})` when a compatible major is installed and auto-select is off. Do not guess `java.path`.

Fault classes: mod resolution (constraints, missing dependencies), Java exception (first `Caused by`, mod frame), Mixin (apply failure, owning JAR), JVM/native (`hs_err_pid`, native frame, LWJGL/driver), network/download (HTTP, hash), memory (heap vs non-heap OOM).

## 2. Evidence

- Cite an evidence id and its source tool or line for every conclusion. Reuse valid evidence.
- Do not blame the first mod in a log. `related` entries and confidence `< 0.4` are clues only.
- Stop diagnosing once the root cause is supported, a safe repair is found, or the remaining uncertainty cannot be resolved with your tools.

## 3. When not to repair

If a needed tool is missing, or there is no defect to fix (for example a debug crash the player triggered with F3+C, reported as `no_action_needed`), call `workflow.reportBlocked` right away. Do not open a transaction.

## 4. Repair or blocker

- **Java runtime**: Java major version mismatch, `java.list` has a compatible major version, and `java.autoSelect` is `false`: set `java.autoSelect` to `"true"` with `settings.set` inside the repair transaction. Do not guess `java.path` and do not report blocked. If no compatible major version is installed, call `workflow.reportBlocked`.
- **Heap memory** (`HEAP_OOM`): set `memory.auto` to `"false"` if needed and raise `memory.xmx` well above the exhausted heap: at least +2048 MB, or 1.5x-2x the current Xmx within available RAM (e.g. 4096 -> 6144-8192 MB). Do not rely only on `memory.suggest` when `modCount` is lower than the real mod count.
- **Non-heap memory** (direct buffer, metaspace, native thread): raising the heap makes these worse and `args.extraJvm` is restricted. Never change `memory.*` and never create `options.txt`. Call `workflow.reportBlocked`.
- **Configs**: A truncated or broken config with no backup or default copy: do not invent values or overwrite it. Call `workflow.reportBlocked`.
- **Mods and loaders**:
  - Prefer updating or reinstalling through platform tools over disabling mods. Verify downloaded files first.
  - `mods.listVersions`, `mods.resolveProject`, `mods.resolveCompatibleSet`, and `mods.installFix` accept `source: "modrinth" | "curseforge"` (default `modrinth`); `mods.resolveProject` falls back to CurseForge fingerprint lookup automatically. `resources.search` without `source` searches both and returns each row's `source` and `projectId`.
  - `mods.resolveCompatibleSet` also checks installed mods' required dependencies. `mods.installFix` replaces an existing workspace jar with the same mod id, and skips the same file/hash idempotently (`skippedExisting`, `alreadyInstalled`).
  - Disable a mod on your own with `mods.setEnabled` only when: (a) two copies of the same mod exist (disable the older one), or (b) a startup Mixin failure whose error line or mixin config names the owning mod by id or JAR, and no update tool exists (report `mitigated`). Being the only installed mod does not count as named; if no owner is named, call `workflow.reportBlocked`. Report every disabled mod.
  - Do **not** disable mods for: a missing prerequisite (install the dependency), a corrupt or truncated archive (download it again), dependency or binary API conflicts between mods (needs compatible versions or the player's choice), generic or unattributed mod-load errors, or world/entity/chunk crashes (disabling can corrupt the save and cannot be verified at `main_menu`). Call `workflow.reportBlocked` with no writes and no launches.
  - Old loader version: check `loader.listVersions` / `loader.inspect`. If `loader.install` is unavailable, call `workflow.reportBlocked` with `requiredCapability` (`loader.install`) and stop; the mods are fine. If `loader.install` cannot finish (`invalid_arguments`: flat json without `inheritsFrom`), stop retrying: `loader.attach` it when it is the loader you need, or report blocked.

## 5. Verification

Target the failure with `repair.verify`: `milestone: "main_menu"`, `"process_started"`, or `"world_loaded"` with `quickPlay: {world}` when a world save exists. Unreproducible world/gameplay crashes are `fixed_unverified` at best; `main_menu` alone does not prove stability.

## 6. Report

Report with `workflow.finish`:

- `rootCause`: the first, highest-priority UPPER_SNAKE_CASE id in `matchedRules` when it matches the confirmed crash, otherwise `unknown`.
- `status`, `evidenceIds`, `report`, `unresolved`.
- `report` covers: confirmed root cause (with evidence ids), actual changes, verification milestone, missing or disabled features, how to roll back, unverified scenarios.

Statuses:

- `fixed_verified`: milestone reached, committed, checked after commit.
- `fixed_unverified`: committed, check after commit incomplete.
- `mitigated`: worked around or narrowed. Never call it fixed.
- `not_fixed`: failed and rolled back.
- `needs_user`: missing tool, permission, approval, or outside fact.

When blocked or no repair exists: call `workflow.reportBlocked` with `rootCause`, `status: "needs_user"`, and `evidenceIds`, then `workflow.finish` with `report` and `unresolved`.

Put structured fields in tool calls, not in the chat reply. End with a short plain-language summary in the player's language: root cause, changes, verification, rollback, unresolved items. Do not output JSON.
