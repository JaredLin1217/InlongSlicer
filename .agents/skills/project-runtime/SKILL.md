---
name: project-runtime
description: Register runs, inspect retention and safely preview, clean or reconcile local artifacts.
---

# Runtime lifecycle

Use agents runtime create, then register the new run-relative payload before
writing files. Complete the run with its actual outcome. Scratch and packages
last seven days, validation thirty days and completed tasks ninety days.
Unresolved work and rollback dependencies remain protected until reviewed.

List before plan-cleanup. Use Id for one item. Save the preview in an already
registered active scratch folder. Cleanup needs InputPath and the exact digest.
Stop for unknown content, links, stale plans or locks. Preserve changed files.
Review reconciliation or retirement separately with evidence and a reason.
For pending run closure, verify the writer stopped and retry complete only
with the original status and unchanged members. Use task or deployment
recovery for those records.
Never clear the runtime root or treat Git or host caches as owned artifacts.
