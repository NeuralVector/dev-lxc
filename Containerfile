ARG RELEASE=latest
FROM registry.fedoraproject.org/fedora:${RELEASE}

RUN sed -i '/^tsflags=nodocs/d' /etc/dnf/dnf.conf \
    && dnf group install -y \
        --skip-broken \
        --skip-unavailable \
        --exclude='NetworkManager*,firewalld*,kernel*,dracut*,grub2*,shim*,linux-firmware*,microcode_ctl,plymouth*,selinux-policy*,chrony*,systemd-resolved*,openssh-server' \
        core standard \
    && dnf install -y \
        systemd \
        dbus-broker \
        polkit \
        flatpak-spawn \
        bash-completion \
        xhost \
    && dnf clean all
