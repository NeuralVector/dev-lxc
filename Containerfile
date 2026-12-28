ARG RELEASE=latest
FROM registry.fedoraproject.org/fedora:${RELEASE}

RUN sed -i '/^tsflags=nodocs/d' /etc/dnf/dnf.conf \
    && dnf group install -y \
        --skip-broken \
        --skip-unavailable \
        --exclude='NetworkManager*,firewalld*,kernel*,dracut*,grub2*,shim*,linux-firmware*,microcode_ctl,plymouth*,selinux-policy*,chrony*,systemd-resolved*,openssh-server' \
        core standard base-graphical fonts multimedia \
    && dnf install -y \
        systemd \
        dbus-broker \
        polkit \
        flatpak-spawn \
        bash-completion \
        xhost \
        xdg-utils \
        xdg-user-dirs \
        libwayland-client \
        libwayland-cursor \
        libwayland-egl \
        qt5-qtwayland \
        qt6-qtwayland \
        vulkan-loader \
        mesa-va-drivers \
        adwaita-icon-theme \
        hicolor-icon-theme \
        python3-gobject \
        libappindicator-gtk3 \
        libsecret \
        libnotify \
        libcanberra-gtk3 \
    && dnf clean all
