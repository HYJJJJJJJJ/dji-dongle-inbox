#!/usr/bin/env bash
# Run the host-side test suites (C unit tests under ASan/UBSan, JS logic tests,
# and a browser-less UI test against host-mock). No dongle needed.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
CC="${CC:-/usr/bin/cc}"
W="$(mktemp -d "${TMPDIR:-/tmp}/djagent-tests.XXXXXX")"
trap 'kill "${MOCK:-}" 2>/dev/null || true' EXIT
F=(-std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -Isrc)
python3 -I tools/embed.py web src/gen

run() { printf '== %s\n' "$1"; shift; "$@" 2>&1 | grep -E 'passed|fails=|^FAIL|PASS ' | tail -3; }

"$CC" "${F[@]}" tests/test_pdu.c src/pdu.c -o "$W/test_pdu"
run pdu "$W/test_pdu"
"$CC" "${F[@]}" tests/test_store.c src/store.c src/sbuf.c -o "$W/test_store"
run store "$W/test_store" "$W"
"$CC" "${F[@]}" tests/test_backend.c src/backend_qmi.c src/pdu.c src/store.c src/sbuf.c -o "$W/test_backend"
run backend "$W/test_backend" "$W"
"$CC" "${F[@]}" tests/test_push.c src/push.c src/jparse.c src/sbuf.c -o "$W/test_push"
run push "$W/test_push" "$W"
"$CC" "${F[@]}" tests/t_jparse.c src/jparse.c src/sbuf.c -o "$W/t_jparse"
run jparse "$W/t_jparse"

if command -v node >/dev/null 2>&1; then
    node --check web/app.js
    run app.js node tests/t_app.js
    "$CC" -std=gnu11 -O1 -Isrc src/http_main.c src/sbuf.c src/jparse.c src/backend_mock.c src/push.c -o "$W/host-mock"
    DJAGENT_CURL=tests/fake_curl.sh FAKE_CURL_LOG="$W/curl.log" "$W/host-mock" -l 127.0.0.1:18088 -d "$W/mock-data" 2>"$W/mock.log" &
    MOCK=$!
    sleep 1
    run "ui (wide)" node --experimental-eventsource tests/t_dom.js http://127.0.0.1:18088 wide
    run "ui (narrow)" node --experimental-eventsource tests/t_dom.js http://127.0.0.1:18088 narrow
else
    echo "node not found: skipping JS tests"
fi
echo "work dir: $W"
