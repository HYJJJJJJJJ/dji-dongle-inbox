#!/usr/bin/env bash
# Remove djagent from a DJI Cellular Dongle over adb.
# Usage: deploy/uninstall.sh [--purge]    (--purge also deletes stored SMS/calls and push settings)
#   ADB="adb -s <serial>" / ADB="adb -t <id>" as for install.sh.
set -euo pipefail
read -r -a ADB <<< "${ADB:-adb}"
sh_() { "${ADB[@]}" shell "$@"; }
sh_ 'test -x /data/djagent/run.sh && /data/djagent/run.sh stop; true'
sh_ 'if [ -e /etc/init.d/djagent ] || [ -L /etc/rc5.d/S99djagent ]; then
         set -e; mount -o remount,rw /; rm -f /etc/rc5.d/S99djagent /etc/init.d/djagent; sync; mount -o remount,ro /;
     fi'
if [[ "${1:-}" == "--purge" ]]; then
    sh_ 'rm -rf /data/djagent'
    echo "removed djagent and its data"
else
    sh_ 'rm -f /data/djagent/djagent /data/djagent/djagent.prev /data/djagent/djagent.new /data/djagent/run.sh /data/djagent/djagent.init'
    echo "removed djagent; stored data kept in /data/djagent/data (use --purge to delete it)"
fi
