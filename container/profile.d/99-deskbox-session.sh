if [ "$(id -u)" -ge 1000 ]; then
    HOST_RUN="/run/host/run/user/$(id -u)"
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
    if [ -S "$LOCAL_RUN/deskbox-router" ]; then
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$LOCAL_RUN/deskbox-router"
    elif [ -S "$LOCAL_RUN/bus" ]; then
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$LOCAL_RUN/bus"
    fi

    # Dual-bus system D-Bus router (routes host NetworkManager/firewalld/BlueZ/UPower/UDisks2
    # to host proxy while keeping container polkitd/systemd/libvirtd/snapd local)
    if [ -S "$LOCAL_RUN/deskbox-sys-router" ]; then
        export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$LOCAL_RUN/deskbox-sys-router"
    fi
    if [ -S "/run/host/run/dbus/system_bus_socket" ]; then
        alias host-dbus='DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/host/run/dbus/system_bus_socket'
    fi

    # Push session env into container systemd --user and trigger XDG autostart on graphical sessions
    if [ -S "$LOCAL_RUN/systemd/private" ] && command -v systemctl >/dev/null 2>&1; then
        _dbx_update_graphical=0
        _dbx_restart_autostart=0

        if [ -n "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
            _dbx_sock=""
            if [ -n "${WAYLAND_DISPLAY:-}" ] && [ -S "$HOST_RUN/$WAYLAND_DISPLAY" ]; then
                _dbx_sock="$HOST_RUN/$WAYLAND_DISPLAY"
            elif [ -n "${DISPLAY:-}" ]; then
                _dbx_disp_num="${DISPLAY#:}"
                _dbx_sock="/tmp/.X11-unix/X${_dbx_disp_num%%.*}"
            fi
            _dbx_cur_id=""
            [ -n "$_dbx_sock" ] && [ -S "$_dbx_sock" ] && _dbx_cur_id="$(stat -c '%i:%Z' "$_dbx_sock" 2>/dev/null || true)"

            _dbx_stamp="$LOCAL_RUN/deskbox-graphical-session-id"
            _dbx_prev_sock=""
            _dbx_prev_id=""
            if [ -r "$_dbx_stamp" ]; then
                IFS='|' read -r _dbx_prev_sock _dbx_prev_id < "$_dbx_stamp" || true
            fi

            # Check whether the previously anchored host display socket is still alive
            _dbx_prev_alive=0
            if [ -n "$_dbx_prev_sock" ] && [ -n "$_dbx_prev_id" ] && [ -S "$_dbx_prev_sock" ]; then
                _dbx_prev_now="$(stat -c '%i:%Z' "$_dbx_prev_sock" 2>/dev/null || true)"
                [ "$_dbx_prev_now" = "$_dbx_prev_id" ] && _dbx_prev_alive=1
            fi

            if [ "$_dbx_prev_alive" -eq 0 ]; then
                # First graphical login or previous host graphical session ended (logout/re-login)
                _dbx_update_graphical=1
                _dbx_restart_autostart=1
                [ -n "$_dbx_sock" ] && [ -n "$_dbx_cur_id" ] && printf '%s|%s\n' "$_dbx_sock" "$_dbx_cur_id" > "$_dbx_stamp" 2>/dev/null || true
            elif [ "$_dbx_sock" = "$_dbx_prev_sock" ]; then
                # Same active host graphical session: keep env in sync without restarting autostart
                _dbx_update_graphical=1
            fi
        fi

        # Optional fail-open Wayland & X11 title-tagging proxies (falls back to direct host sockets)
        if [ "$_dbx_update_graphical" -eq 1 ] && [ "${DESKBOX_NO_TITLE_TAG:-0}" != "1" ] && [ -x /usr/local/bin/deskbox-display-proxy ]; then
            if [ -n "${WAYLAND_DISPLAY:-}" ] && [ "$WAYLAND_DISPLAY" != "deskbox-wayland" ] && [ -S "$HOST_RUN/$WAYLAND_DISPLAY" ]; then
                if [ "$_dbx_restart_autostart" -eq 1 ] || ! systemctl --user is-active --quiet deskbox-wayland-proxy.service; then
                    systemctl --user set-environment "DESKBOX_HOST_WAYLAND_DISPLAY=$WAYLAND_DISPLAY" >/dev/null 2>&1 || true
                    systemctl --user restart --no-block deskbox-wayland-proxy.service >/dev/null 2>&1 || true
                    _dbx_w=0
                    while [ "$_dbx_w" -lt 10 ] && [ ! -S "$LOCAL_RUN/deskbox-wayland" ]; do
                        sleep 0.05
                        _dbx_w=$((_dbx_w + 1))
                    done
                fi
                if [ -S "$LOCAL_RUN/deskbox-wayland" ] && systemctl --user is-active --quiet deskbox-wayland-proxy.service; then
                    export WAYLAND_DISPLAY="deskbox-wayland"
                fi
            fi

            if [ -n "${DISPLAY:-}" ]; then
                _dbx_disp_num="${DISPLAY#:}"
                _dbx_disp_num="${_dbx_disp_num%%.*}"
                _dbx_host_x11="/tmp/.X11-unix/X$_dbx_disp_num"
                _dbx_cur_proxy_disp=""
                [ -r "$LOCAL_RUN/deskbox-x11-display" ] && IFS= read -r _dbx_cur_proxy_disp < "$LOCAL_RUN/deskbox-x11-display" || true
                if [ -S "$_dbx_host_x11" ] && [ "$DISPLAY" != "$_dbx_cur_proxy_disp" ]; then
                    if [ "$_dbx_restart_autostart" -eq 1 ] || ! systemctl --user is-active --quiet deskbox-x11-proxy.service; then
                        systemctl --user set-environment "DESKBOX_HOST_DISPLAY=$DISPLAY" >/dev/null 2>&1 || true
                        systemctl --user restart --no-block deskbox-x11-proxy.service >/dev/null 2>&1 || true
                        _dbx_w=0
                        while [ "$_dbx_w" -lt 10 ] && [ ! -r "$LOCAL_RUN/deskbox-x11-display" ]; do
                            sleep 0.05
                            _dbx_w=$((_dbx_w + 1))
                        done
                    fi
                    if [ -r "$LOCAL_RUN/deskbox-x11-display" ] && systemctl --user is-active --quiet deskbox-x11-proxy.service; then
                        _dbx_proxy_disp=""
                        IFS= read -r _dbx_proxy_disp < "$LOCAL_RUN/deskbox-x11-display" || true
                        _dbx_proxy_x11="/tmp/.X11-unix/X${_dbx_proxy_disp#:}"
                        if [ -n "$_dbx_proxy_disp" ] && [ -S "$_dbx_proxy_x11" ]; then
                            if [ -n "${XAUTHORITY:-}" ] && [ -r "$XAUTHORITY" ] && command -v xauth >/dev/null 2>&1; then
                                _dbx_xauth_out="$LOCAL_RUN/deskbox-xauth"
                                cp -f "$XAUTHORITY" "$_dbx_xauth_out" 2>/dev/null || true
                                chmod 600 "$_dbx_xauth_out" 2>/dev/null || true
                                xauth -f "$XAUTHORITY" nlist "$DISPLAY" 2>/dev/null | \
                                    sed -e 's/^..../ffff/' | \
                                    xauth -f "$_dbx_xauth_out" nmerge - >/dev/null 2>&1 || true
                                export XAUTHORITY="$_dbx_xauth_out"
                            fi
                            export DISPLAY="$_dbx_proxy_disp"
                        fi
                    fi
                fi
            fi
        fi

        _dbx_push_env() {
            _dbx_cnt=$#
            while [ "$_dbx_cnt" -gt 0 ]; do
                _var="$1"
                shift
                eval "_val=\${$_var-}"
                [ -n "$_val" ] && set -- "$@" "${_var}=${_val}"
                _dbx_cnt=$((_dbx_cnt - 1))
            done
            [ "$#" -gt 0 ] && systemctl --user set-environment "$@" >/dev/null 2>&1 || true
        }

        if [ "$_dbx_update_graphical" -eq 1 ]; then
            _dbx_push_env PULSE_SERVER DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS \
                WAYLAND_DISPLAY DISPLAY XAUTHORITY XDG_SESSION_TYPE XDG_SESSION_ID \
                EGL_PLATFORM QT_QPA_PLATFORM SDL_VIDEODRIVER ELECTRON_OZONE_PLATFORM_HINT XDG_CURRENT_DESKTOP
        else
            _dbx_push_env PULSE_SERVER DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS
        fi

        if [ "$_dbx_restart_autostart" -eq 1 ]; then
            systemctl --user restart --no-block deskbox-autostart.target >/dev/null 2>&1 || true
        elif [ "$_dbx_update_graphical" -eq 1 ]; then
            systemctl --user start --no-block deskbox-autostart.target >/dev/null 2>&1 || true
        fi
        unset -f _dbx_push_env
        unset _dbx_cnt _var _val _dbx_update_graphical _dbx_restart_autostart _dbx_sock _dbx_cur_id _dbx_stamp _dbx_prev_sock _dbx_prev_id _dbx_prev_alive _dbx_prev_now _dbx_w _dbx_disp_num _dbx_cur_proxy_disp _dbx_host_x11 _dbx_proxy_disp _dbx_proxy_x11 _dbx_xauth_out
    fi
fi
