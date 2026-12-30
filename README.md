# deskbox

`deskbox` is an alternative to Toolbx and Distrobox for immutable Linux desktops, built for Fedora Atomic.

### Why deskbox?

Toolbx and Distrobox are built on OCI/Podman containers, which are meant for single applications rather than a full operating system. On an immutable host, you quickly run into their limits when you try to run real background services, `snapd`, `libvirt`/QEMU virtual machines, nested containers, or low-level hardware tools—often forcing you back to layering packages onto the host. They also tend to share your host home directory directly, cluttering host configs, and struggle with desktop integration like polkit prompts, file dialogs, and system services.

`deskbox` uses raw LXC instead of Podman to run a real, `systemd`-backed Fedora workstation container with its own isolated home directory. You get a mutable system that behaves like a normal Fedora install—capable of running system daemons, VMs, and snaps—while still integrating cleanly with your host desktop for GUI apps, audio, notifications, tray icons, and links.

## Installation

You need `podman`, `lxc`, `xdg-dbus-proxy`, and a C++17 compiler installed on the host.

Run the installer as your normal user (do not use `sudo`):

```bash
./install.sh            # uses the same Fedora version as your host
./install.sh -r 45      # or pick a specific Fedora release
```

You will be prompted for a container name (for example, `dev`). Once installed, use:

```bash
deskbox-run dev         # open a shell (starts the container if stopped)
deskbox-stop dev        # gracefully stop the container (-k to force-stop)
deskbox-clone dev test  # create an instant copy-on-write clone
deskbox-rm test         # remove a container and its exported apps
```

## Uninstallation

Run as your normal user:

```bash
./uninstall.sh                      # pick a container interactively
./uninstall.sh -n dev               # remove a specific container
./uninstall.sh -n dev --keep-image  # keep the cached local rootfs image
```

Removing a container deletes its filesystem and any apps, icons, or CLI wrappers exported from it. Host-side services, wrapper scripts, polkit rules, and local images are cleaned up automatically once no containers remain.

## Features

- **Full mutable Fedora system:** Runs its own `systemd` init and system services, supporting `podman`, `libvirt`/QEMU, `snapd`, and hardware utilities without layering them onto the host.
- **Isolated home with host access:** Keeps a separate `/home` per container while exposing the host filesystem under `/run/host`.
- **Desktop and audio integration:** GUI apps (Wayland and X11/XWayland), PipeWire audio, desktop notifications, keyring/secrets, system tray icons, media controls, and XDG autostart work with your host session.
- **Window title tagging:** Container windows automatically append `[<container>]` to their title so you can tell them apart from host apps (disable per session with `DESKBOX_NO_TITLE_TAG=1`).
- **Host app and CLI integration:**
  - `deskbox-export` exports container GUI apps (`.desktop` entries + icons) and CLI binaries to your host launcher and `~/.local/bin`.
  - `host-exec` runs commands on the host with full TTY, pipes, exit codes, and tab completion.
  - `xdg-open` opens web links and non-file URIs on the host first and falls back to the container (override with `DESKBOX_LOCAL_XDG_OPEN=1` or `~/.config/deskbox-local-schemes`).
- **Passwordless multi-user entry:** Any active local user can enter a container via `deskbox-run`; matching accounts are provisioned automatically on first login.
- **Fast snapshots and clean shutdown:** Instant copy-on-write cloning on Btrfs/XFS via `deskbox-clone`, and automatic graceful container shutdown when the host powers off.

## Architecture

### Rootfs and LXC configuration
`install.sh` builds a Fedora image via `podman` from `Containerfile` (installing `core`, `standard`, `base-graphical`, `fonts`, `multimedia`, `printing`, and Wayland/X11 toolkits while stripping `tsflags=nodocs` and excluding host-conflicting boot, network, and kernel packages) and exports it into `/var/lib/lxc/<name>/rootfs` (as a Btrfs subvolume when `/var/lib/lxc` is on Btrfs).

Containers share `user`, `net`, and `ipc` namespaces with the host and use a private PID namespace for `systemd`. Host `/usr/lib/modules` is bind-mounted read-only so modules always match the running host kernel. `work.conf` clears LXC's default `common.conf` capability drops and drops only `CAP_MAC_ADMIN` so container packages cannot overwrite the host's live SELinux policy. Two LXC hooks run at container start:
- `lxc/mount-hook.sh` (`lxc.hook.mount`) detaches any `selinuxfs` mounts inherited under `/run/host` before `pivot_root`, ensuring both `libselinux` and Go tools like `snapd` consistently see SELinux as disabled inside the container.
- `lxc/autodev-hook.sh` (`lxc.hook.autodev`) bind-mounts host `/dev/*` into the container's private `/dev` while skipping TTYs, `ptmx`, `console`, and watchdog nodes.

### Multi-user entry and logind sessions
`deskbox-run` invokes `/usr/local/libexec/deskbox-run-helper` through `pkexec` (permitted for active local users via `50-deskbox-run.rules`). The helper reads the caller's UID from `PKEXEC_UID`, starts the container if stopped, creates the matching user account on first entry, and calls `deskbox-enter`, which attaches to a per-host-session `logind` scope anchored by `deskbox-session-anchor` (running `lxqt-policykit-agent`).

### Dual-bus D-Bus routers
Two host user units (`deskbox-dbus-proxy.service` and `deskbox-sys-dbus-proxy.service`) expose filtered sockets of the host session and system buses via `xdg-dbus-proxy`. Inside the container, two instances of `dbus-router/dbus-router.cpp` (`deskbox-dbus-router.service` and `deskbox-sys-dbus-router.service`) listen on `/run/user/$UID/deskbox-router` and `/run/user/$UID/deskbox-sys-router` with SASL `EXTERNAL` auth, `SCM_RIGHTS` FD passing, and XDG portal request/session path rewriting:
- **Session bus:** Routes portals, notifications, secrets, screensaver, StatusNotifierWatcher, MPRIS, and `org.freedesktop.Flatpak.*` to the host while keeping FileChooser and other session traffic local.
- **System bus:** Routes `NetworkManager`, `FirewallD1`, `BlueZ`, `UPower`, and `UDisks2` to the host while keeping container `systemd`, `polkitd`, `libvirtd`, and `snapd` local.

### Display title proxy
`display-proxy/display-proxy.cpp` runs as `deskbox-wayland-proxy.service` and `deskbox-x11-proxy.service`. It forwards Wayland and X11 traffic with `SCM_RIGHTS` FD passing (preserving zero-copy DMA-BUF/SHM/DRI3) and rewrites `xdg_toplevel.set_title`, `WM_NAME`, and `_NET_WM_NAME` to append `[<container>]`. If a proxy is unavailable or encounters unexpected protocol traffic, connections fall back directly to the raw host display sockets.
