# dev-lxc

Rootful, systemd-backed Fedora workstation container built on raw LXC for Fedora Atomic hosts (no `lxg`, no Incus/LXD daemon, isolated container `$HOME`).

## Repository Layout

```text
.
├── Containerfile                                   # Fedora base + core/standard/base-graphical/fonts/multimedia + Wayland toolkits
├── install.sh                                      # Builds/exports rootfs, provisions host + container
├── uninstall.sh                                    # Removes container, host services, and local images
├── dbus-router/
│   └── dbus-router.cpp                             # Zero-dependency C++17 dual-bus D-Bus router
├── host/
│   ├── lxc-dbus-proxy.service                      # Host session bus xdg-dbus-proxy (%t/lxc-bus)
│   ├── lxc-sys-dbus-proxy.service                  # Filtered host system bus proxy (%t/lxc-sys-bus)
│   └── lxc-run                                     # Host launcher (starts container, waits, attaches)
├── lxc/
│   ├── config.tmpl                                 # Base LXC config template
│   ├── work.conf.tmpl                              # Privileges, namespaces, /sys, /host, autodev hook
│   └── autodev-hook.sh                             # Bind-mounts host /dev/* safely into private /dev
└── container/
    ├── bin/
    │   ├── host-exec                               # flatpak-spawn --host -- wrapper
    │   ├── lxc-export                              # Export container .desktop apps & CLI binaries to host
    │   └── xdg-open                                # Host-first URI dispatcher with container fallback
    ├── bash-completion/
    │   ├── host-exec                               # Dynamic host bash-completion 2.x script
    │   └── lxc-export                              # Bash completion for lxc-export
    ├── profile.d/
    │   └── 99-host-session.sh                      # Wayland, PipeWire, D-Bus routers, XDG autostart
    ├── systemd/
    │   ├── system/console-getty.service.d/
    │   │   └── override.conf                       # Sets TTYPath=/dev/lxc/console (avoids sys:rw VT clash)
    │   └── user/
    │       ├── dbus-router.service                 # Dual-bus session D-Bus router (%t/lxc-router)
    │       ├── dbus-sys-router.service             # Dual-bus system D-Bus router (%t/lxc-sys-router)
    │       └── container-autostart.target          # Wrapper to start xdg-desktop-autostart.target
    └── tmpfiles.d/
        └── host-links.conf                         # Symlinks /run/host, /run/udev, /run/media -> /host
```

## Usage

### Install
Run as your normal user (never `sudo ./install.sh`):
```bash
./install.sh                  # defaults RELEASE to host /etc/os-release VERSION_ID
./install.sh -r 45            # override Fedora release
```

### Enter & Run Commands
```bash
lxc-run dev                   # interactive login shell (starts dev if stopped)
lxc-run dev <command...>      # run a single command inside dev
```

### Host Integration Inside the Container
- **Run commands on the host** (with full pipes, TTY, exit codes, and dynamic Tab completion):
  ```bash
  host-exec nmcli -t -f NAME,TYPE connection show | jq -R -s 'split("\n")[:-1]'
  ```
- **URI opening (`xdg-open`):** Non-`file://` URI schemes (`http://`, `https://`, `mailto:`, `magnet:`, custom OAuth schemes) open on the host first and fall back to the container if unhandled.
  - Per-app override: `LXC_LOCAL_XDG_OPEN=1 <app>`
  - Persistent per-scheme override: add scheme names (one per line, e.g. `vscode`) to `~/.config/lxc-local-schemes` or `/etc/lxc-local-schemes`.
- **Export apps & binaries to the host (`lxc-export`):**
  ```bash
  lxc-export --app gemini-desktop        # export .desktop launcher + icons to host
  lxc-export --bin nvim                  # export CLI wrapper to host ~/.local/bin
  lxc-export --list                      # list exported apps & binaries
  lxc-export --app gemini-desktop -d     # remove exported app from host
  ```
- **Direct host system D-Bus alias:** `host-dbus <cmd>`

