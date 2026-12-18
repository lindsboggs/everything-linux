# Everything for Linux

Fast, instant filename search across Linux block devices, built with C++26 and Qt 6. Inspired by Voidtools' *Everything* and forked from [Reikooters/kerything](https://github.com/Reikooters/kerything) (`v2.9.0`).

*Not affiliated with Voidtools.*

## Key Features

- **Direct low-level filesystem scanners** — reads NTFS Master File Tables (MFT), Btrfs trees (`BTRFS_IOC_TREE_SEARCH_V2`), and EXT4 inodes (`libext2fs`) directly, with a generic VFS fallback for other mounted filesystems. NTFS and EXT4 devices can also be scanned offline (unmounted).
- **Compact parallel search engine** — replaces gram-based indexing with a compact in-memory index, parallel TBB matching, cancellable off-thread virtualized results, RE2 regular expressions, and saved sort orders.
- **Everything-style query syntax** — boolean grouping, wildcards, path matching, size/date comparisons, attribute filters, duplicate detection, filter macros, bookmarks, and optional on-demand document text search.
- **View-only exclusions and visibility** — toggle hidden files, system folders, and custom exclusion rules instantaneously without rescanning volumes.
- **Details table & virtualized thumbnail grid** — switch between details view and an on-demand thumbnail grid (`Ctrl+G`) backed by system XDG thumbnailers (`glycin`, `ffmpegthumbnailer`) with visible-range demand scheduling and strict offscreen cancellation.
- **Live filesystem updates** — tracks live changes via `fanotify` (including mounted Btrfs subvolumes through a private read-only namespace mount) and `libudev`/`libmount` device monitoring, with overflow rescan backoff.
- **On-demand privilege separation** — no always-on root daemon, systemd service, socket unit, or dedicated system group. The GUI launches a short-lived root metadata reader via `pkexec` only while running.

## Architecture

Everything for Linux splits UI and disk metadata access into two binaries:

| Component | Binary | Privilege | Role |
| --- | --- | --- | --- |
| GUI | `/usr/bin/everything` | Unprivileged user | Qt 6 interface, in-memory index, search/sort engine, persistence, thumbnail grid, and file operations (`GIO` trash, D-Bus `FileManager1`). |
| Metadata reader | `/usr/lib/everything/everything-daemon` | `root` (via `pkexec`) | Block device discovery (`libblkid`/`libudev`/`libmount`), raw filesystem scanners, and `fanotify` live updates. |

### Privilege Boundary & Lifecycle

- **Narrow Polkit authorization**: `packaging/io.github.lindsboggs.everything-linux.policy` registers action `io.github.lindsboggs.everything-linux.daemon` with default `no` for all sessions. `packaging/50-everything.rules` allows passwordless launch of `/usr/lib/everything/everything-daemon` only for local, active (foreground seat) sessions in the `wheel` group.
- **Reverse rendezvous & peer verification**: The GUI opens a per-PID abstract Unix socket (`everything.app.<pid>`) and spawns `pkexec --disable-internal-agent /usr/lib/everything/everything-daemon <pid>`. The root helper never listens; it validates `PKEXEC_UID`, resolves the caller via `getpwuid`, checks `/proc/<pid>` UID and `/proc/<pid>/exe` device/inode against root-owned `/usr/bin/everything` (`AppIdentity::processMatches`), connects to the GUI's rendezvous socket, and both endpoints verify `SO_PEERCRED` (`AppIdentity::peerMatches`).
- **Kernel-enforced lifetime**: The helper opens a `pidfd` (`SYS_pidfd_open`) for the owning GUI PID and blocks on `poll()`; if the GUI exits, crashes, or receives `SIGKILL`—even mid-scan—the helper exits immediately via `_exit(0)`.
- **Private mount namespace**: Before watching Btrfs volumes, the helper calls `unshare(CLONE_NEWNS)`, switches propagation to `MS_REC | MS_SLAVE`, and mounts a private `tmpfs` over `/usr/lib/everything/runtime`. Temporary read-only top-level Btrfs mounts for `fanotify` exist solely inside that namespace and are torn down automatically by the kernel on exit, leaving host mounts and `/etc/fstab` untouched.
- **Daemon hardening**: `everything-daemon` is compiled with `-fstack-protector-strong`, `-fstack-clash-protection`, `-D_FORTIFY_SOURCE=3` (on optimized builds), `-D_GLIBCXX_ASSERTIONS`, `-fcf-protection` (x86), and full RELRO (`-z,relro -z,now`).

## Search Syntax & Shortcuts

The complete reference is built into the app under **Help > Search Syntax & Shortcuts**.

