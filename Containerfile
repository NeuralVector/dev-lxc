ARG RELEASE=latest
FROM registry.fedoraproject.org/fedora-toolbox:${RELEASE}

RUN dnf install -y \
        systemd \
        dbus-broker \
        polkit \
        flatpak-spawn \
        bash-completion \
    && dnf clean all
