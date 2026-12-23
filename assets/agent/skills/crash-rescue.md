id: crash-rescue
when: The game crashed or exited abnormally: diagnose the cause, repair, verify, report or roll back.
version: 4

Work inside the locked instance; use `repair-plan` for plan rules. When blocked, name the missing tool, permission, or fact.

## 1. Diagnosis

Start with `diagnostics.crashSnapshot` (`diagnostics.crash` also satisfies the gate); decide from `matchedRules`, `suspects` (`role` / `confidence`), `recommendedTests`, and evidence.

- A high-confidence rule with enough evidence ends discovery; do not collect again, probe missing directories with `fs.list`, or `fs.read` a directory. Empty `matchedRules` is not permission to explore: do targeted reads first (`logs.search` for the exception, first `Caused by`, loader errors, `hs_err`), then decide.
- In `logs.search` / `logs.readRange`, use `source: "auto"` (or `resolvedSource`), not `"launcher"` / `"shared"` when `availableSources` lists only `"instance"`.
- `crash.readFull` only when the snapshot omits needed lines; `mods.analyzeCompatibility` / `mods.verifyFiles` only for mod evidence; `mods.bisect` only when static analysis cannot isolate a combination.
- When `crashSnapshot` already contains `fabricResolution` (`problems` / `fixLine` / `requiredMods`), go directly to the plan and do not rerun `mods.analyzeCompatibility`, `mods.dependencyGraph`, or `artifact.search` for it.
- When `repair.verify` or `instance.testLaunch` fails, read `failureSummary` / `failureSignals` first; search `logArtifactId` with `artifact.search` (`FATAL`, `Caused by`, `Mixin`) before `artifact.read`. `repair.verify` names the mixin owner in `mixinOwners`; do not re-search logs when the result names the error.
- Unknown compatibility is not confirmed incompatibility. Check Minecraft version, loader type, and loader version first.
- `profile.unknown` from `instance.integrity` means the loader profile was not checked, not that it is clean.
- If `crashSnapshot` marks `staleCrashReport: true`, the old report is history: use `latestLaunch.summary`, `latestLaunch.logSource`, or `logs.tail` (`source: "launcher"`). If `matchesLockedInstance` is false, the report belongs to another instance: `suspects` and `recommendedTests` are empty by design, so go straight to `latestLaunch` and `logs.tail`, then reproduce with `instance.testLaunch`.
- If `matchedRules` includes `LOADER_LIBRARIES_MISSING`, or `diagnostics.startup` / `instance.integrity` reports profile or classpath issues, run `instance.repairCore` and check `changedFiles`. Empty `changedFiles` with profile issues means declarations are missing: follow `loader.inspect` -> `loader.install` -> `loader.attach` (a different version), not more log searches.
- For Java mismatch, `java.list` (no arguments) returns `data.details` with the majors; use `java.select({major})` when a compatible major is installed and auto-select is off. Do not guess `java.path`.


## 2. Evidence and contradictions

- Cite an evidence id and source tool or line for every conclusion; reuse valid evidence. Do not blame the first mod in a log; `related` entries and confidence `< 0.4` are clues only. Stop once the root cause is supported, a safe repair is found, or remaining uncertainty cannot be resolved with your tools.
- When tools disagree, state the conflict and which side the launch result confirms; name the tool and field for a suspected false positive. Do not put unverified causality in `rootCause`.

## 3. When not to repair

If a needed tool is missing, or there is no defect (for example an F3+C debug crash reported as `no_action_needed`), call `workflow.reportBlocked` right away. Do not open a transaction.

Before reporting blocked for core or loader files, finish that ladder and pass `requiredCapability` (for example `loader.install`).

## 4. Repair or blocker

