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
        lxc-destroy -n "$CONTAINER"
        echo "    Deleted container '\''$CONTAINER'\''."
    else
        echo "    Container '\''$CONTAINER'\'' not found, skipping."
    fi
    if [ -z "$(find /var/lib/lxc -mindepth 1 -maxdepth 1 -type d 2>/dev/null)" ]; then
        rm -f /usr/local/bin/lxc-run \
              /usr/local/libexec/lxc-run-helper \
              /etc/polkit-1/rules.d/50-lxc-run.rules \
              /etc/systemd/user/lxc-dbus-proxy.service \
              /etc/systemd/user/lxc-sys-dbus-proxy.service \
              /etc/systemd/user/graphical-session.target.wants/lxc-dbus-proxy.service \
              /etc/systemd/user/graphical-session.target.wants/lxc-sys-dbus-proxy.service
    fi
' _ "$CONTAINER"

echo "2/2 Stopping host D-Bus proxy services and cleaning up images..."
systemctl --user stop lxc-dbus-proxy.service lxc-sys-dbus-proxy.service >/dev/null 2>&1 || true
rm -f "$HOME/.config/systemd/user/lxc-dbus-proxy.service" \
      "$HOME/.config/systemd/user/lxc-sys-dbus-proxy.service" \
      "$HOME/.config/systemd/user/graphical-session.target.wants/lxc-dbus-proxy.service" \
      "$HOME/.config/systemd/user/graphical-session.target.wants/lxc-sys-dbus-proxy.service"
systemctl --user daemon-reload
rm -f "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/lxc-bus" \
      "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/lxc-sys-bus"
rm -f "$HOME/.local/bin/lxc-run"

# Remove desktop entries, private icons, and CLI wrappers exported from this container
if [ -d "$HOME/.local/share/applications" ]; then
    while IFS= read -r -d '' f; do
        if grep -qxF "# Exported by lxc-export from container: ${CONTAINER}" "$f" 2>/dev/null; then
            rm -f "$f"
        fi
    done < <(find "$HOME/.local/share/applications" -maxdepth 1 -type f -name "${CONTAINER}-*.desktop" -print0 2>/dev/null)
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
fi
rm -rf "$HOME/.local/share/icons/lxc-export/${CONTAINER}"
if [ -d "$HOME/.local/bin" ]; then
    while IFS= read -r -d '' f; do
        if grep -qxF "# Exported by lxc-export from container: ${CONTAINER}" "$f" 2>/dev/null; then
            rm -f "$f"
        fi
    done < <(find "$HOME/.local/bin" -maxdepth 1 -type f -print0 2>/dev/null)
fi

if [ "$KEEP_IMAGE" -eq 1 ]; then
    echo "    Keeping local Podman dev-lxc images."
elif command -v podman >/dev/null 2>&1; then
    mapfile -t imgs < <(podman images --format '{{.Repository}}:{{.Tag}}' --filter 'reference=localhost/dev-lxc' 2>/dev/null || true)
    if [ "${#imgs[@]}" -gt 0 ]; then
        podman rmi -f "${imgs[@]}" >/dev/null
        echo "    Removed local Podman images: ${imgs[*]}"
    fi
fi

echo "Done."
