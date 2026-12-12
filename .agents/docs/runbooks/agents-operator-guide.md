# Operator guide

Use the local launcher in .agents/bin inside an installed repository. The
distribution provides bin/agents and scripts/agents.ps1. Run help to see each
verb and accepted arguments. JSON is the default. Options accept one or two
leading hyphens. Exit 0 means success, 1 failed checks, 2 invalid or blocked
actions and 3 review required. Conflict lists in a preview must be empty before
applying. Set AGENTS_READ_ONLY=1 or pass -ReadOnly for inspection.
For CI, require exit 0 and a validation result of `passed`. A review returns
exit 3 and `passed=false`. A failed check takes priority over a pending review.

## Working agreement

Read the latest goal and applicable instructions. Inspect relevant files and
Git first. For material work, run plan -Objective <goal> -Acceptance <outcome>.
Use -Path with comma-separated repository-relative files for a narrow plan or
validate changed. Without paths Changed inspects staged, unstaged and new paths.
Use validate checkpoint once for a handoff. Check the returned receipt and scope.
A narrow check cannot establish full coverage. The release gate is separate.

Read JSON with a parser. A background process with a legacy console encoding
can return escaped Unicode. If an older task reports index drift after changing
hosts, compare HEAD, the staged paths, worktree and recorded file hashes.
Older sessions could decode non-ASCII Git paths differently. After reviewing
the actual state, save a new revision with the expected revision number.
Preserve the old task bytes.

## After a fresh checkout

Run the installed doctor before upgrading. Git can change LF to CRLF on
checkout. Ownership checks accept a different line ending only when the
normalized bytes match the Git index and the alternate bytes match the saved
hash. Edits and mixed line endings still require review. Preview an upgrade
with the distribution CLI. A current installation should need no changes.

## Project checks

Check `doctor.project_checks` after installation. Zero means the tools verify
governance only. Review every local PowerShell script and its arguments before
using a repository. Project checks execute with your permissions. Preserve other
registrations when adding a check to `.agents/config.json`. The example assumes
your project already has a reviewed `checks/import.ps1` accepting `-Mode fast`.

```json
{
  "schema_version": "agents-config/v6",
  "consumer_checks": [
    {
      "path": "checks/import.ps1",
      "arguments": ["-Mode", "fast"],
      "paths": ["src/import/*", "tests/import/*"]
    }
  ]
}
```

Run `plan -Path src/import/example.csv`. Look for `product:checks/import.ps1`
in the checks array. A change to the wrapper selects its registrations. A
configuration change selects all registrations. An empty or omitted paths list
matches any change. Checkpoint runs all wrappers even on a clean checkout.
If the file or a wrapper disappears, restore it from reviewed history. An
upgrade never silently replaces missing settings with an empty check list.

Wrappers start in the project root. Keep temporary output in `$env:TEMP` and
return a nonzero process exit code on failure. Receipts store the exit code
and omit raw wrapper output and arguments. Run the reviewed wrapper locally
for diagnostics. Edits to Git-visible inputs during checks invalidate the result.
Keep credentials, customer data and side effects out of check scripts.

## Project evidence

Run memory recall with -Query, -Tag, -Module or -File (comma-separated), and
-Scope or -Expand as needed. memory recheck -VerifyOfficial compares official
documents live. memory export emits the expanded active set to stdout. memory
index and task index rebuild advisory views. Source files remain authoritative.

Prepare a reviewed copy of `.agents/templates/knowledge-entry.json` in a registered run.
Use memory promote -InputPath <path> -Automatic. Review semantic support,
verification time, source kind, hash and deadline before publication. Exclude
sensitive data. Automated official promotions verify live. Replace with a fresh
ID and supersedes, or use memory retract with status retracted and retracts.
Use canonical project-relative source paths with forward slashes. Pin durable
files outside Git internals, native Codex state and runtime. Changed checks
referenced files, including application code. Conflicts suspend recall even if
one source expires. Use a reviewed replacement with the same key and a new ID.
An explicit memory recheck returns exit 3 for evidence gaps.

Use `.agents/templates/task-input.json` in registered scratch space. task save -InputPath
<path> -ExpectedRevision 0 creates an immutable revision. Subsequent saves and
task complete require the actual revision. task list and task resume -Id <id>
check state. Inspect all reported drift. Never replay completed external actions.
After a crash, task reconcile requires Id, InputPath, ExpectedRevision, the
orphan revision's ExpectedDigest and a Reason. Multiple candidates need a choice.
For a recorded completion with an active artifact or run, inspect the matching
pointer in `.agents/runtime/state/v6/tasks` and all revisions first. Supply
the recorded completed revision number and its exact path and SHA-256 to the
same command. This only finishes that closure. Never edit status fields by hand.
Use task complete for normal closure. Runtime complete cannot close a task.

## Runtime

Run runtime create -Purpose <purpose>, then runtime register -RunId <id> -Path
.agents/runtime/runs/<id>/<new-directory> -Category scratch -Purpose <purpose>.
Write under that directory, then runtime complete -RunId <id> -Status completed,
failed or interrupted. Inspect runtime list -Expand. Ledger and state are scoped
to the active contract. Earlier data stays protected. Scratch and packages expire
after seven days, validation after thirty and completed tasks after ninety.
Deployment backups and unresolved failures require explicit retirement.

If inventory reports a pending run closure, inspect the run ID, status and
members in `.agents/runtime/ledger/v6/runs`. Verify that the writer has stopped.
Review interrupted locks or writes separately. Retry `runtime complete` with
the same run ID and the recorded status. Every payload must match the original
digest. Resuming preserves the original retention clock. Use task reconciliation
or deployment rollback for their respective records. Never edit the ledger
to make cleanup pass.

Preview runtime plan-cleanup -Id <artifact> or omit Id to inspect all. Store the
JSON in an already registered, open scratch folder. Use runtime cleanup -InputPath
<plan> -ExpectedDigest <digest>. Review exclusions and global blockers. Recheck
on any change. runtime retire needs Id and Reason. runtime reconcile takes the
observed record digest, Id and Reason for an interrupted delete, failed write
or abandoned lock. Preserve unknown bytes. Git state, host memory and external
caches remain outside this contract.

## Deployment

Use the installed plugin or distribution launcher. Choose deploy install,
migrate, upgrade, uninstall or rollback with -TargetPath <existing Git root>.
Preview using -DryRun, review the exact operations and apply using -Apply
-ExpectedDigest <plan_digest>. Rollback additionally requires -Id. The target
keeps its settings, knowledge, protected runtime and runtime ignore rule when
uninstalled. Hooks are separate, opt-in and require native trust review.

If doctor or a preview reports missing managed assets, compare the manifest
and files with the last verified installation in Git. Restore only the
reviewed version and preserve local edits. Do not remove entries to bypass
ownership checks. The catalog records when new files first became required.
An interrupted deployment needs its own rollback preview before another change.

## Official sources

sources check runs offline. sources compare makes explicit HTTPS requests to
official documents and reports drift without renewing review dates.
