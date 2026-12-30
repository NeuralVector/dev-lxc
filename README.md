# deskbox

Rootful, systemd-backed Fedora workstation container built on raw LXC for Fedora Atomic hosts (no `lxg`, no Incus/LXD daemon, isolated container `$HOME`).

## Repository Layout

```text
.
├── Containerfile                                   # Fedora base + core/standard/base-graphical/fonts/multimedia + Wayland toolkits
├── install.sh                                      # Builds/exports rootfs, provisions host + container
├── uninstall.sh                                    # Removes container, host services, exported apps, and local images
├── dbus-router/
│   └── dbus-router.cpp                             # Zero-dependency C++17 dual-bus D-Bus router (deskbox-dbus-router)
├── display-proxy/
│   └── display-proxy.cpp                           # Fail-open C++17 Wayland & X11 title-tagging proxy (deskbox-display-proxy)
├── host/
│   ├── deskbox-dbus-proxy.service                  # Host session bus xdg-dbus-proxy (%t/deskbox-bus)
│   ├── deskbox-sys-dbus-proxy.service              # Filtered host system bus proxy (%t/deskbox-sys-bus)
│   ├── deskbox-shutdown.service                    # Gracefully stops running LXC containers on host shutdown
│   ├── deskbox-run                                 # Host launcher (starts container, waits, attaches)
│   ├── deskbox-stop                                # Gracefully stop (or -k force-stop) a container
│   ├── deskbox-clone                               # CoW snapshot/clone any container (Btrfs snapshot / reflink)
│   ├── deskbox-rm                                  # Remove a single container and all of its host exports
│   ├── deskbox-run-helper                          # Scoped root helper for passwordless multi-user entry
│   └── polkit/
│       └── 50-deskbox-run.rules                    # Polkit rule allowing active local users to invoke deskbox-run-helper
├── lxc/
│   ├── config.tmpl                                 # Base LXC config template
│   ├── work.conf.tmpl                              # Privileges, namespaces, /sys, /run/host, hooks
│   ├── mount-hook.sh                               # Detaches inherited selinuxfs mounts under /run/host
│   └── autodev-hook.sh                             # Bind-mounts host /dev/* safely into private /dev
└── container/
    ├── bin/
    │   ├── host-exec                               # flatpak-spawn --host -- wrapper
    │   ├── deskbox-export                          # Export container .desktop apps & CLI binaries to host
    │   └── xdg-open                                # Host-first URI dispatcher with container fallback
    ├── bash-completion/
    │   ├── host-exec                               # Dynamic host bash-completion 2.x script
    │   └── deskbox-export                          # Bash completion for deskbox-export
    ├── libexec/
    │   ├── deskbox-enter                           # Root trampoline attaching into per-host-session logind scope
    │   └── deskbox-session-anchor                  # Per-session logind anchor + lxqt-policykit-agent
    ├── pam.d/
    │   └── deskbox-session                         # PAM config for container logind sessions
    ├── profile.d/
    │   └── 99-deskbox-session.sh                   # Wayland, PipeWire, D-Bus routers, XDG autostart
    ├── systemd/
    │   ├── system/
    │   │   ├── console-getty.service.d/
    │   │   │   └── override.conf                   # Sets TTYPath=/dev/lxc/console (avoids sys:rw VT clash)
    │   │   └── session-.scope.d/
    │   │       └── 10-delegate.conf                # Cgroup v2 delegation for session scopes
    │   └── user/
    │       ├── deskbox-dbus-router.service         # Dual-bus session D-Bus router (%t/deskbox-router)
    │       ├── deskbox-sys-dbus-router.service     # Dual-bus system D-Bus router (%t/deskbox-sys-router)
    │       ├── deskbox-wayland-proxy.service       # Fail-open Wayland title-tagging proxy (%t/deskbox-wayland)
    │       ├── deskbox-x11-proxy.service           # Fail-open X11/XWayland title-tagging proxy (/tmp/.X11-unix/X1xx)
    │       └── deskbox-autostart.target            # Wrapper to start xdg-desktop-autostart.target
    └── tmpfiles.d/
        └── host-links.conf                         # Symlinks /run/udev, /run/media -> /run/host/run/*
```

## Usage

### Install
Run as your normal user (never `sudo ./install.sh`):
```bash
./install.sh                  # defaults RELEASE to host /etc/os-release VERSION_ID
./install.sh -r 45            # override Fedora release
```

### Enter, Clone & Clean Up
```bash
deskbox-run dev               # interactive login shell (starts dev if stopped)
deskbox-run dev <command...>  # run a single command inside dev
deskbox-stop dev              # gracefully stop dev (use -k to force-stop)
deskbox-clone dev scratch     # instant CoW snapshot of any container (~0 B on Btrfs/XFS)
deskbox-rm scratch            # delete a single container + all its host exports
```

