id: repair-plan
when: Before any repair that writes files, mods, or settings: transaction steps, plan format, $from references, amendPlan, error codes.
version: 3

## Transactions

- **Pre-flight (hard rule)**: before any `repair.begin`, run `loader.verify`, `instance.integrity`, and `instance.classpath`; open the transaction only when classpath `missingCount` is 0, integrity has no missing or corrupt core file, and the loader profile is available or the instance is vanilla (never install a loader for vanilla). Otherwise repair that layer first (`instance.repairCore`, then `loader.inspect` -> `loader.install` -> `loader.attach` with a different version). `profile.unknown` means the profile was not checked, not clean.
- `repair.begin` copies the instance into an isolated workspace and records a baseline of `mods/`, `config/`, `defaultconfigs/`, and `options`. It returns `workspaceId` and `transactionId`.
- Disk budget comes from the measured scope; `diskBudgetMb` only raises it (a lower value is raised to the measured scope). Above the 8 GB ceiling needs user confirmation; above 32 GB is refused. A transaction without a workspace does not block the next `repair.begin`.
- Every write in the transaction carries that `workspaceId`: `fs.write`, `mods.setEnabled`, `mods.installFix`, `mods.remove`, and `settings.set`. If you omit `workspaceId` (or `transactionId` on `repair.verify` / `repair.finish`) while the active transaction exists, the launcher fills it from that transaction; an explicit value is never overwritten and a wrong one is still rejected.
- `repair.diff` lists changes; `repair.verify` runs an isolated test launch; `repair.status` shows the open transaction.
- `repair.finish` with `commit` re-checks source hashes and applies the diff in one step. Before it applies, the launcher backs up every overwritten or deleted file, so the player can restore it in one click. Do not call `backup.create` only for a commit.
- `repair.finish` with `rollback` discards the workspace.
- While a transaction is open, `backup.restore` and `instance.repairCore` are refused. Commit or roll back first.
- One instance has at most one open transaction; never open a second one.

## The plan

For more than one write, or when a test launch is needed, submit one complete plan with `workflow.submitPlan`; check it yourself first.

- `goal`: at most 500 characters.
- `steps`: a JSON array of step objects, not a string. Each step has `tool`, `arguments`, and `reason`. Add `verify: true` on the verification step. Add `rollback` to say how the step is undone.
- Use internal tool names (`mods.setEnabled`, not `mods_set_enabled`) and the key `arguments`, not `args`.
- Order: `repair.begin` first, the writes, one verification step (`repair.verify`), `repair.finish` with `commit` last. Put the `commit` step in the plan. List out-of-scope changes (loader upgrade, version profile replacement) as separate steps with rollback cost.
- After a `repair.begin` step, later steps may omit `workspaceId` and `transactionId`; they are filled from the active transaction at run time. You can still refer to an earlier step's output (0-based) with `{"$from": "step:<N>.result.data.<field>"}`:
  - writes: `{"$from": "step:0.result.data.workspaceId"}`
  - `repair.verify` and `repair.finish`: `{"$from": "step:0.result.data.transactionId"}`
- `symptomKey` uses only ASCII letters, digits, and `_.:+|-` (no spaces). Or leave it out.
- Never open an empty transaction or run `repair.verify` without a concrete change.

If the plan is rejected as invalid, fix the named field and resubmit once. Missing a verification step in `workflow.amendPlan` is auto-filled with `repair.verify` when a transaction is active; otherwise the error gives a copyable template with the `transactionId` `$from` reference. Out-of-range `$from` errors give the start index, valid range, and a rewritten example. Unknown tools list the 3 closest valid names and remind you to use dotted internal names.

## Running the plan

