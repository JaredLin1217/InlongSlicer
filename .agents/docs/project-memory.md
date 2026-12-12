# Project memory

Use the deployed project-memory skill. Run
`.agents/bin/agents.cmd memory recall -Query <terms> -ReadOnly` before relying
on a previous finding. Use `.agents/bin/agents` on Unix. Add `-Expand` to
inspect sources and lineage. Use `memory recheck` to identify evidence gaps.

Current records live in `.agents/memory/entries/`. Keep the historical records
in `docs/memory/entries/` unchanged. Recheck their original sources before use.
Prepare new findings from `.agents/templates/knowledge-entry.json` in a
registered run and use `memory promote` to publish verified project knowledge.

Keep assumptions and unfinished work in registered `.agents/runtime/runs/`
payloads. Use `task list` and select an explicit ID for `task resume -Id <id>`.
Use `task save -InputPath <path> -ExpectedRevision <revision>` for new
revisions. Resolve any drift against the current checkout. Never replay
external actions from a prior record.

Follow `.agents/docs/runbooks/agents-operator-guide.md` for migration and the
versioned `.agents/docs/agents/runtime-policy.json` for normal retention.
Do not edit native/global Codex memory or settings, and do not automatically
share project knowledge.
