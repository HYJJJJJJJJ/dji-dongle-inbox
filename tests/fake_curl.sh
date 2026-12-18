#!/bin/sh
# fake_curl.sh — stands in for /usr/bin/curl in tests (DJAGENT_CURL=tests/fake_curl.sh).
# Appends its arguments and stdin to $FAKE_CURL_LOG, then answers the way curl
# with -w '\n%{http_code}' would against bark-server:
#   FAKE_CURL_MODE=ok (default)  {"code":200,"message":"success",...} + HTTP 200
#   FAKE_CURL_MODE=bad           HTTP 400, bad device key (bark-server's real wording)
#   FAKE_CURL_MODE=5xx           HTTP 503
#   FAKE_CURL_MODE=net           exit 6, "Could not resolve host"
#   FAKE_CURL_MODE=hang          never answers (sleeps 60 s)
#   FAKE_CURL_MODE=slow:N        answers like "ok" after N seconds
# Never touches the network.
log=${FAKE_CURL_LOG:-/dev/null}
body=$(cat)
{
    printf 'ARGS:'
    for a in "$@"; do printf ' [%s]' "$a"; done
    printf '\nSTDIN: %s\n---\n' "$body"
} >> "$log"
mode=${FAKE_CURL_MODE:-ok}
case "$mode" in
    ok)     printf '{"code":200,"message":"success","timestamp":1797580000}\n200' ;;
    bad)    printf '{"code":400,"message":"failed to get device token: failed to get [x] device token from database","timestamp":1797580000}\n400' ;;
    5xx)    printf '{"code":500,"message":"push failed: upstream","timestamp":1797580000}\n503' ;;
    net)    echo 'curl: (6) Could not resolve host: api.day.app' >&2; exit 6 ;;
    hang)   exec sleep 60 ;;
    slow:*) sleep "${mode#slow:}"; printf '{"code":200,"message":"success","timestamp":1797580000}\n200' ;;
    *)      echo "fake_curl: unknown FAKE_CURL_MODE=$mode" >&2; exit 2 ;;
esac