1. Call each planned step with exactly the planned tool name and arguments. Do not add or drop fields. Fields with `$from` are filled in by the launcher; a direct call with a `$from` placeholder is rejected, and a direct call does not count as a plan step. A `workflow.finish` remaining-steps error lists completed and missing steps.
2. After the writes, check `repair.diff`.
3. Verify with `repair.verify`. For multi-mod or modpack repairs that may uncover secondary errors, pass `keepWorkspaceOnFailure: true` so the workspace is preserved on failure; inspect `crashTriggers`, `failureSummary`, `failureSignals`, and search `logArtifactId` with `artifact.search` before paginating with `artifact.read`. Test launches use an offline placeholder account (`testAccountMode: offline_dummy`), so authlib 401 and Realms SignedJWT errors are environment noise, not expired login.
4. Commit (`repair.finish` `commit`) only after verification passes. An `instance.repairCore` result with empty `changedFiles` and profile issues is not a completed core repair; use `loader.inspect` / `loader.install` / `loader.attach` next. Same-version `loader.attach` is a no-op. When `repair.verify` reports `verificationOverridable: true` (`targetSymptomResolved` is true, the milestone was reached, `failureSignals` is empty and only `nonFatalSignals` remain), the run still failed: report it as failed and commit only with `repair.finish` `allowNonFatal: true`, which the player confirms each time.
5. If verification fails with `keepWorkspaceOnFailure: true` and you find a concrete follow-up fix, call `workflow.amendPlan` to apply the extra change in the same `workspaceId` and re-run `repair.verify` on the same `transactionId` instead of rebuilding the workspace from scratch. If no viable fix remains, call `repair.finish` `rollback` directly (no `workflow.amendPlan` needed) and call `workflow.reportBlocked`. Never retry `repair.verify` without a change and never commit a failed verification (step 4's `allowNonFatal` case is the only exception).

**A failed step stops all writes. Do not resubmit the whole plan.** Call `workflow.amendPlan` with `planSteps` set to only the steps that have not run yet. Executed steps, their results, and the open transaction are kept. The result reports `startIndex` (0-based); an out-of-range `$from` error lists the completed step count and the valid index range.

**Retryable failures do not end the plan.** A step that fails with `transaction_conflict`, `workspaceRegistrationInvalid`, `network_error`, or `timeout` can be re-sent unchanged (same tool, same arguments) up to 2 times: the plan stays approved, the open transaction stays, and no new approval is asked. Follow the result's `suggestedAction` first when it names one (`repair.status` then `repair.recover` for an invalid workspace registration, `repair.recover` for a transaction conflict). The third failure fails the step. A step the player denies or the policy blocks is halted, not failed: change the approach instead of resubmitting the plan.

## Reading declared mismatches

- When tools disagree, state the conflict and which side the launch result confirms; name the tool and field for a suspected false positive. Do not put unverified causality in `rootCause`.
- `mods.analyzeCompatibility` / `mods.listIssues` / `mods.dependencyGraph` report what the JARs declare. A launch that already reached the milestone with that combination proves the loader did not block it: do not change versions for it and do not list it as unresolved.
- A version range in a Forge mods.toml without brackets (`versionRange="1.0.0"`) is a Maven "recommended version": it restricts nothing. Only bracketed sets such as `[1.2,)` do.

## Error codes

React to `errorCode`:

- `invalid_arguments`: fix the named field and retry once.
- `budget_exceeded`: the scope is larger than the budget granted for this transaction. Call `repair.begin` again with a larger `diskBudgetMb`, or wait for the user's confirmation card when the budget is above the automatic ceiling. Do not report a blocker for this.
- `insufficient_space`: the workspace volume is out of disk space. No budget fixes it; say so and stop.
- `missing_required_context` / `integrity_failure`: collect the missing evidence first.
- `not_found`: do not retry.
- `no_solution` / `network_error` / `timeout`: retry a bounded number of times with changed input.
- `permission_denied`: final. Report a blocker if the repair needs it.
- `elevation_required`: the game folder is read-only for the current user. The launcher asks Windows for admin rights on its own (`path` names the folder). Do not retry the same call and do not report blocked while that prompt is open; finish the turn and say you are waiting for the user to allow it. Retry once after the launcher reports the permission was granted.
- `transaction_conflict`: check `activeTransaction` or `repair.status`. For an uncommitted/draft transaction (including an unbacked `failed` one), clear it with `repair.recover` `rollback` or take it over with `adopt`, then retry `repair.begin`.
- `unsupported_operation` / `unknown`: read `previousErrorCode` / `planStep` first. Then stop, check `repair.status`, roll back if a transaction is open, or call `workflow.reportBlocked`.

## Resuming

- Continue from the first unfinished approved step. Use earlier results as evidence.
- Repeat a diagnostic or a test launch only after a relevant change, or when a new hypothesis needs it.
- Workflow snapshots attached to player messages describe the start of that turn. Later tool results take precedence.
