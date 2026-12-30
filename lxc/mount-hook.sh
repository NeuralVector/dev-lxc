#!/usr/bin/env bash
set -euo pipefail

# Detach any selinuxfs mounts inherited under the container rootfs (e.g. via
# rbind of host / at /run/host). Over-mounting tmpfs leaves selinuxfs visible
# in /proc/self/mountinfo, which makes Go tools like snapd think SELinux is
# enabled while libselinux/restorecon sees it as disabled.
prefix="${LXC_ROOTFS_MOUNT%/}/"
while IFS= read -r mp; do
    [ -n "$mp" ] || continue
    umount "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true
done < <(
    awk -v prefix="$prefix" '
        {
            mp = $5
            if (index(mp, prefix) != 1) next
            for (i = 7; i <= NF; i++) {
                if ($i == "-") {
                    if ($(i + 1) == "selinuxfs") print mp
                    break
                }
            }
        }
    ' /proc/self/mountinfo | sort -r
)
