# InlongSlicer Project Structure

This repository is an InlongSlicer product checkout and an Agents 6 Consumer.

## Governance Layout

- `AGENTS.override.md` is the project-owned Codex entry point. It incorporates
  the managed `AGENTS.md` shared rules and applies the Consumer publication policy.
  Root `CLAUDE.md` imports the same project-owned entry point.
- `docs/agents/consumer-publication-policy.json` routes routine product commits
  and pushes through Consumer Checkpoint, product verification and fresh remote
  checks. A current explicit push request is its authorization; a Provider-gate
  exception and separate Provider evidence commit are not routine requirements.
  Provider distribution releases retain their own release-readiness gate.
- `.agents/managed.json` records the deployed version and owned file hashes.
- Use `.agents/bin/agents.cmd` on Windows or `.agents/bin/agents` on Unix.
  Run `doctor` to check the installed role, version and registered checks.
  Run `plan` before changes, `validate changed -Scope Consumer` during work
  and `validate checkpoint -Scope Consumer` for delivery.
- `.agents/config.json` registers the project guidance audit. Run the relevant
  slicer checks separately for product changes.
- `pwsh -NoProfile -File scripts/check-agents-guidance.ps1` checks project-owned
  guidance entry points, the Consumer publication boundary, resource references
  and retired operational instructions.
- `.agents/skills/` contains project-local skills, including the Inlong
  branding migration guardrails.
- `.agents/docs/runbooks/` contains operator procedures.
- `.agents/memory/entries/` holds immutable project knowledge. Recall checks
  source evidence. Preserve `docs/memory/entries/` as historical material.
- Under `.agents/runtime/`, `runs/` holds registered payloads, `state/v6/`
  holds current recovery pointers and locks, and `ledger/v6/` retains provenance.
  Keep archived runs and rollback dependencies. Preview cleanup before acting.
- Native hooks require separate trust review. Deployment leaves Codex settings
  unchanged.
- Deployment does not replace product files, local configuration, project
  knowledge, or project-owned skills.

## Product Layout

| Area | Purpose | Change guidance |
|---|---|---|
| `src/libslic3r/` | Slicing engine and geometry | Verify the affected Release target and a real slicing scenario. |
| `src/slic3r/` | Desktop application and GUI | Preserve Inlong identity and verify the Release application when changed. |
| `resources/profiles/` | Printer, process, and material profiles | Validate cross-profile relationships, not file presence alone. |
| `localization/i18n/` | Gettext sources using `InlongSlicer_*.po` | Rebuild catalogs and verify the staged runtime resource. |
| `cmake/`, `CMakeLists.txt`, `src/CMakeLists.txt` | Build, install, and package contracts | Verify the affected target before a full install. |
| `.github/workflows/` | CI and release automation | Keep platform and packaging behavior aligned with local build entry points. |
| `InlongSlicer_doc/` | Product-specific migration and operating records | Treat the branding migration record as the source of truth during upstream merges. |

## Build And Profile Validation

- Windows build entry points include `build_release_vs.bat` and
  `build_release_vs2022.bat`.
- Full packaging uses the `install` target; the scoped Inlong package uses
  `install_only_inlong` when configured.
- Open the affected printer, material, and process presets in the application
  after rebuilding their vendor caches.
- Build output under `build/` is generated local state. Do not hand-edit or
  treat it as tracked source evidence.

## Upstream And Branding Boundary

`origin` is the InlongSlicer fork and `upstream` is OrcaSlicer. Before an
upstream merge or branding-sensitive edit, read
`.agents/skills/inlong-branding-migration/SKILL.md` and
`InlongSlicer_doc/orcaslicer_to_inlongslicer_migration.md`. Preserve documented
external Orca contracts and dependency names unless a separate product change
authorizes their replacement.

## Runtime And Local State

Do not deploy or check in `.agents/runtime/`, `.workflow/`, live thread IDs,
context indexes, provider session/history, secrets, `.git/`, or generated build
output. Target-owned dirty product files remain protected during Agents
maintenance.

Agents-created test copies, diagnostics and backups are disposable only after
checking their provenance, current hashes, active users and recovery dependencies.
Installed applications, user data, source fixtures and uncommitted product changes
are not cleanup targets. Explicit user-directed legacy cleanup must record its
reviewed scope and deletions separately from the normal runtime retention policy.