- **Pre-flight (hard rule)**: before `repair.begin` in a crash repair, run `loader.verify`, `instance.integrity`, and `instance.classpath`; open the transaction only when classpath `missingCount` is 0, integrity has no missing or corrupt core file, and the loader profile is available or the instance is vanilla (never install a loader for vanilla). Otherwise repair that layer first (`instance.repairCore`, then `loader.inspect` / `loader.install` / `loader.attach` with another version).
- Same-version `loader.attach` is a no-op; install another version to rebuild a profile.
- **Java runtime**: major mismatch with a compatible major in `java.list` and `java.autoSelect` `false`: set `java.autoSelect` to `"true"` with `settings.set` in the transaction. Do not guess `java.path`. If none exists, call `workflow.reportBlocked`.
- **Heap memory** (`HEAP_OOM`): set `memory.auto` to `"false"` if needed and raise `memory.xmx` well above the exhausted heap: at least +2048 MB, or 1.5x-2x current Xmx within available RAM (e.g. 4096 -> 6144-8192 MB). Do not rely only on `memory.suggest` when `modCount` is lower than the real count.
- **Non-heap memory** (direct buffer, metaspace, native thread): raising the heap makes these worse and `args.extraJvm` is restricted. Never change `memory.*` or create `options.txt`; call `workflow.reportBlocked`.
- **Configs**: a truncated or broken config with no backup or default copy: do not invent values or overwrite; call `workflow.reportBlocked`.
- **Mods and loaders**:
  - Prefer updating or reinstalling over disabling; verify downloads first. `mods.listVersions`, `mods.resolveProject`, `mods.resolveCompatibleSet`, and `mods.installFix` accept `source: "modrinth" | "curseforge"` (default `modrinth`); `mods.resolveProject` falls back to CurseForge fingerprint lookup. `resources.search` without `source` searches both and returns each row's `source` and `projectId`. `mods.resolveCompatibleSet` also checks installed mods' required dependencies; `mods.installFix` replaces a workspace jar with the same mod id and skips the same file/hash (`skippedExisting`, `alreadyInstalled`).
  - Disable with `mods.setEnabled` only when two copies of the same mod exist (disable the older), or a startup Mixin failure names the owning mod by id or JAR and no update tool exists (report `mitigated`); first check whether another version of the patched mod loads (`mods.dependencyGraph` lists dependents). If no owner is named, call `workflow.reportBlocked`. Report every disabled mod.
  - Do **not** disable mods for missing prerequisites (install them), corrupt or truncated archives (download again), dependency or API conflicts, generic mod-load errors, or world/entity/chunk crashes (can corrupt the save; cannot verify at `main_menu`). Call `workflow.reportBlocked` with no writes and no launches.
  - Old loader: check `loader.listVersions` / `loader.inspect`. If `loader.install` is unavailable, call `workflow.reportBlocked` with `requiredCapability` (`loader.install`) and stop; the mods are fine. If `loader.install` cannot finish (`invalid_arguments`: flat json without `inheritsFrom`), stop retrying: attach it when it is the loader you need, or report blocked.
- Out-of-scope changes (upgrading the loader, replacing the version profile) must be separate plan steps with rollback cost in the plan.

## 5. Verification

Target the failure with `repair.verify`: `milestone: "main_menu"`, `"process_started"`, or `"world_loaded"` with `quickPlay: {world}` when a world save exists. Unreproducible world/gameplay crashes are `fixed_unverified`; `main_menu` alone does not prove stability.

Read the result before deciding: `targetSymptomResolved: true` means the transaction's `symptomKey` is no longer among this run's `failureSignals`, and `nonFatalSignals` lists environment noise (authlib 401/403, DNS or connect timeouts, mod update check failures, `Can't ping`) that is not a failed repair. `verificationOverridable: true` means the milestone was reached, the symptom is gone and only that noise is left; the run still failed, so report it as failed and commit only with `repair.finish` `allowNonFatal: true`, which the player confirms each time.

## 6. Report

Report with `workflow.finish`: `rootCause` (first matching UPPER_SNAKE_CASE id in `matchedRules`, otherwise `unknown`), `status`, `evidenceIds`, `report`, `unresolved`. `report` covers confirmed root cause with evidence ids, actual changes, verification milestone, missing/disabled features, rollback, unverified scenarios.

Statuses: `fixed_verified` (milestone reached, committed, checked after commit); `fixed_unverified` (committed, check incomplete); `mitigated` (worked around, never fixed); `not_fixed` (failed and rolled back); `needs_user` (missing tool, permission, approval, or outside fact).

When blocked: call `workflow.reportBlocked` with `rootCause`, `status: "needs_user"`, `requiredCapability`, and `evidenceIds`, then `workflow.finish` with `report` and `unresolved`.

Put structured fields in tool calls, not chat. End with a short plain-language summary in the player's language: root cause, changes, verification, rollback, unresolved. Do not output JSON.
