#!/usr/bin/env bash
set -euo pipefail

[ "$(id -u)" -ne 0 ] || { echo "Error: run ./install.sh as your normal user, not root/sudo." >&2; exit 1; }

if command -v pkexec >/dev/null 2>&1; then
    ELEVATE=(pkexec)
elif command -v sudo >/dev/null 2>&1; then
    ELEVATE=(sudo)
else
    echo "Error: neither pkexec nor sudo found." >&2; exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Validate required source files before prompting or elevating
REQUIRED_FILES=(
    "lxc/work.conf.tmpl"
    "lxc/autodev-hook.sh"
    "host/lxc-dbus-proxy.service"
    "host/lxc-run"
    "container/tmpfiles.d/host-links.conf"
    "container/profile.d/99-host-session.sh"
    "container/bin/host-exec"
    "container/bash-completion/host-exec"
    "container/systemd/user/dbus-router.service"
    "container/systemd/user/container-autostart.target"
    "dbus-router/dbus-router.cpp"
)
for rel in "${REQUIRED_FILES[@]}"; do
    [ -f "$SCRIPT_DIR/$rel" ] || { echo "Error: missing required file '$rel'." >&2; exit 1; }
done

DISTRO="${DISTRO:-fedora}"
ARCH="${ARCH:-amd64}"
HOST_UID="$(id -u)"
HOST_GID="$(id -g)"
HOST_MNT="$([ -d /var/mnt ] && echo /var/mnt || echo /mnt)"
HOST_MNT_REL="${HOST_MNT#/}"

# Prompt for container name and username (with defaults)
default_container="${CONTAINER:-work}"
read -rp "Container name [$default_container]: " input_container
CONTAINER="${input_container:-$default_container}"

default_user="${CUSER:-workuser}"
read -rp "Container username [$default_user]: " input_user
CUSER="${input_user:-$default_user}"

# Prompt for container user password once before elevating
while true; do
    read -rsp "Password for container user '$CUSER': " CPASS; echo
    read -rsp "Confirm password: " CPASS2; echo
    [ -n "$CPASS" ] && [ "$CPASS" = "$CPASS2" ] && break
    echo "Passwords empty or do not match, try again." >&2
done

if [ -z "${RELEASE:-}" ]; then
    echo "Resolving latest $DISTRO release..."
    RELEASE=$(curl -fsSL https://images.linuxcontainers.org/meta/1.0/index-system \
        | awk -F';' -v d="$DISTRO" -v a="$ARCH" '$1==d && $3==a && $4=="default" {print $2}' \
        | sort -V | tail -n1)
    [ -n "$RELEASE" ] || { echo "Error: failed to resolve latest $DISTRO release" >&2; exit 1; }
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

# Prepare rendered work.conf (strip AppArmor line if host lacks AppArmor)
TMP_CONF="$TMP_DIR/work.conf"
sed \
    -e "s|__CONTAINER__|${CONTAINER}|g" \
    -e "s|__HOST_MNT__|${HOST_MNT}|g" \
    -e "s|__HOST_MNT_REL__|${HOST_MNT_REL}|g" \
    "$SCRIPT_DIR/lxc/work.conf.tmpl" > "$TMP_CONF"
[ -d /sys/kernel/security/apparmor ] || sed -i '/^lxc\.apparmor\.profile/d' "$TMP_CONF"

# Build dbus-router on the host when g++ is available, or reuse a prebuilt binary
ROUTER_BIN=""
if command -v g++ >/dev/null 2>&1; then
    echo "Compiling dbus-router..."
    ROUTER_BIN="$TMP_DIR/dbus-router"
    g++ -std=c++17 -O2 -Wall -Wextra -pthread "$SCRIPT_DIR/dbus-router/dbus-router.cpp" -o "$ROUTER_BIN"
elif [ -x "$SCRIPT_DIR/dbus-router/dbus-router" ]; then
    echo "Using prebuilt dbus-router/dbus-router (host g++ not found)."
    ROUTER_BIN="$SCRIPT_DIR/dbus-router/dbus-router"
fi

echo "1/3 Installing host D-Bus proxy service and lxc-run..."
install -Dm644 "$SCRIPT_DIR/host/lxc-dbus-proxy.service" "$HOME/.config/systemd/user/lxc-dbus-proxy.service"
install -Dm755 "$SCRIPT_DIR/host/lxc-run" "$HOME/.local/bin/lxc-run"
systemctl --user daemon-reload
systemctl --user enable --now lxc-dbus-proxy.service

