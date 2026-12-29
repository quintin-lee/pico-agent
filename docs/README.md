# pico-agent Documentation Index

Start here for the project overview and quick start: [../README.md](../README.md).
Engineering constraints for AI agents live in [../AGENTS.md](../AGENTS.md);
release history in [../CHANGELOG.md](../CHANGELOG.md).

## Directory Guide

| Path | Contents |
|---|---|
| [cli.md](cli.md) | Full CLI subcommand reference, HTTP API endpoints, examples, and the Runner trust model |
| [configuration.md](configuration.md) | Environment variables, configuration files, auto-continuation, and SQLite migrations |
| [architecture/](architecture/) | System-level architecture documents (data models, security boundaries, subsystem contracts) |
| [design/](design/) | Feature design documents (UX flows, interaction contracts) |
| [deploy/](deploy/) | Deployment and operations guides |
| [protocol/](protocol/) | Generated JSON Schema for the `app-server` JSON-RPC protocol (`app-server-v2/`); regenerate with `./build/pico-agent app-server generate-json-schema --out docs/protocol/app-server-v2` |
| [development/](development/) | Developer-facing guides (testing, tooling) |
| [superpowers/](superpowers/) | Working documents: `specs/` (design specs) and `plans/` (implementation plans) |
| [tasks/](tasks/) | Task tracking notes |

## Key Documents

### Desktop

- [deploy/desktop-release.md](deploy/desktop-release.md) — release pipeline,
  updater signing key lifecycle, and the platform support policy

### Automations (Phase 4)

- [architecture/automations.md](architecture/automations.md) — thread-host scheduler,
  review queue, reusable thread templates, security boundaries
- [design/automations.md](design/automations.md) — feature design and UX flows
- [deploy/automations.md](deploy/automations.md) — deployment notes for the
  automation scheduler and desktop Automations view

### Design Specs & Plans (superpowers/)

- [design/2026-12-28-cloud-automation-scheduler-rfc.md](design/2026-12-28-cloud-automation-scheduler-rfc.md) — server-side automation scheduler RFC (draft; ships as migrations `V002`/`V003` + `src/application/automation/`)
- [specs/2026-12-29-files-rich-previews-design.md](superpowers/specs/2026-12-29-files-rich-previews-design.md) — Phase 5 files sidebar and rich previews (design)
- [specs/2026-12-22-tui-native-selection-design.md](superpowers/specs/2026-12-22-tui-native-selection-design.md) — TUI native drag selection
- [specs/2026-12-24-desktop-tui-share-design.md](superpowers/specs/2026-12-24-desktop-tui-share-design.md) — desktop/TUI share design
- [specs/2026-12-24-mermaid-realtime-render-design.md](superpowers/specs/2026-12-24-mermaid-realtime-render-design.md) — Mermaid realtime render design
- [plans/2026-12-29-files-rich-previews.md](superpowers/plans/2026-12-29-files-rich-previews.md) — Files rich previews implementation plan
- [plans/](superpowers/plans/) — per-feature implementation plans

### Development

- [development/testing.md](development/testing.md) — testing matrix: unit tests,
  E2E verification suites, sanitizer workflow, and the `vibe.sh` wrapper