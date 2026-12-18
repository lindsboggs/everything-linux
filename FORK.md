# Fork Provenance

This repository is a fork of [Reikooters/kerything](https://github.com/Reikooters/kerything) branched from **`v2.9.0`** (commit `df4a7ce99f85109b119e2510b7499ac808de1aaf`), licensed under **GPL-3.0-or-later**.

## Summary of Changes from Upstream v2.9.0

- **Compact search & indexing engine**: Replaced the upstream bigram/trigram index with a compact in-memory index, parallel TBB matching, cancellable off-thread virtualized search results, saved sort orders, and end-to-end creation time (`dc:`) and file attribute (`attrib:`) metadata.
- **Expanded Everything-compatible query language**: Added boolean grouping (`<...>`), `**` recursive wildcards, `size:`, `dm:`, `dc:`, `attrib:`, `parent:`/`infolder:`/`nosubfolders:`, `path:`, `len:`, `depth:`, `root:`, `startwith:`, `endwith:`, `wfn:`, `nodiacritics:`, `count:`, `dupe:`/`dupe:size`/`dupe:dm`, RE2 `regex:`, editable filter macros, bookmarks, and optional on-demand `content:` document search.
- **View-only exclusions**: Hidden files, system folders, and custom exclusion lists are evaluated view-only against the published index without triggering full-volume rescans.
- **Virtualized thumbnail grid**: Replaced the upstream Preview Pane with a toggleable thumbnail grid (`Ctrl+G`) using visible-range demand scheduling and system XDG thumbnailers (`glycin`, `ffmpegthumbnailer`), plus GIO `g_file_trash` integration.
- **On-demand privilege model**: Removed the always-on systemd service/socket units and `kerything` system group in favor of an on-demand `pkexec` root metadata helper bound to the GUI process via `PKEXEC_UID`, `/proc/<pid>/exe` inode verification, `SO_PEERCRED` abstract-socket rendezvous, kernel `pidfd` lifetime binding, and a private `CLONE_NEWNS` mount namespace for read-only Btrfs `fanotify` watches.
- **Scanner, stability & test hardening**: Fixed NTFS MFT / EXT4 / Btrfs scanner path and timestamp edge cases, added bounded streaming backpressure and overflow rescan backoff, hardened the daemon build flags, and added 9 self-contained CTest/QtTest suites.

## Third-Party Attributions & Licenses

- **Kerything**: `Copyright (C) 2026 Reikooters` and upstream contributors (`derickso`, `VitroidFPV`), licensed under **GPL-3.0-or-later** ([LICENSE](LICENSE)).
- **Flea**: XDG thumbnailer discovery, `%i`/`%u`/`%o`/`%s` argv expansion, URI/cache/failure identity, and visible-range demand scheduling in `kerything/ThumbnailCache.{h,cpp}` and `kerything/ResultsGrid.{h,cpp}` were adapted from [thisisgm/flea](https://github.com/thisisgm/flea) (`5da91810946b711c7af546fcc729a90d40284b01`, `Copyright (c) 2026 GM`), licensed under **MIT** ([LICENSES/Flea-MIT.txt](LICENSES/Flea-MIT.txt)).
- **utfcpp**: Vendored header-only UTF-8 library in `kerythingd/lib/utfcpp` retained from upstream.
