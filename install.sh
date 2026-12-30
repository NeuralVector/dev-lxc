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

if command -v podman >/dev/null 2>&1; then
    OCI_ENGINE="podman"
elif command -v docker >/dev/null 2>&1; then
    OCI_ENGINE="docker"
else
    echo "Error: podman or docker is required to build/export the rootfs image." >&2; exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

DISTRO="${DISTRO:-}"
RELEASE="${RELEASE:-}"
CUSTOM_IMAGE="${CUSTOM_IMAGE:-}"
CONTAINER="${CONTAINER:-}"
KEEP_IMAGE=0

usage() {
    cat <<'EOF'
Usage: ./install.sh [options]

Options:
  -d, --distro <name>   Container distro: fedora, debian, ubuntu, arch (default: match host or fedora)
  -r, --release <tag>   Distro release tag (default: host VERSION_ID on Fedora, trixie/24.04/latest otherwise)
  -i, --image <ref>     Use a custom systemd-capable OCI image instead of building a Containerfile
  -n, --name <name>     Container name (skips interactive prompt)
  --keep-image          Keep the built local OCI image after installation
  -h, --help            Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -d|--distro)  DISTRO="${2:?missing distro}"; shift ;;
        -r|--release) RELEASE="${2:?missing release}"; shift ;;
        -i|--image)   CUSTOM_IMAGE="${2:?missing image}"; shift ;;
        -n|--name)    CONTAINER="${2:?missing container name}"; shift ;;
        --keep-image) KEEP_IMAGE=1 ;;
        -h|--help)    usage; exit 0 ;;
        *)            echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
    shift
done

HOST_OS_ID=""
HOST_VERSION_ID=""
if [ -r /etc/os-release ]; then
    HOST_OS_ID="$(awk -F= '$1=="ID"{gsub(/"/,"",$2); print $2}' /etc/os-release)"
    HOST_VERSION_ID="$(awk -F= '$1=="VERSION_ID"{gsub(/"/,"",$2); print $2}' /etc/os-release)"
fi

CONTAINERFILE=""
if [ -z "$CUSTOM_IMAGE" ]; then
    if [ -z "$DISTRO" ]; then
        if [ -n "$HOST_OS_ID" ] && [ -f "$SCRIPT_DIR/images/$HOST_OS_ID/Containerfile" ]; then
            DISTRO="$HOST_OS_ID"
        else
            DISTRO="fedora"
        fi
    fi

    CONTAINERFILE="$SCRIPT_DIR/images/$DISTRO/Containerfile"
    if [ ! -f "$CONTAINERFILE" ]; then
        echo "Error: unsupported distro '$DISTRO' (expected one of: fedora, debian, ubuntu, arch)." >&2
        exit 1
    fi

    if [ -z "$RELEASE" ]; then
        case "$DISTRO" in
            fedora)
                if [ "$HOST_OS_ID" = "fedora" ] && [ -n "$HOST_VERSION_ID" ]; then
                    RELEASE="$HOST_VERSION_ID"
                else
                    RELEASE="latest"
                fi
                ;;
            debian) RELEASE="trixie" ;;
            ubuntu) RELEASE="24.04" ;;
            arch)   RELEASE="latest" ;;
            *)      RELEASE="latest" ;;
        esac
    fi
fi

# Validate required source files before prompting or elevating
REQUIRED_FILES=(
    "lxc/config.tmpl"
    "lxc/work.conf.tmpl"
    "lxc/mount-hook.sh"
    "lxc/autodev-hook.sh"
    "host/deskbox-dbus-proxy.service"
    "host/deskbox-sys-dbus-proxy.service"
    "host/deskbox-shutdown.service"
    "host/deskbox-run"
    "host/deskbox-stop"
    "host/deskbox-clone"
    "host/deskbox-rm"
    "host/deskbox-run-helper"
    "host/polkit/50-deskbox-run.rules"
    "container/tmpfiles.d/host-links.conf"
    "container/user-environment-generators/10-deskbox-path"
    "container/profile.d/99-deskbox-session.sh"
    "container/bin/host-exec"
    "container/bin/deskbox-export"
    "container/bin/xdg-open"
    "container/libexec/deskbox-enter"
    "container/libexec/deskbox-session-anchor"
    "container/pam.d/deskbox-session"
    "container/bash-completion/host-exec"
    "container/bash-completion/deskbox-export"
    "container/systemd/system/session-.scope.d/10-delegate.conf"
    "container/xdg-desktop-portal/portals.conf"
    "container/systemd/user/deskbox-dbus-router.service"
    "container/systemd/user/deskbox-sys-dbus-router.service"
    "container/systemd/user/deskbox-wayland-proxy.service"
    "container/systemd/user/deskbox-x11-proxy.service"
    "container/systemd/user/deskbox-autostart.target"
    "container/systemd/user/xdg-desktop-portal.service.d/10-container-bus.conf"
    "container/systemd/user/xdg-desktop-portal-gtk.service.d/10-container-bus.conf"
    "container/systemd/system/console-getty.service.d/override.conf"
    "dbus-router/dbus-router.cpp"
    "display-proxy/display-proxy.cpp"
)

