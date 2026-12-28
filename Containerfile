ARG RELEASE=latest
FROM registry.fedoraproject.org/fedora:${RELEASE}

RUN sed -i '/^tsflags=nodocs/d' /etc/dnf/dnf.conf \
    && printf '\nmax_parallel_downloads=10\n' >> /etc/dnf/dnf.conf \
    && dnf install -y \
        --skip-broken \
        --skip-unavailable \
        --exclude='NetworkManager*,firewalld*,kernel*,dracut*,grub2*,shim*,linux-firmware*,microcode_ctl,plymouth*,selinux-policy*,systemd-resolved*' \
        @core @standard @base-graphical @fonts @multimedia @printing \
        systemd \
        dbus-broker \
        polkit \
        lxqt-policykit \
        glibc-langpack-en \
        flatpak-spawn \
        bash-completion \
        xhost \
        xorg-x11-xauth \
        xdg-utils \
        xdg-user-dirs \
        wl-clipboard \
        fuse3 \
        pulseaudio-utils \
        pinentry-gnome3 \
        libwayland-client \
        libwayland-cursor \
        libwayland-egl \
        qt5-qtwayland \
        qt6-qtwayland \
        vulkan-loader \
        mesa-va-drivers \
        dconf \
        gsettings-desktop-schemas \
        gvfs \
        gvfs-smb \
        at-spi2-core \
        glib-networking \
        shared-mime-info \
        desktop-file-utils \
        dbus-x11 \
        python3-gobject \
        libappindicator-gtk3 \
        libsecret \
        libnotify \
        libcanberra-gtk3 \
        adwaita-icon-theme \
        adwaita-cursor-theme \
        hicolor-icon-theme \
        sound-theme-freedesktop \
    && sed -i '/^OnlyShowIn=/d' /etc/xdg/autostart/lxqt-policykit-agent.desktop \
    && dnf clean all
