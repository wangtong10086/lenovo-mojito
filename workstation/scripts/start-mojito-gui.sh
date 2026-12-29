#!/bin/sh
umask 022
# Host-to-chroot shim so invoking /system_ext/bin/start-mojito-gui.sh from Android works directly.
if [ -f /system/build.prop ]; then
    # Keep Android mksh temp files (if any) inside writable mojito_linux_ipc_file instead of /data/local.
    export TMPDIR=/mnt/linux_ipc
    # Escape init's transient oneshot service cgroup before exec into chroot so background daemons
    # (kwin, dbus-bridge, input-mux, pw-bridge) survive oneshot service teardown.
    [ -w /sys/fs/cgroup/cgroup.procs ] && echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true
    if [ -z "${MOJITO_DESKTOP_BACKEND:-}" ]; then
        MOJITO_DESKTOP_BACKEND="$(getprop persist.mojito.desktop.backend 2>/dev/null || true)"
    fi
    [ -n "${MOJITO_DESKTOP_BACKEND:-}" ] || MOJITO_DESKTOP_BACKEND="wayland-hwc"

    if [ "${1:-}" = "--exec" ]; then
        shift
        if [ "$#" -eq 0 ] || [ ! -d /mnt/deb_root/usr/local/bin ]; then
            echo "Usage: start-mojito-gui.sh --exec <command> [args...]" >&2
            exit 2
        fi
        _exec_ns_pid=""
        if [ -r /mnt/linux_ipc/.linux_ns_init.pid ]; then
            read -r _exec_ns_pid < /mnt/linux_ipc/.linux_ns_init.pid 2>/dev/null || true
        fi
        case "$_exec_ns_pid" in
            ''|*[!0-9]*) _exec_ns_pid="" ;;
        esac
        if [ -n "$_exec_ns_pid" ] && [ "$_exec_ns_pid" -gt 1 ] && kill -0 "$_exec_ns_pid" 2>/dev/null \
                && [ "$(cat "/mnt/deb_root/proc/${_exec_ns_pid}/comm" 2>/dev/null || true)" = "mojito-ns-init" ] \
                && [ -x /system/bin/nsenter ]; then
            _exec_ns_mode="$(awk -F= '$1=="mode" {print $2; exit}' /mnt/linux_ipc/.linux_ns_init.ready 2>/dev/null || echo pivot)"
            if [ "$_exec_ns_mode" = "pivot" ]; then
                exec env -i \
                    PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                    HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
                    MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
                    /system/bin/nsenter -t "$_exec_ns_pid" -m -p -- "$@"
            fi
            exec env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
                MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
                /system/bin/nsenter -t "$_exec_ns_pid" -m -p -- /system/bin/chroot /mnt/deb_root "$@"
        fi
        exec env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
            MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
            chroot /mnt/deb_root "$@"
    fi

    _host_action=""
    for _ha in "$@"; do
        case "$_ha" in
            --stop|stop|--stop-all|stop-all) _host_action="stop" ;;
            --start|start) _host_action="start" ;;
            --restart|restart) _host_action="restart" ;;
            --restart-plasma|restart-plasma) _host_action="restart-plasma" ;;
            --start-ttyd|start-ttyd) exit 2 ;; # removed legacy web terminal
        esac
    done

    write_lifecycle_done() {
        _act="$1"
        _rc="$2"
        [ -d /mnt/linux_ipc ] || return 0
        _done="/mnt/linux_ipc/.gui_lifecycle.done"
        _prev_seq=0
        if [ -r "$_done" ]; then
            _prev_seq="$(awk -F= '$1=="seq" {print $2; exit}' "$_done" 2>/dev/null || echo 0)"
        fi
        case "$_prev_seq" in
            ''|*[!0-9]*) _prev_seq=0 ;;
        esac
        _next_seq=$((_prev_seq + 1))
        _dtmp="${_done}.tmp.$$"
        printf 'seq=%s\naction=%s\nrc=%s\nstage=%s\n' "$_next_seq" "$_act" "$_rc" "${3:-session}" > "$_dtmp" 2>/dev/null \
            && chmod 0644 "$_dtmp" 2>/dev/null \
            && mv -f "$_dtmp" "$_done" 2>/dev/null \
            || rm -f "$_dtmp" 2>/dev/null
    }

    _LOCK_DIR="/mnt/linux_ipc/.gui_lifecycle.lockdir"
    _LOCK_HELD=0
    release_lifecycle_lock() {
        if [ "$_LOCK_HELD" -eq 1 ]; then
            rm -f "${_LOCK_DIR}/owner.pid" 2>/dev/null || true
            rmdir "$_LOCK_DIR" 2>/dev/null || true
            _LOCK_HELD=0
        fi
    }
    acquire_lifecycle_lock() {
        [ -d /mnt/linux_ipc ] || return 0
        # Atomic mkdir spinlock (avoids Android mksh O_CLOEXEC on exec 9> which broke flock with EBADF)
        _lk_i=0
        while [ "$_lk_i" -lt 250 ]; do
            if mkdir "$_LOCK_DIR" 2>/dev/null; then
                printf '%s\n' "$$" > "${_LOCK_DIR}/owner.pid" 2>/dev/null || true
                _LOCK_HELD=1
                return 0
            fi
            if [ "$_lk_i" -ge 5 ] && [ $((_lk_i % 10)) -eq 5 ]; then
                _owner_pid=""
                [ -r "${_LOCK_DIR}/owner.pid" ] && read -r _owner_pid < "${_LOCK_DIR}/owner.pid" 2>/dev/null || true
                case "$_owner_pid" in
                    ''|*[!0-9]*) _owner_pid="" ;;
                esac
                if [ -n "$_owner_pid" ]; then
                    if ! kill -0 "$_owner_pid" 2>/dev/null; then
                        rm -f "${_LOCK_DIR}/owner.pid" 2>/dev/null || true
                        rmdir "$_LOCK_DIR" 2>/dev/null || true
                        continue
                    fi
                elif [ "$_lk_i" -ge 30 ]; then
                    rmdir "$_LOCK_DIR" 2>/dev/null || true
                    continue
                fi
            fi
            _lk_i=$((_lk_i + 1))
            sleep 0.1
        done
        return 1
    }

    if [ -n "$_host_action" ] && [ -d /mnt/linux_ipc ]; then
        trap 'release_lifecycle_lock' EXIT INT TERM HUP
        acquire_lifecycle_lock || exit 1
    fi

    # Only an explicit first open can provision a new workstation. The init
    # service has the same domain and mount namespace as mojito_linux_setup.
    case "$_host_action" in
        start)
            # A failed identity setup can leave a mounted, incomplete guest.
            # Retry that setup before starting any desktop process.
            if [ -x /system_ext/bin/mojito-install-linux ] &&
                { ! grep -qs ' /mnt/deb_root ext4 ' /proc/mounts ||
                  [ -f /mnt/deb_root/etc/mojito-first-install ]; }; then
                /system_ext/bin/mojito-linux-setup --provision || {
                    _setup_rc=$?
                    write_lifecycle_done "$_host_action" "$_setup_rc" setup
                    exit "$_setup_rc"
                }
            fi
            ;;
    esac

    if [ ! -d /mnt/deb_root/usr/local/bin ]; then
        echo "Debian rootfs not mounted at /mnt/deb_root" >&2
        [ -n "$_host_action" ] && write_lifecycle_done "$_host_action" 1
        exit 1
    fi

    if [ -d /mnt/linux_ipc ] && [ -d /mnt/deb_root/run/mojito-hwc ]; then
        grep -q " /mnt/deb_root/run/mojito-hwc " /proc/mounts || mount -o bind /mnt/linux_ipc /mnt/deb_root/run/mojito-hwc 2>/dev/null || true
    fi
    if [ -d /sys/fs/cgroup ]; then
        mkdir -p /sys/fs/cgroup/mojito_linux_gui /sys/fs/cgroup/mojito_linux_sys /sys/fs/cgroup/mojito_linux_work /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
        grep -q " /mnt/deb_root/sys/fs/cgroup " /proc/mounts || mount -o bind /sys/fs/cgroup /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
    fi

    ensure_linux_oom_adj() {
        _target="${1:-0}"
        [ -r /proc/self/oom_score_adj ] && [ -w /proc/self/oom_score_adj ] || return 0
        _cur="$(cat /proc/self/oom_score_adj 2>/dev/null || echo 0)"
        case "$_cur" in
            ''|*[!0-9-]*) _cur=0 ;;
        esac
        if [ "$_cur" -lt "$_target" ]; then
            printf '%s\n' "$_target" > /proc/self/oom_score_adj 2>/dev/null || true
        fi
        unset _target _cur
    }

    configure_linux_memory_limits() {
        [ -r /proc/meminfo ] || return 0
        _cg_root="${1:-/sys/fs/cgroup}"
        _limits="$(awk '
            /^MemTotal:/ { mem_kb = $2 }
            /^SwapTotal:/ { swap_kb = $2 }
            END {
                if (mem_kb <= 0) exit 1
                mem_mb = int(mem_kb / 1024)
                swap_mb = int(swap_kb / 1024)

                gui_max = mem_mb - 4096
                if (gui_max < 2048) gui_max = int(mem_mb * 3 / 4)
                gui_high = mem_mb - 5632
                if (gui_high < 1536) gui_high = int(gui_max * 4 / 5)
                if (gui_high >= gui_max) gui_high = gui_max - 512

                if (swap_mb > 4608) {
                    gui_smax = swap_mb - 4096
                    gui_shigh = gui_smax - 1024
                    if (gui_shigh < 512) gui_shigh = int(gui_smax * 3 / 4)
                } else if (swap_mb > 0) {
                    gui_smax = int(swap_mb / 2)
                    gui_shigh = int(gui_smax * 3 / 4)
                } else {
                    gui_smax = 0
                    gui_shigh = 0
                }

                work_max = int(gui_max / 2)
                if (work_max > 4096) work_max = 4096
                if (work_max < 1024) work_max = 1024
                work_high = int(work_max * 3 / 4)
                work_smax = int(gui_smax / 2)
                if (work_smax > 2048) work_smax = 2048

                sys_max = 2048
                if (sys_max > int(gui_max / 2)) sys_max = int(gui_max / 2)
                sys_high = int(sys_max / 2)
                sys_smax = 1024
                if (sys_smax > gui_smax) sys_smax = gui_smax

                printf "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n", \
                    gui_high * 1048576, gui_max * 1048576, gui_shigh * 1048576, gui_smax * 1048576, \
                    work_high * 1048576, work_max * 1048576, work_smax * 1048576, \
                    sys_high * 1048576, sys_max * 1048576, sys_smax * 1048576
            }
        ' /proc/meminfo 2>/dev/null || true)"
        [ -n "$_limits" ] || { unset _cg_root _limits; return 0; }
        set -- $_limits
        if [ "$#" -eq 10 ]; then
            _apply_cg_mem() {
                _cg="$1"; _hi="$2"; _mx="$3"; _shi="$4"; _smx="$5"
                [ -d "$_cg" ] || return 0
                [ -w "${_cg}/memory.oom.group" ] && printf '0\n' > "${_cg}/memory.oom.group" 2>/dev/null || true
                [ -w "${_cg}/memory.high" ] && printf '%s\n' "$_hi" > "${_cg}/memory.high" 2>/dev/null || true
                [ -w "${_cg}/memory.max" ] && printf '%s\n' "$_mx" > "${_cg}/memory.max" 2>/dev/null || true
                if [ "$_smx" != "0" ]; then
                    [ -w "${_cg}/memory.swap.high" ] && [ "$_shi" != "0" ] && printf '%s\n' "$_shi" > "${_cg}/memory.swap.high" 2>/dev/null || true
                    [ -w "${_cg}/memory.swap.max" ] && printf '%s\n' "$_smx" > "${_cg}/memory.swap.max" 2>/dev/null || true
                fi
            }
            _apply_cg_mem "${_cg_root}/mojito_linux_gui"  "$1" "$2" "$3" "$4"
            _apply_cg_mem "${_cg_root}/mojito_linux_work" "$5" "$6" "0"  "$7"
            _apply_cg_mem "${_cg_root}/mojito_linux_sys"  "$8" "$9" "0"  "${10}"
        fi
        unset _cg_root _limits
    }
    if [ -d /data/media/0 ] && [ -d /mnt/deb_root/sdcard ]; then
        grep -q " /mnt/deb_root/sdcard " /proc/mounts || mount -o bind /data/media/0 /mnt/deb_root/sdcard 2>/dev/null || true
    fi
    if [ -s /system_ext/bin/start-mojito-gui.sh ]; then
        if [ ! -f /mnt/deb_root/usr/local/bin/start-mojito-gui.sh ] || ! cmp -s /system_ext/bin/start-mojito-gui.sh /mnt/deb_root/usr/local/bin/start-mojito-gui.sh 2>/dev/null; then
            _tmp="/mnt/deb_root/usr/local/bin/start-mojito-gui.sh.tmp.$$"
            cp /system_ext/bin/start-mojito-gui.sh "$_tmp" 2>/dev/null && chmod 0755 "$_tmp" 2>/dev/null && chown 0:0 "$_tmp" 2>/dev/null && mv -f "$_tmp" /mnt/deb_root/usr/local/bin/start-mojito-gui.sh 2>/dev/null || rm -f "$_tmp"
        fi
    fi
    if [ -r /system_ext/share/mojito-linux/gpu_env.sh ]; then
        mkdir -p /mnt/deb_root/usr/local/share/mojito 2>/dev/null || true
        if [ ! -f /mnt/deb_root/usr/local/share/mojito/gpu_env.sh ] || ! cmp -s /system_ext/share/mojito-linux/gpu_env.sh /mnt/deb_root/usr/local/share/mojito/gpu_env.sh 2>/dev/null; then
            _tmp="/mnt/deb_root/usr/local/share/mojito/gpu_env.sh.tmp.$$"
            cp /system_ext/share/mojito-linux/gpu_env.sh "$_tmp" 2>/dev/null && chmod 0644 "$_tmp" 2>/dev/null && chown 0:0 "$_tmp" 2>/dev/null && mv -f "$_tmp" /mnt/deb_root/usr/local/share/mojito/gpu_env.sh 2>/dev/null || rm -f "$_tmp"
        fi
    fi
    if [ -r /system_ext/share/mojito-linux/mojito-darling-env.sh ]; then
        mkdir -p /mnt/deb_root/usr/local/share/mojito 2>/dev/null || true
        if [ ! -f /mnt/deb_root/usr/local/share/mojito/darling_env.sh ] || ! cmp -s /system_ext/share/mojito-linux/mojito-darling-env.sh /mnt/deb_root/usr/local/share/mojito/darling_env.sh 2>/dev/null; then
            _tmp="/mnt/deb_root/usr/local/share/mojito/darling_env.sh.tmp.$$"
            cp /system_ext/share/mojito-linux/mojito-darling-env.sh "$_tmp" 2>/dev/null && chmod 0644 "$_tmp" 2>/dev/null && chown 0:0 "$_tmp" 2>/dev/null && mv -f "$_tmp" /mnt/deb_root/usr/local/share/mojito/darling_env.sh 2>/dev/null || rm -f "$_tmp"
        fi
    fi
    if [ -d /dev/cpuset ]; then
        mkdir -p /dev/cpuset/mojito_linux_gui 2>/dev/null || true
        [ -w /dev/cpuset/mojito_linux_gui/mems ] && { cat /dev/cpuset/top-app/mems 2>/dev/null || echo 0; } > /dev/cpuset/mojito_linux_gui/mems 2>/dev/null || true
        [ -w /dev/cpuset/mojito_linux_gui/cpus ] && echo 0-7 > /dev/cpuset/mojito_linux_gui/cpus 2>/dev/null || true
    fi
    if [ -d /dev/cpuctl ]; then
        mkdir -p /dev/cpuctl/mojito_linux_gui /dev/cpuctl/mojito_linux_rt 2>/dev/null || true
    fi

    set_mojito_core_ctl() {
        _val="$1"
        for _c in cpu0 cpu6; do
            _p="/sys/devices/system/cpu/${_c}/core_ctl/enable"
            [ -w "$_p" ] && printf '%s\n' "$_val" > "$_p" 2>/dev/null || true
        done
    }

    _NS_PID_FILE="/mnt/linux_ipc/.linux_ns_init.pid"
    _NS_READY_FILE="/mnt/linux_ipc/.linux_ns_init.ready"
    _NS_LOG_FILE="/mnt/linux_ipc/.linux_ns_init.log"
    _NS_PY_FILE="/mnt/linux_ipc/.mojito-ns-init.py"

    get_live_linux_ns_pid() {
        _np=""
        [ -r "$_NS_PID_FILE" ] && read -r _np < "$_NS_PID_FILE" 2>/dev/null || true
        case "$_np" in
            ''|*[!0-9]*) return 1 ;;
        esac
        [ "$_np" -gt 1 ] || return 1
        kill -0 "$_np" 2>/dev/null || return 1
        _nc="$(cat "/mnt/deb_root/proc/${_np}/comm" 2>/dev/null || cat "/proc/${_np}/comm" 2>/dev/null || true)"
        [ "$_nc" = "mojito-ns-init" ] || return 1
        if [ -r "/mnt/deb_root/proc/${_np}/cgroup" ]; then
            grep -q '0::/mojito_linux_sys' "/mnt/deb_root/proc/${_np}/cgroup" 2>/dev/null || return 1
        fi
        printf '%s\n' "$_np"
        return 0
    }

    get_linux_ns_mode() {
        _nm="$(awk -F= '$1=="mode" {print $2; exit}' "$_NS_READY_FILE" 2>/dev/null || true)"
        [ -n "$_nm" ] || _nm="pivot"
        printf '%s\n' "$_nm"
    }

    ensure_linux_ns() {
        if get_live_linux_ns_pid >/dev/null 2>&1; then
            return 0
        fi
        [ -x /system/bin/unshare ] && [ -x /system/bin/nsenter ] || return 1
        rm -f "$_NS_PID_FILE" "$_NS_READY_FILE" "$_NS_LOG_FILE" 2>/dev/null || true

        _py_tmp="${_NS_PY_FILE}.tmp.$$"
        printf '%s\n' \
            'import ctypes' \
            'import os' \
            'import signal' \
            '' \
            'try:' \
            '    os.setsid()' \
            'except OSError:' \
            '    pass' \
            '' \
            'try:' \
            '    ctypes.CDLL("libc.so.6").prctl(15, b"mojito-ns-init\x00", 0, 0, 0)' \
            'except Exception:' \
            '    pass' \
            '' \
            'def _reap(_signum, _frame):' \
            '    while True:' \
            '        try:' \
            '            pid, _ = os.waitpid(-1, os.WNOHANG)' \
            '            if pid <= 0:' \
            '                break' \
            '        except ChildProcessError:' \
            '            break' \
            '        except OSError:' \
            '            break' \
            '' \
            '_stop = False' \
            '' \
            'def _terminate(_signum, _frame):' \
            '    global _stop' \
            '    _stop = True' \
            '' \
            'signal.signal(signal.SIGCHLD, _reap)' \
            'signal.signal(signal.SIGTERM, _terminate)' \
            'signal.signal(signal.SIGINT, _terminate)' \
            '' \
            '_ready = "/run/mojito-hwc/.linux_ns_init.ready"' \
            '_tmp = _ready + ".tmp"' \
            'with open(_tmp, "w", encoding="utf-8") as _f:' \
            '    _f.write(' \
            '        "token=" + os.environ.get("MOJITO_NS_TOKEN", "") + "\n"' \
            '        + "mode=" + os.environ.get("MOJITO_NS_MODE", "pivot") + "\n"' \
            '    )' \
            'os.chmod(_tmp, 0o644)' \
            'os.replace(_tmp, _ready)' \
            '' \
            'try:' \
            '    _devnull = os.open("/dev/null", os.O_RDWR)' \
            '    for _fd in (0, 1, 2):' \
            '        os.dup2(_devnull, _fd)' \
            '    if _devnull > 2:' \
            '        os.close(_devnull)' \
            'except OSError:' \
            '    pass' \
            '' \
            'while not _stop:' \
            '    signal.pause()' > "$_py_tmp" \
            && chmod 0644 "$_py_tmp" 2>/dev/null \
            && mv -f "$_py_tmp" "$_NS_PY_FILE" 2>/dev/null \
            || { rm -f "$_py_tmp" 2>/dev/null; return 1; }

        _ns_token="$$-$(date +%s 2>/dev/null || echo 0)"
        (
            # Unshare PID ns in outer helper (stays in Android host mount ns so /mnt/linux_ipc
            # and /system/bin/{grep,sleep} remain visible while waiting for readiness).
            # Inner PID 1 unshares its own mount ns, pivots into /mnt/deb_root, detaches the
            # old Android root, and mounts a fresh private /proc.
            exec /system/bin/unshare -p /system/bin/sh -c '
                _tok="$1"
                [ -w /proc/self/oom_score_adj ] && printf "0\n" > /proc/self/oom_score_adj 2>/dev/null || true
                [ -w /sys/fs/cgroup/mojito_linux_sys/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_sys/cgroup.procs 2>/dev/null || true
                /system/bin/unshare -m /system/bin/sh -c '\''
                    _tok="$1"
                    _log="/mnt/linux_ipc/.linux_ns_init.log"
                    /system/bin/mount -t "" -o rslave none / 2>"$_log" || exit 11
                    cd /mnt/deb_root 2>>"$_log" || exit 12
                    if /system/bin/toybox pivot_root . . 2>>"$_log"; then
                        _log="/run/mojito-hwc/.linux_ns_init.log"
                        /usr/bin/umount -n -l . 2>>"$_log" || exit 13
                        cd / 2>>"$_log" || exit 13
                        /usr/bin/umount -n -l /proc 2>/dev/null || true
                        /usr/bin/mount -n -t proc -o rw,nosuid,nodev,noexec,relatime proc /proc 2>>"$_log" || exit 14
                        [ -d /proc/sys/fs/binfmt_misc ] && /usr/bin/mount -n -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc 2>/dev/null || true
                        exec /usr/bin/env -i \
                            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                            HOME=/root TMPDIR=/tmp \
                            MOJITO_NS_TOKEN="$_tok" MOJITO_NS_MODE="pivot" \
                            /usr/bin/python3 -I /run/mojito-hwc/.mojito-ns-init.py 2>>"$_log"
                    else
                        exec /system/bin/chroot /mnt/deb_root /usr/bin/env -i \
                            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                            HOME=/root TMPDIR=/tmp \
                            MOJITO_NS_TOKEN="$_tok" MOJITO_NS_MODE="chroot" \
                            /bin/sh -c "/usr/bin/umount -n -l /proc 2>/dev/null || true; /usr/bin/mount -n -t proc -o rw,nosuid,nodev,noexec,relatime proc /proc || exit 14; [ -d /proc/sys/fs/binfmt_misc ] && /usr/bin/mount -n -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc 2>/dev/null || true; exec /usr/bin/python3 -I /run/mojito-hwc/.mojito-ns-init.py" 2>>"$_log"
                    fi
                '\'' sh "$_tok" </dev/null >/dev/null 2>&1 &
                _np=$!
                _ptmp="/mnt/linux_ipc/.linux_ns_init.pid.tmp.$$"
                printf "%s\n" "$_np" > "$_ptmp" 2>/dev/null \
                    && chmod 0644 "$_ptmp" 2>/dev/null \
                    && mv -f "$_ptmp" /mnt/linux_ipc/.linux_ns_init.pid 2>/dev/null \
                    || rm -f "$_ptmp" 2>/dev/null
                _wi=0
                while [ "$_wi" -lt 40 ]; do
                    if [ -r /mnt/linux_ipc/.linux_ns_init.ready ] && grep -qx "token=${_tok}" /mnt/linux_ipc/.linux_ns_init.ready 2>/dev/null; then
                        exit 0
                    fi
                    kill -0 "$_np" 2>/dev/null || exit 15
                    _wi=$((_wi + 1))
                    sleep 0.1
                done
                exit 16
            ' sh "$_ns_token"
        )
        get_live_linux_ns_pid >/dev/null 2>&1
    }

    run_in_linux_ns() {
        # Match the desktop domain's file and process access limits. Dropping
        # the DAC capabilities can make procfs check SYS_PTRACE against a
        # more privileged process. Neither override is available to the GUI.
        # Enforce the same bounds across exec, including setuid helpers.
        # Leave UID transitions available for sudo and namespace helpers.
        set -- /usr/bin/setpriv --bounding-set=-dac_override,-dac_read_search,-sys_ptrace \
            --inh-caps=-dac_override,-dac_read_search,-sys_ptrace -- "$@"
        _np="$(get_live_linux_ns_pid 2>/dev/null || true)"
        if [ -n "$_np" ] && [ -x /system/bin/nsenter ]; then
            _nm="$(get_linux_ns_mode)"
            if [ "$_nm" = "pivot" ]; then
                env -i \
                    PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                    HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
                    MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
                    /system/bin/nsenter -t "$_np" -m -p -- "$@"
                return $?
            fi
            env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
                MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
                /system/bin/nsenter -t "$_np" -m -p -- /system/bin/chroot /mnt/deb_root "$@"
            return $?
        fi
        env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
            MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" \
            chroot /mnt/deb_root "$@"
    }

    if [ "$_host_action" = "stop" ]; then
        [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/mojito_linux_gui/cgroup.freeze 2>/dev/null || true
        touch /mnt/deb_root/tmp/mojito-desktop.stopped 2>/dev/null || true
        run_in_linux_ns /usr/local/bin/start-mojito-gui.sh --stop-inner >/dev/null 2>&1 || true

        # Host-side cgroup v2 teardown: atomically terminate ALL chroot processes (including stray KDE helpers
        # such as plasma_waitforname) in all workstation groups without requiring CAP_SYS_PTRACE.
        _had_cg_procs=0
        for _cg in /sys/fs/cgroup/mojito_linux_gui /sys/fs/cgroup/mojito_linux_work /sys/fs/cgroup/mojito_linux_sys; do
            if [ -r "${_cg}/cgroup.procs" ]; then
                for _p in $(cat "${_cg}/cgroup.procs" 2>/dev/null || true); do
                    [ -n "$_p" ] && [ "$_p" != "1" ] && [ "$_p" != "$$" ] || continue
                    kill -TERM "$_p" 2>/dev/null || true
                    _had_cg_procs=1
                done
            fi
        done
        if [ "$_had_cg_procs" -eq 1 ]; then
            sleep 0.4
        fi
        for _cg in /sys/fs/cgroup/mojito_linux_gui /sys/fs/cgroup/mojito_linux_work /sys/fs/cgroup/mojito_linux_sys; do
            if [ -w "${_cg}/cgroup.kill" ]; then
                echo 1 > "${_cg}/cgroup.kill" 2>/dev/null || true
            fi
            if [ -r "${_cg}/cgroup.procs" ]; then
                for _p in $(cat "${_cg}/cgroup.procs" 2>/dev/null || true); do
                    [ -n "$_p" ] && [ "$_p" != "1" ] && [ "$_p" != "$$" ] || continue
                    kill -KILL "$_p" 2>/dev/null || true
                done
            fi
        done
        _kw_wait=0
        while [ "$_kw_wait" -lt 15 ]; do
            _rem=""
            for _cg in /sys/fs/cgroup/mojito_linux_gui /sys/fs/cgroup/mojito_linux_work /sys/fs/cgroup/mojito_linux_sys; do
                [ -r "${_cg}/cgroup.procs" ] && _rem="${_rem}$(cat "${_cg}/cgroup.procs" 2>/dev/null || true)"
            done
            [ -z "$_rem" ] && break
            for _cg in /sys/fs/cgroup/mojito_linux_gui /sys/fs/cgroup/mojito_linux_work /sys/fs/cgroup/mojito_linux_sys; do
                [ -w "${_cg}/cgroup.kill" ] && echo 1 > "${_cg}/cgroup.kill" 2>/dev/null || true
            done
            _kw_wait=$((_kw_wait + 1))
            sleep 0.1
        done

        umount -l /mnt/deb_root/dev/rfkill 2>/dev/null || true
        env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/home/droid \
            chroot /mnt/deb_root setpriv --reuid=1000 --regid=100 --clear-groups \
            /bin/sh -c 'rm -f /tmp/xdg-runtime-droid/wayland-* /tmp/xdg-runtime-droid/bus /tmp/xdg-runtime-droid/mojito-kwin-kgsl.active' >/dev/null 2>&1 || true
        rm -f /mnt/deb_root/run/mojito-hwc/display.sock \
              /mnt/deb_root/run/mojito-hwc/input.sock \
              /mnt/deb_root/run/mojito-hwc/audio.sock \
              /mnt/deb_root/run/dbus/pid \
              /mnt/deb_root/run/dbus/system_bus_socket \
              /mnt/deb_root/tmp/.X11-unix/X0 /mnt/deb_root/tmp/.X0-lock \
              /mnt/deb_root/tmp/.X11-unix/X1 /mnt/deb_root/tmp/.X1-lock \
              /mnt/deb_root/tmp/pulse-socket \
              /mnt/deb_root/tmp/mojito-ttyd.pid \
              /mnt/deb_root/tmp/mojito-dbus-bridge.pid \
              /mnt/deb_root/tmp/mojito-desktop-supervisor.pid \
              "$_NS_PID_FILE" "$_NS_READY_FILE" "$_NS_LOG_FILE" "$_NS_PY_FILE" 2>/dev/null || true
        set_mojito_core_ctl 1
        # Reclaim deleted ext4 blocks from thin-provisioned sparse root_part back to Android /data (f2fs)
        if [ -z "$(getprop sys.shutdown.requested 2>/dev/null || true)" ] && [ -x /mnt/deb_root/usr/sbin/fstrim ]; then
            timeout 5 env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin chroot /mnt/deb_root /usr/sbin/fstrim / >/dev/null 2>&1 || true
        fi
        sync 2>/dev/null || true
        write_lifecycle_done "stop" 0
        echo "Linux subsystem stopped"
        exit 0
    fi

    case "$_host_action" in
        start|restart|restart-plasma)
            ensure_linux_oom_adj 0
            configure_linux_memory_limits /sys/fs/cgroup
            ensure_linux_ns || true
            if [ -L /mnt/deb_root/opt/darling ] &&
               [ "$(readlink /mnt/deb_root/opt/darling 2>/dev/null || true)" = "/opt/mojito-darling/current" ]; then
                ln -sfn mojito-darling/current /mnt/deb_root/opt/darling 2>/dev/null || true
            fi
            if [ -x /mnt/deb_root/opt/darling/libexec/darling/bin/darling-binfmt ] &&
               [ ! -e /mnt/deb_root/etc/mojito-darling-binfmt.disabled ]; then
                setprop mojito.linux.binfmt.darling 1 2>/dev/null || true
            fi
            ;;
    esac

    case "$_host_action" in
        start|restart|restart-plasma)
            # Join before entering the namespace. Its /dev bind does not include nested v1 mounts.
            for group in /dev/cpuset/mojito_linux_gui /dev/cpuctl/mojito_linux_gui; do
                if ! echo $$ > "$group/cgroup.procs" ||
                        ! grep -qx "$$" "$group/cgroup.procs"; then
                    echo "Failed to join $group before desktop launch" >&2
                fi
            done
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/mojito_linux_gui/cgroup.freeze 2>/dev/null || true
            ;;
    esac

    if [ -n "$_host_action" ]; then
        run_in_linux_ns /usr/local/bin/start-mojito-gui.sh "$@"
        _rc=$?
        write_lifecycle_done "$_host_action" "$_rc"
        exit "$_rc"
    fi

    run_in_linux_ns /usr/local/bin/start-mojito-gui.sh "$@"
    exit $?