### Uninstall
```bash
./uninstall.sh                     # interactive container picker, removes local Podman images
./uninstall.sh -n dev --keep-image # keep cached localhost/dev-lxc Podman image
```

## Architecture

- **Rootfs (`Containerfile` + `podman`):** Built from `registry.fedoraproject.org/fedora:${RELEASE}` with `tsflags=nodocs` stripped so man pages work, installing Fedora's `core` and `standard` groups while excluding host-conflicting boot/network/firewall packages (`NetworkManager*`, `firewalld*`, `kernel*`, `dracut*`, `grub2*`, `shim*`, `linux-firmware*`, `microcode_ctl`, `plymouth*`, `selinux-policy*`, `chrony*`, `systemd-resolved*`, `openssh-server`), plus `systemd`, `dbus-broker`, `polkit`, `flatpak-spawn`, `bash-completion`, `xhost`, and `xdg-utils`. Exported via `podman export` and extracted into `/var/lib/lxc/<name>/rootfs`.
- **Namespaces & `/host`:** Shares `user`, `net`, and `ipc` with the host (`lxc.namespace.keep = user net ipc`) while keeping a private PID namespace for container `systemd`. Host `/` is recursively bind-mounted at `/host` (with `/run/host` symlinked to `/host` after container `systemd` mounts `/run` tmpfs).
- **Dual-Bus Session D-Bus (`dbus-router.service`):** C++17 router (`dbus-router.cpp`) with SASL `EXTERNAL` + `SCM_RIGHTS` FD passing. Listens on `/run/user/$UID/lxc-router`, routing host portals, notifications, secrets, screensaver, StatusNotifierWatcher, `org.freedesktop.Flatpak.*`, and incoming host `MethodCall`s (MPRIS) to `/host/run/user/$UID/lxc-bus` (`lxc-dbus-proxy.service`) while keeping all other session traffic local to `/run/user/$UID/bus`.
- **Dual-Bus System D-Bus (`dbus-sys-router.service`):** Second `dbus-router` instance on `/run/user/$UID/lxc-sys-router`, routing `org.freedesktop.NetworkManager.*`, `org.fedoraproject.FirewallD1.*`, `org.bluez.*`, `org.freedesktop.UPower.*`, and `org.freedesktop.UDisks2.*` through the host's filtered `lxc-sys-dbus-proxy.service` (so host `polkitd` sees an active host graphical session), while keeping container `polkitd`, `systemd`, `libvirtd`, and `snapd` on `/run/dbus/system_bus_socket`.

## Fixes & Gotchas Log

