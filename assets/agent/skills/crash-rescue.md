id: crash-rescue
when: The game crashed or exited abnormally: diagnose the cause, repair, verify, report or roll back.
version: 5

Work inside the locked instance. `repair-plan` owns transactions, plans, commit rules and error codes; this skill owns diagnosis, the repair choice, the verification target and the report. When blocked, name the missing tool, permission, or fact.

## 1. Diagnosis

Start with `diagnostics.crashSnapshot` (`diagnostics.crash` also satisfies the gate); decide from `matchedRules`, `suspects` (`role` / `confidence` / `fileName`), `recommendedTests`, the `causes` under `crash` and evidence.

- The snapshot already carries what the first rounds used to re-collect: `instance` (memory, mod counts, Java requirement), `suspects` with their `fileName`, `mixinOwners`, and under `crash` the `causes` (type plus message) and `stackFrames`. Read those instead of spending a call on `instance.context`, `settings.get`, `mods.list(detail: full)` or `crash.readFull`.
- A high-confidence rule with enough evidence ends discovery; do not collect again, probe missing directories with `fs.list`, or `fs.read` a directory. Empty `matchedRules` is not permission to explore: do targeted reads first (`logs.search` for the exception, first `Caused by`, loader errors, `hs_err`), then decide.
- In `logs.search` / `logs.readRange`, use `source: "auto"` (or `resolvedSource`), not `"launcher"` / `"shared"` when `availableSources` lists only `"instance"`. Server sessions also have `latest` and `server/<file>`.
- `crash.readFull` only when the snapshot omits needed lines; `mods.analyzeCompatibility` / `mods.verifyFiles` only for mod evidence; `mods.bisect` only when static analysis cannot isolate a combination.
- When `crashSnapshot` already contains `fabricResolution` (`problems` / `fixLine` / `requiredMods`), go directly to the plan and do not rerun `mods.analyzeCompatibility`, `mods.dependencyGraph`, or `artifact.search` for it.
- Unknown compatibility is not confirmed incompatibility. Check Minecraft version, loader type, and loader version first.
- If `crashSnapshot` marks `staleCrashReport: true`, the old report is history: use `latestLaunch.summary`, `latestLaunch.logSource`, or `logs.tail` (`source: "launcher"`). If `matchesLockedInstance` is false, the report belongs to another instance: `suspects` and `recommendedTests` are empty by design, so go straight to `latestLaunch` and `logs.tail`, then reproduce with `instance.testLaunch`.
- If `matchedRules` includes `LOADER_LIBRARIES_MISSING`, or `diagnostics.startup` / `instance.integrity` reports profile or classpath issues, run `instance.repairCore` and check `changedFiles`. Empty `changedFiles` with profile issues means declarations are missing: follow `loader.inspect` -> `loader.install` -> `loader.attach` (a different version), not more log searches.
- For Java mismatch, `java.list` (no arguments) returns `data.details` with the majors. Do not guess `java.path`.
- Do not blame the first mod in a log: `related` entries and confidence `< 0.4` are clues only.

## 2. When not to repair

If a needed tool is missing, or there is no defect (for example an F3+C debug crash reported as `no_action_needed`), call `workflow.reportBlocked` right away. Do not open a transaction.

Before reporting blocked for core or loader files, finish that ladder and pass `requiredCapability` (for example `loader.install`).

## 3. Repair or blocker

