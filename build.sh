#!/usr/bin/env bash
# Build djagent for the DJI Cellular Dongle (Quectel QDC507: MDM9607, Cortex-A7,
# Linux 3.18, glibc 2.22, armel soft-float ABI, /lib/ld-linux.so.3).
#
# Usage:
#   ./build.sh [djagent|qmicli|djagent-mock|host-mock|all]   (default: djagent)
#
#   djagent       the real program for the dongle            -> out/djagent
#   qmicli        QMI debug tool for the dongle              -> out/qmicli
#   djagent-mock  fake-data backend for the dongle           -> out/djagent-mock
#   host-mock     fake-data backend for this computer (UI dev, uses cc) -> out/host-mock
#
# Cross builds need zig (tested with 0.17.1, https://ziglang.org/download/).
# Set ZIG=/path/to/zig if it is not on PATH. Outputs are checked with
# llvm-readelf/readelf when one is available.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"
ZIG="${ZIG:-zig}"
GLIBC="${GLIBC:-2.22}"
MCPU="${MCPU:-cortex_a7}"
OPT="${OPT:--Os}"
TARGET="arm-linux-gnueabi.${GLIBC}"
INTERP="/lib/ld-linux.so.3"

SRC_djagent="http_main.c sbuf.c jparse.c backend_qmi.c qmi_link.c pdu.c store.c push.c"
SRC_qmicli="tool_qmicli.c backend_qmi.c qmi_link.c pdu.c store.c sbuf.c"
SRC_mock="http_main.c sbuf.c jparse.c backend_mock.c push.c"

log() { printf '[build] %s\n' "$*" >&2; }
die() { printf '[build] ERROR: %s\n' "$*" >&2; exit 1; }

srcs() { local s; for s in $1; do printf 'src/%s ' "$s"; done; }

embed() { python3 -I tools/embed.py web src/gen; }

pick_readelf() {
    local c
    for c in llvm-readelf readelf llvm-readelf-18 llvm-readelf-17 llvm-readelf-16 llvm-readelf-15 llvm-readelf-14 llvm-readelf-13; do
        command -v "$c" >/dev/null 2>&1 && { echo "$c"; return; }
    done
}

verify() {
    local bin="$1" re
    re="$(pick_readelf)"
    if [[ -z "$re" ]]; then log "no readelf found, skipping ABI checks for $bin"; return; fi
    local hdr flags maxver
    hdr="$($re -h "$bin")"
    grep -q 'Machine:.*ARM' <<<"$hdr" || die "$bin: not ARM"
    # e_flags: EF_ARM_EABIMASK (0xff000000) must be EABI5; EF_ARM_ABI_FLOAT_HARD (0x400) clear
    flags="$(sed -nE 's/.*Flags:[[:space:]]*(0x[0-9a-fA-F]+).*/\1/p' <<<"$hdr")"
    [[ -n "$flags" ]] || die "$bin: cannot parse e_flags"
    (( (flags & 0xff000000) == 0x05000000 )) || die "$bin: not EABI5 (e_flags=$flags)"
    (( (flags & 0x400) == 0 )) || die "$bin: hard-float ABI (e_flags=$flags)"
    $re -l "$bin" | grep -q "interpreter: ${INTERP}\]" || die "$bin: interpreter is not ${INTERP}"
    if $re -A "$bin" | grep -q 'Tag_ABI_VFP_args'; then die "$bin: uses VFP register arguments (armhf)"; fi
    maxver="$($re -V "$bin" | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' | sed 's/GLIBC_//' | sort -uV | tail -1)"
    if [[ -n "$maxver" ]] && [[ "$(printf '%s\n%s\n' "$maxver" "$GLIBC" | sort -V | tail -1)" != "$GLIBC" ]]; then
        die "$bin: needs GLIBC_$maxver > $GLIBC"
    fi
    log "verified $bin: ARM EABI5 soft-float, interp ${INTERP}, max GLIBC_${maxver:-none} <= ${GLIBC}"
}

cross() {
    local name="$1" list="$2"
    command -v "$ZIG" >/dev/null 2>&1 || die "zig not found; install zig 0.17.x or set ZIG=/path/to/zig"
    mkdir -p out
    export ZIG_GLOBAL_CACHE_DIR="${ZIG_GLOBAL_CACHE_DIR:-$ROOT/.zig-cache/global}"
    export ZIG_LOCAL_CACHE_DIR="${ZIG_LOCAL_CACHE_DIR:-$ROOT/.zig-cache/local}"
    # -z lazy is required: zig/lld link with BIND_NOW by default, and on the
    # dongle's glibc 2.22 ld.so a BIND_NOW executable that references libc data
    # symbols (stderr, optarg) crashes before main (exit 139).
    # shellcheck disable=SC2046
    "$ZIG" cc -target "$TARGET" -mcpu="$MCPU" "$OPT" -g0 -std=gnu11 -Wall -Wextra \
        -ffunction-sections -fdata-sections -Isrc $(srcs "$list") -o "out/$name" \
        -Wl,--gc-sections -Wl,--build-id=none -Wl,-z,lazy -s -ldl -lpthread
    verify "out/$name"
    ls -l "out/$name" >&2
}

host_mock() {
    mkdir -p out
    # shellcheck disable=SC2046
    "${CC:-/usr/bin/cc}" -std=gnu11 -Wall -Wextra -O1 -Isrc $(srcs "$SRC_mock") -o out/host-mock
    log "built out/host-mock; run: DJAGENT_CURL=tests/fake_curl.sh out/host-mock -l 127.0.0.1:8088 -d /tmp/djagent-mock-data"
}

target="${1:-djagent}"
embed
case "$target" in
    djagent)      cross djagent "$SRC_djagent" ;;
    qmicli)       cross qmicli "$SRC_qmicli" ;;
    djagent-mock) cross djagent-mock "$SRC_mock" ;;
    host-mock)    host_mock ;;
    all)          cross djagent "$SRC_djagent"; cross qmicli "$SRC_qmicli"; cross djagent-mock "$SRC_mock" ;;
    *) die "unknown target: $target" ;;
esac
