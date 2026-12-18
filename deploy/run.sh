#!/bin/sh
# /data/djagent/run.sh {start|stop|status|supervise}
# Keeps djagent running (restart 10 s after any exit) and caps its tmpfs log.
D=/data/djagent
BIN=$D/djagent
PIDF=/var/run/djagent-supervisor.pid
LOG=/tmp/djagent.log
LOG_MAX=262144

agent_pids() {
    for _ap in $(pidof djagent 2>/dev/null); do
        [ "$(readlink "/proc/$_ap/exe" 2>/dev/null)" = "$BIN" ] && echo "$_ap"
    done
}

sup_running() {
    [ -s "$PIDF" ] || return 1
    _sp=$(cat "$PIDF" 2>/dev/null)
    case "$_sp" in ''|*[!0-9]*) return 1;; esac
    [ -d "/proc/$_sp" ] && tr '\000' ' ' < "/proc/$_sp/cmdline" 2>/dev/null | grep -q 'run.sh supervise'
}

case "$1" in
start)
    sup_running && exit 0
    [ -f "$D/disabled" ] && { echo "djagent disabled ($D/disabled)"; exit 0; }
    setsid "$D/run.sh" supervise </dev/null >/dev/null 2>&1 &
    sleep 1
    sup_running
    ;;
stop)
    if sup_running; then
        sp=$(cat "$PIDF"); kill -TERM "$sp" 2>/dev/null
        n=0; while [ -d "/proc/$sp" ] && [ $n -lt 50 ]; do sleep 0.1; n=$((n+1)); done
    fi
    rm -f "$PIDF"
    p=$(agent_pids); [ -n "$p" ] && kill -TERM $p 2>/dev/null
    n=0; while [ -n "$(agent_pids)" ] && [ $n -lt 30 ]; do sleep 0.1; n=$((n+1)); done
    p=$(agent_pids); [ -n "$p" ] && kill -KILL $p 2>/dev/null
    exit 0
    ;;
status)
    p=$(agent_pids)
    if sup_running && [ -n "$p" ]; then echo "running (pid $p)"; exit 0; fi
    echo "not running"; exit 1
    ;;
supervise)
    echo $$ > "$PIDF"
    child=
    # remove the pid file only if it is still ours (a restart may already have
    # started the next supervisor); sleeps run as "sleep & wait" so TERM is
    # handled at once instead of after the current sleep.
    trap '[ -n "$child" ] && kill -TERM "$child" 2>/dev/null; [ "$(cat "$PIDF" 2>/dev/null)" = "$$" ] && rm -f "$PIDF"; exit 0' TERM INT
    export DJAGENT_PRUNE_ME=1
    while :; do
        if [ -f "$LOG" ] && [ "$(wc -c < "$LOG")" -gt $LOG_MAX ]; then
            tail -c 65536 "$LOG" > "$LOG.1"; : > "$LOG"
        fi
        echo "$(date '+%F %T') supervisor: starting djagent" >> "$LOG"
        "$BIN" -l 192.168.225.1:80 -d "$D/data" >> "$LOG" 2>&1 &
        child=$!
        # cap the log while djagent runs (it appends with O_APPEND, so truncation is safe)
        while [ -d "/proc/$child" ]; do
            sleep 5 & wait $!
            if [ "$(wc -c < "$LOG")" -gt $LOG_MAX ]; then
                tail -c 65536 "$LOG" > "$LOG.1"; : > "$LOG"
            fi
        done
        wait $child; rc=$?
        echo "$(date '+%F %T') supervisor: djagent exited rc=$rc, restarting in 10 s" >> "$LOG"
        sleep 10 & wait $!
    done
    ;;
*) echo "usage: $0 {start|stop|status}" >&2; exit 64 ;;
esac
