if [ "$(id -u)" -ge 1000 ]; then
    HOST_RUN="/host/run/user/$(id -u)"
    LOCAL_RUN="/run/user/$(id -u)"

    mkdir -p "$LOCAL_RUN/pulse"
    chmod 700 "$LOCAL_RUN" "$LOCAL_RUN/pulse"
    export XDG_RUNTIME_DIR="$LOCAL_RUN"

    # Symlink the host Wayland socket only if the caller passed WAYLAND_DISPLAY
    if [ -n "${WAYLAND_DISPLAY:-}" ] && [ -S "$HOST_RUN/$WAYLAND_DISPLAY" ]; then
        ln -sfn "$HOST_RUN/$WAYLAND_DISPLAY" "$LOCAL_RUN/$WAYLAND_DISPLAY"
    fi

    # Symlink host PipeWire and PulseAudio sockets
    [ -S "$HOST_RUN/pipewire-0" ] && ln -sfn "$HOST_RUN/pipewire-0" "$LOCAL_RUN/pipewire-0"
    [ -S "$HOST_RUN/pulse/native" ] && ln -sfn "$HOST_RUN/pulse/native" "$LOCAL_RUN/pulse/native"
    [ -S "$LOCAL_RUN/pulse/native" ] && export PULSE_SERVER="unix:$LOCAL_RUN/pulse/native"

    # Wayland toolkit hints only when running inside a Wayland session
    if [ "${XDG_SESSION_TYPE:-}" = "wayland" ] && [ -n "${WAYLAND_DISPLAY:-}" ]; then
        export EGL_PLATFORM="${EGL_PLATFORM:-wayland}"
        export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland;xcb}"
        export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland,x11}"
        export ELECTRON_OZONE_PLATFORM_HINT="${ELECTRON_OZONE_PLATFORM_HINT:-auto}"
    fi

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

    # Push session env into container systemd --user and trigger XDG autostart on graphical sessions
    if [ -S "$LOCAL_RUN/systemd/private" ] && command -v systemctl >/dev/null 2>&1; then
        _lxc_update_graphical=0
        _lxc_restart_autostart=0

        if [ -n "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
            _lxc_sock=""
            if [ -n "${WAYLAND_DISPLAY:-}" ] && [ -S "$HOST_RUN/$WAYLAND_DISPLAY" ]; then
                _lxc_sock="$HOST_RUN/$WAYLAND_DISPLAY"
            elif [ -n "${DISPLAY:-}" ]; then
                _lxc_sock="/tmp/.X11-unix/X${DISPLAY#:}"
                _lxc_sock="${_lxc_sock%%.*}"
            fi
            _lxc_cur_id=""
            [ -n "$_lxc_sock" ] && [ -S "$_lxc_sock" ] && _lxc_cur_id="$(stat -c '%i:%Z' "$_lxc_sock" 2>/dev/null || true)"

            _lxc_stamp="$LOCAL_RUN/lxc-graphical-session-id"
            _lxc_prev_sock=""
            _lxc_prev_id=""
            if [ -r "$_lxc_stamp" ]; then
                IFS='|' read -r _lxc_prev_sock _lxc_prev_id < "$_lxc_stamp" || true
            fi

            # Check whether the previously anchored host display socket is still alive
            _lxc_prev_alive=0
            if [ -n "$_lxc_prev_sock" ] && [ -n "$_lxc_prev_id" ] && [ -S "$_lxc_prev_sock" ]; then
                _lxc_prev_now="$(stat -c '%i:%Z' "$_lxc_prev_sock" 2>/dev/null || true)"
                [ "$_lxc_prev_now" = "$_lxc_prev_id" ] && _lxc_prev_alive=1
            fi

            if [ "$_lxc_prev_alive" -eq 0 ]; then
                # First graphical login or previous host graphical session ended (logout/re-login)
                _lxc_update_graphical=1
                _lxc_restart_autostart=1
                [ -n "$_lxc_sock" ] && [ -n "$_lxc_cur_id" ] && printf '%s|%s\n' "$_lxc_sock" "$_lxc_cur_id" > "$_lxc_stamp" 2>/dev/null || true
            elif [ "$_lxc_sock" = "$_lxc_prev_sock" ]; then
                # Same active host graphical session: keep env in sync without restarting autostart
                _lxc_update_graphical=1
            fi
        fi

        _lxc_push_env() {
            _lxc_cnt=$#
            while [ "$_lxc_cnt" -gt 0 ]; do
                _var="$1"
                shift
                eval "_val=\${$_var-}"
                [ -n "$_val" ] && set -- "$@" "${_var}=${_val}"
                _lxc_cnt=$((_lxc_cnt - 1))
            done
            [ "$#" -gt 0 ] && systemctl --user set-environment "$@" >/dev/null 2>&1 || true
        }

        if [ "$_lxc_update_graphical" -eq 1 ]; then
            _lxc_push_env PULSE_SERVER DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS \
                WAYLAND_DISPLAY DISPLAY XDG_SESSION_TYPE XDG_SESSION_ID \
                EGL_PLATFORM QT_QPA_PLATFORM SDL_VIDEODRIVER ELECTRON_OZONE_PLATFORM_HINT XDG_CURRENT_DESKTOP
        else
            _lxc_push_env PULSE_SERVER DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS
        fi

        if [ "$_lxc_restart_autostart" -eq 1 ]; then
            systemctl --user restart --no-block container-autostart.target >/dev/null 2>&1 || true
        elif [ "$_lxc_update_graphical" -eq 1 ]; then
            systemctl --user start --no-block container-autostart.target >/dev/null 2>&1 || true
        fi
        unset -f _lxc_push_env
        unset _lxc_cnt _var _val _lxc_update_graphical _lxc_restart_autostart _lxc_sock _lxc_cur_id _lxc_stamp _lxc_prev_sock _lxc_prev_id _lxc_prev_alive _lxc_prev_now
    fi
fi