fi

umask 0002

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export LANG="zh_CN.UTF-8"

if [ -z "${MOJITO_DESKTOP_BACKEND:-}" ] && [ -r /etc/mojito-desktop-backend ]; then
    MOJITO_DESKTOP_BACKEND=$(tr -d ' \t\r\n' </etc/mojito-desktop-backend 2>/dev/null || true)
fi
MOJITO_DESKTOP_BACKEND="${MOJITO_DESKTOP_BACKEND:-wayland-hwc}"

STOP_FLAG="/tmp/mojito-desktop.stopped"
SUP_PID_FILE="/tmp/mojito-desktop-supervisor.pid"
GUI_CGROUP_DIR="/sys/fs/cgroup/mojito_linux_gui"
GUI_CGROUP_PROCS="${GUI_CGROUP_DIR}/cgroup.procs"
GUI_CGROUP_FREEZE="${GUI_CGROUP_DIR}/cgroup.freeze"
SYS_CGROUP_DIR="/sys/fs/cgroup/mojito_linux_sys"
SYS_CGROUP_PROCS="${SYS_CGROUP_DIR}/cgroup.procs"
SUPERVISOR_CMD='/bin/sh /usr/local/bin/start-mojito-gui\.sh --supervisor'

ensure_gui_cgroup() {
    if [ -d /sys/fs/cgroup ]; then
        mkdir -p "$GUI_CGROUP_DIR" "$SYS_CGROUP_DIR" 2>/dev/null || true
        [ -w "$GUI_CGROUP_FREEZE" ] && echo 0 > "$GUI_CGROUP_FREEZE" 2>/dev/null || true
    fi
}

set_mojito_core_ctl() {
    _val="$1"
    for _c in cpu0 cpu6; do
        _p="/sys/devices/system/cpu/${_c}/core_ctl/enable"
        [ -w "$_p" ] && printf '%s\n' "$_val" > "$_p" 2>/dev/null || true
    done
}

is_gui_cgroup_frozen() {
    [ -r "$GUI_CGROUP_FREEZE" ] && [ "$(cat "$GUI_CGROUP_FREEZE" 2>/dev/null || echo 0)" = "1" ]
}

run_as_droid() {
    setpriv --reuid=1000 --regid=100 --clear-groups "$@"
}

droid_has_sock() {
    setpriv --reuid=1000 --regid=100 --clear-groups test -S "$1" 2>/dev/null
}

has_turnip_icd() {
    { [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; } \
        || { [ -f /etc/mojito-turnip-kgsl.enabled ] && [ -r /usr/share/vulkan/icd.d/freedreno_icd.json ]; }
}

has_layer3_gpu() {
    [ -r /dev/dri/renderD129 ] && [ -w /dev/dri/renderD129 ] && [ ! -d /dev/dri/renderD129 ] \
        && [ ! -e /dev/dri/card0 ] && [ ! -e /dev/dri/renderD128 ] \
        && [ -r /usr/lib/aarch64-linux-gnu/gbm/mojito_gbm.so ] \
        && [ -r /etc/glvnd/egl_vendor.d/10_mojito.json ] \
        && [ -r /etc/vulkan/icd.d/freedreno_icd.aarch64.json ] \
        && [ ! -e /etc/mojito-kwin-software ]
}

has_hw_gpu() {
    { [ -f /etc/mojito-turnip-a830.enabled ] && has_turnip_icd; } || has_layer3_gpu
}

clear_stale_qtquick_software_backend() {
    _role="${1:-plasma}"
    [ "$_role" != "recovery" ] || return 0
    has_hw_gpu || return 0
    [ -f /home/droid/.config/kdeglobals ] || return 0
    run_as_droid python3 - <<'PY_CLEAR_SW_EOF' >/dev/null 2>&1 || true
import os

path = "/home/droid/.config/kdeglobals"
if not os.path.isfile(path):
    raise SystemExit(0)
try:
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
except OSError:
    raise SystemExit(0)

out = []
in_sec = False
sec_buf = []
changed = False

def flush_sec():
    if not sec_buf:
        return
    if any(ln.strip() and not ln.strip().startswith("#") for ln in sec_buf[1:]):
        out.extend(sec_buf)
    sec_buf.clear()

for ln in lines:
    s = ln.strip()
    if s.startswith("[") and s.endswith("]"):
        flush_sec()
        if s == "[QtQuickRendererSettings]":
            in_sec = True
            sec_buf = [ln]
        else:
            in_sec = False
            out.append(ln)
    elif in_sec:
        if "=" in ln and not s.startswith("#"):
            k, v = ln.split("=", 1)
            if k.strip() == "SceneGraphBackend" and v.strip().lower() in ("software", "softwarecontext"):
                changed = True
                continue
        sec_buf.append(ln)
    else:
        out.append(ln)
flush_sec()

if changed:
    tmp = f"{path}.tmp.{os.getpid()}"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write("\n".join(out).rstrip("\n") + "\n")
    os.chmod(tmp, 0o600)
    os.replace(tmp, path)
PY_CLEAR_SW_EOF
}

stop_plasmashell_before_kwin() {
    # Terminate plasmashell strictly BEFORE kwin_wayland_mojito so compositor exit
    # never triggers QtQuick sceneGraphError -> ShellCorona::glInitializationFailed
    # writing SceneGraphBackend=software into kdeglobals.
    if pgrep -u droid -x plasmashell >/dev/null 2>&1; then
        pkill -TERM -u droid -x plasmashell >/dev/null 2>&1 || true
        _ps_w=0
        while [ "$_ps_w" -lt 10 ] && pgrep -u droid -x plasmashell >/dev/null 2>&1; do
            _ps_w=$((_ps_w + 1))
            sleep 0.05
        done
        pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
    fi
}

ACTION="start"
JSON_OUT=0
for _arg in "$@"; do
    case "$_arg" in
        --start|start) ACTION="start" ;;
        --start-ttyd|start-ttyd) exit 2 ;; # removed legacy web terminal
        --restart|restart) ACTION="restart" ;;
        --stop|stop|--stop-all|stop-all) ACTION="stop" ;;
        --stop-inner) ACTION="stop-inner" ;;
        --status|status) ACTION="status" ;;
        --restart-plasma|restart-plasma) ACTION="restart-plasma" ;;
        --supervisor) ACTION="supervisor" ;;
        --json) JSON_OUT=1 ;;
    esac
done

# The host shim already left init's transient group. Put the guest launcher in
# the system group *before* it forks. This also covers D-Bus activation, the
# supervisor and its children. Only desktop processes opt into GUI freezing.
case "$ACTION" in
    start|restart|restart-plasma|supervisor)
        if ! echo $$ > "$SYS_CGROUP_PROCS"; then
            echo "Cannot join the workstation system cgroup" >&2
            exit 1
        fi
        ;;
esac

write_if_changed() {
    _dst="$1"
    _mode="$2"
    _dir="$(dirname "$_dst")"
    [ -d "$_dir" ] || mkdir -p -m 0755 "$_dir"
    _tmp="${_dst}.tmp.$$"
    cat > "$_tmp"
    if [ ! -f "$_dst" ] || ! cmp -s "$_tmp" "$_dst" 2>/dev/null; then
        mv -f "$_tmp" "$_dst"
    else
        rm -f "$_tmp"
    fi
    chmod "$_mode" "$_dst" 2>/dev/null || true
    chown 0:0 "$_dst" 2>/dev/null || true
}

install_desktop_tools() {
    mkdir -p /usr/local/bin /usr/share/applications

    write_if_changed /usr/local/bin/mojito-desktop 0755 <<'MOJITO_DESKTOP_CLI_EOF'
#!/bin/sh
set -u
CMD="${1:-status}"
if [ "$(id -u)" -eq 0 ]; then
    case "$CMD" in
        restart|start|stop|restart-plasma)
            exec /usr/local/bin/start-mojito-gui.sh "--$CMD"
            ;;
        restart-kwin)
            exec /usr/local/bin/start-mojito-gui.sh --restart
            ;;
        status)
            shift || true
            exec /usr/local/bin/start-mojito-gui.sh --status "$@"
            ;;
        logs)
            for _lf in /tmp/mojito-desktop-supervisor.log /tmp/kwin-wayland.log /tmp/plasma-session.log /tmp/mojito-dbus-bridge.log /tmp/mojito-input-mux.log; do
                if [ -r "$_lf" ]; then
                    echo "=== $_lf ==="
                    tail -n 25 "$_lf" 2>/dev/null || true
                fi
            done
            exit 0
            ;;
        *)
            echo "Usage: mojito-desktop {restart|start|stop|status|restart-kwin|restart-plasma|logs}" >&2
            exit 2
            ;;
    esac
else
    export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg-runtime-droid}"
    export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/tmp/xdg-runtime-droid/bus}"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    call_desktop_dbus() {
        _method="$1"
        _timeout="$2"
        _reply=$(dbus-send --system --print-reply --reply-timeout="$_timeout" \
            --dest=org.xiaomi.Mojito.Desktop /org/xiaomi/Mojito/Desktop \
            "org.xiaomi.Mojito.Desktop.${_method}" 2>&1)
        _rc=$?
        printf '%s\n' "$_reply"
        if [ "$_rc" -ne 0 ] || printf '%s\n' "$_reply" | grep -q 'boolean false'; then
            return 1
        fi
        return 0
    }
    case "$CMD" in
        restart|start|restart-kwin)
            call_desktop_dbus Restart 45000 || exit 1
            exit 0
            ;;
        stop)
            call_desktop_dbus Stop 30000 || exit 1
            exit 0
            ;;
        restart-plasma)
            call_desktop_dbus RestartPlasma 35000 || exit 1
            exit 0
            ;;
        status)
            exec dbus-send --system --print-reply \
                --dest=org.xiaomi.Mojito.Desktop /org/xiaomi/Mojito/Desktop \
                org.xiaomi.Mojito.Desktop.Status
            ;;
        logs)
            for _lf in /tmp/mojito-desktop-supervisor.log /tmp/kwin-wayland.log /tmp/plasma-session.log /tmp/mojito-dbus-bridge.log /tmp/mojito-input-mux.log; do
                if [ -r "$_lf" ]; then
                    echo "=== $_lf ==="
                    tail -n 25 "$_lf" 2>/dev/null || true
                fi
            done
            exit 0
            ;;
        *)
            echo "Usage: mojito-desktop {restart|start|stop|status|restart-kwin|restart-plasma|logs}" >&2
            exit 2
            ;;
    esac
fi
MOJITO_DESKTOP_CLI_EOF

    write_if_changed /usr/share/applications/mojito-desktop-restart.desktop 0644 <<'MOJITO_DESKTOP_APP_EOF'
[Desktop Entry]
Version=1.0
Type=Application
Name=Restart Desktop
Name[zh_CN]=重启桌面
Comment=Restart KDE Wayland compositor and Plasma desktop
Comment[zh_CN]=重启 KDE Wayland 合成器与 Plasma 桌面
Exec=/usr/local/bin/mojito-desktop restart
Icon=system-reboot
Terminal=false
StartupNotify=false
Categories=System;Utility;
MOJITO_DESKTOP_APP_EOF

    write_if_changed /usr/share/applications/mojito-desktop-stop.desktop 0644 <<'MOJITO_DESKTOP_STOP_APP_EOF'
[Desktop Entry]
Version=1.0
Type=Application
Name=Shut Down Linux
Name[zh_CN]=关闭 Linux
Comment=Shut down Linux desktop and background services
Comment[zh_CN]=关闭 Linux 桌面与全部后台服务以释放内存并省电
Exec=/usr/local/bin/mojito-desktop stop
Icon=system-shutdown
Terminal=false
StartupNotify=false
Categories=System;Utility;
MOJITO_DESKTOP_STOP_APP_EOF

    write_if_changed /usr/local/bin/systemctl 0755 <<'MOJITO_SYSCTL_WRAP_EOF'
#!/bin/sh
# Apt/dpkg-safe systemctl wrapper for Mojito chroot services.
if [ -n "${DPKG_MAINTSCRIPT_PACKAGE:-}" ]; then
    exec /usr/bin/systemctl "$@"
fi

for _a in "$@"; do
    case "$_a" in
        --root=*|--root|-r|--version|-h|--help)
            exec /usr/bin/systemctl "$@"
            ;;
        enable|disable|is-enabled|mask|unmask|preset|reenable)
            exec /usr/bin/systemctl "$@"
            ;;
    esac
done

ACTION=""
QUIET=0
UNITS=""
for _a in "$@"; do
    case "$_a" in
        --quiet|-q) QUIET=1 ;;
        --user|--system|--no-pager|--full|-l|--now|--plain|--no-legend|-a|--all) ;;
        -*)
            exec /usr/bin/systemctl "$@"
            ;;
        *)
            if [ -z "$ACTION" ]; then
                ACTION="$_a"
            else
                UNITS="$UNITS $_a"
            fi
            ;;
    esac
done

norm_unit() {
    printf '%s' "${1%.service}"
}

is_managed_unit() {
    case "$(norm_unit "$1")" in
        mojito-desktop|display-manager|plasma-kwin_wayland|plasma-plasmashell|pipewire|pipewire-pulse|wireplumber|fcitx5|dbus|mojito-dbus-bridge|ssh|sshd)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