| Syntax | Meaning |
| --- | --- |
| `a b` / `a\|b` / `!a` / `<a\|b> c` | AND / OR (binds tighter than AND) / NOT / grouping |
| `"a b"` | Exact phrase (`\"` for a literal quote) |
| `*.mkv`, `a?c`, `/mnt/data/**/*.jpg` | Wildcards (`*`, `?`); a `/` matches the full path; `**` crosses folders |
| `ext:jpg;png`, `file:`, `folder:` | Extension list, files only, folders only |
| `size:>1gb`, `size:10mb..100mb` | File size comparisons and ranges |
| `dm:today`, `dc:2026-01-01` | Date modified / date created (keywords, comparisons, and `..` ranges) |
| `attrib:h`, `parent:/mnt/data/`, `path:x` | Attributes (`d` `l` `h` `s` `r`), direct children, full-path match |
| `len:>40`, `depth:2`, `root:` | Name length in characters, folder depth, top-level entries |
| `startwith:`, `endwith:`, `wfn:` | Prefix, suffix, or exact whole filename match |
| `case:`, `regex:`, `ww:`, `nodiacritics:` | Per-term case sensitivity, RE2 regex, whole-word, or diacritic-insensitive match |
| `dupe:`, `dupe:size`, `dupe:dm` | Duplicate detection by name, size, or date modified |
| `count:100` | Limit maximum result count |
| `content:"words"` | On-demand document text search (enabled via **Search > Words Inside Documents**) |
| `audio:` `video:` `image:` `doc:` `zip:` `exe:` | Editable filter macros |

| Shortcut | Action |
| --- | --- |
| `Ctrl+F` / `Ctrl+L` / `Alt+D` | Focus search box |
| `Ctrl+Shift+C` / `Ctrl+Alt+C` | Copy filename / copy full path |
| `Ctrl+D` / `Ctrl+Space` | Bookmark current search / search history |
| `Ctrl+H` / `Ctrl+G` | Toggle hidden files / switch details list and thumbnail grid |
| `F2` / `Del` / `Shift+Del` | Rename / move to trash / delete permanently |
| `Ctrl+=` / `Ctrl+-` / `Ctrl+0` | Zoom in / out / reset |
| `F5` | Refresh indexes |

CLI launch options: `everything [-s|--search QUERY] [-p|--path DIR] [-v|--version] [-h|--help]`.

## Build & Install

### Arch Linux (from a local checkout)

`PKGBUILD` builds directly from the repository checkout (`source=()`), runs the CTest suite and `desktop-file-validate` in `check()`, and packages the Qt-only build (`-DKERYTHING_WITH_KF6=OFF`):

```sh
git clone https://github.com/lindsboggs/everything-linux.git
cd everything-linux
makepkg -f
sudo pacman -U everything-linux-*.pkg.tar.zst
```

See [docs/install.md](docs/install.md) for dependencies, polkit `wheel` group authorization details, and clean uninstallation.

### CMake & CTest

Requires a C++26 compiler (GCC), CMake ≥ 4.2, Qt 6 (`Widgets`, `Core`, `Network`, `Concurrent`, `DBus`, `Test`), `onetbb`, `re2`, `e2fsprogs` (`ext2fs`, `com_err`), `util-linux-libs` (`blkid`, `mount`), `systemd-libs` (`libudev`), `glib2` (`gio-2.0`, `gio-unix-2.0`), and `polkit` (plus `KF6` if building with `-DKERYTHING_WITH_KF6=ON`).

```sh
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=g++ \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DKERYTHING_WITH_KF6=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The test suite comprises 9 self-contained QtTest binaries (`tst_filterparsing`, `tst_searchengine`, `tst_searchfilterutils`, `tst_visibility`, `tst_integrity`, `tst_singleinstance`, `tst_tier1_utils`, `tst_ntfs_mft`, and `tst_overflow_backoff`). Every test runs offscreen with isolated XDG directories under the build tree and a private D-Bus session bus, without touching system drives or user configuration.

## Compatibility Notes

To preserve settings and cached index compatibility with existing Kerything installations, the CMake project name remains `kerything`, `QApplication::setOrganizationName("Reikooters")` and `QSettings("Reikooters", "Kerything")` are intentionally retained, and caches/state are stored under `${XDG_CACHE_HOME:-~/.cache}/Reikooters/Everything` and `${XDG_STATE_HOME:-~/.local/state}/Reikooters/Everything`. The installed application name, desktop entry (`everything.desktop`), and window title are **Everything**.

## Credits & License

- **Upstream base**: Forked from [Reikooters/kerything](https://github.com/Reikooters/kerything) (`v2.9.0`, commit `df4a7ce`) by Reikooters and contributors (`derickso`, `VitroidFPV`). See [FORK.md](FORK.md) for fork provenance and differences.
- **Thumbnail grid & cache adaptation**: XDG thumbnailer routing, URI/cache/failure identity, and visible-range demand scheduling in `kerything/ThumbnailCache.*` and `kerything/ResultsGrid.*` are adapted from [thisisgm/flea](https://github.com/thisisgm/flea) (`Copyright (c) 2026 GM`, MIT — see [LICENSES/Flea-MIT.txt](LICENSES/Flea-MIT.txt)).
- **License**: Licensed under the **GNU General Public License v3.0 or later** (see [LICENSE](LICENSE)). Adapted Flea components remain MIT-compatible under [LICENSES/Flea-MIT.txt](LICENSES/Flea-MIT.txt).
