#!/usr/bin/env bash
set -euo pipefail

[ "$(id -u)" -ne 0 ] || { echo "Error: run ./install.sh as your normal user, not root/sudo." >&2; exit 1; }

if command -v sudo >/dev/null 2>&1; then
    ELEVATE=(sudo)
elif command -v pkexec >/dev/null 2>&1; then
    ELEVATE=(pkexec)
else
    echo "Error: neither sudo nor pkexec found." >&2; exit 1
fi

command -v podman >/dev/null 2>&1 || { echo "Error: podman is required to build the rootfs image." >&2; exit 1; }

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

RELEASE="${RELEASE:-}"

usage() {
    cat <<'EOF'
Usage: ./install.sh [options]

Options:
  -r, --release <ver>  Fedora release tag (default: host VERSION_ID or latest)
  -h, --help           Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -r|--release) RELEASE="${2:?missing release}"; shift ;;
        -h|--help)    usage; exit 0 ;;
        *)            echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
    shift
done

# Validate required source files before prompting or elevating
REQUIRED_FILES=(
    "Containerfile"
    "lxc/config.tmpl"
    "lxc/work.conf.tmpl"
    "lxc/autodev-hook.sh"
    "host/lxc-dbus-proxy.service"
    "host/lxc-sys-dbus-proxy.service"
    "host/lxc-run"
    "host/lxc-run-helper"
    "host/polkit/50-lxc-run.rules"
    "container/tmpfiles.d/host-links.conf"
    "container/environment.d/10-user-path.conf"
    "container/profile.d/99-host-session.sh"
    "container/bin/host-exec"
    "container/bin/xdg-open"
    "container/libexec/lxc-enter"
    "container/libexec/lxc-session-anchor"
    "container/pam.d/container-session"
    "container/bash-completion/host-exec"
    "container/systemd/system/session-.scope.d/10-delegate.conf"
    "container/xdg-desktop-portal/portals.conf"
    "container/systemd/user/dbus-router.service"
    "container/systemd/user/dbus-sys-router.service"
    "container/systemd/user/container-autostart.target"
    "container/systemd/user/xdg-desktop-portal.service.d/10-container-bus.conf"
    "container/systemd/user/xdg-desktop-portal-gtk.service.d/10-container-bus.conf"
    "dbus-router/dbus-router.cpp"
)

for rel in "${REQUIRED_FILES[@]}"; do
    [ -f "$SCRIPT_DIR/$rel" ] || { echo "Error: missing required file '$rel'." >&2; exit 1; }
done

HOST_UID="$(id -u)"
HOST_GID="$(id -g)"
HOST_MNT="$([ -d /var/mnt ] && echo /var/mnt || echo /mnt)"
HOST_MNT_REL="${HOST_MNT#/}"

case "$(uname -m)" in
    x86_64)  LXC_ARCH="linux64" ;;
    aarch64) LXC_ARCH="aarch64" ;;
    *)       LXC_ARCH="$(uname -m)" ;;
esac

if [ -z "$RELEASE" ]; then
    if [ -r /etc/os-release ]; then
        RELEASE="$(awk -F= '$1=="VERSION_ID"{gsub(/"/,"",$2); print $2}' /etc/os-release)"
    fi
    RELEASE="${RELEASE:-latest}"
fi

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

