#!/usr/bin/env bash
# Install or update djagent on a DJI Cellular Dongle over adb.
#
# Usage: deploy/install.sh [path/to/djagent]          (default: out/djagent)
#   ADB="adb -s <serial>" or ADB="adb -t <transport_id>" picks the device when
#   more than one is attached (the dongle shows up as "(no serial number)").
#
# What it changes on the dongle:
#   /data/djagent/{djagent,run.sh,djagent.init}    program + supervisor (data partition)
#   /etc/init.d/djagent, /etc/rc5.d/S99djagent     boot hook, written once; the read-only
#                                                  root filesystem is remounted rw just for
#                                                  that and remounted ro right after
# Undo with deploy/uninstall.sh.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
read -r -a ADB <<< "${ADB:-adb}"
BIN="${1:-out/djagent}"
[[ -f "$BIN" ]] || { echo "no binary at $BIN (run ./build.sh first or download a release)" >&2; exit 1; }

sh_() { "${ADB[@]}" shell "$@"; }

[[ "$(sh_ id -u | tr -d '\r')" == 0 ]] || { echo "adb shell is not root on this device; is this the dongle?" >&2; exit 1; }
sh_ 'test -d /sys/class/android_usb/android0 && test -x /usr/bin/curl' >/dev/null || echo "warning: this does not look like a QDC507 dongle" >&2

sh_ 'mkdir -p /data/djagent/data'
"${ADB[@]}" push "$BIN" /data/djagent/djagent.new >/dev/null
"${ADB[@]}" push deploy/run.sh /data/djagent/run.sh >/dev/null
"${ADB[@]}" push deploy/djagent.init /data/djagent/djagent.init >/dev/null
sh_ 'cd /data/djagent && chmod 755 djagent.new run.sh djagent.init &&
     { [ ! -f djagent ] || cp -p djagent djagent.prev; } && mv djagent.new djagent'

if ! sh_ 'test -x /etc/init.d/djagent && test -L /etc/rc5.d/S99djagent'; then
    echo "adding the boot hook (remounting / read-write for a moment)"
    sh_ 'set -e; mount -o remount,rw /;
         cp /data/djagent/djagent.init /etc/init.d/djagent; chmod 755 /etc/init.d/djagent;
         ln -sfn ../init.d/djagent /etc/rc5.d/S99djagent; sync; mount -o remount,ro /'
fi

sh_ '/etc/init.d/djagent restart; sleep 3; /data/djagent/run.sh status'
sh_ 'curl -s -m 5 -o /dev/null -w "web console: HTTP %{http_code} at http://192.168.225.1/\n" http://192.168.225.1/' ||
    echo "web console not answering yet; see /tmp/djagent.log on the dongle" >&2