run_as_droid_bg() {
    _log="$1"
    shift
    if [ "$(id -u)" -eq 0 ]; then
        rm -f "$_log" 2>/dev/null || true
        _turnip_icd=""
        if [ -f /etc/mojito-turnip-a830.enabled ]; then
            if [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then
                _turnip_icd="/etc/vulkan/icd.d/freedreno_kgsl_icd.json"
            elif [ -r /usr/share/vulkan/icd.d/freedreno_icd.json ]; then
                _turnip_icd="/usr/share/vulkan/icd.d/freedreno_icd.json"
            fi
        fi
        if [ -n "$_turnip_icd" ]; then
            setsid setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/opt/kitty/bin:/opt/nvim-linux-arm64/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
                TERMINAL=kitty EDITOR=nvim VISUAL=nvim \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
                ENABLE_MOJITO_DRM_LAYER=1 \
                VK_ICD_FILENAMES="$_turnip_icd" \
                MESA_LOADER_DRIVER_OVERRIDE=zink \
                KDE_DEBUG=1 \
                QT_QPA_PLATFORM=wayland \
                QT_IM_MODULES="wayland;fcitx" XMODIFIERS=@im=fcitx SDL_IM_MODULE=fcitx \
                /bin/sh -c '_l="$1"; shift; cd /home/droid 2>/dev/null || true; exec "$@" >"$_l" 2>&1' sh "$_log" "$@" </dev/null >/dev/null 2>&1 &
        else
            setsid setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/opt/kitty/bin:/opt/nvim-linux-arm64/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
                TERMINAL=kitty EDITOR=nvim VISUAL=nvim \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                XDG_SESSION_TYPE=wayland WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
                MOJITO_GPU_ENV_ROLE=session \
                KDE_DEBUG=1 \
                QT_QPA_PLATFORM=wayland \
                QT_IM_MODULES="wayland;fcitx" XMODIFIERS=@im=fcitx SDL_IM_MODULE=fcitx \
                /bin/sh -c '_l="$1"; shift; cd /home/droid 2>/dev/null || true; if [ -r /usr/local/share/mojito/gpu_env.sh ]; then . /usr/local/share/mojito/gpu_env.sh; else export LIBGL_ALWAYS_SOFTWARE=1 MOJITO_HWC_NO_DRM=1 QSG_RHI_BACKEND=opengl; fi; exec "$@" >"$_l" 2>&1' sh "$_log" "$@" </dev/null >/dev/null 2>&1 &
        fi
    else
        setsid env XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
            "$@" </dev/null >"$_log" 2>&1 &
    fi
}

unit_pid() {
    case "$(norm_unit "$1")" in
        mojito-desktop|display-manager)
            pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1
            ;;
        plasma-kwin_wayland)
            pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1
            ;;
        plasma-plasmashell)
            pgrep -u droid -x plasmashell 2>/dev/null | head -n 1
            ;;
        pipewire)
            pgrep -u droid -x pipewire 2>/dev/null | head -n 1
            ;;
        pipewire-pulse)
            pgrep -u droid -x pipewire-pulse 2>/dev/null | head -n 1
            ;;
        wireplumber)
            pgrep -u droid -x wireplumber 2>/dev/null | head -n 1
            ;;
        fcitx5)
            pgrep -u droid -x fcitx5 2>/dev/null | head -n 1
            ;;
        dbus)
            pgrep -f "dbus-daemon --system" 2>/dev/null | head -n 1
            ;;
        mojito-dbus-bridge)
            pgrep -f "/usr/local/bin/mojito-dbus-bridge" 2>/dev/null | head -n 1
            ;;
        ssh|sshd)
            pgrep -x sshd 2>/dev/null | head -n 1
            ;;
    esac
}

unit_action() {
    _u="$(norm_unit "$1")"
    _cmd="$2"
    case "$_u:$_cmd" in
        mojito-desktop:start|display-manager:start)
            /usr/local/bin/mojito-desktop start >/dev/null
            ;;
        mojito-desktop:stop|display-manager:stop)
            /usr/local/bin/mojito-desktop stop >/dev/null
            ;;
        mojito-desktop:restart|display-manager:restart|mojito-desktop:reload|display-manager:reload)
            /usr/local/bin/mojito-desktop restart >/dev/null
            ;;
        plasma-kwin_wayland:start)
            [ -n "$(unit_pid plasma-kwin_wayland)" ] || /usr/local/bin/mojito-desktop start >/dev/null
            ;;
        plasma-kwin_wayland:stop)
            pkill -TERM -u droid -x plasmashell >/dev/null 2>&1 || true
            sleep 0.2
            pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
            pkill -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1 || true
            ;;
        plasma-kwin_wayland:restart|plasma-kwin_wayland:reload)
            /usr/local/bin/mojito-desktop restart >/dev/null
            ;;
        plasma-plasmashell:start|plasma-plasmashell:restart|plasma-plasmashell:reload)
            /usr/local/bin/mojito-desktop restart-plasma >/dev/null
            ;;
        plasma-plasmashell:stop)
            pkill -u droid -x plasmashell >/dev/null 2>&1 || true
            ;;
        pipewire:start)
            [ -n "$(unit_pid pipewire)" ] || {
                if [ "$(id -u)" -eq 0 ]; then
                    setpriv --reuid=1000 --regid=100 --clear-groups rm -f /tmp/xdg-runtime-droid/pipewire-0 /tmp/xdg-runtime-droid/pipewire-0.lock
                else
                    rm -f /tmp/xdg-runtime-droid/pipewire-0 /tmp/xdg-runtime-droid/pipewire-0.lock
                fi
                run_as_droid_bg /tmp/pipewire.log /usr/bin/pipewire
            }
            ;;
        pipewire:stop)
            pkill -u droid -x pipewire >/dev/null 2>&1 || true
            ;;
        pipewire:restart)
            unit_action pipewire stop
            sleep 0.3
            unit_action pipewire start
            ;;
        pipewire-pulse:start)
            [ -n "$(unit_pid pipewire-pulse)" ] || {
                if [ "$(id -u)" -eq 0 ]; then
                    setpriv --reuid=1000 --regid=100 --clear-groups rm -f /tmp/xdg-runtime-droid/pulse/native /tmp/xdg-runtime-droid/pulse/pid
                else
                    rm -f /tmp/xdg-runtime-droid/pulse/native /tmp/xdg-runtime-droid/pulse/pid
                fi
                run_as_droid_bg /tmp/pipewire-pulse.log /usr/bin/pipewire-pulse
            }
            ;;
        pipewire-pulse:stop)
            pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
            ;;
        pipewire-pulse:restart)
            unit_action pipewire-pulse stop
            sleep 0.3
            unit_action pipewire-pulse start
            ;;
        wireplumber:start)
            [ -n "$(unit_pid wireplumber)" ] || run_as_droid_bg /tmp/wireplumber.log /usr/bin/wireplumber
            ;;
        wireplumber:stop)
            pkill -u droid -x wireplumber >/dev/null 2>&1 || true
            ;;
        wireplumber:restart)
            unit_action wireplumber stop
            sleep 0.3
            unit_action wireplumber start
            ;;
        fcitx5:start)
            [ -n "$(unit_pid fcitx5)" ] || run_as_droid_bg /tmp/fcitx5.log /usr/bin/fcitx5 -d -r
            ;;
        fcitx5:stop)
            pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
            ;;
        fcitx5:restart)
            unit_action fcitx5 stop
            sleep 0.3
            unit_action fcitx5 start
            ;;
        dbus:start)
            if [ ! -S /run/dbus/system_bus_socket ] || [ -z "$(unit_pid dbus)" ]; then
                mkdir -p -m 0755 /run/dbus
                rm -f /run/dbus/pid /run/dbus/system_bus_socket
                dbus-daemon --system --fork >/tmp/dbus-system.log 2>&1
            fi
            ;;
        dbus:stop)
            pkill -f "dbus-daemon --system" >/dev/null 2>&1 || true
            ;;
        dbus:restart|dbus:reload)
            if [ "$_cmd" = "reload" ]; then
                dbus-send --system --type=method_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
            else
                unit_action dbus stop
                sleep 0.3
                unit_action dbus start
            fi
            ;;
        mojito-dbus-bridge:start)
            [ -n "$(unit_pid mojito-dbus-bridge)" ] || setsid sh -c 'echo $$ > /tmp/mojito-dbus-bridge.pid 2>/dev/null || true; exec env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
                DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket \
                /usr/local/bin/mojito-dbus-bridge' </dev/null >/tmp/mojito-dbus-bridge.log 2>&1 &
            ;;
        mojito-dbus-bridge:stop)
            pkill -f "/usr/local/bin/mojito-dbus-bridge" >/dev/null 2>&1 || true
            ;;
        mojito-dbus-bridge:restart)
            unit_action mojito-dbus-bridge stop
            sleep 0.3
            unit_action mojito-dbus-bridge start
            ;;
        ssh:start|sshd:start)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh start >/dev/null
            else
                mkdir -p -m 0755 /run/sshd
                /usr/sbin/sshd
            fi
            ;;
        ssh:stop|sshd:stop)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh stop >/dev/null
            else
                pkill -x sshd >/dev/null 2>&1 || true
            fi
            ;;
        ssh:restart|sshd:restart|ssh:reload|sshd:reload)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh restart >/dev/null
            else
                unit_action ssh stop
                sleep 0.3
                unit_action ssh start
            fi
            ;;
    esac
}

if [ -z "$ACTION" ] || [ "$ACTION" = "list-units" ]; then
    if [ -d /run/systemd/system ]; then
        exec /usr/bin/systemctl "$@"
    fi
    printf '%-30s %-7s %-7s %-8s %s\n' "UNIT" "LOAD" "ACTIVE" "SUB" "DESCRIPTION"
    for _u in mojito-desktop display-manager plasma-kwin_wayland plasma-plasmashell pipewire pipewire-pulse wireplumber fcitx5 dbus mojito-dbus-bridge ssh; do
        _pid="$(unit_pid "$_u")"
        if [ -n "$_pid" ]; then
            printf '%-30s %-7s %-7s %-8s %s\n' "${_u}.service" "loaded" "active" "running" "Mojito chroot service (pid $_pid)"
        else
            printf '%-30s %-7s %-7s %-8s %s\n' "${_u}.service" "loaded" "inactive" "dead" "Mojito chroot service"
        fi
    done
    exit 0
fi

if [ "$ACTION" = "poweroff" ] || [ "$ACTION" = "halt" ]; then
    exec /usr/local/bin/mojito-desktop stop
fi
if [ "$ACTION" = "reboot" ]; then
    exec /usr/local/bin/mojito-desktop restart
fi

if [ -z "$UNITS" ]; then
    exec /usr/bin/systemctl "$@"
fi

for _u in $UNITS; do
    if ! is_managed_unit "$_u"; then
        exec /usr/bin/systemctl "$@"
    fi
done

_exit=0
for _u in $UNITS; do
    _name="$(norm_unit "$_u")"
    _pid="$(unit_pid "$_name")"
    case "$ACTION" in
        is-active)
            if [ -n "$_pid" ]; then
                [ "$QUIET" -eq 1 ] || echo "active"
            else
                [ "$QUIET" -eq 1 ] || echo "inactive"
                _exit=3
            fi
            ;;
        is-failed)
            [ "$QUIET" -eq 1 ] || echo "inactive"
            ;;
        status|show)
            if [ "$ACTION" = "show" ]; then
                if [ -n "$_pid" ]; then
                    echo "Id=${_name}.service"
                    echo "ActiveState=active"
                    echo "SubState=running"
                    echo "MainPID=${_pid}"
                else
                    echo "Id=${_name}.service"
                    echo "ActiveState=inactive"
                    echo "SubState=dead"
                    echo "MainPID=0"
                fi
            else
                if [ -n "$_pid" ]; then
                    echo "● ${_name}.service - Mojito managed service"
                    echo "     Loaded: loaded (chroot wrapper)"
                    echo "     Active: active (running)"
                    echo "   Main PID: ${_pid}"
                else
                    echo "○ ${_name}.service - Mojito managed service"
                    echo "     Loaded: loaded (chroot wrapper)"
                    echo "     Active: inactive (dead)"
                    _exit=3
                fi
            fi
            ;;
        start|stop|restart|reload)
            unit_action "$_name" "$ACTION" || _exit=$?
            ;;
        *)
            exec /usr/bin/systemctl "$@"
            ;;
    esac
done
exit $_exit
MOJITO_SYSCTL_WRAP_EOF
}

# fusermount3 enters the directory as droid, then mounts "." with fsuid 0.
# Enforcing denies DAC override. Allow search only for the FUSE group on the
# empty mountpoint, keeping XDG_RUNTIME_DIR private. Never chmod a live portal.
prepare_document_mountpoint() {
    [ -c /dev/fuse ] && [ ! -L /dev/fuse ] &&
        [ "$(stat -c '%t:%T:%a:%u:%g' /dev/fuse 2>/dev/null)" = a:e5:660:0:2998 ] || return 0
    setpriv --reuid=1000 --regid=100 --init-groups /usr/bin/python3 -ISB - <<'PY_DOCUMENT_EOF' || {
import grp
import os
import stat


def prepare(runtime, gid, mountinfo):
    target = os.fsencode(runtime) + b"/doc"
    if any(row.split()[4] == target for row in mountinfo):
        return
    flags = os.O_RDONLY | os.O_CLOEXEC | os.O_DIRECTORY | os.O_NOFOLLOW
    parent = os.open(runtime, flags)
    try:
        base = os.fstat(parent)
        if base.st_uid != os.geteuid() or stat.S_IMODE(base.st_mode) != 0o700:
            raise PermissionError("unexpected runtime directory")
        try:
            os.mkdir("doc", 0o700, dir_fd=parent)
        except FileExistsError:
            pass
        doc = os.open("doc", flags, dir_fd=parent)
        try:
            sb = os.fstat(doc)
            mode = stat.S_IMODE(sb.st_mode)
            if (sb.st_uid != base.st_uid or sb.st_dev != base.st_dev or
                    (sb.st_gid, mode) not in ((os.getegid(), 0o700), (gid, 0o700), (gid, 0o710)) or
                    os.listdir(doc)):
                raise PermissionError("unexpected document mountpoint")
            if sb.st_gid != gid:
                os.fchown(doc, -1, gid)
            if mode != 0o710:
                os.fchmod(doc, 0o710)
        finally:
            os.close(doc)
    finally:
        os.close(parent)


if __name__ == "__main__":
    if (os.geteuid() != 1000 or os.getegid() != 100 or 2998 not in os.getgroups() or
            grp.getgrgid(2998).gr_name != "aid_mojito_fuse"):
        raise PermissionError("document group unavailable")
    with open("/proc/self/mountinfo", "rb") as mounts:
        prepare("/tmp/xdg-runtime-droid", 2998, mounts)
PY_DOCUMENT_EOF
        echo "Could not prepare the document portal mountpoint" >&2
        return 0
    }
}

init_common_dirs_and_configs() {
    mkdir -p -m 1777 /tmp/.X11-unix /tmp/.ICE-unix
    mkdir -p -m 0755 /run/dbus /run/user /run/sshd
    mkdir -p -m 0777 /run/mojito-hwc
    chmod 0777 /run/mojito-hwc 2>/dev/null || true
    mkdir -p -m 0700 /tmp/xdg-runtime-droid
    chown -h 1000:100 /tmp/xdg-runtime-droid
    prepare_document_mountpoint
    if [ ! -L /run/user/1000 ] || [ "$(readlink /run/user/1000 2>/dev/null || true)" != "/tmp/xdg-runtime-droid" ]; then
        rm -rf /run/user/1000
        ln -sfn /tmp/xdg-runtime-droid /run/user/1000
    fi

    mkdir -p -m 0755 /etc/profile.d /usr/local/share/dbus-1/services /usr/local/share/dbus-1/system-services /etc/chromium.d
    chmod 0755 /usr/local/share/dbus-1 /usr/local/share/dbus-1/services /usr/local/share/dbus-1/system-services 2>/dev/null || true
    # Seed /etc/resolv.conf fallback if missing or empty (mojito-dbus-bridge later keeps it live-synced)
    if [ ! -s /etc/resolv.conf ]; then
        write_if_changed /etc/resolv.conf 0644 <<'RESOLV_FALLBACK_EOF'
# Generated by start-mojito-gui.sh (fallback before mojito-dbus-bridge sync)
nameserver 223.5.5.5
nameserver 119.29.29.29
nameserver 1.1.1.1
nameserver 8.8.8.8
RESOLV_FALLBACK_EOF
    fi

    # Remove stale dangling google-chrome.desktop when Google Chrome binary is absent on arm64
    if [ ! -x /opt/google/chrome/google-chrome ]; then
        rm -f /usr/local/share/applications/google-chrome.desktop 2>/dev/null || true
    fi

    # Debian 13 trixie /usr/bin/chromium sources /etc/chromium.d/* in order.
    write_if_changed /etc/chromium.d/zz-mojito-wayland 0644 <<'CHROMIUM_D_EOF'
# Sourced by Debian's /usr/bin/chromium, after its distribution defaults.
# Keep backend selection local to this invocation. Explicit user flags win.
_mj_user="${XDG_CONFIG_HOME:-${HOME}/.config}/chromium-flags.conf"
_mj_kgsl=1
if [ -r "$_mj_user" ]; then
    while IFS= read -r _mj_line || [ -n "$_mj_line" ]; do
        for _mj_tok in ${_mj_line%%#*}; do
            case " ${CHROMIUM_FLAGS:-} " in
                *" ${_mj_tok} "*) ;;
                *) CHROMIUM_FLAGS="${CHROMIUM_FLAGS:+${CHROMIUM_FLAGS} }${_mj_tok}" ;;
            esac
        done
    done < "$_mj_user"
fi

_mj_store=--password-store=kwallet6
_mj_ozone="--ozone-platform=wayland --enable-wayland-ime"
_mj_rnode="--render-node-override=/dev/dri/renderD129"
for _mj_tok in ${CHROMIUM_FLAGS:-} "$@"; do
    case "$_mj_tok" in
        --password-store=*) _mj_store="" ;;
        --ozone-platform=wayland) _mj_ozone=--enable-wayland-ime; _mj_kgsl=0 ;;
        --ozone-platform|--ozone-platform=*) _mj_ozone=""; _mj_kgsl=0 ;;
        --render-node-override|--render-node-override=*) _mj_rnode="" ;;
        --disable-gpu|--disable-gpu-compositing|--disable-vulkan|--disable-gpu-rasterization|\
        --use-angle=*|--use-gl=*|--use-vulkan=*|--enable-wayland-ime|\
        --enable-features=*|--disable-features=*Vulkan*) _mj_kgsl=0 ;;
    esac
done

# Debian's matching chromium-sandbox package supplies the SUID helper.
# Leave both the GPU and the renderer sandboxes under Chromium's control.
if [ "$_mj_kgsl" = 1 ] && [ -r /dev/dri/renderD129 ] && [ -w /dev/dri/renderD129 ] &&
   [ ! -d /dev/dri/renderD129 ] && [ ! -e /dev/dri/card0 ] && [ ! -e /dev/dri/renderD128 ] &&
   [ -r /etc/glvnd/egl_vendor.d/10_mojito.json ] &&
   [ -r /etc/vulkan/icd.d/freedreno_icd.aarch64.json ] &&
   [ -r /usr/lib/aarch64-linux-gnu/gbm/mojito_gbm.so ] &&
   [ ! -e /etc/mojito-kwin-software ] && [ ! -e /etc/mojito-kwin-no-dmabuf ] &&
   [ ! -e /etc/mojito-chromium-software ] && [ "${MOJITO_CHROMIUM_SOFTWARE:-0}" != 1 ]; then
    unset LIBGL_ALWAYS_SOFTWARE MOJITO_HWC_NO_DRM LP_NUM_THREADS \
          VK_DRIVER_FILES VK_ICD_FILENAMES ENABLE_MOJITO_DRM_LAYER \
          MOJITO_VK_DMABUF_WSI __EGL_VENDOR_LIBRARY_FILENAMES \
          __GLX_VENDOR_LIBRARY_NAME MESA_VK_WSI_DEBUG MOJITO_WSI_DMA \
          MOJITO_X11_SHM LIBGL_KOPPER_DRI2 GALLIUM_DRIVER \
          MESA_LOADER_DRIVER_OVERRIDE LIBVA_DRIVERS_PATH
    _mj_feats="AcceleratedVideoDecoder,AcceleratedVideoDecodeLinuxGL,VaapiIgnoreDriverChecks"
    if [ "${MOJITO_CHROME_VULKAN:-0}" = 1 ]; then
        export DISPLAY="${DISPLAY:-:0}"
        export GTK_IM_MODULE="${GTK_IM_MODULE:-fcitx}"
        export XMODIFIERS="${XMODIFIERS:-@im=fcitx}"
        _mj_ozone="--ozone-platform=x11"
        _mj_feats="${_mj_feats},Vulkan"
        _mj_extra="--use-gl=angle --use-angle=gl-egl --use-vulkan=native${_mj_rnode:+ ${_mj_rnode}} --enable-features=${_mj_feats}"
    else
        unset DISPLAY
        _mj_extra="${_mj_rnode:+${_mj_rnode} }--enable-features=${_mj_feats}"
    fi
elif [ "$_mj_kgsl" = 1 ] && [ -r /usr/local/lib/mojito-chrome-mesa/env.sh ] &&
   . /usr/local/lib/mojito-chrome-mesa/env.sh && mojito_chrome_kgsl; then
    _mj_ozone=--ozone-platform=x11
    _mj_extra="--use-gl=angle --use-angle=gl-egl --use-vulkan=native --enable-features=Vulkan"
else
    # With no suitable display driver avoid retrying unsupported GPU backends.
    _mj_keep=""
    for _mj_tok in ${CHROMIUM_FLAGS:-}; do
        case "$_mj_tok" in
            --enable-gpu-rasterization|--enable-zero-copy|--use-gl=*|--use-angle=*|--enable-unsafe-swiftshader) ;;
            *) _mj_keep="${_mj_keep:+${_mj_keep} }${_mj_tok}" ;;
        esac
    done
    CHROMIUM_FLAGS="$_mj_keep"
    _mj_extra="--disable-gpu --disable-gpu-compositing"
fi

for _mj_tok in $_mj_store $_mj_ozone $_mj_extra --no-first-run; do
    case " ${CHROMIUM_FLAGS:-} " in
        *" ${_mj_tok} "*) ;;
        *) CHROMIUM_FLAGS="${CHROMIUM_FLAGS:+${CHROMIUM_FLAGS} }${_mj_tok}" ;;
    esac
