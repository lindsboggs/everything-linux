# Building & Installing on Arch Linux

## Dependencies

Runtime dependencies (installed automatically by `pacman` from `PKGBUILD`):

- `qt6-base`, `re2`, `onetbb`, `e2fsprogs`, `util-linux-libs`, `systemd-libs`, `glib2`, `polkit`

Build dependencies:

- `cmake` (≥ 4.2), `gcc`, `make`, `pkgconf`, `desktop-file-utils`

Optional thumbnail providers:

- `glycin` — image thumbnails
- `ffmpegthumbnailer` — video thumbnails

## Build and Install

`PKGBUILD` builds directly from a local Git checkout (no source tarball download) using GCC, Qt 6 Release mode, and `-DKERYTHING_WITH_KF6=OFF`, and runs `desktop-file-validate` plus the full CTest suite during `check()`:

```sh
git clone https://github.com/lindsboggs/everything-linux.git
cd everything-linux
makepkg -f
sudo pacman -U everything-linux-*.pkg.tar.zst
```

If you need `makepkg` to install missing build dependencies automatically, run `makepkg -sf` instead of `makepkg -f`.

### Installed Files

- `/usr/bin/everything` — unprivileged Qt 6 GUI
- `/usr/lib/everything/everything-daemon` — on-demand root metadata reader
- `/usr/lib/everything/runtime/` — empty mountpoint directory for the helper's private `tmpfs`
- `/usr/share/polkit-1/actions/io.github.lindsboggs.everything-linux.policy` — Polkit action definition
- `/usr/share/polkit-1/rules.d/50-everything.rules` — Polkit `wheel` group rule
- `/usr/share/applications/everything.desktop` — application launcher entry (`Everything`)
- `/usr/share/icons/hicolor/{16,32,48,256}x.../apps/everything.png` — application icons
- `/usr/share/licenses/everything-linux/{LICENSE,Flea-MIT.txt}` — GPL-3.0 and Flea MIT licenses

No systemd service/socket units, `sysusers` entries, extra system groups, or boot hooks are installed.

## Polkit Authorization (`wheel` Group)

When **Everything** launches, the GUI starts the metadata reader via:

```sh
/usr/bin/pkexec --disable-internal-agent /usr/lib/everything/everything-daemon <gui-pid>
```

- The Polkit action `io.github.lindsboggs.everything-linux.daemon` defaults to `no` for all sessions.
- The packaged rule `/usr/share/polkit-1/rules.d/50-everything.rules` authorizes passwordless execution of `/usr/lib/everything/everything-daemon` **only** when the caller is in the `wheel` group and holds an active, local (foreground seat) session.
- Inside the helper, `everything-daemon` verifies `geteuid() == 0`, `PKEXEC_UID`, `/proc/<pid>` UID, and that `/proc/<pid>/exe` matches the root-owned `/usr/bin/everything` binary inode before connecting back over a per-PID abstract Unix socket verified with `SO_PEERCRED`.
- A kernel `pidfd` monitor terminates the helper immediately when the owning GUI exits or is killed.

Users not in the `wheel` group will not be granted automatic elevation by the default rule. To customize authorization (for example, to require an interactive authentication prompt or target a different group), override the rule in `/etc/polkit-1/rules.d/` with a lower numeric prefix than `50-everything.rules`.

## Uninstall

```sh
sudo pacman -R everything-linux
```

This removes all package-owned binaries, Polkit policy/rules, desktop entry, icons, and licenses. As with standard Arch packages, `pacman` leaves per-user configuration and cached indexes intact:

- `${XDG_CONFIG_HOME:-~/.config}/Reikooters/`
- `${XDG_CACHE_HOME:-~/.cache}/Reikooters/Everything/`
- `${XDG_STATE_HOME:-~/.local/state}/Reikooters/Everything/`

Remove those directories manually if you want a complete wipe of user preferences and saved indexes.
