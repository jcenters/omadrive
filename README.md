# Omadrive

![Omadrive](docs/screenshot.png)

A native Synology Drive sync client built for [Omarchy](https://omarchy.org/) in C++ and Qt Quick — supporting both **x86_64** and **ARM64 / Apple Silicon** natively, with **Smart Sync** on-demand downloads and automatic offloading of unused files.

## Features

- **Native ARM64 & x86_64**: Built from standard C++17 and Qt 6 with zero x86-only binaries or emulation — runs natively on Apple Silicon (Asahi / Omarchy ARM64), Snapdragon, and x86_64 desktops.
- **Synology DSM Web API**: Connects directly to any DSM 6/7 Synology NAS over HTTP/HTTPS (`SYNO.API.Auth` + `SYNO.FileStation.*`), supporting `/home/Drive` (My Drive), Team / Shared Folders, 2FA/OTP codes, and optional self-signed TLS certificates.
- **Smart Sync (On-Demand + Auto-Offload)**:
  - Indexes remote NAS files as zero-byte cloud placeholders (`Cloud`) and downloads files only when needed (`Download` or `Open`).
  - Optional **FUSE3 virtual on-demand mount** exposes cloud-only files transparently in Folio, Plain, and terminal apps, hydrating on open.
  - Automatically offloads cleanly-synced, unpinned files that haven't been accessed in `N` days (configurable per folder) or when a local cache quota is exceeded (least-recently-used first).
  - **Pin** important files so they always stay available offline and are never auto-offloaded.
  - Never evicts files with unuploaded local edits.
- **Safe Two-Way Sync**: 3-way baseline sync with configurable direction (`Two-way`, `Download only`, `Upload only`), conflict handling (`Keep both`, `Prefer local`, `Prefer NAS`), atomic saves via `QSaveFile`, and reactive local watching.
- **Background Sync & Headless CLI**: One-click `systemd --user` service toggle (`omadrive daemon`) plus JSON-capable CLI subcommands.
- **Omarchy Native**: Live theme colors (dark & light), Hyprland corner rounding, XDG Desktop Portal folder picker, live Omarchy language switching (with RTL support), and keyboard-first shortcuts.

## Keyboard Shortcuts

| Key | Action |
|-----|--------|
| `Space` | Sync selected folder now |
| `C` | Connect or edit Synology NAS |
| `N` | Add sync folder |
| `E` | Edit selected folder |
| `P` | Pause or resume selected folder |
| `O` | Open local folder |
| `F` | Free unused Smart Sync files now |
| `B` | Toggle background sync service |
| `1` / `2` | Switch between Files and Activity |
| `Up` / `Down` | Select sync folder |
| `Delete` | Remove selected sync folder link |
| `?` | Show or hide keyboard shortcuts |
| `Q` | Quit |

## CLI

```bash
omadrive open                                 # Launch desktop app
omadrive status --json                        # NAS, tasks, architecture, FUSE3 & service status
omadrive list --json                          # List configured sync folders
omadrive sync [--task NAME] [--dry-run]       # Run one-shot sync
omadrive hydrate <task> <relative-path>       # Download an online-only file on demand
omadrive offload <task> <relative-path>       # Free local space for a cleanly synced file
omadrive pin <task> <relative-path>           # Pin file for offline access
omadrive unpin <task> <relative-path>         # Allow pinned file to be auto-offloaded
omadrive evict [--task NAME]                  # Run Smart Sync auto-offload now
omadrive pause [--task NAME]                  # Pause sync
omadrive resume [--task NAME]                 # Resume sync
omadrive service status|enable|disable        # Manage ~/.config/systemd/user/omadrive.service
omadrive daemon                               # Headless background sync & Smart Sync mounts
```

## Build & Test

```bash
bin/build
bin/test
cmake --install build --prefix ~/.local
```