done
unset _mj_user _mj_kgsl _mj_tok _mj_line _mj_keep _mj_extra _mj_store _mj_ozone _mj_rnode _mj_feats
CHROMIUM_D_EOF

    # Configure fontconfig monospace fallback chain when 0xProto Nerd Font is installed.
    # Place at priority 99 (after 65-nonlatin.conf & 70-fonts-noto-cjk.conf) with
    # mode="prepend_first" binding="strong" so LANG=zh_CN.UTF-8 fc-match monospace
    # resolves 0xProto Nerd Font Mono first while CJK/Emoji fall back cleanly.
    if ls /usr/local/share/fonts/0xProtoNerdFont/*.ttf >/dev/null 2>&1; then
        mkdir -p /etc/fonts /etc/fonts/conf.d
        _fc_prev=""
        [ -r /etc/fonts/conf.d/99-mojito-0xproto.conf ] && _fc_prev="$(cat /etc/fonts/conf.d/99-mojito-0xproto.conf 2>/dev/null || true)"
        write_if_changed /etc/fonts/conf.d/99-mojito-0xproto.conf 0644 <<'FONTCONFIG_99_EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <match target="pattern">
    <test qual="any" name="family">
      <string>monospace</string>
    </test>
    <edit name="family" mode="prepend_first" binding="strong">
      <string>0xProto Nerd Font Mono</string>
    </edit>
  </match>
  <alias>
    <family>monospace</family>
    <prefer>
      <family>0xProto Nerd Font Mono</family>
      <family>JetBrains Mono</family>
      <family>Noto Sans Mono CJK SC</family>
      <family>Noto Color Emoji</family>
    </prefer>
  </alias>
</fontconfig>
FONTCONFIG_99_EOF
        write_if_changed /etc/fonts/local.conf 0644 <<'FONTCONFIG_LOCAL_EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <match target="pattern">
    <test qual="any" name="family">
      <string>monospace</string>
    </test>
    <edit name="family" mode="prepend_first" binding="strong">
      <string>0xProto Nerd Font Mono</string>
    </edit>
  </match>
  <alias>
    <family>monospace</family>
    <prefer>
      <family>0xProto Nerd Font Mono</family>
      <family>JetBrains Mono</family>
      <family>Noto Sans Mono CJK SC</family>
      <family>Noto Color Emoji</family>
    </prefer>
  </alias>
</fontconfig>
FONTCONFIG_LOCAL_EOF
        _fc_now="$(cat /etc/fonts/conf.d/99-mojito-0xproto.conf 2>/dev/null || true)"
        if [ "$_fc_prev" != "$_fc_now" ] && command -v fc-cache >/dev/null 2>&1; then
            fc-cache -f /usr/local/share/fonts/0xProtoNerdFont >/dev/null 2>&1 || true
        fi
        unset _fc_prev _fc_now
    fi

    # Mask system D-Bus activation for ModemManager on Wi-Fi-only tablet and for upowerd
    # (mojito-dbus-bridge owns org.freedesktop.UPower natively via Android BatteryManager).
    write_if_changed /usr/local/share/dbus-1/system-services/org.freedesktop.ModemManager1.service 0644 <<'MM_MASK_EOF'
[D-BUS Service]
Name=org.freedesktop.ModemManager1
Exec=/bin/false
User=root
MM_MASK_EOF
    write_if_changed /usr/local/share/dbus-1/system-services/org.freedesktop.UPower.service 0644 <<'UPOWER_MASK_EOF'
[D-BUS Service]
Name=org.freedesktop.UPower
Exec=/bin/false
User=root
UPOWER_MASK_EOF

    # Debian 13 kwallet6 (6.13.0) ships org.kde.kwalletd{5,6}.service, but omits
    # D-Bus activation files for org.freedesktop.impl.portal.desktop.kwallet and
    # org.freedesktop.secrets. Without them, xdg-desktop-portal's StartServiceByName
    # fails with ServiceUnknown on Chrome 159 os_crypt_async RetrieveSecret even when
    # kwalletd6 is already running. Stage in /usr/local/share/dbus-1/services (dpkg-safe).
    if [ -x /usr/bin/kwalletd6 ]; then
        for _kw_svc in org.freedesktop.impl.portal.desktop.kwallet org.freedesktop.secrets; do
            if [ ! -f "/usr/share/dbus-1/services/${_kw_svc}.service" ]; then
                write_if_changed "/usr/local/share/dbus-1/services/${_kw_svc}.service" 0644 <<KW_SVC_EOF
[D-BUS Service]
Name=${_kw_svc}
Exec=/usr/bin/kwalletd6
KW_SVC_EOF
            elif [ -f "/usr/local/share/dbus-1/services/${_kw_svc}.service" ]; then
                rm -f "/usr/local/share/dbus-1/services/${_kw_svc}.service" 2>/dev/null || true
            fi
        done
        unset _kw_svc
    fi

    if [ ! -d /home/droid ]; then
        mkdir -p /home/droid
        chown 1000:100 /home/droid 2>/dev/null || true
    fi
    run_as_droid sh -c 'mkdir -p /home/droid/.config /home/droid/.local/share/kwalletd && chmod 0700 /home/droid/.local/share/kwalletd' 2>/dev/null || true

    _has_hw_gpu=0
    if has_hw_gpu; then
        _has_hw_gpu=1
    fi
    MOJITO_HAS_HW_GPU="$_has_hw_gpu" MOJITO_HAS_TURNIP_A830="$_has_hw_gpu" MOJITO_DESKTOP_BACKEND="$MOJITO_DESKTOP_BACKEND" run_as_droid python3 - <<'PY_CFG_EOF'
import json
import math
import os
import re

uid, gid = 1000, 100
is_root = (os.geteuid() == 0)
cfg_dir = "/home/droid/.config"
backend = os.environ.get("MOJITO_DESKTOP_BACKEND", "wayland-hwc")
has_hw_gpu = os.environ.get("MOJITO_HAS_HW_GPU", os.environ.get("MOJITO_HAS_TURNIP_A830", "0")) == "1"
has_google_chrome = os.path.isfile("/opt/google/chrome/google-chrome") and os.access("/opt/google/chrome/google-chrome", os.X_OK)
has_0xproto = os.path.isdir("/usr/local/share/fonts/0xProtoNerdFont") and any(
    f.endswith(".ttf") for f in os.listdir("/usr/local/share/fonts/0xProtoNerdFont")
)
has_jetbrains_mono = (
    os.path.isdir("/usr/share/fonts/truetype/jetbrains-mono")
    or os.path.exists("/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf")
)
has_kitty = any(
    os.path.isfile(p) and os.access(p, os.X_OK)
    for p in ("/opt/kitty/bin/kitty", "/usr/local/bin/kitty", "/usr/bin/kitty")
)


def _find_desktop_file(desktop_name: str) -> str | None:
    for app_dir in ("/usr/local/share/applications", "/usr/share/applications"):
        cand = os.path.join(app_dir, desktop_name)
        if os.path.isfile(cand):
            return cand
    return None


def ensure_droid_dir(dirpath: str, mode: int = 0o755) -> None:
    if not dirpath:
        return
    norm = os.path.normpath(dirpath)
    if norm == "/home/droid" or norm.startswith("/home/droid/"):
        rel = os.path.relpath(norm, "/home/droid")
        cur = "/home/droid"
        if not os.path.isdir(cur):
            os.makedirs(cur, mode=0o755, exist_ok=True)
            if is_root:
                os.chown(cur, uid, gid)
        if rel != ".":
            for part in rel.split(os.sep):
                cur = os.path.join(cur, part)
                created = not os.path.isdir(cur)
                if created:
                    os.makedirs(cur, mode=mode, exist_ok=True)
                if is_root:
                    try:
                        st = os.stat(cur)
                        if created or st.st_uid != uid or st.st_gid != gid:
                            os.chown(cur, uid, gid)
                    except OSError:
                        pass
    else:
        os.makedirs(norm, mode=mode, exist_ok=True)


def _ensure_droid_owner(path: str) -> None:
    if not is_root or not os.path.exists(path):
        return
    try:
        st = os.stat(path)
        if st.st_uid != uid or st.st_gid != gid:
            os.chown(path, uid, gid)
    except OSError:
        pass


def _write_if_changed(path: str, content: str, mode: int = 0o644) -> None:
    ensure_droid_dir(os.path.dirname(path))
    old = None
    if os.path.exists(path):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                old = f.read()
        except OSError:
            old = None
    if old != content:
        tmp = f"{path}.tmp.{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(content)
        os.chmod(tmp, mode)
        if is_root:
            os.chown(tmp, uid, gid)
        os.replace(tmp, path)
    else:
        os.chmod(path, mode)
        if is_root:
            os.chown(path, uid, gid)


def _read_ini(path: str) -> dict[str, dict[str, str]]:
    secs: dict[str, dict[str, str]] = {}
    if not os.path.exists(path):
        return secs
    cur: str | None = None
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#") or s.startswith(";"):
                    continue
                if s.startswith("[") and s.endswith("]"):
                    cur = s[1:-1]
                    secs.setdefault(cur, {})
                elif cur is not None and "=" in line:
                    k, v = line.split("=", 1)
                    secs[cur][k.strip()] = v.strip()
    except OSError:
        return {}
    return secs


def update_ini(path: str, updates: dict[str, dict[str, str]], mode: int = 0o644) -> None:
    lines = []
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    out = []
    cur_sec = None
    seen_secs = set()
    written_in_sec: dict[str, set[str]] = {s: set() for s in updates}

    def flush_missing(sec: str | None) -> None:
        if sec and sec in updates:
            for k, v in updates[sec].items():
                if k not in written_in_sec[sec]:
                    out.append(f"{k}={v}")
                    written_in_sec[sec].add(k)

    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            flush_missing(cur_sec)
            cur_sec = s[1:-1]
            seen_secs.add(cur_sec)
            out.append(line)
        elif cur_sec in updates and "=" in line and not s.startswith("#"):
            key = line.split("=", 1)[0].strip()
            if key in updates[cur_sec]:
                if key not in written_in_sec[cur_sec]:
                    out.append(f"{key}={updates[cur_sec][key]}")
                    written_in_sec[cur_sec].add(key)
            else:
                out.append(line)
        else:
            out.append(line)
    flush_missing(cur_sec)

    for sec, kvs in updates.items():
        if sec not in seen_secs:
            if out and out[-1] != "":
                out.append("")
            out.append(f"[{sec}]")
            for k, v in kvs.items():
                out.append(f"{k}={v}")

    _write_if_changed(path, "\n".join(out) + "\n", mode=mode)


# 1. kded5rc + kded6rc (KF6 kded6 reads kded5rc; keep both synced so bloat modules stay disabled)
kded_updates = {
    "Module-kscreen": {"autoload": "false" if backend == "x11-vnc" else "true"},
    "Module-bluedevil": {"autoload": "true"},
    "Module-kdeconnect": {"autoload": "false"},
    "Module-powerdevil": {"autoload": "false"},
    "Module-baloosearchmodule": {"autoload": "false"},
    "Module-browserintegrationflatpakintegrator": {"autoload": "false"},
    "Module-browserintegrationreminder": {"autoload": "false"},
    "Module-colorcorrectlocationupdater": {"autoload": "false"},
    "Module-desktopnotifier": {"autoload": "false"},
    "Module-device_automounter": {"autoload": "false"},
    "Module-donationmessage": {"autoload": "false"},
    "Module-filenamesearchmodule": {"autoload": "false"},
    "Module-freespacenotifier": {"autoload": "false"},
    "Module-geotimezoned": {"autoload": "false"},
    "Module-gtkconfig": {"autoload": "false"},
    "Module-kded_bolt": {"autoload": "false"},
    "Module-kded_plasma-welcome": {"autoload": "false"},
    "Module-kded_touchpad": {"autoload": "false"},
    "Module-kwrited": {"autoload": "false"},
    "Module-oom-notifier": {"autoload": "false"},
    "Module-plasmavault": {"autoload": "false"},
    "Module-remotenotifier": {"autoload": "false"},
    "Module-smart": {"autoload": "false"},
    "Module-smbwatcher": {"autoload": "false"},
    "Module-wpad-detector": {"autoload": "false"},
}
for _kded_rc in ("kded5rc", "kded6rc"):
    update_ini(os.path.join(cfg_dir, _kded_rc), kded_updates, mode=0o644)

# 1b. Disable Baloo indexing, bloat autostart apps, redundant portals, and D-Bus activated bloat
#     (KEEP udisksd & upowerd for USB drives & battery status!)
update_ini(
    os.path.join(cfg_dir, "baloofilerc"),
    {"Basic Settings": {"Indexing-Enabled": "false"}},
    mode=0o644,
)
autostart_dir = os.path.join(cfg_dir, "autostart")
ensure_droid_dir(autostart_dir, mode=0o755)
for _auto_disable in (
    "at-spi-dbus-bus.desktop",
    "baloo_file.desktop",
    "powerdevil.desktop",
    "kaccess.desktop",
    "org.kde.kdeconnect.daemon.desktop",
    "org.kde.discover.notifier.desktop",
    "org.kde.xwaylandvideobridge.desktop",
    "geoclue-demo-agent.desktop",
    "kup-daemon.desktop",
    "pulseaudio.desktop",
    "gmenudbusmenuproxy.desktop",
    "xembedsniproxy.desktop",
    "org.kde.plasma-fallback-session-restore.desktop",
):
    _write_if_changed(
        os.path.join(autostart_dir, _auto_disable),
        "[Desktop Entry]\nHidden=true\n",
        mode=0o644,
    )

# Avoid spawning duplicate xdg-desktop-portal-gtk alongside xdg-desktop-portal-kde
portal_cfg_dir = os.path.join(cfg_dir, "xdg-desktop-portal")
ensure_droid_dir(portal_cfg_dir, mode=0o755)
_write_if_changed(
    os.path.join(portal_cfg_dir, "kde-portals.conf"),
    "[preferred]\ndefault=kde\norg.freedesktop.impl.portal.Settings=kde\norg.freedesktop.impl.portal.Secret=kwallet\n",
    mode=0o644,
)

# Mask session D-Bus activation for bloat daemons (keeps dpkg files intact)
user_dbus_dir = "/home/droid/.local/share/dbus-1/services"
ensure_droid_dir("/home/droid/.local/share", mode=0o755)
ensure_droid_dir("/home/droid/.local/share/dbus-1", mode=0o755)
ensure_droid_dir(user_dbus_dir, mode=0o755)
for _svc_file, _svc_name in (
    ("org.kde.kdeconnect.service", "org.kde.kdeconnect"),
    ("org.bluez.obex.service", "org.bluez.obex"),
    ("org.a11y.Bus.service", "org.a11y.Bus"),
    ("org.freedesktop.impl.portal.desktop.gtk.service", "org.freedesktop.impl.portal.desktop.gtk"),
):
    _write_if_changed(
        os.path.join(user_dbus_dir, _svc_file),
        f"[D-BUS Service]\nName={_svc_name}\nExec=/bin/false\n",
        mode=0o644,
    )
# Plasma 6 plasmashell hard-requires kactivitymanagerd, and Chrome/portals require
# kwallet6 Secret portal & Secret Service; ensure none of them are ever user-masked.
for _unmask_svc in (
    "org.kde.ActivityManager.service",
    "org.freedesktop.impl.portal.desktop.kwallet.service",
    "org.freedesktop.secrets.service",
):
    try:
        _unmask_path = os.path.join(user_dbus_dir, _unmask_svc)
        if os.path.exists(_unmask_path):
            os.remove(_unmask_path)
    except Exception:
        pass

# Strip kdeconnect/vault/kupapplet from Plasma systemtray extraItems and seed icontasks default launchers
appletsrc_path = os.path.join(cfg_dir, "plasma-org.kde.plasma.desktop-appletsrc")
if os.path.exists(appletsrc_path):
    try:
        with open(appletsrc_path, "r", encoding="utf-8", errors="replace") as _f:
            _ap_lines = _f.read().splitlines()
        _drop_plugins = {"org.kde.kdeconnect", "org.kde.plasma.vault", "org.kde.kupapplet"}
        _drop_prefixes = set()
        _icontasks_prefixes: list[str] = []
        _cur_hdr = None
        for _ln in _ap_lines:
            _s = _ln.strip()
            if _s.startswith("[") and _s.endswith("]"):
                _cur_hdr = _s[1:-1]
            elif _cur_hdr and _s.startswith("plugin="):
                _plg = _s.split("=", 1)[1].strip()
                if _plg in _drop_plugins and "[Applets][" in _cur_hdr:
                    _drop_prefixes.add(_cur_hdr)
                elif _plg == "org.kde.plasma.icontasks" and "[Applets][" in _cur_hdr:
                    _icontasks_prefixes.append(_cur_hdr)
        _terminal_desktop = "kitty.desktop" if (has_kitty and _find_desktop_file("kitty.desktop")) else "org.kde.konsole.desktop"
        _default_launcher_candidates = (
            "chromium.desktop",
            _terminal_desktop,
            "org.kde.dolphin.desktop",
            "org.kde.kate.desktop",
            "systemsettings.desktop",
        )
        _default_launchers = [
            f"applications:{_d}"
            for _d in _default_launcher_candidates
            if _find_desktop_file(_d) is not None
        ]
        _icontasks_gen_secs = {f"{_p}][Configuration][General": _p for _p in _icontasks_prefixes}
        _seen_icontasks_gen: set[str] = set()
        _icontasks_has_launchers: set[str] = set()
        _new_lines = []
        _skip_sec = False
        _changed_ap = False
        _cur_out_sec = None

        def _flush_icontasks_launchers(sec: str | None) -> bool:
            if sec and sec in _icontasks_gen_secs and sec not in _icontasks_has_launchers and _default_launchers:
                _new_lines.append("launchers=" + ",".join(_default_launchers))
                _icontasks_has_launchers.add(sec)
                return True
            return False

        for _ln in _ap_lines:
            _s = _ln.strip()
            if _s.startswith("[") and _s.endswith("]"):
                if _flush_icontasks_launchers(_cur_out_sec):
                    _changed_ap = True
                _sec = _s[1:-1]
                _skip_sec = any(_sec == _p or _sec.startswith(_p + "][") for _p in _drop_prefixes)
                if _skip_sec:
                    _cur_out_sec = None
                    _changed_ap = True
                    continue
                _cur_out_sec = _sec
                if _sec in _icontasks_gen_secs:
                    _seen_icontasks_gen.add(_sec)
                _new_lines.append(_ln)
            elif _skip_sec:
                continue
            elif _s.startswith("extraItems="):
                _vals = [x for x in _s.split("=", 1)[1].split(",") if x and x not in _drop_plugins]
                _rebuilt = "extraItems=" + ",".join(_vals)
                if _rebuilt != _ln:
                    _changed_ap = True
                _new_lines.append(_rebuilt)
            elif _cur_out_sec in _icontasks_gen_secs and _s.startswith("launchers="):
                _icontasks_has_launchers.add(_cur_out_sec)
                _raw_items = [x.strip() for x in _s.split("=", 1)[1].split(",") if x.strip()]
                if not has_google_chrome:
                    _raw_items = [x for x in _raw_items if x != "applications:google-chrome.desktop"]
                if _terminal_desktop == "kitty.desktop":
                    _upgraded_items = []
                    for _it in _raw_items:
                        if _it == "applications:org.kde.konsole.desktop":
                            if "applications:kitty.desktop" not in _raw_items and "applications:kitty.desktop" not in _upgraded_items:
                                _upgraded_items.append("applications:kitty.desktop")
                        else:
                            _upgraded_items.append(_it)
                    _raw_items = _upgraded_items
                if not _raw_items and _default_launchers:
                    _raw_items = list(_default_launchers)
                _rebuilt = "launchers=" + ",".join(_raw_items)
                if _rebuilt != _ln:
                    _changed_ap = True
                _new_lines.append(_rebuilt)
            else:
                _new_lines.append(_ln)
        if _flush_icontasks_launchers(_cur_out_sec):
            _changed_ap = True

        if _default_launchers:
            for _gen_sec in _icontasks_gen_secs:
                if _gen_sec not in _seen_icontasks_gen:
                    if _new_lines and _new_lines[-1] != "":
                        _new_lines.append("")
                    _new_lines.append(f"[{_gen_sec}]")
                    _new_lines.append("launchers=" + ",".join(_default_launchers))
                    _changed_ap = True

        if _changed_ap:
            _write_if_changed(appletsrc_path, "\n".join(_new_lines) + "\n", mode=0o600)
    except OSError:
        pass

# 2. kwinoutputconfig.json
kwin_out_path = os.path.join(cfg_dir, "kwinoutputconfig.json")
if not os.path.exists(kwin_out_path):
    _write_if_changed(
        kwin_out_path,
        json.dumps(
            [
                {
                    "data": [
                        {
                            "allowSdrSoftwareBrightness": False,
                            "autoRotation": "InTabletMode",
                            "brightness": 1,
                            "colorPowerTradeoff": "PreferEfficiency",
                            "colorProfileSource": "sRGB",
                            "connectorName": "MOJITO-0",
                            "highDynamicRange": False,
                            "iccProfilePath": "",
                            "mode": {"height": 2560, "refreshRate": 144000, "width": 3840},
                            "overscan": 0,
                            "rgbRange": "Automatic",
                            "scale": 2,
                            "sdrBrightness": 200,
                            "sdrGamutWideness": 0,
                            "transform": "Normal",
                            "vrrPolicy": "Automatic",
                            "wideColorGamut": False,
                        }
                    ],
                    "name": "outputs",
                },
                {
                    "data": [
                        {
                            "lidClosed": False,
                            "outputs": [
                                {"enabled": True, "outputIndex": 0, "position": {"x": 0, "y": 0}, "priority": 0}
                            ],
                        }
                    ],
                    "name": "setups",
                },
            ],
            indent=4,
        )
        + "\n",
        mode=0o644,
    )
else:
    _ensure_droid_owner(kwin_out_path)
    try:
        with open(kwin_out_path, "r", encoding="utf-8", errors="replace") as f:
            kwin_cfg = json.load(f)
        if isinstance(kwin_cfg, list):
            kwin_changed = False
            for sec in kwin_cfg:
                if not isinstance(sec, dict) or sec.get("name") != "outputs":
                    continue
                data_list = sec.get("data")
                if not isinstance(data_list, list):
                    continue
                for out_entry in data_list:
                    if not isinstance(out_entry, dict) or out_entry.get("connectorName") != "MOJITO-0":
                        continue
                    if out_entry.get("allowSdrSoftwareBrightness") is not False:
                        out_entry["allowSdrSoftwareBrightness"] = False
                        kwin_changed = True
                    if "brightness" in out_entry:
                        cur_b = out_entry.get("brightness")
                        if (
                            isinstance(cur_b, bool)
                            or not isinstance(cur_b, (int, float))
                            or not math.isfinite(float(cur_b))
                            or abs(float(cur_b) - 1.0) > 1e-6
                        ):
                            out_entry["brightness"] = 1
                            kwin_changed = True
            if kwin_changed:
                _write_if_changed(kwin_out_path, json.dumps(kwin_cfg, indent=4) + "\n", mode=0o644)
    except (OSError, ValueError):
        pass

# 2b. One-time migration to 200% (scale=2) on Wayland backend
scale_marker = os.path.join(cfg_dir, ".mojito_scale_200_v1")
if backend != "x11-vnc" and not os.path.exists(scale_marker):
    if os.path.exists(kwin_out_path):
        try:
            with open(kwin_out_path, "r", encoding="utf-8", errors="replace") as f:
                kwin_cfg = json.load(f)
            if isinstance(kwin_cfg, list):
                kwin_changed = False
                for sec in kwin_cfg:
                    if not isinstance(sec, dict) or sec.get("name") != "outputs":
                        continue
                    data_list = sec.get("data")
                    if not isinstance(data_list, list):
                        continue
                    for out_entry in data_list:
                        if not isinstance(out_entry, dict) or out_entry.get("connectorName") != "MOJITO-0":
                            continue
                        cur_scale = out_entry.get("scale")
                        if (
                            isinstance(cur_scale, bool)
                            or not isinstance(cur_scale, (int, float))
                            or not math.isfinite(float(cur_scale))
                            or cur_scale <= 0
                            or abs(float(cur_scale) - 1.5) < 1e-6
                        ):
                            out_entry["scale"] = 2
                            kwin_changed = True
                if kwin_changed:
                    _write_if_changed(kwin_out_path, json.dumps(kwin_cfg, indent=4) + "\n", mode=0o644)
        except (OSError, ValueError):
            pass

    kcmfonts_path = os.path.join(cfg_dir, "kcmfonts")
    force_dpi = _read_ini(kcmfonts_path).get("General", {}).get("forceFontDPI")
    if force_dpi is not None and force_dpi != "0":
        update_ini(kcmfonts_path, {"General": {"forceFontDPI": "0"}}, mode=0o644)
    elif os.path.exists(kcmfonts_path):
        _ensure_droid_owner(kcmfonts_path)

    kdeglobals_path = os.path.join(cfg_dir, "kdeglobals")
    kscreen_sec = _read_ini(kdeglobals_path).get("KScreen", {})
    kscreen_updates: dict[str, str] = {}
    sf_val = kscreen_sec.get("ScaleFactor")
    if sf_val is not None:
        try:
            if abs(float(sf_val) - 1.5) < 1e-6:
                kscreen_updates["ScaleFactor"] = "2"
        except ValueError:
            pass
    ssf_val = kscreen_sec.get("ScreenScaleFactors")
    if ssf_val is not None:
        for part in ssf_val.split(";"):
            if "=" in part:
                _, sv = part.split("=", 1)
                try:
                    if abs(float(sv.strip()) - 1.5) < 1e-6:
                        kscreen_updates["ScreenScaleFactors"] = "MOJITO-0=2;"
                        break
                except ValueError:
                    pass
    if kscreen_updates:
        update_ini(kdeglobals_path, {"KScreen": kscreen_updates}, mode=0o600)

    kscreen_dir = "/home/droid/.local/share/kscreen"
    if os.path.isdir(kscreen_dir):
        for root, _, files in os.walk(kscreen_dir):
            for fname in files:
                fpath = os.path.join(root, fname)
                try:
                    with open(fpath, "r", encoding="utf-8", errors="replace") as f:
                        if '"VNC-0"' in f.read(1048576):
                            os.remove(fpath)
                except OSError:
                    pass

    _write_if_changed(scale_marker, "", mode=0o644)

# 3. powerdevilrc (preserve Item 0 settings)
update_ini(
    os.path.join(cfg_dir, "powerdevilrc"),
    {
        "AC][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "AC][SuspendAndShutdown": {"AutoSuspendAction": "0"},
        "Battery][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "Battery][SuspendAndShutdown": {"AutoSuspendAction": "0"},
        "LowBattery][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "LowBattery][SuspendAndShutdown": {"AutoSuspendAction": "0"},
    },
    mode=0o644,
)

# 4. UX 2: kwalletrc + Chromium/Chrome/VSCode flags
update_ini(
    os.path.join(cfg_dir, "kwalletrc"),
    {
        "Wallet": {
            "Enabled": "true",
            "First Use": "false",
            "Default Wallet": "kdewallet",
            "Close When Idle": "false",
            "Close on Screensaver": "false",
            "Prompt on Open": "false",
            "Launch Manager": "false",
        },
        "org.freedesktop.secrets": {"apiEnabled": "true"},
    },
    mode=0o600,
)
for flags_name in ("chromium-flags.conf", "chrome-flags.conf", "code-flags.conf"):
    fp = os.path.join(cfg_dir, flags_name)
    cur_lines = []
    if os.path.exists(fp):
        with open(fp, "r", encoding="utf-8", errors="replace") as f:
            cur_lines = f.read().splitlines()
    if flags_name == "chromium-flags.conf":
        # Early builds wrote the session's backend into this file. Only
        # migrate those exact defaults. Leave edited files byte-for-byte
        # intact, including explicit software rendering and comment lines.
        legacy = [
            "--password-store=kwallet6", "--ozone-platform=wayland",
            "--enable-wayland-ime", "--disable-dev-shm-usage",
            "--no-first-run", "--no-sandbox", "--disable-gpu",
            "--disable-gpu-compositing",
        ]
        if not os.path.islink(fp) and cur_lines in (
            legacy, [legacy[0], legacy[5], *legacy[1:5], *legacy[6:]],
        ):
            _write_if_changed(fp, legacy[0] + "\n", mode=0o644)
        continue
    if not any(line.strip().startswith("--password-store=") for line in cur_lines):
        cur_lines.append("--password-store=kwallet6")
    _write_if_changed(fp, "\n".join(cur_lines) + "\n", mode=0o644)

# 5. Bug 5 & UX 3: kwinrc + kdeglobals + kglobalshortcutsrc
#    (Note: KWin 6 uses kglobalshortcutsrc [plasmashell] "activate application launcher=Meta\tAlt+F1"
#     instead of Plasma 5's [ModifierOnlyShortcuts] Meta=... in kwinrc; strip stale entries if present.)
kwinrc_path = os.path.join(cfg_dir, "kwinrc")
update_ini(
    kwinrc_path,
    {
        "Compositing": {
            "AnimationSpeed": "1",
            "Backend": "OpenGL",
            "Enabled": "true",
            "WindowsBlockCompositing": "false",
        },
        "Plugins": {
            "blurEnabled": "false",
            "contrastEnabled": "false",
            "translucencyEnabled": "false",
            "kwin4_effect_fadeEnabled": "false",
            "kwin4_effect_scaleEnabled": "false",
            "slidingpopupsEnabled": "false",
            "wobblywindowsEnabled": "false",
            "screencastEnabled": "true" if has_hw_gpu else "false",
            "overviewEnabled": "true",
            "windowviewEnabled": "true",
            "showdesktopEnabled": "true",
        },
    },
    mode=0o644,
)
if os.path.exists(kwinrc_path):
    try:
        with open(kwinrc_path, "r", encoding="utf-8", errors="replace") as f:
            _kw_lines = f.read().splitlines()
        _kw_out = []
        _in_mos = False
        _mos_changed = False
        _mos_buf = []
        def _flush_mos() -> None:
            if _mos_buf:
                # Only keep [ModifierOnlyShortcuts] if non-legacy keys remain inside it.
                if any(l.strip() and not l.strip().startswith("#") for l in _mos_buf[1:]):
                    _kw_out.extend(_mos_buf)
                _mos_buf.clear()
        for _ln in _kw_lines:
            _st = _ln.strip()
            if _st.startswith("[") and _st.endswith("]"):
                _flush_mos()
                if _st == "[ModifierOnlyShortcuts]":
                    _in_mos = True
                    _mos_buf = [_ln]
                else:
                    _in_mos = False
                    _kw_out.append(_ln)
            elif _in_mos:
                if _st == "Meta=org.kde.plasmashell,/PlasmaShell,org.kde.PlasmaShell,activateLauncherMenu":
                    _mos_changed = True
                else:
                    _mos_buf.append(_ln)
            else:
                _kw_out.append(_ln)
        _flush_mos()
        if _mos_changed:
            _write_if_changed(kwinrc_path, "\n".join(_kw_out).rstrip("\n") + "\n", mode=0o644)
    except OSError:
        pass
kdeglobals_path = os.path.join(cfg_dir, "kdeglobals")
kdeglobals_cur = _read_ini(kdeglobals_path)
kdeglobals_updates: dict[str, dict[str, str]] = {
    "KDE": {"AnimationDurationFactor": "0.25"},
}
mono_family = "0xProto Nerd Font Mono" if has_0xproto else ("JetBrains Mono" if has_jetbrains_mono else "Monospace")
mono_qt_font = f"{mono_family},11,-1,5,400,0,0,0,0,0,0,0,0,0,0,1"
gen_cur = kdeglobals_cur.get("General", {})
gen_updates: dict[str, str] = {}
if os.path.exists("/usr/share/applications/chromium.desktop"):
    cur_browser = gen_cur.get("BrowserApplication", "")
    if not cur_browser or ("google-chrome" in cur_browser and not has_google_chrome):
        gen_updates["BrowserApplication"] = "chromium.desktop"
cur_fixed = gen_cur.get("fixed", "")
if not cur_fixed or any(
    cur_fixed.startswith(pfx)
    for pfx in ("Monospace,", "DejaVu Sans Mono,", "Hack,", "Noto Sans Mono,")
) or (has_0xproto and cur_fixed.startswith("JetBrains Mono,")):
    gen_updates["fixed"] = mono_qt_font
if has_kitty:
    cur_term = gen_cur.get("TerminalApplication", "")
    if cur_term in ("", "konsole", "org.kde.konsole"):
        gen_updates["TerminalApplication"] = "kitty"
    cur_term_svc = gen_cur.get("TerminalService", "")
    if cur_term_svc in ("", "org.kde.konsole.desktop"):
        gen_updates["TerminalService"] = "kitty.desktop"
elif os.path.exists("/usr/bin/konsole") and not gen_cur.get("TerminalApplication"):
    gen_updates["TerminalApplication"] = "konsole"
if gen_updates:
    kdeglobals_updates["General"] = gen_updates
update_ini(kdeglobals_path, kdeglobals_updates, mode=0o600)

# Clear stale [QtQuickRendererSettings] SceneGraphBackend=software left behind by
# any prior plasmashell glInitializationFailed event when HW GPU is active.
if has_hw_gpu and os.path.exists(kdeglobals_path):
    try:
        with open(kdeglobals_path, "r", encoding="utf-8", errors="replace") as f:
            _kg_lines = f.read().splitlines()
        _kg_out = []
        _in_qrs = False
        _qrs_changed = False
        _qrs_buf = []
        def _flush_qrs() -> None:
            if _qrs_buf:
                if any(l.strip() and not l.strip().startswith("#") for l in _qrs_buf[1:]):
                    _kg_out.extend(_qrs_buf)
                _qrs_buf.clear()
        for _ln in _kg_lines:
            _st = _ln.strip()
            if _st.startswith("[") and _st.endswith("]"):
                _flush_qrs()
                if _st == "[QtQuickRendererSettings]":
                    _in_qrs = True
                    _qrs_buf = [_ln]
                else:
                    _in_qrs = False
                    _kg_out.append(_ln)
            elif _in_qrs:
                if "=" in _ln and not _st.startswith("#"):
                    _k, _v = _ln.split("=", 1)
                    if _k.strip() == "SceneGraphBackend" and _v.strip().lower() in ("software", "softwarecontext"):
                        _qrs_changed = True
                        continue
                _qrs_buf.append(_ln)
            else:
                _kg_out.append(_ln)
        _flush_qrs()
        if _qrs_changed:
            _write_if_changed(kdeglobals_path, "\n".join(_kg_out).rstrip("\n") + "\n", mode=0o600)
    except OSError:
        pass

# 5b. Kate default monospace editor font (0xProto Nerd Font Mono when installed)
katerc_path = os.path.join(cfg_dir, "katerc")
kate_cur = _read_ini(katerc_path).get("KTextEditor Renderer", {})
cur_kate_font = kate_cur.get("Text Font", "")
if not cur_kate_font or any(
    cur_kate_font.startswith(pfx)
    for pfx in ("Monospace,", "DejaVu Sans Mono,", "Hack,", "Noto Sans Mono,")
) or (has_0xproto and cur_kate_font.startswith("JetBrains Mono,")):
    update_ini(katerc_path, {"KTextEditor Renderer": {"Text Font": mono_qt_font}}, mode=0o644)
elif os.path.exists(katerc_path):
    _ensure_droid_owner(katerc_path)

# Repair kglobalshortcutsrc preserving default/description columns (fields 1 and 2)
kgs_path = os.path.join(cfg_dir, "kglobalshortcutsrc")
shortcut_targets = {
    "kwin": {
        "Walk Through Windows": ("Alt+Tab", "Alt+Tab", "Walk Through Windows"),
        "Walk Through Windows (Reverse)": ("Alt+Shift+Tab", "Alt+Shift+Tab", "Walk Through Windows (Reverse)"),
        "Show Desktop": ("Meta+D", "Meta+D", "Peek at Desktop"),
        "Overview": ("Meta+W\\tMeta+Tab", "Meta+W", "Toggle Overview"),
        "Expose": ("Ctrl+F9", "Ctrl+F9", "Toggle Present Windows (Current desktop)"),
        "ExposeAll": ("Ctrl+F10\\tLaunch (C)", "Ctrl+F10\\tLaunch (C)", "Toggle Present Windows (All desktops)"),
        "Grid View": ("Meta+G", "Meta+G", "Toggle Grid View"),
        "Window Close": ("Alt+F4", "Alt+F4", "Close Window"),
        "Switch to Desktop 1": ("Ctrl+F1", "Ctrl+F1", "Switch to Desktop 1"),
        "Switch to Desktop 2": ("Ctrl+F2", "Ctrl+F2", "Switch to Desktop 2"),
        "Switch to Desktop 3": ("Ctrl+F3", "Ctrl+F3", "Switch to Desktop 3"),
        "Switch to Desktop 4": ("Ctrl+F4", "Ctrl+F4", "Switch to Desktop 4"),
    },
    "plasmashell": {
        "activate application launcher": ("Meta\\tAlt+F1", "Meta\\tAlt+F1", "Activate Application Launcher"),
    },
}
kgs_lines = []
if os.path.exists(kgs_path):
    with open(kgs_path, "r", encoding="utf-8", errors="replace") as f:
        kgs_lines = f.read().splitlines()

kgs_out = []
cur_sec = None
seen_secs = set()
written_keys = {s: set() for s in shortcut_targets}

def flush_kgs(sec: str | None) -> None:
    if sec and sec in shortcut_targets:
        for k, (act, dflt, desc) in shortcut_targets[sec].items():
            if k not in written_keys[sec]:
                kgs_out.append(f"{k}={act},{dflt},{desc}")
                written_keys[sec].add(k)

for line in kgs_lines:
    s = line.strip()
    if s.startswith("[") and s.endswith("]"):
        flush_kgs(cur_sec)
        cur_sec = s[1:-1]
        seen_secs.add(cur_sec)
        kgs_out.append(line)
    elif cur_sec in shortcut_targets and "=" in line and not s.startswith("#"):
        k, val = line.split("=", 1)
        k_s = k.strip()
        if k_s in shortcut_targets[cur_sec]:
            if k_s not in written_keys[cur_sec]:
                act, dflt, desc = shortcut_targets[cur_sec][k_s]
                parts = val.split(",", 2)
                if len(parts) == 3:
                    kgs_out.append(f"{k_s}={act},{parts[1]},{parts[2]}")
                elif len(parts) == 2:
                    kgs_out.append(f"{k_s}={act},{parts[1]},{desc}")
                else:
                    kgs_out.append(f"{k_s}={act},{dflt},{desc}")
                written_keys[cur_sec].add(k_s)
        else:
            kgs_out.append(line)
    else:
        kgs_out.append(line)
flush_kgs(cur_sec)

for sec, items in shortcut_targets.items():
    if sec not in seen_secs:
        if kgs_out and kgs_out[-1] != "":
            kgs_out.append("")
        kgs_out.append(f"[{sec}]")
        for k, (act, dflt, desc) in items.items():
            kgs_out.append(f"{k}={act},{dflt},{desc}")

_write_if_changed(kgs_path, "\n".join(kgs_out) + "\n", mode=0o600)

# 6. Kitty full OSC + 0xProto Nerd Font + zoom persistence config
kitty_dir = os.path.join(cfg_dir, "kitty")
ensure_droid_dir(kitty_dir, mode=0o755)
kitty_conf_path = os.path.join(kitty_dir, "kitty.conf")
kitty_saved_font_path = os.path.join(kitty_dir, "saved-font-size.conf")
if not os.path.exists(kitty_saved_font_path):
    _write_if_changed(kitty_saved_font_path, "", mode=0o644)
else:
    _ensure_droid_owner(kitty_saved_font_path)

kitty_font_line = (
    'font_family family="0xProto Nerd Font Mono"'
    if has_0xproto
    else ('font_family family="JetBrains Mono"' if has_jetbrains_mono else "font_family monospace")
)
kitty_shell = "/bin/bash"
if (os.path.isfile("/usr/local/lib/mojito-pty/bash") and
        os.access("/usr/local/lib/mojito-pty/bash", os.X_OK) and
        os.path.realpath("/usr/local/lib/mojito-pty/bash") == "/usr/local/bin/mojito-pty" and
        os.path.isfile("/usr/local/share/mojito/mojito-gpu-work.py") and
        (os.path.isfile("/usr/local/lib/mojito-gpu/active/env.sh") or os.path.exists("/dev/dri/renderD129"))):
    kitty_shell = "/usr/local/lib/mojito-pty/bash"
kitty_managed_block = (
    "# BEGIN MOJITO_KITTY_CONFIG\n"
    f"shell {kitty_shell}\n"
    "term xterm-kitty\n"
    f"{kitty_font_line}\n"
    "bold_font auto\n"
    "italic_font auto\n"
    "bold_italic_font auto\n"
    "font_size 12.0\n"
    "wayland_enable_ime yes\n"
    "repaint_delay 16\n"
    "input_delay 3\n"
    "sync_to_monitor no\n"
    "clipboard_control write-clipboard write-primary read-clipboard read-primary\n"
    "shell_integration enabled\n"
    "notify_on_cmd_finish invisible 10.0 notify\n"
    "allow_hyperlinks yes\n"
    "detect_urls yes\n"
    "allow_remote_control socket-only\n"
    "listen_on unix:/tmp/xdg-runtime-droid/kitty-{kitty_pid}\n"
    "map ctrl+equal change_font_size all +1.0\n"
    "map ctrl+plus change_font_size all +1.0\n"
    "map ctrl+kp_add change_font_size all +1.0\n"
    "map ctrl+minus change_font_size all -1.0\n"
    "map ctrl+kp_subtract change_font_size all -1.0\n"
    "map ctrl+0 change_font_size all 12.0\n"
    "watcher /usr/local/share/mojito/kitty_zoom_persist.py\n"
    "globinclude saved-font-size.conf\n"
    "# END MOJITO_KITTY_CONFIG\n"
)

if os.path.exists(kitty_conf_path):
    try:
        with open(kitty_conf_path, "r", encoding="utf-8", errors="replace") as f:
            kitty_conf = f.read()
    except OSError:
        kitty_conf = ""
    # Strip legacy MOJITO_KITTY_PERSIST or existing MOJITO_KITTY_CONFIG managed blocks
    kitty_user = re.sub(
        r"\n?# BEGIN MOJITO_KITTY_(?:PERSIST|CONFIG)\n.*?# END MOJITO_KITTY_(?:PERSIST|CONFIG)\n?",
        "\n",
        kitty_conf,
        flags=re.DOTALL,
    )
    # Remove stock seeded lines superseded by the managed block while preserving custom user lines
    _stock_seed_lines = {"shell /bin/bash", "shell /usr/bin/zsh", "font_size 12.0"}
    _kept_lines = [ln for ln in kitty_user.splitlines() if ln.strip() not in _stock_seed_lines]
    while _kept_lines and not _kept_lines[0].strip():
        _kept_lines.pop(0)
    while _kept_lines and not _kept_lines[-1].strip():
        _kept_lines.pop()
    new_kitty_conf = kitty_managed_block
    if _kept_lines:
        new_kitty_conf += "\n" + "\n".join(_kept_lines) + "\n"
else:
    new_kitty_conf = kitty_managed_block

_write_if_changed(kitty_conf_path, new_kitty_conf, mode=0o644)

# 6b. Seed btop config with show_battery = False (avoid Android sysfs power_supply probing)
btop_dir = os.path.join(cfg_dir, "btop")
btop_conf_path = os.path.join(btop_dir, "btop.conf")
if not os.path.exists(btop_conf_path):
    _write_if_changed(btop_conf_path, "show_battery = False\n", mode=0o644)
else:
    _ensure_droid_owner(btop_conf_path)

# 7. Konsole writable default profile (0xProto Nerd Font Mono + Command=/bin/bash + Directory=/home/droid)
konsole_dir = "/home/droid/.local/share/konsole"
ensure_droid_dir(konsole_dir, mode=0o755)
mojito_profile_path = os.path.join(konsole_dir, "Mojito.profile")
default_konsole_font = f"{mono_family},12,-1,5,400,0,0,0,0,0,0,0,0,0,0,1"
if not os.path.exists(mojito_profile_path):
    _write_if_changed(
        mojito_profile_path,
        f"[Appearance]\nFont={default_konsole_font}\n\n[General]\nCommand=/bin/bash\nDirectory=/home/droid\nName=Mojito\n",
        mode=0o644,
    )
else:
    prof_ini = _read_ini(mojito_profile_path)
    prof_updates: dict[str, dict[str, str]] = {}
    app_sec = prof_ini.get("Appearance", {})
    cur_kfont = app_sec.get("Font", "")
    stock_mono_vals = {
        "Monospace,12,-1,5,400,0,0,0,0,0,0,0,0,0,0,1",
        "JetBrains Mono,12,-1,5,400,0,0,0,0,0,0,0,0,0,0,1",
    }
    if not cur_kfont or (has_0xproto and cur_kfont in stock_mono_vals) or (
        has_jetbrains_mono and cur_kfont == "Monospace,12,-1,5,400,0,0,0,0,0,0,0,0,0,0,1"
    ):
        prof_updates["Appearance"] = {"Font": default_konsole_font}
    gen_sec = prof_ini.get("General", {})
    gen_prof_upd: dict[str, str] = {}
    if not gen_sec.get("Name"):
        gen_prof_upd["Name"] = "Mojito"
    if not gen_sec.get("Command"):
        gen_prof_upd["Command"] = "/bin/bash"
    if not gen_sec.get("Directory"):
        gen_prof_upd["Directory"] = "/home/droid"
    if gen_prof_upd:
        prof_updates["General"] = gen_prof_upd
    if prof_updates:
        update_ini(mojito_profile_path, prof_updates, mode=0o644)
    else:
        _ensure_droid_owner(mojito_profile_path)

konsolerc_path = os.path.join(cfg_dir, "konsolerc")
if not _read_ini(konsolerc_path).get("Desktop Entry", {}).get("DefaultProfile"):
    update_ini(konsolerc_path, {"Desktop Entry": {"DefaultProfile": "Mojito.profile"}}, mode=0o644)
else:
    _ensure_droid_owner(konsolerc_path)

# 8. Seed clean Desktop shortcuts (Chromium, Kitty/Konsole, Dolphin) if missing
desktop_dir = "/home/droid/Desktop"
ensure_droid_dir(desktop_dir, mode=0o755)
if not has_google_chrome:
    _stale_chrome_desk = os.path.join(desktop_dir, "google-chrome.desktop")
    if os.path.exists(_stale_chrome_desk):
        try:
            os.remove(_stale_chrome_desk)
        except OSError:
            pass
_desk_terminal = "kitty.desktop" if (has_kitty and _find_desktop_file("kitty.desktop")) else "org.kde.konsole.desktop"
if _desk_terminal == "kitty.desktop":
    _old_konsole_desk = os.path.join(desktop_dir, "org.kde.konsole.desktop")
    _sys_konsole_desk = "/usr/share/applications/org.kde.konsole.desktop"
    if os.path.isfile(_old_konsole_desk) and os.path.isfile(_sys_konsole_desk):
        try:
            with open(_old_konsole_desk, "rb") as _f1, open(_sys_konsole_desk, "rb") as _f2:
                if _f1.read() == _f2.read():
                    os.remove(_old_konsole_desk)
        except OSError:
            pass
for _desk_app in ("chromium.desktop", _desk_terminal, "org.kde.dolphin.desktop"):
    _src_desk = _find_desktop_file(_desk_app)
    _dst_desk = os.path.join(desktop_dir, _desk_app)
    if _src_desk and not os.path.exists(_dst_desk):
        try:
            with open(_src_desk, "r", encoding="utf-8", errors="replace") as _sf:
                _write_if_changed(_dst_desk, _sf.read(), mode=0o755)
        except OSError:
            pass
PY_CFG_EOF

    # Grant root POSIX ACL access (ACL_USER uid=0 rwX + default ACL on dirs) on
    # droid's standard XDG config/data/cache trees using Linux UAPI xattrs directly
    # (the guest includes Python 3 but not setfacl), so sudo/root diagnostics and
    # config management work without violating AOSP's CAP_DAC_OVERRIDE neverallow.
    # Deliberately skips /home/droid/.ssh, /home/droid/.gnupg, and /tmp/xdg-runtime-droid
    # (which have strict 0700 owner-only mode checks in ssh, gpg-agent, and Qt/Wayland).
    run_as_droid python3 - <<'PY_ACL_EOF' >/dev/null 2>&1 || true
import errno
import os
import stat
import struct

POSIX_ACL_XATTR_VERSION = 2
ACL_ACCESS = "system.posix_acl_access"
ACL_DEFAULT = "system.posix_acl_default"
ACL_USER_OBJ, ACL_USER, ACL_GROUP_OBJ, ACL_GROUP, ACL_MASK, ACL_OTHER = 1, 2, 4, 8, 16, 32
ACL_UNDEFINED_ID = 0xFFFFFFFF


def _decode_acl(raw: bytes) -> list[tuple[int, int, int]] | None:
    if len(raw) < 4 or (len(raw) - 4) % 8 != 0:
        return None
    ver, = struct.unpack_from("<I", raw, 0)
    if ver != POSIX_ACL_XATTR_VERSION:
        return None
    return list(struct.iter_unpack("<HHI", raw[4:]))


def _encode_acl(entries: list[tuple[int, int, int]]) -> bytes:
    ordered = sorted(entries, key=lambda e: (e[0], e[2]))
    return struct.pack("<I", POSIX_ACL_XATTR_VERSION) + b"".join(
        struct.pack("<HHI", tag, perm, ident) for tag, perm, ident in ordered
    )


def _merge_root_acl(existing: bytes | None, mode: int, perm: int) -> bytes:
    parsed = _decode_acl(existing) if existing else None
    if parsed:
        entries = [(t, p, i) for (t, p, i) in parsed if not (t == ACL_USER and i == 0) and t != ACL_MASK]
    else:
        entries = [
            (ACL_USER_OBJ, (mode >> 6) & 7, ACL_UNDEFINED_ID),
            (ACL_GROUP_OBJ, (mode >> 3) & 7, ACL_UNDEFINED_ID),
            (ACL_OTHER, mode & 7, ACL_UNDEFINED_ID),
        ]
    entries.append((ACL_USER, perm, 0))
    mask = 0
    for tag, p, _ in entries:
        if tag in (ACL_USER, ACL_GROUP_OBJ, ACL_GROUP):
            mask |= p
    entries.append((ACL_MASK, mask, ACL_UNDEFINED_ID))
    return _encode_acl(entries)


def _get_xattr(path: str, name: str) -> bytes | None:
    try:
        return os.getxattr(path, name, follow_symlinks=False)
    except OSError as exc:
        if exc.errno == errno.ENODATA:
            return None
        raise


def grant_root_acl(path: str, uid: int = 1000) -> None:
    try:
        st = os.lstat(path)
    except OSError:
        return
    if stat.S_ISLNK(st.st_mode) or st.st_uid != uid:
        return
    is_dir = stat.S_ISDIR(st.st_mode)
    if not is_dir and not stat.S_ISREG(st.st_mode):
        return
    mode = stat.S_IMODE(st.st_mode)
    perm = 7 if (is_dir or (mode & 0o111)) else 6
    try:
        cur_acc = _get_xattr(path, ACL_ACCESS)
        want_acc = _merge_root_acl(cur_acc, mode, perm)
        if cur_acc != want_acc:
            os.setxattr(path, ACL_ACCESS, want_acc, follow_symlinks=False)
        if is_dir:
            cur_def = _get_xattr(path, ACL_DEFAULT)
            want_def = _merge_root_acl(cur_def, mode | 0o700, 7)
            if cur_def != want_def:
                os.setxattr(path, ACL_DEFAULT, want_def, follow_symlinks=False)
    except OSError:
        pass


def grant_root_acl_tree(root_path: str, uid: int = 1000) -> None:
    try:
        st = os.lstat(root_path)
    except OSError:
        return
    if stat.S_ISLNK(st.st_mode) or st.st_uid != uid:
        return
    grant_root_acl(root_path, uid)
    if stat.S_ISDIR(st.st_mode):
        for dirpath, dirnames, filenames in os.walk(root_path, followlinks=False):
            # Prune symlinks and any sensitive subdirectories defensively.
            dirnames[:] = [
                d for d in dirnames
                if d not in (".ssh", ".gnupg") and not os.path.islink(os.path.join(dirpath, d))
            ]
            for name in dirnames:
                grant_root_acl(os.path.join(dirpath, name), uid)
            for name in filenames:
                grant_root_acl(os.path.join(dirpath, name), uid)


for _d in (
    "/home/droid/.config",
    "/home/droid/.local",
    "/home/droid/.local/share",
    "/home/droid/.cache",
):
    grant_root_acl(_d)

for _p in (
    "/home/droid/.config/kwalletrc",
    "/home/droid/.config/btop",
    "/home/droid/.config/kitty",
    "/home/droid/.config/chrome-flags.conf",
    "/home/droid/.config/chromium-flags.conf",
    "/home/droid/.local/share/kwalletd",
):
    grant_root_acl_tree(_p)
PY_ACL_EOF

    if [ "$MOJITO_DESKTOP_BACKEND" = "x11-vnc" ]; then
        write_if_changed /etc/profile.d/mojito-desktop.sh 0644 <<'PROFILE_X11_EOF'
# A sudo login must keep root's umask and stay out of the desktop runtime.
[ "$(/usr/bin/id -u)" = 1000 ] || return 0
umask 0002
export LANG="zh_CN.UTF-8"
export XDG_SESSION_TYPE="x11"
export DISPLAY=":1"
unset WAYLAND_DISPLAY ENABLE_MOJITO_DRM_LAYER
_mojito_turnip_icd=""
if [ -f /etc/mojito-turnip-a830.enabled ]; then
    if [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then
        _mojito_turnip_icd="/etc/vulkan/icd.d/freedreno_kgsl_icd.json"
    elif [ -r /usr/share/vulkan/icd.d/freedreno_icd.json ]; then
        _mojito_turnip_icd="/usr/share/vulkan/icd.d/freedreno_icd.json"
    fi
fi
if [ -n "$_mojito_turnip_icd" ]; then
    unset LIBGL_ALWAYS_SOFTWARE MOJITO_HWC_NO_DRM
    export VK_ICD_FILENAMES="$_mojito_turnip_icd"
    export MESA_LOADER_DRIVER_OVERRIDE="zink"
    export GALLIUM_DRIVER="zink"
    export LIBGL_KOPPER_DRI2="1"
else
    unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER LIBGL_KOPPER_DRI2
    export LIBGL_ALWAYS_SOFTWARE="1"
    export MOJITO_HWC_NO_DRM="1"
    export QSG_RHI_BACKEND="opengl"
fi
unset _mojito_turnip_icd
export QT_QPA_PLATFORM="xcb"
export GDK_BACKEND="x11"
export KDE_DEBUG="1"
export GTK_IM_MODULE="fcitx"
export QT_IM_MODULE="fcitx"
export XMODIFIERS="@im=fcitx"
export SDL_IM_MODULE="fcitx"
export PULSE_SERVER="unix:/tmp/pulse-socket"
export XDG_RUNTIME_DIR="/tmp/xdg-runtime-droid"
export DBUS_SESSION_BUS_ADDRESS="unix:path=/tmp/xdg-runtime-droid/bus"
PROFILE_X11_EOF
    else
        write_if_changed /etc/profile.d/mojito-desktop.sh 0644 <<'PROFILE_WL_EOF'
# A sudo login must keep root's umask and stay out of the desktop runtime.
[ "$(/usr/bin/id -u)" = 1000 ] || return 0
umask 0002
unset LIBGL_KOPPER_DRI2 PULSE_SERVER GALLIUM_DRIVER
for _mojito_dir in /opt/kitty/bin /opt/nvim-linux-arm64/bin /opt/darling/bin /usr/local/bin; do
    if [ -d "$_mojito_dir" ]; then
        case ":${PATH:-}:" in
            *":${_mojito_dir}:"*) ;;
            *) export PATH="${_mojito_dir}:${PATH}" ;;
        esac
    fi
done
unset _mojito_dir
if [ -d /opt/darling/share ]; then
    case ":${XDG_DATA_DIRS:-/usr/local/share:/usr/share}:" in
        *:/opt/darling/share:*) ;;
        *) export XDG_DATA_DIRS="/usr/local/share:/opt/darling/share:/usr/share" ;;
    esac
fi
export DARLING_NONROOT="${DARLING_NONROOT:-1}"
if command -v kitty >/dev/null 2>&1; then
    export TERMINAL="${TERMINAL:-kitty}"
fi
if command -v nvim >/dev/null 2>&1; then
    export EDITOR="${EDITOR:-nvim}"
    export VISUAL="${VISUAL:-nvim}"
fi
export LANG="zh_CN.UTF-8"
export XDG_SESSION_TYPE="wayland"
export WAYLAND_DISPLAY="wayland-0"
export DISPLAY=":0"
export MESA_SHADER_CACHE_MAX_SIZE="${MESA_SHADER_CACHE_MAX_SIZE:-2G}"
export NO_AT_BRIDGE="1"
export QT_LINUX_ACCESSIBILITY_ALWAYS_ON="0"
export PLASMA_PRELOAD_POLICY="0"
export QT_QPA_PLATFORM="wayland"
export GDK_BACKEND="wayland,x11"
export KDE_DEBUG="1"
# Let native Wayland clients use KWin's text input protocol. Forcing the
# legacy plugins as well conflicts with Fcitx's active Wayland frontend.
export QT_IM_MODULES="wayland;fcitx"
export XMODIFIERS="@im=fcitx"
export SDL_IM_MODULE="fcitx"
export XDG_RUNTIME_DIR="/tmp/xdg-runtime-droid"
export DBUS_SESSION_BUS_ADDRESS="unix:path=/tmp/xdg-runtime-droid/bus"
if [ -r /usr/local/share/mojito/gpu_env.sh ]; then
    MOJITO_GPU_ENV_ROLE="${MOJITO_GPU_ENV_ROLE:-session}" . /usr/local/share/mojito/gpu_env.sh
else
    _mojito_turnip_icd=""
    if [ -f /etc/mojito-turnip-a830.enabled ]; then
        if [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then
            _mojito_turnip_icd="/etc/vulkan/icd.d/freedreno_kgsl_icd.json"
        elif [ -r /usr/share/vulkan/icd.d/freedreno_icd.json ]; then
            _mojito_turnip_icd="/usr/share/vulkan/icd.d/freedreno_icd.json"
        fi
    fi
    if [ -n "$_mojito_turnip_icd" ]; then
        unset LIBGL_ALWAYS_SOFTWARE MOJITO_HWC_NO_DRM
        export ENABLE_MOJITO_DRM_LAYER="1"
        export VK_ICD_FILENAMES="$_mojito_turnip_icd"
        export MESA_LOADER_DRIVER_OVERRIDE="zink"
    else
        unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI
        export LIBGL_ALWAYS_SOFTWARE="1"
        export MOJITO_HWC_NO_DRM="1"
        export LP_NUM_THREADS="${LP_NUM_THREADS:-4}"
        export QSG_RHI_BACKEND="opengl"
    fi
    unset _mojito_turnip_icd
fi
PROFILE_WL_EOF
    fi

    write_if_changed /etc/profile.d/mojito-session.sh 0644 <<'MOJITO_SESSION_ENV_EOF'
[ "$(/usr/bin/id -u)" = 1000 ] || return 0
for _mojito_dir in /opt/kitty/bin /opt/nvim-linux-arm64/bin /opt/darling/bin /usr/local/bin; do
    if [ -d "$_mojito_dir" ]; then
        case ":${PATH:-}:" in
            *":${_mojito_dir}:"*) ;;
            *) export PATH="${_mojito_dir}:${PATH}" ;;
        esac
    fi
done
unset _mojito_dir
if [ -d /opt/darling/share ]; then
    case ":${XDG_DATA_DIRS:-/usr/local/share:/usr/share}:" in
        *:/opt/darling/share:*) ;;
        *) export XDG_DATA_DIRS="/usr/local/share:/opt/darling/share:/usr/share" ;;
    esac
fi
export DARLING_NONROOT="${DARLING_NONROOT:-1}"
if command -v kitty >/dev/null 2>&1; then
    export TERMINAL="${TERMINAL:-kitty}"
fi
if command -v nvim >/dev/null 2>&1; then
    export EDITOR="${EDITOR:-nvim}"
    export VISUAL="${VISUAL:-nvim}"
fi
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg-runtime-droid}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/tmp/xdg-runtime-droid/bus}"
# Keep interactive user shells and their child workloads above the Wayland compositor (0)
# so memcg OOM kills heavy user workloads before KWin/Plasma if a memory cap is reached.
if [ -r /proc/self/oom_score_adj ] && [ -w /proc/self/oom_score_adj ]; then
    _mojito_oom="$(cat /proc/self/oom_score_adj 2>/dev/null || echo 0)"
    case "$_mojito_oom" in
        ''|*[!0-9-]*) _mojito_oom=0 ;;
    esac
    if [ "$_mojito_oom" -lt 200 ]; then
        printf '200\n' > /proc/self/oom_score_adj 2>/dev/null || true
    fi
    unset _mojito_oom
fi
_backend="${MOJITO_DESKTOP_BACKEND:-}"
if [ -z "$_backend" ] && [ -r /etc/mojito-desktop-backend ]; then
    _backend=$(tr -d ' \t\r\n' </etc/mojito-desktop-backend 2>/dev/null || true)
fi
if [ "$_backend" = "x11-vnc" ]; then
    export XDG_SESSION_TYPE="x11"
    export DISPLAY="${DISPLAY:-:1}"
else
    export XDG_SESSION_TYPE="wayland"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    export DISPLAY="${DISPLAY:-:0}"
fi
unset _backend
MOJITO_SESSION_ENV_EOF

    if [ -d /home/droid ]; then
        run_as_droid sh -c '
            for _rc in /home/droid/.bashrc /home/droid/.zshrc; do
                if [ "$_rc" = "/home/droid/.zshrc" ] && [ ! -f "$_rc" ] && [ ! -x /usr/bin/zsh ]; then
                    continue
                fi
                if [ ! -f "$_rc" ] || ! grep -q "# >>> mojito-session >>>" "$_rc" 2>/dev/null; then
                    cat <<'\''BASHRC_SNIPPET_EOF'\'' >> "$_rc"

# >>> mojito-session >>>
if [ -r /etc/profile.d/mojito-session.sh ]; then
    . /etc/profile.d/mojito-session.sh
fi
# <<< mojito-session <<<
BASHRC_SNIPPET_EOF
                fi
            done
        ' 2>/dev/null || true
    fi

    mkdir -p /etc/polkit-1/rules.d
    chown 0:988 /etc/polkit-1/rules.d 2>/dev/null || true
    chmod 0750 /etc/polkit-1/rules.d 2>/dev/null || true
    if [ -f /etc/polkit-1/rules.d/50-mojito-droid.rules ]; then
        chown 0:988 /etc/polkit-1/rules.d/50-mojito-droid.rules 2>/dev/null || true
        chmod 0644 /etc/polkit-1/rules.d/50-mojito-droid.rules 2>/dev/null || true
    fi
}

ensure_system_services() {
    ensure_gui_cgroup
    if { [ -r /usr/local/lib/mojito-gpu/active/env.sh ] || [ -r /dev/dri/renderD129 ]; } &&
       [ -r /usr/local/share/mojito/mojito-gpu-work.py ] &&
       [ -w /sys/fs/cgroup/mojito_linux_work/cgroup.procs ]; then
        setsid /usr/bin/python3 -I /usr/local/share/mojito/mojito-gpu-work.py </dev/null >/dev/null 2>&1 &
    fi
    _reload_dbus="${1:-1}"
    _dbus_started=0
    if [ ! -S /run/dbus/system_bus_socket ] || ! pgrep -f "dbus-daemon --system" >/dev/null 2>&1; then
        rm -f /run/dbus/pid /run/dbus/system_bus_socket
        dbus-daemon --system --fork </dev/null >/tmp/dbus-system.log 2>&1 || true
        _dbus_started=1
    fi
    if [ "$_reload_dbus" = "1" ] || [ "$_dbus_started" = "1" ]; then
        dbus-send --system --type=method_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
    fi

    if [ -x /usr/local/bin/mojito-dbus-bridge ] && ! pgrep -f "/usr/local/bin/mojito-dbus-bridge" >/dev/null 2>&1; then
        setsid sh -c '[ -w /sys/fs/cgroup/mojito_linux_sys/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_sys/cgroup.procs 2>/dev/null || true; echo $$ > /tmp/mojito-dbus-bridge.pid 2>/dev/null || true; exec env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
            DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket \
            /usr/local/bin/mojito-dbus-bridge' </dev/null >/tmp/mojito-dbus-bridge.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            _dbus_names=$(dbus-send --system --dest=org.freedesktop.DBus --print-reply /org/freedesktop/DBus org.freedesktop.DBus.ListNames 2>/dev/null || true)
            if printf '%s\n' "$_dbus_names" | grep -q '"org.freedesktop.NetworkManager"' && \
               printf '%s\n' "$_dbus_names" | grep -q '"org.bluez"' && \
               printf '%s\n' "$_dbus_names" | grep -q '"org.freedesktop.UPower"'; then
                break
            fi
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

}

warm_open_kwallet() {
    droid_has_sock /tmp/xdg-runtime-droid/bus || return 0
    setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
        TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        XDG_CURRENT_DESKTOP=KDE XDG_SESSION_TYPE=wayland \
        KDE_FULL_SESSION=true KDE_SESSION_VERSION=6 \
        WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
        QT_QPA_PLATFORM=wayland QT_WAYLAND_RECONNECT=1 KDE_DEBUG=1 \
        python3 - <<'PY_WALLET_EOF' >/tmp/mojito-kwallet-init.log 2>&1 || true
import hashlib
import os
import subprocess
import time
from gi.repository import Gio, GLib

bus_addr = os.environ["DBUS_SESSION_BUS_ADDRESS"]
kdir = "/home/droid/.local/share/kwalletd"
salt_path = os.path.join(kdir, "kdewallet.salt")
kwl_path = os.path.join(kdir, "kdewallet.kwl")
os.makedirs(kdir, mode=0o700, exist_ok=True)


def connect_bus():
    return Gio.DBusConnection.new_for_address_sync(
        bus_addr,
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
        None,
        None,
    )


def has_owner(bus, name: str) -> bool:
    try:
        res = bus.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "NameHasOwner",
            GLib.Variant("(s)", (name,)),
            GLib.VariantType("(b)"),
            Gio.DBusCallFlags.NONE,
            2000,
            None,
        )
        return bool(res.unpack()[0])
    except Exception:
        return False


def reload_dbus_config(bus) -> None:
    try:
        bus.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "ReloadConfig",
            None,
            None,
            Gio.DBusCallFlags.NONE,
            2000,
            None,
        )
    except Exception as exc:
        print("dbus ReloadConfig warning:", exc)


def ensure_kwalletd(bus) -> bool:
    required_names = (
        "org.kde.kwalletd6",
        "org.freedesktop.secrets",
        "org.freedesktop.impl.portal.desktop.kwallet",
    )
    if all(has_owner(bus, n) for n in required_names):
        return True
    # Prefer D-Bus activation so dbus-daemon launches kwalletd6 detached in
    # mojito_linux_gui with the full synced desktop environment.
    activated = False
    try:
        bus.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "StartServiceByName",
            GLib.Variant("(su)", ("org.kde.kwalletd6", 0)),
            GLib.VariantType("(u)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        )
        activated = True
    except Exception as exc:
        print("StartServiceByName(org.kde.kwalletd6) warning:", exc)
    if not activated and not has_owner(bus, "org.kde.kwalletd6"):
        with open("/tmp/kwalletd6.log", "ab") as log_f:
            subprocess.Popen(
                ["/usr/bin/kwalletd6"],
                stdin=subprocess.DEVNULL,
                stdout=log_f,
                stderr=subprocess.STDOUT,
                close_fds=True,
                start_new_session=True,
            )
    for _ in range(50):
        if all(has_owner(bus, n) for n in required_names):
            return True
        time.sleep(0.1)
    return has_owner(bus, "org.kde.kwalletd6")


def is_wallet_open(bus) -> bool:
    try:
        r = bus.call_sync(
            "org.kde.kwalletd6",
            "/modules/kwalletd6",
            "org.kde.KWallet",
            "isOpen",
            GLib.Variant("(s)", ("kdewallet",)),
            GLib.VariantType("(b)"),
            Gio.DBusCallFlags.NONE,
            3000,
            None,
        )
        return bool(r.unpack()[0])
    except Exception:
        return False


def read_or_create_salt(force_new: bool = False) -> tuple[bytes, bool]:
    if not force_new and os.path.isfile(salt_path) and os.path.getsize(salt_path) == 56:
        with open(salt_path, "rb") as f:
            data = f.read()
        if len(data) == 56:
            return data, False
    salt = os.urandom(56)
    with open(salt_path, "wb") as f:
        f.write(salt)
    os.chmod(salt_path, 0o600)
    return salt, True


def try_pam_open(bus, key_hash: bytes) -> bool:
    for attempt in range(2):
        try:
            bus.call_sync(
                "org.kde.kwalletd6",
                "/modules/kwalletd6",
                "org.kde.KWallet",
                "pamOpen",
                GLib.Variant("(sayi)", ("kdewallet", key_hash, 0)),
                None,
                Gio.DBusCallFlags.NONE,
                5000,
                None,
            )
            if is_wallet_open(bus):
                return True
        except Exception as exc:
            print(f"pamOpen attempt {attempt + 1} failed:", exc)
        time.sleep(0.3)
    return is_wallet_open(bus)


bus = connect_bus()
reload_dbus_config(bus)
if not ensure_kwalletd(bus):
    print("kwalletd6 did not claim bus names in time")
    raise SystemExit(0)

if not is_wallet_open(bus):
    salt, salt_created = read_or_create_salt(force_new=False)
    key_hash = hashlib.pbkdf2_hmac("sha512", b"", salt, 50000, dklen=56)
    if not try_pam_open(bus, key_hash):
        # Only rotate kdewallet.kwl when salt was newly created (cannot decrypt
        # legacy wallet) or when no wallet file exists yet. Never wipe a valid
        # wallet on a transient startup timing race.
        if salt_created or not os.path.exists(kwl_path):
            if os.path.exists(kwl_path):
                bak = kwl_path + ".bak"
                try:
                    os.replace(kwl_path, bak)
                except OSError:
                    pass
            subprocess.run(["pkill", "-u", "1000", "-x", "kwalletd6"], check=False)
            time.sleep(0.3)
            salt, _ = read_or_create_salt(force_new=True)
            key_hash = hashlib.pbkdf2_hmac("sha512", b"", salt, 50000, dklen=56)
            if ensure_kwalletd(bus):
                try_pam_open(bus, key_hash)

if is_wallet_open(bus):
    try:
        handle = bus.call_sync(
            "org.kde.kwalletd6",
            "/modules/kwalletd6",
            "org.kde.KWallet",
            "open",
            GLib.Variant("(sxs)", ("kdewallet", 0, "mojito-warm")),
            GLib.VariantType("(i)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        ).unpack()[0]
        print(handle)
    except Exception as exc:
        print("kwallet open handle warning:", exc)
else:
    print("kwallet remained closed after pamOpen; skipping interactive open prompt")


def is_collection_locked(bus, col_path: str) -> bool:
    try:
        locked = bus.call_sync(
            "org.freedesktop.secrets",
            col_path,
            "org.freedesktop.DBus.Properties",
            "Get",
            GLib.Variant("(ss)", ("org.freedesktop.Secret.Collection", "Locked")),
            GLib.VariantType("(v)"),
            Gio.DBusCallFlags.NONE,
            3000,
            None,
        ).unpack()[0]
        return bool(locked)
    except Exception:
        return True


def unlock_secret_service(bus) -> None:
    svc = "org.freedesktop.secrets"
    root = "/org/freedesktop/secrets"
    iface = "org.freedesktop.Secret.Service"
    try:
        cols = ["/org/freedesktop/secrets/collection/kdewallet"]
        try:
            default_col = bus.call_sync(
                svc,
                root,
                iface,
                "ReadAlias",
                GLib.Variant("(s)", ("default",)),
                GLib.VariantType("(o)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            if default_col and default_col != "/" and default_col not in cols:
                cols.append(default_col)
        except Exception:
            pass
        locked_cols = [c for c in cols if is_collection_locked(bus, c)]
        if not locked_cols:
            return
        bus.call_sync(
            svc,
            root,
            iface,
            "OpenSession",
            GLib.Variant("(sv)", ("plain", GLib.Variant("s", ""))),
            GLib.VariantType("(vo)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        )
        _, prompt = bus.call_sync(
            svc,
            root,
            iface,
            "Unlock",
            GLib.Variant("(ao)", (locked_cols,)),
            GLib.VariantType("(aoo)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        ).unpack()
        if prompt and prompt != "/" and is_wallet_open(bus):
            bus.call_sync(
                svc,
                prompt,
                "org.freedesktop.Secret.Prompt",
                "Prompt",
                GLib.Variant("(s)", ("",)),
                None,
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            )
        for _ in range(25):
            if not any(is_collection_locked(bus, c) for c in locked_cols):
                return
            time.sleep(0.1)
    except Exception as exc:
        print("secret service unlock warning:", exc)


unlock_secret_service(bus)
PY_WALLET_EOF
}

sync_session_dbus_env() {
    droid_has_sock /tmp/xdg-runtime-droid/bus || return 0
    command -v dbus-update-activation-environment >/dev/null 2>&1 || return 0
    _sess_path="/opt/kitty/bin:/opt/nvim-linux-arm64/bin:/opt/darling/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
    _sess_xdg_data="/usr/local/share:/opt/darling/share:/usr/share"
    # Applications activated via D-Bus must see the same GPU policy as Plasma.
    # Pass only a clean, explicit desktop environment after setpriv.
    if [ "${1:-plasma}" = plasma ] && [ -r /usr/local/share/mojito/gpu_env.sh ] &&
       { [ -r /usr/local/lib/mojito-gpu/active/env.sh ] ||
         { [ -r /dev/dri/renderD129 ] && [ -w /dev/dri/renderD129 ] && [ ! -d /dev/dri/renderD129 ] &&
           [ -r /etc/glvnd/egl_vendor.d/10_mojito.json ] &&
           [ -r /etc/vulkan/icd.d/freedreno_icd.aarch64.json ] &&
           [ ! -e /etc/mojito-kwin-software ]; }; }; then
        if timeout 3 setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH="$_sess_path" XDG_DATA_DIRS="$_sess_xdg_data" DARLING_NONROOT=1 \
            HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash \
            LANG=zh_CN.UTF-8 TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_SESSION_TYPE=wayland \
            XDG_CURRENT_DESKTOP=KDE QT_QPA_PLATFORM=wayland KDE_DEBUG=1 \
            TERMINAL=kitty EDITOR=nvim VISUAL=nvim XMODIFIERS=@im=fcitx \
            QT_IM_MODULES="wayland;fcitx" MOJITO_GPU_ENV_ROLE=plasma \
            sh -ec '. /usr/local/share/mojito/gpu_env.sh
                if [ "${LIBGL_ALWAYS_SOFTWARE:-0}" = 1 ]; then exit 1; fi
                unset MOJITO_GPU_ENV_ROLE
                export LIBGL_ALWAYS_SOFTWARE=0 MOJITO_HWC_NO_DRM=0
                exec dbus-update-activation-environment --all' >/dev/null 2>&1; then
            return 0
        fi
    fi
    if [ -f /etc/mojito-turnip-a830.enabled ] && has_turnip_icd; then
        timeout 3 setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH="$_sess_path" \
            HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            dbus-update-activation-environment \
                PATH="$_sess_path" \
                XDG_DATA_DIRS="$_sess_xdg_data" \
                DARLING_NONROOT=1 \
                SHELL=/bin/bash \
                TERMINAL=kitty \
                EDITOR=nvim \
                VISUAL=nvim \
                DISPLAY=:0 \
                WAYLAND_DISPLAY=wayland-0 \
                XDG_SESSION_TYPE=wayland \
                XDG_CURRENT_DESKTOP=KDE \
                QT_QPA_PLATFORM=wayland \
                KDE_DEBUG=1 \
                XMODIFIERS=@im=fcitx \
                QT_IM_MODULES="wayland;fcitx" >/dev/null 2>&1 || true
    else
        timeout 3 setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH="$_sess_path" \
            HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            dbus-update-activation-environment \
                PATH="$_sess_path" \
                XDG_DATA_DIRS="$_sess_xdg_data" \
                DARLING_NONROOT=1 \
                SHELL=/bin/bash \
                TERMINAL=kitty \
                EDITOR=nvim \
                VISUAL=nvim \
                DISPLAY=:0 \
                WAYLAND_DISPLAY=wayland-0 \
                XDG_SESSION_TYPE=wayland \
                XDG_CURRENT_DESKTOP=KDE \
                QT_QPA_PLATFORM=wayland \
                KDE_DEBUG=1 \
                LIBGL_ALWAYS_SOFTWARE=1 \
                MOJITO_HWC_NO_DRM=1 \
                QSG_RHI_BACKEND=opengl \
                XMODIFIERS=@im=fcitx \
                QT_IM_MODULES="wayland;fcitx" >/dev/null 2>&1 || true
    fi
}

ensure_wayland_runtime_deps() {
    ensure_gui_cgroup
    run_as_droid sh -c '
        mkdir -p /home/droid/.config/pulse
        if [ -f /home/droid/.config/pulse/client.conf ] && grep -q "/tmp/pulse-socket" /home/droid/.config/pulse/client.conf 2>/dev/null; then
            [ -f /home/droid/.config/pulse/client.conf.x11-vnc ] || cp /home/droid/.config/pulse/client.conf /home/droid/.config/pulse/client.conf.x11-vnc
        fi
        printf "autospawn = no\n" > /home/droid/.config/pulse/client.conf
    ' 2>/dev/null || true

    if [ -x /usr/local/bin/mojito-input-mux ] && ! pgrep -f "/usr/local/bin/mojito-input-mux" >/dev/null 2>&1; then
        rm -f /run/mojito-hwc/input.sock /tmp/mojito-input-mux.log
        # Keep mojito-input-mux in unfrozen mojito_linux_sys cgroup (NEVER mojito_linux_gui) so
        # background GUI cgroup freeze can never stall an EVIOCGRAB-holding input daemon while
        # stop teardown still reaps mojito_linux_sys cleanly.
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_sys/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_sys/cgroup.procs 2>/dev/null || true
            exec env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
                /usr/local/bin/mojito-input-mux --sock /run/mojito-hwc/input.sock
        ' </dev/null >/tmp/mojito-input-mux.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /run/mojito-hwc/input.sock ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    [ -S /run/mojito-hwc/input.sock ] && chmod a=rw /run/mojito-hwc/input.sock 2>/dev/null || true

    if ! droid_has_sock /tmp/xdg-runtime-droid/bus || ! pgrep -u droid -f "dbus-daemon --session" >/dev/null 2>&1; then
        run_as_droid rm -f /tmp/xdg-runtime-droid/bus 2>/dev/null || true
        rm -f /tmp/dbus-session.log 2>/dev/null || true
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                XDG_DATA_DIRS=/usr/local/share:/opt/darling/share:/usr/share \
                sh -c "exec dbus-daemon --session --address=\"unix:path=/tmp/xdg-runtime-droid/bus\" --nofork --nopidfile >/tmp/dbus-session.log 2>&1"
        ' </dev/null >/dev/null 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            droid_has_sock /tmp/xdg-runtime-droid/bus && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    sync_session_dbus_env "${1:-plasma}"

    if ! pgrep -u droid -x pipewire >/dev/null 2>&1; then
        run_as_droid rm -f /tmp/xdg-runtime-droid/pipewire-0 /tmp/xdg-runtime-droid/pipewire-0.lock 2>/dev/null || true
        rm -f /tmp/pipewire.log 2>/dev/null || true
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                sh -c "exec pipewire >/tmp/pipewire.log 2>&1"
        ' </dev/null >/dev/null 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            droid_has_sock /tmp/xdg-runtime-droid/pipewire-0 && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

    if ! pgrep -u droid -x wireplumber >/dev/null 2>&1; then
        rm -f /tmp/wireplumber.log 2>/dev/null || true
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                sh -c "exec wireplumber >/tmp/wireplumber.log 2>&1"
        ' </dev/null >/dev/null 2>&1 &
        sleep 0.3
    fi

    if ! pgrep -u droid -x pipewire-pulse >/dev/null 2>&1; then
        run_as_droid rm -f /tmp/xdg-runtime-droid/pulse/native /tmp/xdg-runtime-droid/pulse/pid 2>/dev/null || true
        rm -f /tmp/pipewire-pulse.log 2>/dev/null || true
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                sh -c "exec pipewire-pulse >/tmp/pipewire-pulse.log 2>&1"
        ' </dev/null >/dev/null 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            droid_has_sock /tmp/xdg-runtime-droid/pulse/native && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

    _pw_bridge_started=0
    if [ -x /usr/local/bin/mojito-pw-bridge ] && ! pgrep -u droid -f "/usr/local/bin/mojito-pw-bridge" >/dev/null 2>&1; then
        rm -f /run/mojito-hwc/audio.sock /tmp/mojito-pw-bridge.log 2>/dev/null || true
        setsid sh -c '
            [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                sh -c "exec /usr/local/bin/mojito-pw-bridge --sock /run/mojito-hwc/audio.sock >/tmp/mojito-pw-bridge.log 2>&1"
        ' </dev/null >/dev/null 2>&1 &
        _pw_bridge_started=1
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /run/mojito-hwc/audio.sock ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    [ -S /run/mojito-hwc/audio.sock ] && chmod a=rw /run/mojito-hwc/audio.sock 2>/dev/null || true

    if [ "$_pw_bridge_started" -eq 1 ] && [ -x /usr/local/bin/mojito-pactl ]; then
        _i=0
        while [ "$_i" -lt 20 ]; do
            if setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid \
                XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                /usr/local/bin/mojito-pactl list short sinks 2>/dev/null | grep -q "mojito_android_aaudio"; then
                break
            fi
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
}

write_kwin_wrapper() {
    # Wayland-native fcitx5 wrapper (disables xcb/xim addons & unsets DISPLAY so fcitx5 doesn't wake lazy Xwayland at boot)
    write_if_changed /usr/local/bin/mojito-fcitx5 0755 <<'FCITX_WRAP_EOF'
#!/bin/sh
exec env -u DISPLAY /usr/bin/fcitx5 --disable=xcb,xim "$@"
FCITX_WRAP_EOF
    # Plasma waits for the real session manager to register on D-Bus.
    # Remove only our old success-only stub, leaving local overrides alone.
    if printf '#!/bin/sh\nexit 0\n' | cmp -s - /usr/local/bin/ksmserver; then
        rm -f /usr/local/bin/ksmserver
    fi
    # Avoid waking lazy Xwayland at Plasma login just for kcminit/krdb X11 resource sync
    write_if_changed /usr/local/bin/xrdb 0755 <<'XRDB_SHIM_EOF'
#!/bin/sh
if [ "${MOJITO_DESKTOP_BACKEND:-wayland-hwc}" != "x11-vnc" ] && ! pgrep -u droid -x Xwayland >/dev/null 2>&1; then
    exit 0
fi
exec /usr/bin/xrdb "$@"
XRDB_SHIM_EOF
    write_if_changed /usr/local/bin/kcminit_startup 0755 <<'KCMINIT_SHIM_EOF'
#!/bin/sh
if [ "${MOJITO_DESKTOP_BACKEND:-wayland-hwc}" != "x11-vnc" ]; then
    exec env -u DISPLAY /usr/bin/kcminit_startup "$@"
fi
exec /usr/bin/kcminit_startup "$@"
KCMINIT_SHIM_EOF
    write_if_changed /usr/local/bin/kwin_wayland 0755 <<'KWIN_WRAP_EOF'
#!/bin/sh
if [ "$MOJITO_DESKTOP_BACKEND" = "x11-vnc" ]; then
    exec /usr/bin/kwin_wayland "$@"
fi
if [ -r /usr/local/share/mojito/gpu_env.sh ]; then
    if [ "${MOJITO_GPU_ENV_ROLE:-}" = recovery ]; then
        . /usr/local/share/mojito/gpu_env.sh
    else
        MOJITO_GPU_ENV_ROLE=compositor
        . /usr/local/share/mojito/gpu_env.sh
        unset MOJITO_GPU_ENV_ROLE
    fi
elif [ ! -f /etc/mojito-turnip-a830.enabled ]; then
    unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI
    export LIBGL_ALWAYS_SOFTWARE=1
    export MOJITO_HWC_NO_DRM=1
fi
exec env QSG_RHI_BACKEND=opengl /usr/local/bin/kwin_wayland_mojito \
    --no-lockscreen \
    --width 3840 --height 2560 --refresh 144000 \
    --inputmethod /usr/local/bin/mojito-fcitx5 \
    "$@" >>/tmp/kwin-wayland.log 2>&1
KWIN_WRAP_EOF
}

reset_kwin_showing_desktop() {
    droid_has_sock /tmp/xdg-runtime-droid/bus || return 0
    command -v dbus-send >/dev/null 2>&1 || return 0
    _sd_state=$(timeout 2 setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        dbus-send --session --dest=org.kde.KWin --type=method_call \
        --print-reply=literal --reply-timeout=1500 \
        /KWin org.freedesktop.DBus.Properties.Get \
        string:org.kde.KWin string:showingDesktop 2>/dev/null || true)
    case "$_sd_state" in
        *true*)
            timeout 2 setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                dbus-send --session --dest=org.kde.KWin --type=method_call \
                --print-reply=literal --reply-timeout=1500 \
                /KWin org.kde.KWin.showDesktop boolean:false >/dev/null 2>&1 || true
            ;;
    esac
}

ping_session_dbus_service() {
    _svc="$1"
    _path="$2"
    droid_has_sock /tmp/xdg-runtime-droid/bus || return 0
    command -v dbus-send >/dev/null 2>&1 || return 0
    # Use Introspectable.Introspect rather than Peer.Ping: Qt6's QDBusConnectionManager
    # answers Peer.Ping on its background thread even when Thread 1 (GUI) is deadlocked,
    # whereas Introspect dispatches to the registered object's main GUI thread.
    timeout 3 setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        dbus-send --session --dest="$_svc" --type=method_call \
        --print-reply=literal --reply-timeout=2500 \
        "$_path" org.freedesktop.DBus.Introspectable.Introspect >/dev/null 2>&1
}

launch_plasmashell_only() {
    ensure_gui_cgroup
    clear_stale_qtquick_software_backend "${1:-plasma}"
    reset_kwin_showing_desktop
    run_as_droid sh -c 'rm -f /tmp/xdg-runtime-droid/kwin_wayland*' 2>/dev/null || true
    run_as_droid sh -c '[ -s /tmp/plasma-session.log ] && cp -f /tmp/plasma-session.log /tmp/plasma-session.prev.log' 2>/dev/null || true
    rm -f /tmp/plasma-session.log 2>/dev/null || true
    run_as_droid sh -c ': > /tmp/plasma-session.log && chmod 0664 /tmp/plasma-session.log' 2>/dev/null || true
    _mojito_xauth=$(run_as_droid sh -c 'ls -t /tmp/xdg-runtime-droid/xauth_* 2>/dev/null | head -n 1' || true)
    setsid sh -c '
        [ -w /proc/self/oom_score_adj ] && printf "100\n" > /proc/self/oom_score_adj 2>/dev/null || true
        [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
        exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH=/opt/kitty/bin:/opt/nvim-linux-arm64/bin:/opt/darling/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            XDG_DATA_DIRS=/usr/local/share:/opt/darling/share:/usr/share \
            DARLING_NONROOT=1 \
            HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
            TERMINAL=kitty EDITOR=nvim VISUAL=nvim \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            XDG_SESSION_TYPE=wayland WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
            ${1:+XAUTHORITY="$1"} \
            MOJITO_GPU_ENV_ROLE="$2" MOJITO_PLASMA_ONLY_RESTART=1 \
            XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
            MESA_SHADER_CACHE_MAX_SIZE=2G \
            NO_AT_BRIDGE=1 \
            QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0 \
            PLASMA_PRELOAD_POLICY=none \
            KDE_DEBUG=1 \
            QT_QPA_PLATFORM=wayland \
            QT_IM_MODULES="wayland;fcitx" XMODIFIERS=@im=fcitx \
            sh -c "exec >/tmp/plasma-session.log 2>&1; cd /home/droid 2>/dev/null || true; if [ -r /usr/local/share/mojito/gpu_env.sh ]; then . /usr/local/share/mojito/gpu_env.sh; elif [ -f /etc/mojito-turnip-a830.enabled ] && [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then export ENABLE_MOJITO_DRM_LAYER=1 VK_ICD_FILENAMES=/etc/vulkan/icd.d/freedreno_kgsl_icd.json MESA_LOADER_DRIVER_OVERRIDE=zink; else unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI; export LIBGL_ALWAYS_SOFTWARE=1 MOJITO_HWC_NO_DRM=1 QSG_RHI_BACKEND=opengl; fi; exec /usr/bin/plasmashell"
    ' sh "$_mojito_xauth" "${1:-plasma}" </dev/null >/dev/null 2>&1 &
}

launch_wayland_session() {
    ensure_gui_cgroup
    clear_stale_qtquick_software_backend "${1:-plasma}"
    stop_plasmashell_before_kwin
    pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
    pkill -u droid -x plasma_session >/dev/null 2>&1 || true
    pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1 || true
    pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
    sleep 0.2
    rm -f /run/mojito-hwc/display.sock /tmp/.X11-unix/X0 /tmp/.X0-lock /tmp/kwin-wayland.log /tmp/plasma-session.log 2>/dev/null || true
    run_as_droid sh -c 'rm -f /tmp/xdg-runtime-droid/wayland-* && : > /tmp/kwin-wayland.log && : > /tmp/plasma-session.log && chmod 0664 /tmp/kwin-wayland.log /tmp/plasma-session.log' 2>/dev/null || true
    setsid sh -c '
        [ -w /proc/self/oom_score_adj ] && printf "0\n" > /proc/self/oom_score_adj 2>/dev/null || true
        [ -w /sys/fs/cgroup/mojito_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/mojito_linux_gui/cgroup.procs 2>/dev/null || true
        exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH=/opt/kitty/bin:/opt/nvim-linux-arm64/bin:/opt/darling/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            XDG_DATA_DIRS=/usr/local/share:/opt/darling/share:/usr/share \
            DARLING_NONROOT=1 \
            HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
            TERMINAL=kitty EDITOR=nvim VISUAL=nvim \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
            MESA_SHADER_CACHE_MAX_SIZE=2G \
            NO_AT_BRIDGE=1 \
            QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0 \
            PLASMA_PRELOAD_POLICY=none \
            KDE_DEBUG=1 \
            QT_QPA_PLATFORM=wayland \
            QT_IM_MODULES="wayland;fcitx" XMODIFIERS=@im=fcitx \
            MOJITO_DESKTOP_BACKEND=wayland-hwc \
            MOJITO_GPU_ENV_ROLE="$1" \
            sh -c "exec >/tmp/plasma-session.log 2>&1; cd /home/droid 2>/dev/null || true; if [ -r /usr/local/share/mojito/gpu_env.sh ]; then . /usr/local/share/mojito/gpu_env.sh; elif [ -f /etc/mojito-turnip-a830.enabled ] && [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then export ENABLE_MOJITO_DRM_LAYER=1 VK_ICD_FILENAMES=/etc/vulkan/icd.d/freedreno_kgsl_icd.json MESA_LOADER_DRIVER_OVERRIDE=zink; else unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI; export LIBGL_ALWAYS_SOFTWARE=1 MOJITO_HWC_NO_DRM=1 QSG_RHI_BACKEND=opengl; fi; exec /usr/bin/startplasma-wayland"
    ' sh "${1:-plasma}" </dev/null >/dev/null 2>&1 &
    _i=0
    while [ "$_i" -lt 100 ]; do
        [ -S /run/mojito-hwc/display.sock ] && droid_has_sock /tmp/xdg-runtime-droid/wayland-0 && break
        _i=$((_i + 1))
        sleep 0.1
    done
    chmod a=rw /run/mojito-hwc/display.sock /run/mojito-hwc/input.sock /run/mojito-hwc/audio.sock 2>/dev/null || true
    sync_session_dbus_env "${1:-plasma}"
}

stop_supervisor() {
    # A PID saved before a reboot may now belong to a different process.
    if pkill -TERM -u 0 -fx "$SUPERVISOR_CMD" 2>/dev/null; then
        _w=0
        while pgrep -u 0 -fx "$SUPERVISOR_CMD" >/dev/null 2>&1; do
            if [ "$_w" -ge 10 ]; then
                pkill -KILL -u 0 -fx "$SUPERVISOR_CMD" 2>/dev/null || true
                break
            fi
            _w=$((_w + 1))
            sleep 0.05
        done
    fi
    rm -f "$SUP_PID_FILE"
}

stop_desktop_only() {
    ensure_gui_cgroup
    touch "$STOP_FLAG"
    stop_supervisor

    if [ -x /opt/darling/bin/darling ] && pgrep -u droid -x darlingserver >/dev/null 2>&1; then
        timeout 2 setpriv --reuid=1000 --regid=100 --init-groups env -i \
            HOME=/home/droid USER=droid LOGNAME=droid DARLING_NONROOT=1 \
            PATH=/opt/darling/bin:/usr/local/bin:/usr/bin:/bin \
            /opt/darling/bin/darling shutdown >/dev/null 2>&1 || true
    fi

    stop_plasmashell_before_kwin
    pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
    pkill -u droid -x plasma_session >/dev/null 2>&1 || true
    pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1 || true
    pkill -u droid -x startplasma-x11 >/dev/null 2>&1 || true
    pkill -u droid -x kwin_x11 >/dev/null 2>&1 || true
    pkill -u droid -x Xwayland >/dev/null 2>&1 || true
    pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
    pkill -u droid -x plasma_waitforname >/dev/null 2>&1 || true
    pkill -u droid -x kglobalacceld >/dev/null 2>&1 || true
    pkill -u droid -x ksecretd >/dev/null 2>&1 || true
    pkill -u droid -x kioworker >/dev/null 2>&1 || true
    pkill -u droid -x kwalletd6 >/dev/null 2>&1 || true
    pkill -u droid -x kded6 >/dev/null 2>&1 || true
    pkill -u droid -x ksmserver >/dev/null 2>&1 || true
    pkill -u droid -x org_kde_powerdevil >/dev/null 2>&1 || true
    pkill -u droid -x kaccess >/dev/null 2>&1 || true
    pkill -u droid -x kdeconnectd >/dev/null 2>&1 || true
    pkill -u droid -x kactivitymanagerd >/dev/null 2>&1 || true
    pkill -u droid -x gmenudbusmenuproxy >/dev/null 2>&1 || true
    pkill -u droid -x xembedsniproxy >/dev/null 2>&1 || true
    pkill -u droid -x xsettingsd >/dev/null 2>&1 || true
    pkill -u droid -x obexd >/dev/null 2>&1 || true
    pkill -u droid -f "xdg-desktop-portal" >/dev/null 2>&1 || true
    pkill -u droid -f "xdg-permission-store" >/dev/null 2>&1 || true
    pkill -u droid -f "at-spi" >/dev/null 2>&1 || true
    pkill -u droid -x dconf-service >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/mojito-pw-bridge" >/dev/null 2>&1 || true
    pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
    pkill -u droid -x wireplumber >/dev/null 2>&1 || true
    pkill -u droid -x pipewire >/dev/null 2>&1 || true
    pkill -u droid -x pulseaudio >/dev/null 2>&1 || true
    pkill -x Xtigervnc >/dev/null 2>&1 || true
    pkill -f "/usr/local/bin/mojito-input-mux" >/dev/null 2>&1 || true
    pkill -u droid -f "dbus-daemon --session" >/dev/null 2>&1 || true
    sleep 0.5
    pkill -KILL -u droid -x drkonqi >/dev/null 2>&1 || true
    pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
    pkill -KILL -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1 || true
    run_as_droid sh -c 'rm -f /tmp/xdg-runtime-droid/wayland-* /tmp/xdg-runtime-droid/bus /tmp/xdg-runtime-droid/mojito-kwin-kgsl.active' 2>/dev/null || true
    rm -f /run/mojito-hwc/display.sock /run/mojito-hwc/input.sock /run/mojito-hwc/audio.sock \
          /tmp/.X11-unix/X0 /tmp/.X0-lock /tmp/.X1-lock /tmp/.X11-unix/X1 /tmp/pulse-socket
}

stop_desktop_session() {
    stop_desktop_only
    pkill -f "/usr/local/bin/mojito-dbus-bridge" >/dev/null 2>&1 || true
    pkill -x ttyd >/dev/null 2>&1 || true
    pkill -x upowerd >/dev/null 2>&1 || true
    pkill -x udisksd >/dev/null 2>&1 || true
    pkill -x ModemManager >/dev/null 2>&1 || true
    pkill -x polkitd >/dev/null 2>&1 || true
    pkill -f "dbus-daemon --system" >/dev/null 2>&1 || true
    sleep 0.4
    pkill -KILL -f "/usr/local/bin/mojito-dbus-bridge" >/dev/null 2>&1 || true
    pkill -KILL -f "dbus-daemon --system" >/dev/null 2>&1 || true
    pkill -KILL -x ttyd >/dev/null 2>&1 || true
    rm -f /run/dbus/pid /run/dbus/system_bus_socket /tmp/mojito-ttyd.pid /tmp/mojito-dbus-bridge.pid 2>/dev/null || true
    set_mojito_core_ctl 1
    sync 2>/dev/null || true
}

start_desktop_session() {
    rm -f "$STOP_FLAG"
    unset DISPLAY WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE PULSE_SERVER
    init_common_dirs_and_configs
    install_desktop_tools
    ensure_system_services

    if [ "$MOJITO_DESKTOP_BACKEND" = "x11-vnc" ]; then
        stop_plasmashell_before_kwin
        pkill -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1 || true
        pkill -f "/usr/local/bin/mojito-input-mux" >/dev/null 2>&1 || true
        pkill -f "/usr/local/bin/mojito-pw-bridge" >/dev/null 2>&1 || true
        pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
        pkill -u droid -x wireplumber >/dev/null 2>&1 || true
        pkill -u droid -x pipewire >/dev/null 2>&1 || true
        pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
        pkill -u droid -x plasma_session >/dev/null 2>&1 || true
        pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
        pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
        rm -f /run/mojito-hwc/display.sock /run/mojito-hwc/input.sock /run/mojito-hwc/audio.sock /usr/local/bin/kwin_wayland /usr/local/bin/ksmserver /usr/local/bin/xrdb /usr/local/bin/kcminit_startup /usr/local/bin/mojito-fcitx5

        run_as_droid sh -c '
            mkdir -p /home/droid/.config/pulse
            if [ -f /home/droid/.config/pulse/client.conf.x11-vnc ]; then
                cp /home/droid/.config/pulse/client.conf.x11-vnc /home/droid/.config/pulse/client.conf
            else
                printf "autospawn = no\ndefault-server = unix:/tmp/pulse-socket\n" > /home/droid/.config/pulse/client.conf
            fi
        ' 2>/dev/null || true

        export DISPLAY=":1"
        unset WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE
        export PULSE_SERVER="unix:/tmp/pulse-socket"

        if ! pgrep -x Xtigervnc >/dev/null 2>&1; then
            rm -f /tmp/.X1-lock /tmp/.X11-unix/X1 /tmp/xtigervnc.log
            setsid setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                /bin/sh -c 'exec Xtigervnc :1 -rfbport 5900 -geometry 2286x1524 -depth 24 -dpi 144 \
                    -SecurityTypes None -localhost yes -AlwaysShared \
                    -AcceptSetDesktopSize=1 -AcceptCutText=1 -SendCutText=1 \
                    -dpms -s 0 -ac -nolisten tcp >/tmp/xtigervnc.log 2>&1' \
                </dev/null >/dev/null 2>&1 &
            _i=0
            while [ "$_i" -lt 30 ]; do
                if grep -q ":170C " /proc/net/tcp /proc/net/tcp6 2>/dev/null && DISPLAY=:1 xdpyinfo >/dev/null 2>&1; then
                    break
                fi
                _i=$((_i + 1))
                sleep 0.2
            done
        fi

        if ! pgrep -u droid -x pulseaudio >/dev/null 2>&1; then
            rm -f /tmp/pulse-socket /tmp/pulseaudio-start.log
            setsid setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                /bin/sh -c 'exec pulseaudio --daemonize=yes --exit-idle-time=-1 -n \
                    -F /home/droid/.config/pulse/default.pa \
                    --log-target=file:/tmp/pulseaudio.log >/tmp/pulseaudio-start.log 2>&1' \
                </dev/null >/dev/null 2>&1 || true
        fi

        if ! pgrep -u droid -x plasmashell >/dev/null 2>&1 && ! pgrep -u droid -x startplasma-x11 >/dev/null 2>&1; then
            rm -f /tmp/plasma-session.log
            setsid setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid SHELL=/bin/bash LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp DISPLAY=:1 XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                XDG_SESSION_TYPE=x11 XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
                KDE_DEBUG=1 \
                QT_QPA_PLATFORM=xcb GDK_BACKEND=x11 \
                GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx XMODIFIERS=@im=fcitx SDL_IM_MODULE=fcitx \
                PULSE_SERVER=unix:/tmp/pulse-socket \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                /bin/bash -c "exec >/tmp/plasma-session.log 2>&1; cd /home/droid 2>/dev/null || true; umask 0002; if [ -f /etc/mojito-turnip-a830.enabled ] && [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then export VK_ICD_FILENAMES=/etc/vulkan/icd.d/freedreno_kgsl_icd.json MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_KOPPER_DRI2=1; else unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER LIBGL_KOPPER_DRI2; export LIBGL_ALWAYS_SOFTWARE=1 MOJITO_HWC_NO_DRM=1 QSG_RHI_BACKEND=opengl; fi; fcitx5 -d -r >/tmp/fcitx5.log 2>&1; exec startplasma-x11" \
                </dev/null >/dev/null 2>&1 &
        fi
    else
        if pgrep -x Xtigervnc >/dev/null 2>&1 || pgrep -u droid -x pulseaudio >/dev/null 2>&1 || pgrep -u droid -x startplasma-x11 >/dev/null 2>&1; then
            pkill -x Xtigervnc >/dev/null 2>&1 || true
            pkill -u droid -x pulseaudio >/dev/null 2>&1 || true
            pkill -u droid -x startplasma-x11 >/dev/null 2>&1 || true
            pkill -u droid -x kwin_x11 >/dev/null 2>&1 || true
            pkill -u droid -x plasmashell >/dev/null 2>&1 || true
            rm -f /tmp/.X1-lock /tmp/.X11-unix/X1 /tmp/pulse-socket
        fi

        ensure_wayland_runtime_deps
        write_kwin_wrapper

        if [ -x /usr/local/bin/kwin_wayland_mojito ] && ! pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1; then
            launch_wayland_session
        fi
        chmod a=rw /run/mojito-hwc/display.sock /run/mojito-hwc/input.sock /run/mojito-hwc/audio.sock 2>/dev/null || true

        # Wait briefly for plasmashell on initial boot/restart and warm-open kdewallet
        _w=0
        while [ "$_w" -lt 40 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
            _w=$((_w + 1))
            sleep 0.2
        done
        warm_open_kwallet

        if ! pgrep -u 0 -fx "$SUPERVISOR_CMD" >/dev/null 2>&1; then
            setsid /usr/local/bin/start-mojito-gui.sh --supervisor </dev/null >>/tmp/mojito-desktop-supervisor.log 2>&1 &
        fi
    fi
}

# dash defers a trap until a foreground sleep exits. A shell wait is
# interruptible, so an idle supervisor can stop without waiting 30 seconds.
supervisor_pause() {
    sleep "$1" &
    _sleep_pid=$!
    wait "$_sleep_pid"
    _sleep_pid=
}

supervisor_exit() {
    trap '' INT TERM HUP
    if [ -n "$_sleep_pid" ]; then
        kill -TERM "$_sleep_pid" 2>/dev/null || true
        wait "$_sleep_pid" 2>/dev/null || true
    fi
    rm -f "$SUP_PID_FILE"
    exit 0
}

supervisor_kwin_endpoint() {
    # The Android viewer listener can lose its pathname while existing
    # viewer and Wayland connections are still healthy. KWin renews the
    # listener in place. Retain a live session and check its GUI thread.
    [ -S /run/mojito-hwc/display.sock ] || droid_has_sock /tmp/xdg-runtime-droid/wayland-0
}

run_supervisor() {
    # Automatic recovery gets software Qt Quick for the rest of this session.
    # The next explicit start retries normal graphics without persisting a flag.
    [ "$MOJITO_DESKTOP_BACKEND" = "x11-vnc" ] && exit 0
    _old=$(pgrep -o -u 0 -fx "$SUPERVISOR_CMD" 2>/dev/null || true)
    if [ -n "$_old" ] && [ "$_old" != "$$" ]; then
        exit 0
    fi
    _sleep_pid=
    echo "$$" > "$SUP_PID_FILE"
    trap supervisor_exit INT TERM HUP

    _fail_streak=0
    _kw_pid=""
    _kw_seen_pid=""
    _pl_pid=""
    _pl_seen_pid=""
    while [ ! -f "$STOP_FLAG" ]; do
        if is_gui_cgroup_frozen; then
            supervisor_pause 30
            continue
        fi

        _had_drkonqi=0
        if pgrep -u droid -x drkonqi >/dev/null 2>&1; then
            _had_drkonqi=1
            pkill -KILL -u droid -x drkonqi >/dev/null 2>&1 || true
        fi

        _kw_alive=0
        if [ -n "$_kw_pid" ] && kill -0 "$_kw_pid" 2>/dev/null && supervisor_kwin_endpoint; then
            _kw_alive=1
        else
            _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
            if [ -n "$_kw_pid" ] && supervisor_kwin_endpoint; then
                _kw_alive=1
            fi
        fi

        if [ "$_kw_alive" -eq 0 ] && [ -x /usr/local/bin/kwin_wayland_mojito ]; then
            supervisor_pause 1
            [ -f "$STOP_FLAG" ] && break
            is_gui_cgroup_frozen && { supervisor_pause 15; continue; }
            _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
            if [ -z "$_kw_pid" ] || ! supervisor_kwin_endpoint; then
                printf '%s supervisor: kwin_wayland_mojito down, relaunching Wayland session\n' "$(date '+%F %T' 2>/dev/null || true)"
                ensure_system_services 0
                ensure_wayland_runtime_deps recovery
                launch_wayland_session recovery
                _w=0
                while [ "$_w" -lt 30 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
                    _w=$((_w + 1))
                    supervisor_pause 0.2
                done
                warm_open_kwallet
                _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
                _kw_seen_pid=""
                _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                _pl_seen_pid=""
                _fail_streak=$((_fail_streak + 1))
                [ "$_fail_streak" -gt 4 ] && supervisor_pause 10
                continue
            fi
        elif [ "$_kw_alive" -eq 1 ] && [ -x /usr/local/bin/kwin_wayland_mojito ]; then
            # Active KWin D-Bus liveness watchdog: catches KWin hung/paused inside a crash handler
            # even when kill -0 and display.sock still return true.
            if { [ "$_had_drkonqi" -eq 1 ] || [ "$_kw_pid" = "$_kw_seen_pid" ] ||
                    [ ! -S /run/mojito-hwc/display.sock ]; } && droid_has_sock /tmp/xdg-runtime-droid/bus; then
                if ! ping_session_dbus_service org.kde.KWin /KWin; then
                    if ! is_gui_cgroup_frozen && [ ! -f "$STOP_FLAG" ]; then
                        supervisor_pause 5
                        [ -f "$STOP_FLAG" ] && break
                        is_gui_cgroup_frozen && { supervisor_pause 15; continue; }
                        pkill -KILL -u droid -x drkonqi >/dev/null 2>&1 || true
                        _kw_cur=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
                        # A replacement during the grace period has not
                        # failed either check. Never inherit an old timeout.
                        [ "$_kw_cur" = "$_kw_pid" ] || { _kw_pid=; _kw_seen_pid=; continue; }
                        if ! ping_session_dbus_service org.kde.KWin /KWin && ! is_gui_cgroup_frozen &&
                                [ ! -f "$STOP_FLAG" ] && kill -0 "$_kw_cur" 2>/dev/null; then
                            printf '%s supervisor: kwin_wayland_mojito pid=%s unresponsive on DBus (drkonqi=%s), force-relaunching Wayland session\n' \
                                "$(date '+%F %T' 2>/dev/null || true)" "${_kw_cur:-$_kw_pid}" "$_had_drkonqi"
                            stop_plasmashell_before_kwin
                            kill -KILL "$_kw_cur" >/dev/null 2>&1 || true
                            supervisor_pause 0.3
                            ensure_system_services 0
                            ensure_wayland_runtime_deps recovery
                            launch_wayland_session recovery
                            _w=0
                            while [ "$_w" -lt 30 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
                                _w=$((_w + 1))
                                supervisor_pause 0.2
                            done
                            warm_open_kwallet
                            _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
                            _kw_seen_pid=""
                            _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                            _pl_seen_pid=""
                            _fail_streak=$((_fail_streak + 1))
                            [ "$_fail_streak" -gt 4 ] && supervisor_pause 10
                            continue
                        fi
                    fi
                fi
            fi
            _kw_seen_pid="$_kw_pid"
        fi

        _pl_alive=0
        if [ -n "$_pl_pid" ] && kill -0 "$_pl_pid" 2>/dev/null; then
            _pl_alive=1
        else
            _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
            [ -n "$_pl_pid" ] && _pl_alive=1
        fi

        if [ "$_kw_alive" -eq 1 ] && droid_has_sock /tmp/xdg-runtime-droid/wayland-0; then
            if [ "$_pl_alive" -eq 0 ]; then
                supervisor_pause 2
                [ -f "$STOP_FLAG" ] && break
                is_gui_cgroup_frozen && { supervisor_pause 15; continue; }
                _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                if [ -z "$_pl_pid" ] && [ -n "$_kw_pid" ] && kill -0 "$_kw_pid" 2>/dev/null; then
                    printf '%s supervisor: plasmashell down, respawning\n' "$(date '+%F %T' 2>/dev/null || true)"
                    launch_plasmashell_only recovery
                    _pl_seen_pid=""
                    _fail_streak=$((_fail_streak + 1))
                    [ "$_fail_streak" -gt 4 ] && supervisor_pause 10
                    continue
                fi
            else
                if [ "$_pl_pid" = "$_pl_seen_pid" ] && droid_has_sock /tmp/xdg-runtime-droid/bus; then
                    if ! ping_session_dbus_service org.kde.plasmashell /PlasmaShell; then
                        if ! is_gui_cgroup_frozen && [ ! -f "$STOP_FLAG" ]; then
                            supervisor_pause 5
                            [ -f "$STOP_FLAG" ] && break
                            is_gui_cgroup_frozen && { supervisor_pause 15; continue; }
                            _pl_cur=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                            if [ -n "$_pl_cur" ] && [ "$_pl_cur" = "$_pl_pid" ] && \
                               kill -0 "$_kw_pid" 2>/dev/null && \
                               ! ping_session_dbus_service org.kde.plasmashell /PlasmaShell && \
                               ! is_gui_cgroup_frozen && \
                               ping_session_dbus_service org.kde.KWin /KWin; then
                                printf '%s supervisor: plasmashell pid=%s unresponsive on DBus, killing and respawning\n' "$(date '+%F %T' 2>/dev/null || true)" "$_pl_pid"
                                kill -TERM "$_pl_pid" >/dev/null 2>&1 || true
                                supervisor_pause 1
                                kill -0 "$_pl_pid" 2>/dev/null && kill -KILL "$_pl_pid" >/dev/null 2>&1 || true
                                supervisor_pause 0.3
                                launch_plasmashell_only recovery
                                _pl_pid=""
                                _pl_seen_pid=""
                                _fail_streak=$((_fail_streak + 1))
                                [ "$_fail_streak" -gt 4 ] && supervisor_pause 10
                                continue
                            fi
                        fi
                    fi
                else
                    _pl_seen_pid="$_pl_pid"
                fi
                _fail_streak=0
            fi
        fi
        supervisor_pause 30
    done
    rm -f "$SUP_PID_FILE"
}

print_status() {
    _kw=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" 2>/dev/null | head -n 1 || true)
    _pl=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
    _fc=$(pgrep -u droid -x fcitx5 2>/dev/null | head -n 1 || true)
    # An activation babysitter can inherit the daemon's cmdline and socket.
    # Even across PID wraparound the parent is older than the helper.
    _sb=$(pgrep -o -u droid -f "dbus-daemon --session" 2>/dev/null || true)
    _pw=$(pgrep -u droid -x pipewire 2>/dev/null | head -n 1 || true)
    _db=$(pgrep -f "/usr/local/bin/mojito-dbus-bridge" 2>/dev/null | head -n 1 || true)
    _im=$(pgrep -f "/usr/local/bin/mojito-input-mux" 2>/dev/null | head -n 1 || true)
    _sup=$(pgrep -o -u 0 -fx "$SUPERVISOR_CMD" 2>/dev/null || true)
    _run=0
    [ -n "$_kw" ] && [ -n "$_pl" ] && [ -S /run/mojito-hwc/display.sock ] && _run=1
    _stopped=0
    [ -f "$STOP_FLAG" ] && _stopped=1
    _frozen=0
    is_gui_cgroup_frozen && _frozen=1
    if [ "$JSON_OUT" -eq 1 ]; then
        printf '{"running":%s,"stopped":%s,"frozen":%s,"backend":"%s","kwin_pid":%s,"plasmashell_pid":%s,"fcitx5_pid":%s,"session_dbus_pid":%s,"pipewire_pid":%s,"dbus_bridge_pid":%s,"input_mux_pid":%s,"supervisor_pid":%s,"display_sock":%s,"input_sock":%s,"session_bus":%s}\n' \
            "$([ "$_run" -eq 1 ] && echo true || echo false)" \
            "$([ "$_stopped" -eq 1 ] && echo true || echo false)" \
            "$([ "$_frozen" -eq 1 ] && echo true || echo false)" \
            "$MOJITO_DESKTOP_BACKEND" \
            "${_kw:-0}" "${_pl:-0}" "${_fc:-0}" "${_sb:-0}" "${_pw:-0}" "${_db:-0}" "${_im:-0}" "${_sup:-0}" \
            "$([ -S /run/mojito-hwc/display.sock ] && echo true || echo false)" \
            "$([ -S /run/mojito-hwc/input.sock ] && echo true || echo false)" \
            "$(droid_has_sock /tmp/xdg-runtime-droid/bus && echo true || echo false)"
        return 0
    else
        echo "backend=$MOJITO_DESKTOP_BACKEND running=$_run stopped=$_stopped frozen=$_frozen kwin=$_kw plasma=$_pl fcitx5=$_fc dbus_session=$_sb pipewire=$_pw dbus_bridge=$_db input_mux=$_im supervisor=$_sup"
    fi
    [ "$_run" -eq 1 ]
}

case "$ACTION" in
    start)
        start_desktop_session
        ;;
    restart)
        stop_desktop_only
        start_desktop_session
        ;;
    stop|stop-inner)
        stop_desktop_session
        ;;
    restart-plasma)
        ensure_gui_cgroup
        init_common_dirs_and_configs
        pkill -u droid -x plasmashell >/dev/null 2>&1 || true
        sleep 0.5
        pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
        sleep 0.2
        if droid_has_sock /tmp/xdg-runtime-droid/wayland-0 && pgrep -u droid -f "/usr/local/bin/kwin_wayland_mojito" >/dev/null 2>&1; then
            launch_plasmashell_only
            _w=0
            while [ "$_w" -lt 40 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
                _w=$((_w + 1))
                sleep 0.2
            done
        else
            start_desktop_session
        fi
        ;;
    supervisor)
        run_supervisor
        ;;
    status)
        print_status
        ;;
esac