1. **Missing `user` in `lxc.namespace.keep`:** Omitting `user` causes LXC to clone `CLONE_NEWUSER`, which blocks mounting `sysfs` (`EPERM`). Fixed with `lxc.namespace.keep = user net ipc` and blank `lxc.idmap =`.
2. **SELinux context & AppArmor on Fedora:** Fedora LXC is built without AppArmor (`install.sh` strips `lxc.apparmor.profile` when `/sys/kernel/security/apparmor` is absent), and `lxc.selinux.context` must be the full 4-field `unconfined_u:unconfined_r:unconfined_t:s0-s0:c0.c1023` (bare `unconfined_t` fails `lxc_setup_keyring` with `EINVAL`).
3. **Host `/dev/ptmx` breakage:** Never bind-mount host `/dev` rw with `lxc.autodev = 0` and `lxc.pty.max > 0`—`lxc_setup_devpts_child()` unlinks host `/dev/ptmx`, breaking host PTYs. Fixed using `lxc.autodev = 1` + `lxc/autodev-hook.sh` to bind-mount host `/dev/*` into the container's private `/dev` tmpfs while skipping TTY/PTY/stdio/journal nodes.
4. **Hardware watchdog resets:** `autodev-hook.sh` originally exposed `/dev/watchdog` and `/dev/watchdog0` rw into the container, letting container `systemd` arm the host hardware watchdog (causing instant unlogged hard resets if the container stops or is killed). Fixed by excluding `watchdog|watchdog[0-9]*` in `lxc/autodev-hook.sh`.
5. **`pkexec` spawning `unlabeled_t` `[lxc monitor]`:** When `/usr/bin/lxc-start` comes from a host `systemd-sysext` without SELinux xattrs (`unlabeled_t`), launching it via `pkexec` leaves `[lxc monitor]` in `system_u:object_r:unlabeled_t:s0`, causing `Permission denied` on `lxc-attach`/`lxc-info` (`State: INVALID STATE`). Fixed by preferring `sudo` over `pkexec` in `install.sh`, `uninstall.sh`, and `host/lxc-run`.
6. **`user@1000.service` failing with `203/EXEC` (`Permission denied`):** On Fedora, `restorecon` maps `/var/lib/lxc(/.*)?` to `container_var_lib_t`, which downgraded to `unlabeled_t` and caused SELinux to deny `unconfined_t` `{ entrypoint }` on `/usr/lib/systemd/systemd`. Fixed in `install.sh` by extracting with `tar --numeric-owner --no-xattrs` and labeling with `chcon -R -h -t usr_t "$ROOTFS"`.
7. **First-boot linger & cold-boot `lxc-run` race:** Creating `/var/lib/systemd/linger/$CUSER` offline before `useradd` meant `systemd-logind` ignored it on first boot, and `lxc-run` attached before `/run/user/$UID` existed on cold starts. Fixed by running `loginctl enable-linger` + `systemctl start user@${HOST_UID}.service` after `useradd` in `install.sh`, and waiting up to 5 seconds in `host/lxc-run` for `/run/user/$HOST_UID/lxc-router`.
8. **`host-exec` flag parsing, stale binary, & completion path:**
   - `flatpak-spawn --host` parses flags like `-c`/`-s` as its own options unless `--` is present (`exec flatpak-spawn --host -- "$@"`).
   - `install.sh` now verifies `dbus-router/dbus-router` is newer than `dbus-router/dbus-router.cpp` (`-nt`) before reusing a prebuilt binary.
   - Bash-completion 2.x lazy-loads from `/usr/share/bash-completion/completions/host-exec` (not `/etc/bash_completion.d/`).
9. **Wayland socket detection & XDG autostart:** `99-host-session.sh` auto-detects `"$HOST_RUN"/wayland-[0-9]*` (often `wayland-1` on Sway) instead of hardcoding `wayland-0`, pushes live session vars into `systemctl --user`, and triggers `container-autostart.target` (wrapping `xdg-desktop-autostart.target`, which sets `RefuseManualStart=yes`).
10. **Foreground console (`lxc-start -n <name> -F`) deadlock:** Because `work.conf` mounts `/sys` read-write (`sys:rw`), systemd's `resolve_dev_console()` treats the container like a real host (it checks for read-only `/sys` rather than `detect_container()`), resolves `TTYPath=/dev/console` via `/sys/class/tty/console/active` → `/sys/class/tty/tty0/active` to the host's active VT (e.g., `/dev/tty3` → `/dev/lxc/tty3`), and deadlocks in `ppoll()` against `container-getty@3.service` while leaving `/dev/pts/0` without an `agetty`. Fixed by installing `container/systemd/system/console-getty.service.d/override.conf` (`TTYPath=/dev/lxc/console`) and enabling `console-getty.service` offline in `install.sh`.

## Known Open Items

- **Extra units from `core`/`standard`:** `systemd-udevd-varlink.socket`, `auditd.service`, `audit-rules.service`, `avahi-daemon.{service,socket}`, `cups.{socket,path}`, `upower.service`, `udisks2.service`, `mcelog.service`, and `systemd-oomd.{service,socket}` are pulled in by `core`/`standard` and can be added to the offline mask list in `install.sh`.
- **Host portal unique-name mismatch:** `xdg-desktop-portal` derives `/request/<sender>/` and `/session/<sender>/` paths from the host bus unique name, while `dbus-router` hands clients the container bus unique name. Harmless for unsupported portals (e.g., `GlobalShortcuts` on Sway), but worth adding path rewriting in `dbus-router.cpp` if any interactive host portal hangs waiting for a `Response` signal.
