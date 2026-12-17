# OrcaSlicer To InlongSlicer Migration Record

This file is the source of truth for keeping the fork fully Inlong branded after
upstream OrcaSlicer changes are merged. InlongSlicer follows OrcaSlicer main
for version and architecture. Use the [update workflow](#upstream-update-workflow)
for upstream changes. For a local edit consult the affected sections only.

The goal is not a blind text replacement. Some Orca references are retained
because they identify upstream comparison branches, retained external services,
or third-party dependency sources. Everything else should converge to the
Inlong naming, color, asset, profile, package, and runtime identity listed here.

## Canonical Inlong Identity

| Area | Canonical value |
| --- | --- |
| Product name, compact | `InlongSlicer` |
| Product name, display | `Inlong Slicer` |
| Command name | `inlong-slicer` |
| CMake project | `InlongSlicer` |
| GUI wrapper target | `InlongSlicer_app_gui` |
| Core library or executable target | `InlongSlicer` |
| System preset cache target | `generate_system_cache` |
| Windows GUI exe | `inlong-slicer.exe` |
| Windows core DLL | `InlongSlicer.dll` |
| Main exported entry | `inlongslicer_main` |
| Application key | `InlongSlicer` |
| Application id | `io.github.JaredLin1217.InlongSlicer` |
| GitHub repository | `JaredLin1217/InlongSlicer` |
| Dependency install prefix | `InlongSlicer_dep` |
| Primary accent color | `#D66C47` |
| Primary accent RGB | `214, 108, 71` |
| Primary accent normalized RGB | `214.0f / 255.0f, 108.0f / 255.0f, 71.0f / 255.0f` |
| Runtime config folder | `InlongSlicer` |
| Log folder | `data_dir/log` in portable builds, otherwise platform config under `InlongSlicer/log` |

Keep these values aligned in `version.inc`, `CMakeLists.txt`,
`src/CMakeLists.txt`, `src/libslic3r/libslic3r_version.h.in`, platform resource
templates, packaging scripts, CI, translations, and runtime messages.

## Allowed Orca References

Do not remove these without an explicit product decision:

- Git comparison/base names such as `inlong/orca-2.4-base`.
- `.git` refs, tags, logs, and remote branch names containing `orca`.
- Retained external Orca cloud and wiki URLs:
  - `https://www.orcaslicer.com/wiki`
  - `https://cloud.orcaslicer.com`
  - `https://auth.orcaslicer.com`
  - `api.orcaslicer.com`
  - `/orcaslicer-login`
  - `orca_state`
- Upstream Python plugin ABI and discovery contracts introduced on the 2.5
  development line, including `ORCA_PY_*`, `orca_version`,
  `[tool.orcaslicer.plugin]`, `orca_plugins`, `orca_stubgen`, upstream example
  scripts, and sandbox filenames. These remain compatible even though visible
  UI labels use Inlong branding.
- OrcaSlicer G-code producer detection, legacy Flatpak data-directory names,
  the `orcaslicer://` deep-link protocol, and imported `.orca_printer`,
  `.orca_bundle`, and `.orca_filament` package formats.
- Legacy Orca Arena names in InlongArena `renamed_from` metadata and their
  compatibility tests. Keep canonical names and links Inlong.
- Third-party dependency download origins that still live under SoftFever or
  Orca dependency repositories, for example `Orca-deps-wxWidgets`,
  `OrcaSlicer_deps`, and `orca_deps`.
- The `OrcaSlicer/OrcaSlicer-profile-validator` fixture archive is retained only
  to test compatibility with custom presets saved by older OrcaSlicer versions.
  Run those fixtures with the locally built InlongSlicer profile validator;
  validator binary downloads use the InlongSlicer nightly release.
- Historical notes that explicitly describe upstream comparison context, when
  they are not user-visible product identity.

If one of these needs to change, document the new service, protocol, branch, or
mirror first. Cloud login paths and callback parameters can be service contracts,
not just strings.

## Required Replacement Surface

Use the changed paths, conflict resolutions and their dependencies to select
the sections below. Keep the full list as a reference for identity migrations.

### Build And Target Names

- `version.inc`
  - `SLIC3R_APP_NAME`
  - `SLIC3R_APP_DISPLAY_NAME`
  - `SLIC3R_APP_KEY`
  - `SLIC3R_APP_CMD`
  - `SLIC3R_APP_ID`
  - `INLONGSLICER_VERSION`
- Top-level `CMakeLists.txt`
  - `project(InlongSlicer)`
  - dependency prefix `InlongSlicer_dep`
  - startup project `InlongSlicer_app_gui`
  - CPack package name, vendor, icon, registry key, shortcut, and installer file
    naming
  - gettext output names based on `SLIC3R_APP_KEY`
- `src/CMakeLists.txt`
  - target names
  - output names
  - Windows wrapper exe
  - macOS bundle resources
  - install target names
- Check source definitions first. Regenerate stale outputs only when needed
  to verify the affected target.

### Source Filenames And Symbols

- Root launcher/source files:
  - `src/InlongSlicer.cpp`
  - `src/InlongSlicer.hpp`
  - `src/InlongSlicer_app_msvc.cpp`
- Dev utilities:
  - `src/dev-utils/generate_system_cache.cpp`
  - platform templates under `src/dev-utils/platform`
- Network and printer agents:
  - `InlongCloudServiceAgent`
  - `InlongPrinterAgent`
  - `ICloudServiceAgent` and `IPrinterAgent` call sites
  - factory registration and include paths in `NetworkAgentFactory`
- Logging, crash, exception, CLI, upload, and validation messages must say
  `InlongSlicer` or `Inlong Slicer` unless they identify an allowed external
  service.
- Search for stale symbols such as `OrcaCloudServiceAgent`,
  `OrcaPrinterAgent`, `OrcaSlicer_profile_validator`, `OrcaSlicer.cpp`,
  `OrcaSlicer.hpp`, `orca_slicer`, and `orcaslicer` outside the allowlist.

### UI Brand Color

Use Inlong accent `#D66C47` consistently for product-colored UI accents.

Required source anchors:

- `src/libslic3r/Color.hpp`
  - `ColorRGB::INLONG()`
  - `ColorRGBA::INLONG()`
- GUI code that uses hard-coded accent colors, including wx color values such as
  `wxColour("#D66C47")` or `wxColour(0xD6, 0x6C, 0x47)`.
- Web resources:
  - `resources/web/dialog/css/common.css`
  - `resources/web/dialog/css/theme.css`
  - `resources/web/guide/**`
  - `resources/web/model/**`
  - `resources/web/homepage/**`
- SVG icons and image assets that previously used the Orca accent.
- Flatpak branding colors in
  `scripts/flatpak/io.github.JaredLin1217.InlongSlicer.metainfo.xml`.

When changing color in the future, update all code, CSS, SVG, web, and bitmap
asset sources together. Do not leave mixed brand accents.

### Logos, Icons, And Images

Required resource names should use `InlongSlicer` or `inlong`:

- `resources/images/InlongSlicer.png`
- `resources/images/InlongSlicer.ico`
- `resources/images/InlongSlicer.icns`
- `resources/images/InlongSlicer.svg`
- `resources/images/InlongSlicerTitle.*`
- `resources/images/InlongSlicer_about*.svg`
- `resources/images/InlongSlicer_gradient*.svg`
- `resources/images/inlong_bed_pct_left.svg`
- `resources/profiles/Custom/inlongslicer_bed_texture.svg`

Also check:

- README logo references.
- About dialog image references.
- Windows `.rc.in` icon paths.
- macOS `Info.plist.in` icon paths.
- Linux desktop/AppImage/Flatpak icon paths.
- Web homepage icons and account icons.
- Staged runtime resources copied into `build/src/<config>/resources`.

### Web Resources

Required Inlong paths and commands include:

- `resources/web/inlong`
- `resources/web/guide/4inlong`
- homepage commands such as `homepage_inlong_login_or_register`,
  `homepage_inlong_logout`, and `get_inlong_login_info`
- visible text such as `Inlong Cloud Account`
- translation keys may use an `inlong` prefix when the key was introduced for
  this fork

Keep Bambu-specific text where it is actually about Bambu printers or Bambu
cloud. Keep Orca cloud/wiki URLs only under the allowlist.

### Profiles And Presets

Profile migration is high risk. Change names, references, and validation
together.

Required top-level profile identities:

- `resources/profiles/INLONG`
- `resources/profiles/InlongArena.json`
- `resources/profiles/InlongArena/`
- `resources/profiles/InlongFilamentLibrary.json`
- `resources/profiles/InlongFilamentLibrary/`

Check all JSON keys and values:

- `name`
- `vendor`
- `inherits`
- `compatible_printers`
- `compatible_prints`
- `default_filament_profile`
- `default_materials`
- `printer_model`
- `printer_variant`
- any embedded profile names in process, machine, and filament presets

For preset identity, loading or cache changes, rebuild the affected cache and
load representative presets in InlongSlicer. For value changes use the scoped
checks in `AGENTS.override.md`.

### Calibration And Handy Models

Files bundled with the product should use Inlong names:

- `resources/calib/filament_flow/Inlong-LinearFlow.3mf`
- `resources/calib/filament_flow/Inlong-LinearFlow_fine.3mf`
- `resources/handy_models/InlongCube_v2.3mf`
- `resources/handy_models/InlongToleranceTest.drc`
- `resources/handy_models/Inlong_stringhell.drc`

If model metadata inside these files contains product names, inspect and update
the archive contents as well. Do not rely only on the outer filename.

### Localization

Required gettext names:

- `localization/i18n/InlongSlicer.pot`
- `localization/i18n/<locale>/InlongSlicer_<locale>.po`
- runtime resources `resources/i18n/<locale>/InlongSlicer.mo`

Update visible product strings in all supported locales. Avoid changing
unrelated translations while doing brand migration.

Regenerate or update translations with the repo scripts:

```powershell
scripts\run_gettext.bat
```

If only compiling `.po` to `.mo` on Windows, use the repo's `tools/msgfmt.exe`
when available.

### Packaging And Platform Integration

Check the affected platform integration points:

- Windows:
  - `src/dev-utils/platform/msw/InlongSlicer.rc.in`
  - `src/dev-utils/platform/msw/InlongSlicer-gcodeviewer.rc.in`
  - `src/dev-utils/platform/msw/InlongSlicer.manifest.in`
  - CPack/NSIS package name, registry key, icon, shortcut, and installed exe
- macOS:
  - `src/dev-utils/platform/osx/Info.plist.in`
  - bundle display name
  - bundle id
  - app icon
  - file association names
- Linux:
  - `src/dev-utils/platform/unix/io.github.JaredLin1217.InlongSlicer.desktop`
  - `src/dev-utils/platform/unix/build_appimage.sh.in`
  - `src/dev-utils/platform/unix/build_linux_image.sh.in`
  - Flatpak manifest and metainfo under `scripts/flatpak`
  - Docker scripts and AppImage output names
- CI:
  - `.github/workflows/build_*.yml`
  - release artifact names
  - issue and PR templates

Changing package ids, bundle ids, installer registry keys, update identities, or
protocol handlers can break installed-user behavior. Do it intentionally and
verify upgrade and fresh-install behavior.

### Documentation And Agent Assets

Keep documentation consistent:

- `README.md`
- `AGENTS.md`
- `CLAUDE.md`
- `.agents/README.md`
- `.agents/skills/inlong-branding-migration/SKILL.md`
- `.claude/commands/*` if a matching legacy command exists
- `.github/pull_request_template.md`

Do not duplicate the full checklist in many places. Link back to this document.

## Upstream Update Workflow

1. Inspect local work and record the pre-merge Inlong commit. Set `$incoming`
   to the verified SHA fetched for this update. Review the incoming changes
   from the common ancestor before resolving conflicts.

```powershell
git status -sb
$before = git rev-parse --verify HEAD
git diff --name-status "$before...$incoming" --
```

2. Preserve unrelated work. Once the reviewed merge result is staged, use
   its tree to check filenames, deletions and changed Orca references. This
   includes manual conflict fixes. Exclude historical memory only from the
   branding text search. For a completed merge use the merge SHA
   for `$after` and its first parent for `$before`. Stop on Git errors.

```powershell
$after = git write-tree
git diff --name-status $before $after --
git diff --no-color -U0 -G '[Oo][Rr][Cc][Aa]' $before $after -- ':!.agents/memory/**' ':!docs/memory/**' |
    Select-String '^(\+\+\+ |[+-].*orca)'
```

3. Compare affected names, assets and source definitions with the identity
   table and allowlist. Inspect changed binary assets directly. For a global
   rename or an unverified baseline, expand to tracked filenames and content
   (`git ls-files` and `git grep -inI orca`). Exclude generated output from
   source review.
4. Run the applicable checks in `AGENTS.override.md` against the resolved
   result. For startup or runtime identity changes verify the built executable,
   loaded resources and fresh log together. Verify the final tree still
   matches the tested result before publication.

## Deterministic Profile IDs (2026-09-08)

The upstream product identity scheme is retained verbatim: `OF` followed by six
base62 digits, minted from the fixed namespace and the effective material
vendor/type/base-name triple. The prefix and UUID namespace are compatibility
contracts, not brand strings. Use `scripts/inlong_id_tool.py`; it replaces the
older `assign_vendor_setting_ids.py`. Keep the fork's
`scripts/filament_id_snapshot.json` synchronized with the actual Inlong profiles.

INLONG's approved system ID migration preserves all material names and tuning:

| Material | Previous ID | Deterministic ID |
| --- | --- | --- |
| INLONG ABS | IF201 | OFNmFHz4 |
| INLONG HIPS | IF202 | OFsJHymG |
| INLONG PA6 | IF203 | OFODz6Al |
| INLONG PAEK | IF204 | OFQBAaL7 |
| INLONG PATH-CFGF | IF205 | OFNKQ4ON |
| INLONG PC | IF206 | OFY9FEcg |
| INLONG PEEK | IF207 | OFvBDEKj |
| INLONG PET-CFGF | IF208 | OFpMcYY6 |
| INLONG PETG-CFGF | IF209 | OFG7cUEc |
| INLONG PLA | IF210 | OFP4H4J2 |
| INLONG PPA-CFGF | IF211 | OFRktLCL |
| INLONG PPS-CFGF | IF212 | OFG0tstI |
| INLONG TPU | IF213 | OFOr9TlK |
| INLONG VXL | IF214 | OFXqccCC |

This changes system profile identity, not saved user data. Old project or tray
associations using those `IF` IDs may require reselecting the material. Do not
silently rewrite live user profiles. Bambu `GF` and Qidi `QD_` identifiers remain
external protocol values; user `P` IDs remain reserved. The new C++ boundary
helpers use `to_inlong_filament_id` / `from_inlong_filament_id` internally while
leaving protocol payload keys and values unchanged.

Homepage `orca_userlogin` / `orca_useroffline` callbacks and legacy
`get_orca_login_info` / `homepage_orca_*` requests remain accepted as local bridge
aliases. New homepage controls and requests use Inlong names; cloud hosts and
authentication URLs keep their existing service contracts.

InlongArena's `renamed_from` metadata also retains the former Orca Arena printer
names, `Generic ... @OrcaArena` names, and older `OrcaArena Generic ...` names.
These are read-compatibility aliases for imported presets, not product display
names. Preserve existing Inlong aliases alongside them. Canonical `name`,
`inherits`, `printer_model`, compatible-profile links and filenames remain Inlong.
Do not remove the legacy aliases during future branding passes or rewrite user
files to make compatibility checks pass.

## Common Pitfalls

### Profile Tool Compatibility During Upstream Sync

Run `scripts/inlong_profile_tool.py check --strict` with a repeated `--vendor`
for affected bundles. One invocation already checks cross-vendor identities.
Include dependents for a library change. Use `version-check --base <before>`
to catch missing version bumps on bundle edits. For legacy layout compatibility use
`--fork-compatible` only when applicable. It preserves curated index order,
scalar spellings and legacy per-extruder arrays in fork bundles. Do not apply
`normalize`, `fix-variant` or `update-index` across curated bundles merely to
satisfy upstream formatting expectations: those commands can remove fields or
collapse values that the fork still uses. Preview transformations in disposable
copies and review semantic differences first.

When adding upstream filament-library entries, compare the incoming manifest
with the previous upstream merge base. Add its actual new entries to the fork
manifest; do not replace the curated fork index with the entire upstream index.
Keep original Orca library names when composing historical reference trees for
`legacy-compat`; they are saved inheritance identities, not current product names.

### Other Pitfalls

- Review both sides of renames before staging the intended changes.
- Runtime resources under `build/src/<config>/resources` can be locked while
  the app is running.
- `.mo` files and binary model archives can hide stale product text.
- CMake cache can retain old `OrcaSlicer_dep` paths until the dependency build
  directory is cleaned or reconfigured.
- Cloud login paths and callback parameters may be external service contracts.
- Profile JSON names, file names, and `inherits` values must be changed
  together.
- Do not touch `.git` refs or logs just to make text search clean.

## Stale References to Reject

- `OrcaSlicer.pot` output paths in active tools.
- `OrcaSlicer_profile_validator`.
- `OrcaCloudServiceAgent` or `OrcaPrinterAgent`.
- Canonical `OrcaArena` or `Orca Filament Library` profile names (the explicit
  `renamed_from` exception above is only for loading older presets).
- `OrcaSlicer` image/icon/desktop/package/metainfo names.
- stale `deps/build/OrcaSlicer_dep` output when evaluating a clean dependency
  build.
