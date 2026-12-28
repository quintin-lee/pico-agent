# Desktop Release Operations

This document covers the desktop release pipeline (CI), the updater signing
key lifecycle, and the platform support policy decided for the v0.1.0 line.

## Release pipeline

- Tagging: `git tag v<version> && git push origin v<version>` triggers
  `.github/workflows/desktop-release.yml`, which builds macOS (aarch64),
  Linux (deb/rpm/AppImage), and Windows (NSIS/MSI) bundles via
  `tauri-apps/tauri-action`, then publishes the release directly
  (`releaseDraft: false` since v0.1.0+; earlier releases needed a manual
  `gh release edit --draft=false` flip).
- Backend dependency pins (csilk, csilk-ai, cmod, llhttp, yyjson) live in one
  place: `.github/actions/build-backend-deps/action.yml`, shared with `ci.yml`.
  Bump versions there only. csilk must stay >= v2.0.4 (C23 `bool` /
  `atomic_load_ptr` usage) and the Linux runner must provide GCC >= 13
  (ubuntu-24.04); the v0.1.0 release failed on ubuntu-22.04 / csilk v2.0.3.
- Updater artifacts (`createUpdaterArtifacts: true`) are minisign-signed and
  `latest.json` is uploaded with the release. The updater endpoint configured
  in `desktop/src-tauri/tauri.conf.json` points at the GitHub Releases static
  JSON URL.

## Updater signing key lifecycle

| Item | Value |
|---|---|
| Algorithm | minisign (ed25519) |
| Public key | embedded in `tauri.conf.json` → `plugins.updater.pubkey` |
| Private key (CI) | repo secret `TAURI_SIGNING_PRIVATE_KEY` (+ optional `TAURI_SIGNING_PRIVATE_KEY_PASSWORD` for encrypted keys) |
| Private key (local) | `~/.tauri/pico-agent.key`, auto-discovered by `scripts/build-desktop.sh` (also honors `TAURI_PRIVATE_KEY_FILE`) |

Key handling rules:

1. Generate once with `cargo tauri signer generate -w ~/.tauri/pico-agent.key`.
   Encrypted keys are preferred: set the password via
   `TAURI_SIGNING_PRIVATE_KEY_PASSWORD` (or `_FILE`/`_ENV` variants handled by
   `build-desktop.sh`). Encrypted key files are NOT auto-discovered without a
   password — the script errors out or skips them deliberately to avoid an
   interactive Tauri prompt failing the build.
2. Rotating the key requires a transition release: ship a build signed with
   the NEW key while `tauri.conf.json` still trusts the OLD public key is
   impossible — instead, embed the new pubkey first, publish an unsigned-or-
   old-key release that updates clients to accept it, then rotate. Treat the
   key pair as a long-lived credential: back it up offline, never commit it.
3. If the private key is lost, clients can no longer verify updates: the only
   recovery is a new pubkey in `tauri.conf.json` plus a manual-update release
   note. Store a backup of the key pair in the team password manager.

## Platform support policy (v0.1.0 line)

- **macOS: aarch64 only.** `macos-latest` is an ARM runner; Intel (x86_64)
  Macs are NOT supported by prebuilt bundles and cannot be added without a
  cross-compilation or `macos-13` (deprecated) matrix entry. Decision:
  document the limitation, revisit only if user demand materializes. Apple
  silicon has >95% share of new Mac sales; the maintenance cost of an Intel
  toolchain matrix is not justified for this release line.
- **Linux: x86_64 only** (deb/rpm/AppImage built on ubuntu-24.04).
- **Windows: x64 only** (NSIS + MSI). ARM64 Windows not covered.

## Verification checklist after each release

1. `gh release view v<version> --json assets` — all bundles present with `.sig`
   sidecars and `latest.json`.
2. Download `latest.json`, verify `version`, `pub_date`, and that every
   platform key has both `url` and `signature`.
3. Install one artifact per OS and confirm the app starts and the tray icon
   appears (Linux AppImage under Xvfb is enough for CI-style smoke).