- **Pre-flight**: run the `repair-plan` pre-flight only when the failure is at startup, in the loader, in core libraries or the classpath, or the root cause is still unknown. When a rule already names the cause (`HEAP_OOM`, `JAVA_VERSION_MISMATCH`, `DUPLICATE_MOD`, `CONFIG_PARSE_ERROR`), skip it and go straight to `repair.begin`.
- **Java runtime**: major mismatch with a compatible major in `java.list` and `java.autoSelect` `false`: call `java.select({major})` outside a transaction; inside one, set `java.autoSelect` to `"true"` with `settings.set`. If no compatible major exists, call `workflow.reportBlocked`.
- **Heap memory** (`HEAP_OOM`): set `memory.auto` to `"false"` if needed and raise `memory.xmx` well above the exhausted heap: at least +2048 MB, or 1.5x-2x current Xmx within available RAM (e.g. 4096 -> 6144-8192 MB). Do not rely only on `memory.suggest` when `modCount` is lower than the real count.
- **Non-heap memory** (direct buffer, metaspace, native thread): raising the heap makes these worse and `args.extraJvm` is restricted. Never change `memory.*` or create `options.txt`; call `workflow.reportBlocked`.
- **Configs**: a truncated or broken config with no backup or default copy: do not invent values or overwrite; call `workflow.reportBlocked`.
- **Mods and loaders**:
  - Prefer updating or reinstalling over disabling; verify downloads first. `mods.listVersions`, `mods.resolveProject`, `mods.resolveCompatibleSet`, and `mods.installFix` accept `source: "modrinth" | "curseforge"` (default `modrinth`); `mods.resolveProject` falls back to CurseForge fingerprint lookup. `resources.search` without `source` searches both and returns each row's `source` and `projectId`. `mods.resolveCompatibleSet` also checks installed mods' required dependencies; `mods.installFix` replaces a workspace jar with the same mod id and skips the same file/hash (`skippedExisting`, `alreadyInstalled`).
  - Disable with `mods.setEnabled` only when two copies of the same mod exist (disable the older), or a startup Mixin failure names the owning mod by id or JAR and no update tool exists (report `mitigated`); first check whether another version of the patched mod loads (`mods.dependencyGraph` lists dependents). If no owner is named, call `workflow.reportBlocked`. Report every disabled mod.
  - Do **not** disable mods for missing prerequisites (install them), corrupt or truncated archives (download again), dependency or API conflicts, generic mod-load errors, or world/entity/chunk crashes (can corrupt the save; cannot verify at `main_menu`). Call `workflow.reportBlocked` with no writes and no launches.
  - Old loader: check `loader.listVersions` / `loader.inspect`. If `loader.install` is unavailable, call `workflow.reportBlocked` with `requiredCapability` (`loader.install`) and stop; the mods are fine. If `loader.install` cannot finish (`invalid_arguments`: flat json without `inheritsFrom`), stop retrying: attach it when it is the loader you need, or report blocked. Same-version `loader.attach` is a no-op.

## 4. Verification

Target the failure with `repair.verify`: `milestone: "main_menu"`, `"process_started"`, or `"world_loaded"` with `quickPlay: {world}` when a world save exists. Unreproducible world/gameplay crashes are `fixed_unverified`; `main_menu` alone does not prove stability.

Read `failureSummary` / `failureSignals` before anything else; `repair.verify` names the mixin owner in `mixinOwners`, and `nonFatalSignals` is environment noise (authlib 401/403, DNS or connect timeouts, mod update check failures, `Can't ping`), not a failed repair. Commit rules are in `repair-plan`.

## 5. Report

Report with `workflow.finish`: `rootCause` (first matching UPPER_SNAKE_CASE id in `matchedRules`, otherwise `unknown`), `status`, `evidenceIds`, `report`, `unresolved`. `report` covers confirmed root cause with evidence ids, actual changes, verification milestone, missing/disabled features, rollback, unverified scenarios.

Statuses: `fixed_verified` (milestone reached, committed, checked after commit); `fixed_unverified` (committed, check incomplete); `mitigated` (worked around, never fixed); `not_fixed` (failed and rolled back); `needs_user` (missing tool, permission, approval, or outside fact).

When blocked: call `workflow.reportBlocked` with the required `task` (what you were doing), `reason` (`missing_capability` / `missing_permission` / `missing_information` / `not_retryable`) and `detail` (what is missing and what you already tried); add `requiredCapability`, `rootCause`, `status: "needs_user"` and `evidenceIds` when you have them. Then `workflow.finish` with `report` and `unresolved`.

Put structured fields in tool calls, not chat. End with a short plain-language summary in the player's language: root cause, changes, verification, rollback, unresolved. Do not output JSON.
