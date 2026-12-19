id: repair-plan
when: Before any repair that writes files, mods, or settings: transaction steps, plan format, $from references, amendPlan, error codes.
version: 1

## Transactions

- `repair.begin` copies the instance into an isolated workspace and records a baseline of `mods/`, `config/`, `defaultconfigs/`, and `options`. It returns `workspaceId` and `transactionId`.
- Its disk budget comes from the measured scope size, not from a fixed limit. `diskBudgetMb` is optional and only raises it; a value below the measured scope is raised to it. A budget above the automatic ceiling (8 GB) needs the user's confirmation card, and a scope above 32 GB is refused. A transaction that never got a workspace does not block the next `repair.begin`.
- Every write in the transaction carries that `workspaceId`: `fs.write`, `mods.setEnabled`, `mods.installFix`, `mods.remove`, and `settings.set`. If you omit `workspaceId` (or `transactionId` on `repair.verify` / `repair.finish`) while the active transaction exists, the launcher fills it from that transaction; an explicit value is never overwritten and a wrong one is still rejected.
- `repair.diff` lists the changes. `repair.verify` runs an isolated test launch. `repair.status` shows the open transaction.
- `repair.finish` with `commit` re-checks source hashes and applies the diff in one step. Before it applies, the launcher backs up every overwritten or deleted file, so the player can restore it in one click. Do not call `backup.create` only for a commit.
- `repair.finish` with `rollback` discards the workspace.
- While a transaction is open, `backup.restore` and `instance.repairCore` are refused. Commit or roll back first.
- One instance has at most one open transaction. Never open a second one for the same attempt.

## The plan

For a repair with more than one write, or one that needs a test launch, submit one complete plan with `workflow.submitPlan`. Check it yourself before you submit.

- `goal`: at most 500 characters.
- `steps`: a JSON array of step objects, not a string. Each step has `tool`, `arguments`, and `reason`. Add `verify: true` on the verification step. Add `rollback` to say how the step is undone.
- Use internal tool names (`mods.setEnabled`, not `mods_set_enabled`) and the key `arguments`, not `args`.
- Order: `repair.begin` first, the writes, one verification step (`repair.verify`), `repair.finish` with `commit` last. Put the `commit` step in the plan.
- After a `repair.begin` step, later steps may omit `workspaceId` and `transactionId`; they are filled from the active transaction at run time. You can still refer to an earlier step's output (0-based) with `{"$from": "step:<N>.result.data.<field>"}`:
  - writes: `{"$from": "step:0.result.data.workspaceId"}`
  - `repair.verify` and `repair.finish`: `{"$from": "step:0.result.data.transactionId"}`
- `symptomKey` uses only ASCII letters, digits, and `_.:+|-` (no spaces). Or leave it out.
- Never open an empty transaction. Never run `repair.verify` without a concrete change to verify.

If the plan is rejected as invalid, fix the named field and resubmit once.

## Running the plan

1. Call each planned step with exactly the planned tool name and arguments. Do not add or drop fields. Fields with `$from` are filled in by the launcher.
2. After the writes, check `repair.diff`.
3. Verify with `repair.verify`. For multi-mod or modpack repairs that may uncover secondary errors, pass `keepWorkspaceOnFailure: true` so the workspace is preserved on failure; inspect `failureSummary`, `failureSignals`, and search `logArtifactId` with `artifact.search` before paginating with `artifact.read`.
4. Commit (`repair.finish` `commit`) only after verification passes. An `instance.repairCore` result with empty `changedFiles` and profile issues is not a completed core repair; use `loader.inspect` / `loader.install` / `loader.attach` next.
5. If verification fails with `keepWorkspaceOnFailure: true` and you find a concrete follow-up fix, call `workflow.amendPlan` to apply the extra change in the same `workspaceId` and re-run `repair.verify` on the same `transactionId` instead of rebuilding the workspace from scratch. If no viable fix remains, roll back once (`repair.finish` `rollback`) and call `workflow.reportBlocked`. Never retry `repair.verify` without a change and never commit a failed verification.

**A failed step stops all writes. Do not resubmit the whole plan.** Call `workflow.amendPlan` with `planSteps` set to only the steps that have not run yet. Executed steps, their results, and the open transaction are kept. The result reports `startIndex` (0-based); an out-of-range `$from` error lists the completed step count and the valid index range.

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
- `transaction_conflict`: check the open transaction with `repair.status`.
- `unsupported_operation` / `unknown`: read `previousErrorCode` / `planStep` first. Then stop, check `repair.status`, roll back if a transaction is open, or call `workflow.reportBlocked`.

## Resuming

- Continue from the first unfinished approved step. Use earlier results as evidence.
- Repeat a diagnostic or a test launch only after a relevant change, or when a new hypothesis needs it.
- Workflow snapshots attached to player messages describe the start of that turn. Later tool results take precedence.