### Host Integration Inside the Container
- **Run commands on the host** (with full pipes, TTY, exit codes, and dynamic Tab completion):
  ```bash
  host-exec nmcli -t -f NAME,TYPE connection show | jq -R -s 'split("\n")[:-1]'
  ```
- **Export apps & binaries to the host (`deskbox-export`):**
  ```bash
  deskbox-export --app gemini-desktop        # export .desktop launcher + icons to host
  deskbox-export --bin nvim                  # export CLI wrapper to host ~/.local/bin
  deskbox-export --list                      # list exported apps & binaries
  deskbox-export --app gemini-desktop -d     # remove exported app from host
  ```
  Exported `.desktop` files live under `~/.local/share/applications/deskbox/<container>/` and private icons under `~/.local/share/icons/deskbox/<container>/`.
- **URI opening (`xdg-open`):** Non-`file://` URI schemes (`http://`, `https://`, `mailto:`, `magnet:`, custom OAuth schemes) open on the host first and fall back to the container if unhandled.
  - Per-app override: `DESKBOX_LOCAL_XDG_OPEN=1 <app>`
  - Persistent per-scheme override: add scheme names (one per line, e.g. `vscode`) to `~/.config/deskbox-local-schemes` or `/etc/deskbox-local-schemes`.
- **Window title indicator (`[<container>]`):** Both Wayland (`xdg_toplevel.set_title`) and X11/XWayland (`WM_NAME` / `_NET_WM_NAME`) windows automatically append ` [<container>]` to their title via `deskbox-display-proxy`. If a proxy is unavailable or encounters unexpected protocol traffic, sessions and connections fail open to the direct host display socket. Set `DESKBOX_NO_TITLE_TAG=1` to bypass the proxy for a session.
- **Direct host system D-Bus alias:** `host-dbus <cmd>`

### Uninstall
```bash
./uninstall.sh                     # interactive container picker, removes local Podman images
./uninstall.sh -n dev --keep-image # keep cached localhost/deskbox Podman image
```

## Architecture

- **Rootfs (`Containerfile` + `podman`):** Built from `registry.fedoraproject.org/fedora:${RELEASE}` with `tsflags=nodocs` stripped so man pages work, installing Fedora's `core`, `standard`, `base-graphical`, `fonts`, `multimedia`, and `printing` groups while excluding host-conflicting boot/network/firewall packages, plus `systemd`, `dbus-broker`, `polkit`, `lxqt-policykit`, `flatpak-spawn`, `bash-completion`, `xhost`, and `xdg-utils`. Exported via `podman export` and extracted into `/var/lib/lxc/<name>/rootfs`.
- **Namespaces & `/run/host`:** Shares `user`, `net`, and `ipc` with the host (`lxc.namespace.keep = user net ipc`) while keeping a private PID namespace for container `systemd`. `/run` is pre-mounted as `tmpfs` by LXC with host `/` recursively bind-mounted directly at `/run/host` (preserved by container `systemd` without a separate `/host` directory, matching the host's `/run/host -> ../` symlink so working directories translate cleanly across `host-exec`).
- **Dual-Bus Session D-Bus (`deskbox-dbus-router.service`):** C++17 router (`dbus-router.cpp`) with SASL `EXTERNAL` + `SCM_RIGHTS` FD passing and XDG portal request/session path rewriting. Listens on `/run/user/$UID/deskbox-router`, routing host portals, notifications, secrets, screensaver, StatusNotifierWatcher, `org.freedesktop.Flatpak.*`, and incoming host `MethodCall`s (MPRIS) to `/run/host/run/user/$UID/deskbox-bus` (`deskbox-dbus-proxy.service`) while keeping container FileChooser and all other session traffic local to `/run/user/$UID/bus`.
- **Dual-Bus System D-Bus (`deskbox-sys-dbus-router.service`):** Second `deskbox-dbus-router` instance on `/run/user/$UID/deskbox-sys-router`, routing `org.freedesktop.NetworkManager.*`, `org.fedoraproject.FirewallD1.*`, `org.bluez.*`, `org.freedesktop.UPower.*`, and `org.freedesktop.UDisks2.*` through the host's filtered `deskbox-sys-dbus-proxy.service` (so host `polkitd` sees an active host graphical session), while keeping container `polkitd`, `systemd`, `libvirtd`, and `snapd` on `/run/dbus/system_bus_socket`.
- **Fail-Open Display Title Proxy (`deskbox-wayland-proxy.service` & `deskbox-x11-proxy.service`):** Zero-dependency C++17 proxy (`display-proxy.cpp`) with `SCM_RIGHTS` FD forwarding (DMA-BUF/SHM/DRI3 stay zero-copy). Rewrites `xdg_toplevel.set_title` on Wayland (`%t/deskbox-wayland`) and `WM_NAME`/`_NET_WM_NAME` `ChangeProperty` requests on X11 (`/tmp/.X11-unix/X100..299`, with `xauth` cookie mirroring). Falls back to direct passthrough on protocol anomalies and to the raw host display sockets in `99-deskbox-session.sh` if a proxy service is down.
