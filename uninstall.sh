#!/usr/bin/env bash
set -euo pipefail

[ "$(id -u)" -ne 0 ] || { echo "Error: run ./uninstall.sh as your normal user, not root/sudo." >&2; exit 1; }

if command -v sudo >/dev/null 2>&1; then
    ELEVATE=(sudo)
elif command -v pkexec >/dev/null 2>&1; then
    ELEVATE=(pkexec)
else
    echo "Error: neither sudo nor pkexec found." >&2; exit 1
fi

CONTAINER="${CONTAINER:-}"
KEEP_IMAGE=0

while [ $# -gt 0 ]; do
    case "$1" in
        --keep-image) KEEP_IMAGE=1 ;;
        -n|--name)    CONTAINER="${2:?missing container name}"; shift ;;
        -h|--help)    echo "Usage: ./uninstall.sh [-n|--name <container>] [--keep-image]"; exit 0 ;;
        *)            echo "Unknown option: $1" >&2; exit 1 ;;
    esac
    shift
done

# List installed containers
mapfile -t containers < <(find /var/lib/lxc -mindepth 1 -maxdepth 1 -type d -printf '%f\n' 2>/dev/null | sort)
if [ "${#containers[@]}" -gt 0 ]; then
    echo "Installed containers: ${containers[*]}"
else
    echo "Installed containers: (none)"
fi

if [ -z "$CONTAINER" ]; then
    default_container="${containers[0]:-work}"
    read -rp "Container to delete [$default_container]: " input_container
    CONTAINER="${input_container:-$default_container}"
fi

echo "1/2 Deleting container '$CONTAINER' (${ELEVATE[0]})..."
"${ELEVATE[@]}" bash -euo pipefail -c '
    CONTAINER="$1"
    if lxc-info -n "$CONTAINER" >/dev/null 2>&1; then
        lxc-stop -n "$CONTAINER" -k >/dev/null 2>&1 || true
        lxc-destroy -n "$CONTAINER" >/dev/null 2>&1 || true
        echo "    Deleted container '\''$CONTAINER'\''."
    fi
    if [ -d "/var/lib/lxc/$CONTAINER" ]; then
        if command -v btrfs >/dev/null 2>&1 && btrfs subvolume show "/var/lib/lxc/$CONTAINER/rootfs" >/dev/null 2>&1; then
            btrfs subvolume delete "/var/lib/lxc/$CONTAINER/rootfs" >/dev/null 2>&1 || true
        fi
        rm -rf "/var/lib/lxc/$CONTAINER"
    fi
    if [ -z "$(find /var/lib/lxc -mindepth 1 -maxdepth 1 -type d 2>/dev/null)" ]; then
        systemctl disable --now deskbox-shutdown.service >/dev/null 2>&1 || true
        rm -f /usr/local/bin/deskbox-run \
              /usr/local/bin/deskbox-stop \
              /usr/local/bin/deskbox-clone \
              /usr/local/bin/deskbox-rm \
              /usr/local/libexec/deskbox-run-helper \
              /etc/polkit-1/rules.d/50-deskbox-run.rules \
              /etc/systemd/system/deskbox-shutdown.service \
              /etc/systemd/user/deskbox-dbus-proxy.service \
              /etc/systemd/user/deskbox-sys-dbus-proxy.service \
              /etc/systemd/user/default.target.wants/deskbox-dbus-proxy.service \
              /etc/systemd/user/default.target.wants/deskbox-sys-dbus-proxy.service \
              /etc/systemd/user/graphical-session.target.wants/deskbox-dbus-proxy.service \
              /etc/systemd/user/graphical-session.target.wants/deskbox-sys-dbus-proxy.service
        systemctl daemon-reload >/dev/null 2>&1 || true
    fi
' _ "$CONTAINER"

# Remove desktop entries, private icons, and CLI wrappers exported from this container
rm -rf "$HOME/.local/share/applications/deskbox/${CONTAINER}"
rmdir "$HOME/.local/share/applications/deskbox" 2>/dev/null || true
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
rm -rf "$HOME/.local/share/icons/deskbox/${CONTAINER}"
rmdir "$HOME/.local/share/icons/deskbox" 2>/dev/null || true
if [ -d "$HOME/.local/bin" ]; then
    while IFS= read -r -d '' f; do
        if grep -qxF "# Exported by deskbox-export from container: ${CONTAINER}" "$f" 2>/dev/null; then
            rm -f "$f"
        fi
    done < <(find "$HOME/.local/bin" -maxdepth 1 -type f -print0 2>/dev/null)
fi

REMAINING="$(find /var/lib/lxc -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -n 1 || true)"
if [ -z "$REMAINING" ]; then
    echo "2/2 No containers remain; stopping host D-Bus proxy services and cleaning up images..."
    systemctl --user stop deskbox-dbus-proxy.service deskbox-sys-dbus-proxy.service >/dev/null 2>&1 || true
    systemctl --user daemon-reload
    rm -f "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/deskbox-bus" \
          "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/deskbox-sys-bus"

    if [ "$KEEP_IMAGE" -eq 1 ]; then
        echo "    Keeping local deskbox images."
    else
        for engine in podman docker; do
            command -v "$engine" >/dev/null 2>&1 || continue
            mapfile -t imgs < <("$engine" images --format '{{.Repository}}:{{.Tag}}' --filter 'reference=localhost/deskbox' 2>/dev/null || true)
            if [ "${#imgs[@]}" -gt 0 ]; then
                "$engine" rmi -f "${imgs[@]}" >/dev/null
                echo "    Removed local $engine images: ${imgs[*]}"
            fi
        done
    fi
else
    echo "2/2 Other containers remain; keeping host D-Bus proxy services and local images."
fi

echo "Done."