echo "2/3 Elevating once (${ELEVATE[0]}) to create and provision '$CONTAINER' ($DISTRO $RELEASE)..."
printf '%s:%s\n' "$CUSER" "$CPASS" | "${ELEVATE[@]}" bash -euo pipefail -c '
    SCRIPT_DIR="$1" CONTAINER="$2" DISTRO="$3" RELEASE="$4" ARCH="$5"
    CUSER="$6" HOST_UID="$7" HOST_GID="$8" TMP_CONF="$9" ROUTER_BIN="${10}"
    LXC_DIR="/var/lib/lxc/$CONTAINER"
    ROOTFS="$LXC_DIR/rootfs"

    lxc-create -n "$CONTAINER" -t download -- -d "$DISTRO" -r "$RELEASE" -a "$ARCH" </dev/null

    sed -i "/^lxc\.net\./d" "$LXC_DIR/config"
    install -Dm644 "$TMP_CONF" "$LXC_DIR/work.conf"
    echo "lxc.include = $LXC_DIR/work.conf" >> "$LXC_DIR/config"
    install -Dm755 "$SCRIPT_DIR/lxc/autodev-hook.sh" "$LXC_DIR/autodev-hook.sh"

    for f in etc/localtime etc/hosts etc/resolv.conf; do
        rm -f "$ROOTFS/$f"
        touch "$ROOTFS/$f"
    done

    # Install container config and systemd user units
    install -Dm644 "$SCRIPT_DIR/container/tmpfiles.d/host-links.conf" \
        "$ROOTFS/etc/tmpfiles.d/host-links.conf"
    install -Dm755 "$SCRIPT_DIR/container/profile.d/99-host-session.sh" \
        "$ROOTFS/etc/profile.d/99-host-session.sh"
    install -Dm755 "$SCRIPT_DIR/container/bin/host-exec" \
        "$ROOTFS/usr/local/bin/host-exec"
    install -Dm644 "$SCRIPT_DIR/container/bash-completion/host-exec" \
        "$ROOTFS/usr/share/bash-completion/completions/host-exec"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/dbus-router.service" \
        "$ROOTFS/etc/systemd/user/dbus-router.service"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/container-autostart.target" \
        "$ROOTFS/etc/systemd/user/container-autostart.target"

    # Enable dbus-router.service globally and enable user lingering offline
    mkdir -p "$ROOTFS/etc/systemd/user/default.target.wants" "$ROOTFS/var/lib/systemd/linger"
    ln -sfn ../dbus-router.service "$ROOTFS/etc/systemd/user/default.target.wants/dbus-router.service"
    touch "$ROOTFS/var/lib/systemd/linger/$CUSER"

    # Install dbus-router binary (or source for in-container build fallback)
    if [ -n "$ROUTER_BIN" ] && [ -f "$ROUTER_BIN" ]; then
        install -Dm755 "$ROUTER_BIN" "$ROOTFS/usr/local/bin/dbus-router"
    else
        install -Dm644 "$SCRIPT_DIR/dbus-router/dbus-router.cpp" "$ROOTFS/usr/local/src/dbus-router.cpp"
    fi

    # Mask conflicting system & global user units before first boot
    mkdir -p "$ROOTFS/etc/systemd/system" "$ROOTFS/etc/systemd/user"
    for unit in \
        systemd-udevd.service \
        systemd-udevd-kernel.socket \
        systemd-udevd-control.socket \
        systemd-tmpfiles-clean.timer \
        systemd-sysctl.service \
        systemd-resolved.service \
        NetworkManager.service \
        firewalld.service; do
        ln -sfn /dev/null "$ROOTFS/etc/systemd/system/$unit"
    done

    for unit in \
        wireplumber.service \
        pipewire.socket \
        pipewire.service \
        pipewire-pulse.socket \
        pipewire-pulse.service; do
        ln -sfn /dev/null "$ROOTFS/etc/systemd/user/$unit"
    done

    lxc-start -n "$CONTAINER" </dev/null

    if lxc-attach -n "$CONTAINER" -- command -v dnf >/dev/null 2>&1; then
        echo "    Installing flatpak-spawn and bash-completion inside container..."
        lxc-attach -n "$CONTAINER" -- dnf install -y flatpak-spawn bash-completion </dev/null || true
    fi

    if [ ! -x "$ROOTFS/usr/local/bin/dbus-router" ]; then
        if lxc-attach -n "$CONTAINER" -- command -v g++ >/dev/null 2>&1; then
            echo "    Compiling dbus-router inside container..."
            lxc-attach -n "$CONTAINER" -- g++ -std=c++17 -O2 -Wall -Wextra -pthread \
                /usr/local/src/dbus-router.cpp -o /usr/local/bin/dbus-router </dev/null
        else
            echo "    Warning: g++ not found on host or container; dbus-router was not built." >&2
            echo "    Source saved to /usr/local/src/dbus-router.cpp inside the container." >&2
        fi
    fi

    lxc-attach -n "$CONTAINER" -- bash -c "
        existing=\$(getent passwd $HOST_UID | cut -d: -f1 || true)
        [ -n \"\$existing\" ] && [ \"\$existing\" != \"$CUSER\" ] && userdel -r \"\$existing\"
        getent group $HOST_GID >/dev/null || groupadd -g $HOST_GID $CUSER
        sudo_grp=\$(getent group wheel >/dev/null && echo wheel || echo sudo)
        id -u $CUSER >/dev/null 2>&1 || useradd -m -u $HOST_UID -g $HOST_GID -G \"\$sudo_grp\" -s /bin/bash $CUSER
    " </dev/null

    lxc-attach -n "$CONTAINER" -- chpasswd
' _ "$SCRIPT_DIR" "$CONTAINER" "$DISTRO" "$RELEASE" "$ARCH" "$CUSER" "$HOST_UID" "$HOST_GID" "$TMP_CONF" "$ROUTER_BIN"

echo "3/3 Done. Run: lxc-run $CONTAINER"
