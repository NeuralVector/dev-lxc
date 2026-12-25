if [ "$(id -u)" -ge 1000 ]; then
    HOST_RUN="/host/run/user/$(id -u)"
    LOCAL_RUN="/run/user/$(id -u)"

    mkdir -p "$LOCAL_RUN/pulse"
    chmod 700 "$LOCAL_RUN" "$LOCAL_RUN/pulse"

    # Symlink Wayland compositor sockets and auto-detect WAYLAND_DISPLAY
    detected_wayland=""
    for wsock in "$HOST_RUN"/wayland-[0-9]*; do
        if [ -S "$wsock" ]; then
            wname="${wsock##*/}"
            ln -sfn "$wsock" "$LOCAL_RUN/$wname"
            [ -z "$detected_wayland" ] && detected_wayland="$wname"
        fi
    done

    # Symlink host PipeWire and PulseAudio sockets
    [ -S "$HOST_RUN/pipewire-0" ] && ln -sfn "$HOST_RUN/pipewire-0" "$LOCAL_RUN/pipewire-0"
    [ -S "$HOST_RUN/pulse/native" ] && ln -sfn "$HOST_RUN/pulse/native" "$LOCAL_RUN/pulse/native"

    export XDG_RUNTIME_DIR="$LOCAL_RUN"
    if [ -n "$detected_wayland" ] && { [ -z "${WAYLAND_DISPLAY:-}" ] || [ ! -S "$LOCAL_RUN/${WAYLAND_DISPLAY}" ]; }; then
        export WAYLAND_DISPLAY="$detected_wayland"
    fi
    export DISPLAY="${DISPLAY:-:0}"
    export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"
    export EGL_PLATFORM="${EGL_PLATFORM:-wayland}"
    export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland;xcb}"
    export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland,x11}"
    export ELECTRON_OZONE_PLATFORM_HINT="${ELECTRON_OZONE_PLATFORM_HINT:-auto}"
    [ -S "$LOCAL_RUN/pulse/native" ] && export PULSE_SERVER="unix:$LOCAL_RUN/pulse/native"

    # Private session D-Bus routed via C++17 dual-bus router (fallback: container bus)
    if [ -S "$LOCAL_RUN/lxc-router" ]; then
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$LOCAL_RUN/lxc-router"
    elif [ -S "$LOCAL_RUN/bus" ]; then
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$LOCAL_RUN/bus"
    fi

    # Dual-bus system D-Bus router (routes host NetworkManager/firewalld/BlueZ/UPower/UDisks2
    # to host proxy while keeping container polkitd/systemd/libvirtd/snapd local)
    if [ -S "$LOCAL_RUN/lxc-sys-router" ]; then
        export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$LOCAL_RUN/lxc-sys-router"
    fi
    if [ -S "/host/run/dbus/system_bus_socket" ]; then
        alias host-dbus='DBUS_SYSTEM_BUS_ADDRESS=unix:path=/host/run/dbus/system_bus_socket'
    fi

    # Push session env into container systemd --user and trigger XDG autostart
    if [ -S "$LOCAL_RUN/systemd/private" ] && command -v systemctl >/dev/null 2>&1; then
        _lxc_env=()
        for _var in WAYLAND_DISPLAY DISPLAY XDG_SESSION_TYPE EGL_PLATFORM QT_QPA_PLATFORM SDL_VIDEODRIVER ELECTRON_OZONE_PLATFORM_HINT PULSE_SERVER DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS XDG_CURRENT_DESKTOP; do
            _val="${!_var-}"
            [ -n "$_val" ] && _lxc_env+=("${_var}=${_val}")
        done
        if [ "${#_lxc_env[@]}" -gt 0 ]; then
            systemctl --user set-environment "${_lxc_env[@]}" >/dev/null 2>&1 || true
        fi
        systemctl --user start --no-block container-autostart.target >/dev/null 2>&1 || true
        unset _lxc_env _var _val
    fi

    unset detected_wayland wsock wname
fi