for rel in "${REQUIRED_FILES[@]}"; do
    [ -f "$SCRIPT_DIR/$rel" ] || { echo "Error: missing required file '$rel'." >&2; exit 1; }
done

HOST_MNT="$([ -d /var/mnt ] && echo /var/mnt || echo /mnt)"
HOST_MNT_REL="${HOST_MNT#/}"
HOST_MODULES="$([ -d /usr/lib/modules ] && echo /usr/lib/modules || echo /lib/modules)"

LXC_COMMON_CONF=""
for cand in /usr/share/lxc/config/common.conf /usr/local/share/lxc/config/common.conf; do
    if [ -f "$cand" ]; then
        LXC_COMMON_CONF="$cand"
        break
    fi
done
LXC_COMMON_CONF="${LXC_COMMON_CONF:-/usr/share/lxc/config/common.conf}"

case "$(uname -m)" in
    x86_64)  LXC_ARCH="linux64" ;;
    aarch64) LXC_ARCH="aarch64" ;;
    *)       LXC_ARCH="$(uname -m)" ;;
esac

if [ -z "$CONTAINER" ]; then
    default_container="work"
    read -rp "Container name [$default_container]: " input_container
    CONTAINER="${input_container:-$default_container}"
fi

if ! [[ "$CONTAINER" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
    echo "Error: invalid container name '$CONTAINER'." >&2
    exit 1
fi

TMP_DIR="$(mktemp -d)"
EXPORT_CID=""
cleanup() {
    [ -n "$EXPORT_CID" ] && "$OCI_ENGINE" rm -f "$EXPORT_CID" >/dev/null 2>&1 || true
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

# Prepare rendered LXC configs (strip unused host LSM directives)
TMP_BASE_CONF="$TMP_DIR/config"
sed \
    -e "s|__CONTAINER__|${CONTAINER}|g" \
    -e "s|__LXC_ARCH__|${LXC_ARCH}|g" \
    -e "s|__LXC_COMMON_CONF__|${LXC_COMMON_CONF}|g" \
    "$SCRIPT_DIR/lxc/config.tmpl" > "$TMP_BASE_CONF"

TMP_WORK_CONF="$TMP_DIR/work.conf"
sed \
    -e "s|__CONTAINER__|${CONTAINER}|g" \
    -e "s|__HOST_MNT__|${HOST_MNT}|g" \
    -e "s|__HOST_MNT_REL__|${HOST_MNT_REL}|g" \
    -e "s|__HOST_MODULES__|${HOST_MODULES}|g" \
    "$SCRIPT_DIR/lxc/work.conf.tmpl" > "$TMP_WORK_CONF"
[ -d /sys/kernel/security/apparmor ] || sed -i '/^lxc\.apparmor\.profile/d' "$TMP_WORK_CONF"
[ -d /sys/fs/selinux ] || sed -i '/^lxc\.selinux\.context/d' "$TMP_WORK_CONF"

# Built-in distro Containerfiles compile C++ helpers inside the guest's own ABI.
# For custom --image runs, keep optional prebuilt/host-compiled fallback binaries.
ROUTER_BIN=""
DISPLAY_PROXY_BIN=""
if [ -n "$CUSTOM_IMAGE" ]; then
    IMAGE_TAG="$CUSTOM_IMAGE"
    echo "1/3 Pulling custom rootfs image ($IMAGE_TAG)..."
    "$OCI_ENGINE" pull "$IMAGE_TAG"
    if [ -x "$SCRIPT_DIR/dbus-router/deskbox-dbus-router" ] && [ "$SCRIPT_DIR/dbus-router/deskbox-dbus-router" -nt "$SCRIPT_DIR/dbus-router/dbus-router.cpp" ]; then
        ROUTER_BIN="$SCRIPT_DIR/dbus-router/deskbox-dbus-router"
    fi
    if [ -x "$SCRIPT_DIR/display-proxy/deskbox-display-proxy" ] && [ "$SCRIPT_DIR/display-proxy/deskbox-display-proxy" -nt "$SCRIPT_DIR/display-proxy/display-proxy.cpp" ]; then
        DISPLAY_PROXY_BIN="$SCRIPT_DIR/display-proxy/deskbox-display-proxy"
    fi
else
    IMAGE_TAG="localhost/deskbox:${DISTRO}-${RELEASE}"
    echo "1/3 Building rootfs image ($IMAGE_TAG via $OCI_ENGINE)..."
    "$OCI_ENGINE" build \
        --build-arg "RELEASE=${RELEASE}" \
        -t "$IMAGE_TAG" \
        -f "$CONTAINERFILE" \
        "$SCRIPT_DIR"
fi

echo "2/3 Exporting rootfs archive..."
EXPORT_CID="$("$OCI_ENGINE" create "$IMAGE_TAG" /bin/true)"
if command -v zstd >/dev/null 2>&1; then
    ROOTFS_TAR="$TMP_DIR/rootfs.tar.zst"
    "$OCI_ENGINE" export "$EXPORT_CID" | zstd -1 -T0 -q -o "$ROOTFS_TAR"
else
    ROOTFS_TAR="$TMP_DIR/rootfs.tar.gz"
    "$OCI_ENGINE" export "$EXPORT_CID" | gzip -1 > "$ROOTFS_TAR"
fi
"$OCI_ENGINE" rm -f "$EXPORT_CID" >/dev/null
EXPORT_CID=""

echo "3/3 Elevating once (${ELEVATE[0]}) to install host units and create '$CONTAINER' ($IMAGE_TAG)..."
"${ELEVATE[@]}" bash -euo pipefail -c '
    SCRIPT_DIR="$1" CONTAINER="$2"
    TMP_BASE_CONF="$3" TMP_WORK_CONF="$4" ROUTER_BIN="$5" DISPLAY_PROXY_BIN="$6" ROOTFS_TAR="$7"
    LXC_DIR="/var/lib/lxc/$CONTAINER"
    ROOTFS="$LXC_DIR/rootfs"

    if [ -e "$LXC_DIR" ]; then
        echo "Error: $LXC_DIR already exists. Remove it first with ./uninstall.sh -n $CONTAINER." >&2
        exit 1
    fi

    mkdir -p "$LXC_DIR"
    if [ "$(stat -f -c %T /var/lib/lxc 2>/dev/null || echo unknown)" = "btrfs" ] && command -v btrfs >/dev/null 2>&1; then
        btrfs subvolume create "$ROOTFS" >/dev/null
    else
        mkdir -p "$ROOTFS"
    fi
    tar --numeric-owner --no-xattrs -xpf "$ROOTFS_TAR" -C "$ROOTFS"
    if [ -d /sys/fs/selinux ] && command -v chcon >/dev/null 2>&1; then
        chcon -R -h -t usr_t "$ROOTFS" >/dev/null 2>&1 || true
    fi

    # Match guest kernel modules mountpoint (usrmerge vs legacy /lib/modules)
    if [ -L "$ROOTFS/lib" ] || [ -d "$ROOTFS/usr/lib/modules" ]; then
        GUEST_MODULES_REL="usr/lib/modules"
    else
        GUEST_MODULES_REL="lib/modules"
    fi
    sed -i "s|__GUEST_MODULES_REL__|${GUEST_MODULES_REL}|g" "$TMP_WORK_CONF"

    # Install global host launchers, polkit rule, shutdown hook, and multi-user D-Bus proxy units
    install -Dm755 "$SCRIPT_DIR/host/deskbox-run" /usr/local/bin/deskbox-run
    install -Dm755 "$SCRIPT_DIR/host/deskbox-stop" /usr/local/bin/deskbox-stop
    install -Dm755 "$SCRIPT_DIR/host/deskbox-clone" /usr/local/bin/deskbox-clone
    install -Dm755 "$SCRIPT_DIR/host/deskbox-rm" /usr/local/bin/deskbox-rm
    install -Dm755 "$SCRIPT_DIR/host/deskbox-run-helper" /usr/local/libexec/deskbox-run-helper
    install -Dm644 "$SCRIPT_DIR/host/polkit/50-deskbox-run.rules" /etc/polkit-1/rules.d/50-deskbox-run.rules
    install -Dm644 "$SCRIPT_DIR/host/deskbox-shutdown.service" /etc/systemd/system/deskbox-shutdown.service
    systemctl daemon-reload
    systemctl enable --now deskbox-shutdown.service >/dev/null 2>&1 || true
    install -Dm644 "$SCRIPT_DIR/host/deskbox-dbus-proxy.service" /etc/systemd/user/deskbox-dbus-proxy.service
    install -Dm644 "$SCRIPT_DIR/host/deskbox-sys-dbus-proxy.service" /etc/systemd/user/deskbox-sys-dbus-proxy.service
    mkdir -p /etc/systemd/user/default.target.wants
    ln -sfn ../deskbox-dbus-proxy.service /etc/systemd/user/default.target.wants/deskbox-dbus-proxy.service
    ln -sfn ../deskbox-sys-dbus-proxy.service /etc/systemd/user/default.target.wants/deskbox-sys-dbus-proxy.service
    rm -f /etc/systemd/user/graphical-session.target.wants/deskbox-dbus-proxy.service \
          /etc/systemd/user/graphical-session.target.wants/deskbox-sys-dbus-proxy.service

    install -Dm644 "$TMP_BASE_CONF" "$LXC_DIR/config"
    install -Dm644 "$TMP_WORK_CONF" "$LXC_DIR/work.conf"
    install -Dm755 "$SCRIPT_DIR/lxc/mount-hook.sh" "$LXC_DIR/mount-hook.sh"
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
    install -Dm755 "$SCRIPT_DIR/container/user-environment-generators/10-deskbox-path" \
        "$ROOTFS/etc/systemd/user-environment-generators/10-deskbox-path"
    install -Dm755 "$SCRIPT_DIR/container/profile.d/99-deskbox-session.sh" \
        "$ROOTFS/etc/profile.d/99-deskbox-session.sh"
    install -Dm755 "$SCRIPT_DIR/container/bin/host-exec" \
        "$ROOTFS/usr/local/bin/host-exec"
    install -Dm755 "$SCRIPT_DIR/container/bin/deskbox-export" \
        "$ROOTFS/usr/local/bin/deskbox-export"
    install -Dm755 "$SCRIPT_DIR/container/bin/xdg-open" \
        "$ROOTFS/usr/local/bin/xdg-open"
    install -Dm755 "$SCRIPT_DIR/container/libexec/deskbox-enter" \
        "$ROOTFS/usr/local/libexec/deskbox-enter"
    install -Dm755 "$SCRIPT_DIR/container/libexec/deskbox-session-anchor" \
        "$ROOTFS/usr/local/libexec/deskbox-session-anchor"
    install -Dm644 "$SCRIPT_DIR/container/pam.d/deskbox-session" \
        "$ROOTFS/etc/pam.d/deskbox-session"
    install -Dm644 "$SCRIPT_DIR/container/bash-completion/host-exec" \
        "$ROOTFS/usr/share/bash-completion/completions/host-exec"
    install -Dm644 "$SCRIPT_DIR/container/bash-completion/deskbox-export" \
        "$ROOTFS/usr/share/bash-completion/completions/deskbox-export"
    install -Dm644 "$SCRIPT_DIR/container/systemd/system/session-.scope.d/10-delegate.conf" \
        "$ROOTFS/etc/systemd/system/session-.scope.d/10-delegate.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/deskbox-dbus-router.service" \
        "$ROOTFS/etc/systemd/user/deskbox-dbus-router.service"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/deskbox-sys-dbus-router.service" \
        "$ROOTFS/etc/systemd/user/deskbox-sys-dbus-router.service"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/deskbox-wayland-proxy.service" \
        "$ROOTFS/etc/systemd/user/deskbox-wayland-proxy.service"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/deskbox-x11-proxy.service" \
        "$ROOTFS/etc/systemd/user/deskbox-x11-proxy.service"
    install -Dm644 "$SCRIPT_DIR/container/xdg-desktop-portal/portals.conf" \
        "$ROOTFS/etc/xdg-desktop-portal/portals.conf"
    install -Dm644 "$SCRIPT_DIR/container/systemd/user/deskbox-autostart.target" \
        "$ROOTFS/etc/systemd/user/deskbox-autostart.target"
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
    if [ -e "$ROOTFS/usr/lib/systemd/system/console-getty.service" ]; then
        ln -sfn /usr/lib/systemd/system/console-getty.service \
            "$ROOTFS/etc/systemd/system/getty.target.wants/console-getty.service"
    elif [ -e "$ROOTFS/lib/systemd/system/console-getty.service" ]; then
        ln -sfn /lib/systemd/system/console-getty.service \
            "$ROOTFS/etc/systemd/system/getty.target.wants/console-getty.service"
    fi
    ln -sfn ../deskbox-dbus-router.service "$ROOTFS/etc/systemd/user/default.target.wants/deskbox-dbus-router.service"
    ln -sfn ../deskbox-sys-dbus-router.service "$ROOTFS/etc/systemd/user/default.target.wants/deskbox-sys-dbus-router.service"

    # Install C++ helpers only if not already built into the rootfs image
    if [ ! -x "$ROOTFS/usr/local/bin/deskbox-dbus-router" ]; then
        if [ -n "$ROUTER_BIN" ] && [ -f "$ROUTER_BIN" ]; then
            install -Dm755 "$ROUTER_BIN" "$ROOTFS/usr/local/bin/deskbox-dbus-router"
        else
            install -Dm644 "$SCRIPT_DIR/dbus-router/dbus-router.cpp" "$ROOTFS/usr/local/src/dbus-router.cpp"
        fi
    fi
    if [ ! -x "$ROOTFS/usr/local/bin/deskbox-display-proxy" ]; then
        if [ -n "$DISPLAY_PROXY_BIN" ] && [ -f "$DISPLAY_PROXY_BIN" ]; then
            install -Dm755 "$DISPLAY_PROXY_BIN" "$ROOTFS/usr/local/bin/deskbox-display-proxy"
        else
            install -Dm644 "$SCRIPT_DIR/display-proxy/display-proxy.cpp" "$ROOTFS/usr/local/src/display-proxy.cpp"
        fi
    fi

    # Mask conflicting system & global user units before first boot
    mkdir -p "$ROOTFS/etc/systemd/system" "$ROOTFS/etc/systemd/user"
    for unit in \
        systemd-udevd.service \
        systemd-udevd-kernel.socket \
        systemd-udevd-control.socket \
        systemd-tmpfiles-clean.timer \
        systemd-sysctl.service \
        systemd-modules-load.service \
        systemd-resolved.service \
        systemd-networkd.service \
        systemd-networkd.socket \
        auditd.service \
        audit-rules.service \
        avahi-daemon.service \
        avahi-daemon.socket \
        NetworkManager.service \
        ModemManager.service \
        firewalld.service \
        ufw.service \
        apparmor.service; do
        ln -sfn /dev/null "$ROOTFS/etc/systemd/system/$unit"
    done

    for unit in \
        wireplumber.service \
        pipewire.socket \
        pipewire.service \
        pipewire-pulse.socket \
        pipewire-pulse.service \
        pulseaudio.socket \
        pulseaudio.service; do
        ln -sfn /dev/null "$ROOTFS/etc/systemd/user/$unit"
    done

    lxc-start -n "$CONTAINER" </dev/null

    if [ ! -x "$ROOTFS/usr/local/bin/deskbox-dbus-router" ] || [ ! -x "$ROOTFS/usr/local/bin/deskbox-display-proxy" ]; then
        if lxc-attach -n "$CONTAINER" -- command -v g++ >/dev/null 2>&1; then
            if [ ! -x "$ROOTFS/usr/local/bin/deskbox-dbus-router" ]; then
                echo "    Compiling deskbox-dbus-router inside container..."
                lxc-attach -n "$CONTAINER" -- g++ -std=c++17 -O2 -Wall -Wextra -pthread \
                    /usr/local/src/dbus-router.cpp -o /usr/local/bin/deskbox-dbus-router </dev/null
            fi
            if [ ! -x "$ROOTFS/usr/local/bin/deskbox-display-proxy" ]; then
                echo "    Compiling deskbox-display-proxy inside container..."
                lxc-attach -n "$CONTAINER" -- g++ -std=c++17 -O2 -Wall -Wextra -pthread \
                    /usr/local/src/display-proxy.cpp -o /usr/local/bin/deskbox-display-proxy </dev/null
            fi
        else
            echo "    Warning: g++ not found inside container; C++ helpers were not built." >&2
            echo "    Sources saved under /usr/local/src/ inside the container." >&2
        fi
    fi

' _ "$SCRIPT_DIR" "$CONTAINER" \
    "$TMP_BASE_CONF" "$TMP_WORK_CONF" "$ROUTER_BIN" "$DISPLAY_PROXY_BIN" "$ROOTFS_TAR"

# Start host D-Bus proxies for the current session
systemctl --user daemon-reload
systemctl --user start deskbox-dbus-proxy.service deskbox-sys-dbus-proxy.service

if [ "$KEEP_IMAGE" -eq 0 ] && [ -z "$CUSTOM_IMAGE" ]; then
    "$OCI_ENGINE" rmi -f "$IMAGE_TAG" >/dev/null 2>&1 || true
fi

echo "Done. Run: deskbox-run $CONTAINER"