TMP_DIR="$(mktemp -d)"
EXPORT_CID=""
cleanup() {
    [ -n "$EXPORT_CID" ] && podman rm -f "$EXPORT_CID" >/dev/null 2>&1 || true
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

# Prepare rendered LXC configs (strip AppArmor line if host lacks AppArmor)
TMP_BASE_CONF="$TMP_DIR/config"
sed \
    -e "s|__CONTAINER__|${CONTAINER}|g" \
    -e "s|__LXC_ARCH__|${LXC_ARCH}|g" \
    "$SCRIPT_DIR/lxc/config.tmpl" > "$TMP_BASE_CONF"

TMP_WORK_CONF="$TMP_DIR/work.conf"
sed \
    -e "s|__CONTAINER__|${CONTAINER}|g" \
    -e "s|__HOST_MNT__|${HOST_MNT}|g" \
    -e "s|__HOST_MNT_REL__|${HOST_MNT_REL}|g" \
    "$SCRIPT_DIR/lxc/work.conf.tmpl" > "$TMP_WORK_CONF"
[ -d /sys/kernel/security/apparmor ] || sed -i '/^lxc\.apparmor\.profile/d' "$TMP_WORK_CONF"

# Build dbus-router on the host when g++ is available, or reuse a prebuilt binary
ROUTER_BIN=""
if command -v g++ >/dev/null 2>&1; then
    echo "Compiling dbus-router..."
    ROUTER_BIN="$TMP_DIR/dbus-router"
    g++ -std=c++17 -O2 -Wall -Wextra -pthread "$SCRIPT_DIR/dbus-router/dbus-router.cpp" -o "$ROUTER_BIN"
elif [ -x "$SCRIPT_DIR/dbus-router/dbus-router" ] && [ "$SCRIPT_DIR/dbus-router/dbus-router" -nt "$SCRIPT_DIR/dbus-router/dbus-router.cpp" ]; then
    echo "Using prebuilt dbus-router/dbus-router (host g++ not found)."
    ROUTER_BIN="$SCRIPT_DIR/dbus-router/dbus-router"
fi

IMAGE_TAG="localhost/dev-lxc:fedora-${RELEASE}"
echo "1/4 Building rootfs image ($IMAGE_TAG)..."
podman build \
    --build-arg "RELEASE=${RELEASE}" \
    -t "$IMAGE_TAG" \
    -f "$SCRIPT_DIR/Containerfile" \
    "$SCRIPT_DIR"

echo "2/4 Exporting rootfs archive..."
EXPORT_CID="$(podman create "$IMAGE_TAG" /bin/true)"
if command -v zstd >/dev/null 2>&1; then
    ROOTFS_TAR="$TMP_DIR/rootfs.tar.zst"
    podman export "$EXPORT_CID" | zstd -1 -T0 -q -o "$ROOTFS_TAR"
else
    ROOTFS_TAR="$TMP_DIR/rootfs.tar.gz"
    podman export "$EXPORT_CID" | gzip -1 > "$ROOTFS_TAR"
fi
podman rm -f "$EXPORT_CID" >/dev/null
EXPORT_CID=""

echo "3/4 Installing host D-Bus proxy services and lxc-run..."
install -Dm644 "$SCRIPT_DIR/host/lxc-dbus-proxy.service" "$HOME/.config/systemd/user/lxc-dbus-proxy.service"
install -Dm644 "$SCRIPT_DIR/host/lxc-sys-dbus-proxy.service" "$HOME/.config/systemd/user/lxc-sys-dbus-proxy.service"
install -Dm755 "$SCRIPT_DIR/host/lxc-run" "$HOME/.local/bin/lxc-run"
systemctl --user daemon-reload
systemctl --user enable --now lxc-dbus-proxy.service lxc-sys-dbus-proxy.service

echo "4/4 Elevating once (${ELEVATE[0]}) to create and provision '$CONTAINER' (fedora:$RELEASE)..."
printf '%s:%s\n' "$CUSER" "$CPASS" | "${ELEVATE[@]}" bash -euo pipefail -c '
    SCRIPT_DIR="$1" CONTAINER="$2" CUSER="$3" HOST_UID="$4" HOST_GID="$5"
    TMP_BASE_CONF="$6" TMP_WORK_CONF="$7" ROUTER_BIN="$8" ROOTFS_TAR="$9"
    LXC_DIR="/var/lib/lxc/$CONTAINER"
    ROOTFS="$LXC_DIR/rootfs"

    if [ -e "$LXC_DIR" ]; then
        echo "Error: $LXC_DIR already exists. Remove it first with ./uninstall.sh -n $CONTAINER." >&2
        exit 1
    fi

    mkdir -p "$ROOTFS"
    tar --numeric-owner --no-xattrs -xpf "$ROOTFS_TAR" -C "$ROOTFS"
    command -v chcon >/dev/null 2>&1 && chcon -R -h -t usr_t "$ROOTFS" >/dev/null 2>&1 || true

    install -Dm755 "$SCRIPT_DIR/host/lxc-run-helper" /usr/local/libexec/lxc-run-helper
    install -Dm644 "$SCRIPT_DIR/host/polkit/50-lxc-run.rules" /etc/polkit-1/rules.d/50-lxc-run.rules

    install -Dm644 "$TMP_BASE_CONF" "$LXC_DIR/config"
    install -Dm644 "$TMP_WORK_CONF" "$LXC_DIR/work.conf"
    install -Dm755 "$SCRIPT_DIR/lxc/autodev-hook.sh" "$LXC_DIR/autodev-hook.sh"

    # Reset machine-id and hostname for fresh container identity
    rm -f "$ROOTFS/etc/machine-id"
    : > "$ROOTFS/etc/machine-id"
    printf "%s\n" "$CONTAINER" > "$ROOTFS/etc/hostname"

    for f in etc/localtime etc/hosts etc/resolv.conf; do
        rm -f "$ROOTFS/$f"
        touch "$ROOTFS/$f"
    done

    # Install container config and systemd user units
    install -Dm644 "$SCRIPT_DIR/container/tmpfiles.d/host-links.conf" \
        "$ROOTFS/etc/tmpfiles.d/host-links.conf"
    install -Dm644 "$SCRIPT_DIR/container/environment.d/10-user-path.conf" \
        "$ROOTFS/etc/environment.d/10-user-path.conf"
    install -Dm755 "$SCRIPT_DIR/container/profile.d/99-host-session.sh" \
        "$ROOTFS/etc/profile.d/99-host-session.sh"
    install -Dm755 "$SCRIPT_DIR/container/bin/host-exec" \
        "$ROOTFS/usr/local/bin/host-exec"
    install -Dm755 "$SCRIPT_DIR/container/bin/xdg-open" \
        "$ROOTFS/usr/local/bin/xdg-open"
    install -Dm755 "$SCRIPT_DIR/container/libexec/lxc-enter" \
        "$ROOTFS/usr/local/libexec/lxc-enter"
    install -Dm755 "$SCRIPT_DIR/container/libexec/lxc-session-anchor" \
        "$ROOTFS/usr/local/libexec/lxc-session-anchor"
    install -Dm644 "$SCRIPT_DIR/container/pam.d/container-session" \
        "$ROOTFS/etc/pam.d/container-session"
    install -Dm644 "$SCRIPT_DIR/container/bash-completion/host-exec" \
        "$ROOTFS/usr/share/bash-completion/completions/host-exec"
    install -Dm644 "$SCRIPT_DIR/container/systemd/system/session-.scope.d/10-delegate.conf" \
        "$ROOTFS/etc/systemd/system/session-.scope.d/10-delegate.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/dbus-router.service" \
        "$ROOTFS/etc/systemd/user/dbus-router.service"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/dbus-sys-router.service" \
        "$ROOTFS/etc/systemd/user/dbus-sys-router.service"
    install -Dm644 "$SCRIPT_DIR/container/xdg-desktop-portal/portals.conf" \
        "$ROOTFS/etc/xdg-desktop-portal/portals.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/container-autostart.target" \
        "$ROOTFS/etc/systemd/user/container-autostart.target"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/xdg-desktop-portal.service.d/10-container-bus.conf" \
        "$ROOTFS/etc/systemd/user/xdg-desktop-portal.service.d/10-container-bus.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/xdg-desktop-portal-gtk.service.d/10-container-bus.conf" \
        "$ROOTFS/etc/systemd/user/xdg-desktop-portal-gtk.service.d/10-container-bus.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/system/console-getty.service.d/override.conf" \
        "$ROOTFS/etc/systemd/system/console-getty.service.d/override.conf"

    # Enable console-getty, D-Bus routers globally, and user lingering offline
    mkdir -p "$ROOTFS/etc/systemd/system/getty.target.wants" \
        "$ROOTFS/etc/systemd/user/default.target.wants" \
        "$ROOTFS/var/lib/systemd/linger"
    ln -sfn /usr/lib/systemd/system/console-getty.service \
        "$ROOTFS/etc/systemd/system/getty.target.wants/console-getty.service"
    ln -sfn ../dbus-router.service "$ROOTFS/etc/systemd/user/default.target.wants/dbus-router.service"
    ln -sfn ../dbus-sys-router.service "$ROOTFS/etc/systemd/user/default.target.wants/dbus-sys-router.service"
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
        loginctl enable-linger $CUSER >/dev/null 2>&1 || true
        systemctl start user@${HOST_UID}.service >/dev/null 2>&1 || true
    " </dev/null

    lxc-attach -n "$CONTAINER" -- chpasswd
' _ "$SCRIPT_DIR" "$CONTAINER" "$CUSER" "$HOST_UID" "$HOST_GID" \
    "$TMP_BASE_CONF" "$TMP_WORK_CONF" "$ROUTER_BIN" "$ROOTFS_TAR"

echo "Done. Run: lxc-run $CONTAINER"
