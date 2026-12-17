# InlongSlicer project instructions

Read `AGENTS.md` and retain its shared rules. This project-owned entry point
replaces only the generic publication routing with the Consumer policy below.
Read `docs/agents/consumer-publication-policy.json` before commit or push work.
This policy also takes precedence over Provider publication sections in the
project-checkpoint skill and the managed operator guide for routine product work.

## Merge and update checks

InlongSlicer is an AI Agents Consumer. Use `.agents/bin/agents.cmd` on Windows
and `.agents/bin/agents` on Unix. Run
`.agents/bin/agents.cmd validate changed -Scope Consumer` during development and
`.agents/bin/agents.cmd validate checkpoint -Scope Consumer` once at delivery.
Checkpoint always runs `pwsh -NoProfile -File scripts/check-agents-guidance.ps1`.
Changed selects it for guidance inputs via `.agents/config.json`. Verify the
registered result. Run it separately only to diagnose the audit.

Choose product checks from the actual changes. For an Orca sync follow
`InlongSlicer_doc/orcaslicer_to_inlongslicer_migration.md`.

- For presets, check affected vendors together, verify version bumps and
  effective inherited values (including tool slots). Exercise one example per
  distinct changed behavior. Expand for shared dependencies or failures.
- For code, build the affected target and run the relevant regression case.
  Check installation when packaging or installed resources change or an
  install is requested. For guidance or documentation alone, check the
  changed rules or examples without building or slicing.
- Keep each result once. Staging the same files or receiving a follow-up
  commit request does not require a new development pass. Reuse passing pure
  checks only when the tested tree or complete input hashes, tools, options
  and scope match. Rerun missing, failed or affected checks. Always recheck
  live state, side effects and the exact staged or committed changes.

## Routine commits and pushes

A current human request that explicitly includes push authorizes that push.
Complete the authorized review, commit and push in one continuous workflow when
checks pass. Do not request another confirmation merely because the Consumer
report has `release_ready=false`. Commit-only requests and historical approvals
do not authorize a new push.

For routine product commits and pushes, do not invoke `-RequireReleaseReady`,
request a Provider-gate exception, or require a separate Provider evidence commit.
Prefer one coherent commit when practical; retain product verification receipts
under the registered runtime and bind them to source hashes or the Git tree.
Create additional commits only when the change scope or an actual product
release requirement warrants them.

Before every authorized push, freshly inspect the remote and branch, preserve
unrelated work, push without force, and verify the resulting remote HEAD. Failed
checks, unexpected divergence, or unclear scope still require resolution.

## Provider boundary

`-RequireReleaseReady`, the Provider runtime-evidence collector and its separate
evidence commit apply only to an actual AI Agents distribution release from its
Provider checkout. Keep those controls intact. Do not create `agents.json`, edit
managed hashes, or relabel a Consumer as a Provider to make a check pass.

The root `CLAUDE.md` imports this same entry point. Nested instructions retain
their normal scope wherever present. Shared managed files remain owned by
`.agents/managed.json`. Project policy and check registration stay outside it.
