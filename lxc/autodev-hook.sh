#!/usr/bin/env bash
set -euo pipefail

DST_DEV="${LXC_ROOTFS_MOUNT}/dev"

for src in /dev/*; do
    name="${src#/dev/}"
    dst="$DST_DEV/$name"

    case "$name" in
        ptmx|pts|console|tty|tty[0-9]*|fd|stdin|stdout|stderr|shm|mqueue|log|initctl|null|zero|full|random|urandom|kmsg|core|lxc|watchdog|watchdog[0-9]*)
            continue
            ;;
    esac

    if [ -L "$src" ]; then
        ln -sfn "$(readlink "$src")" "$dst"
    elif [ -d "$src" ]; then
        mkdir -p "$dst"
        mount --rbind --make-rslave "$src" "$dst" 2>/dev/null || true
    elif [ -b "$src" ] || [ -c "$src" ]; then
        touch "$dst"
        mount --bind "$src" "$dst" 2>/dev/null || true
    fi
done
