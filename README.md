# deskbox

`deskbox` is an alternative to Toolbx and Distrobox for Linux desktops, especially immutable ones like Fedora Atomic, openSUSE Aeon, and similar systems.

### Why deskbox?

Toolbx and Distrobox are built on OCI/Podman containers, which are meant for single applications rather than a full operating system. You quickly hit their limits when you try to run real background services, `snapd`, `libvirt`/QEMU virtual machines, nested containers, or low-level hardware tools, which often forces you back to layering packages onto the host. They also share your host home directory by default, cluttering host configs, and struggle with desktop integration like polkit prompts, file dialogs, and system services.

`deskbox` uses raw LXC to run a real, `systemd`-backed workstation container (Fedora, Debian, Ubuntu, Arch Linux, or a custom image) with its own isolated home directory. You get a mutable system that behaves like a normal Linux install (capable of running system daemons, VMs, and snaps) while still integrating cleanly with your host desktop for GUI apps, audio, notifications, tray icons, and links.

## Installation

You need `lxc`, `xdg-dbus-proxy`, `polkit`, and either `podman` or `docker` on a `systemd`-based Linux host.

Run the installer as your normal user (do not use `sudo`):

```bash
./install.sh                              # matches your host distro (or defaults to Fedora)
./install.sh -d ubuntu -r 24.04 -n dev    # Ubuntu 24.04 container named "dev"
./install.sh -d debian -r trixie          # Debian Trixie container
./install.sh -d arch                      # Arch Linux container
./install.sh -d fedora -r 45              # Fedora 45 container
./install.sh -i <oci-image> -n custom     # any custom systemd-capable OCI image
```

The temporary OCI build image is removed automatically after installation (pass `--keep-image` to retain it).

Once installed, use:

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
./uninstall.sh -n dev --keep-image  # keep any cached local deskbox images
```

Removing a container deletes its filesystem and any apps, icons, or CLI wrappers exported from it. Host-side services, wrapper scripts, polkit rules, and any cached local images are cleaned up automatically once no containers remain.

## Features

- **Multiple distros:** Built-in recipes for Fedora, Debian, Ubuntu, and Arch Linux, plus `--image` support for custom systemd-capable OCI images.
- **Full mutable system:** Runs its own `systemd` init and system services, supporting `podman`, `libvirt`/QEMU, `snapd`, and hardware utilities without layering them onto the host.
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
`install.sh` builds an OCI image from `images/<distro>/Containerfile` using `podman` or `docker`, installs packages and compiles `deskbox-dbus-router` and `deskbox-display-proxy` inside the guest's own libc/libstdc++ ABI (so no host compiler is needed and glibc mismatches cannot occur), exports the rootfs into `/var/lib/lxc/<name>/rootfs` (as a Btrfs subvolume when `/var/lib/lxc` is on Btrfs), and removes the temporary build image afterward.

Containers share `user`, `net`, and `ipc` namespaces with the host and use a private PID namespace for `systemd`. `install.sh` auto-detects host/guest kernel module paths (`/usr/lib/modules` vs `/lib/modules`), LXC's `common.conf`, and `console-getty.service`, strips unused host LSM directives (`lxc.apparmor.profile` when AppArmor is absent, `lxc.selinux.context` when SELinux is absent), clears LXC's default capability drops so only `CAP_MAC_ADMIN` is dropped, and masks conflicting guest services (`NetworkManager`, `systemd-networkd`, `firewalld`, `ufw`, `apparmor`, PipeWire/PulseAudio). Two LXC hooks run at container start:
- `lxc/mount-hook.sh` (`lxc.hook.mount`) detaches any `selinuxfs` mounts inherited under `/run/host` before `pivot_root`, ensuring both `libselinux` and Go tools like `snapd` consistently see SELinux as disabled inside the container.
- `lxc/autodev-hook.sh` (`lxc.hook.autodev`) bind-mounts host `/dev/*` into the container's private `/dev` while skipping TTYs, `ptmx`, `console`, and watchdog nodes.

### Multi-user entry and logind sessions
`deskbox-run` invokes `/usr/local/libexec/deskbox-run-helper` through `pkexec` (permitted for active local users via `50-deskbox-run.rules`). The helper reads the caller's UID from `PKEXEC_UID`, starts the container if stopped, creates the matching user account on first entry, and calls `deskbox-enter`, which attaches to a per-host-session `logind` scope anchored by `deskbox-session-anchor` (which starts the container's polkit authentication agent).

### Dual-bus D-Bus routers
Two host user units (`deskbox-dbus-proxy.service` and `deskbox-sys-dbus-proxy.service`, enabled under `default.target` and started on demand by `deskbox-run`) expose filtered sockets of the host session and system buses via `xdg-dbus-proxy`. Inside the container, two instances of `dbus-router/dbus-router.cpp` (`deskbox-dbus-router.service` and `deskbox-sys-dbus-router.service`) listen on `/run/user/$UID/deskbox-router` and `/run/user/$UID/deskbox-sys-router` with SASL `EXTERNAL` auth, `SCM_RIGHTS` FD passing, and XDG portal request/session path rewriting:
- **Session bus:** Routes portals, notifications, secrets, screensaver, StatusNotifierWatcher, MPRIS, and `org.freedesktop.Flatpak.*` to the host while keeping FileChooser and other session traffic local.
- **System bus:** Routes `NetworkManager`, `FirewallD1`, `BlueZ`, `UPower`, and `UDisks2` to the host while keeping container `systemd`, `polkitd`, `libvirtd`, and `snapd` local.

### Display title proxy
`display-proxy/display-proxy.cpp` runs as `deskbox-wayland-proxy.service` and `deskbox-x11-proxy.service`. It forwards Wayland and X11 traffic with `SCM_RIGHTS` FD passing (preserving zero-copy DMA-BUF/SHM/DRI3) and rewrites `xdg_toplevel.set_title`, `WM_NAME`, and `_NET_WM_NAME` to append `[<container>]`. If a proxy is unavailable or encounters unexpected protocol traffic, connections fall back directly to the raw host display sockets.
