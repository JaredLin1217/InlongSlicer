---
name: project-checkpoint
description: Plan affected checks, verify a handoff, or review a project deployment and rollback.
---

# Delivery

Use the project's bin/agents launcher (inside .agents on installed projects).
Before material work, record boundaries, acceptance and expected effects. Run
plan with the intended paths. Run validate changed for affected work and validate
checkpoint once at delivery. Report actual receipt paths and gaps. Freshness and
commit identity matter. Provider publication requires committed evidence and
release verify -RequireReleaseReady. No success claim from missing evidence.
Review project_checks in Consumer doctor and product entries in plan.checks.
Report governance-only coverage when no product checks were registered.

For installation, migration, upgrade, rollback or uninstall, use the distribution
or the installed plugin with deploy and an explicit TargetPath. Review operations,
conflicts and the digest. Reuse that exact digest only for the authorized target
and operation. Stop for drift. Keep backups until explicitly retired.
