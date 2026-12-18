#!/bin/sh
# HTTP/SSE smoke test against a running djagent-mock (fake backend, sends no SMS).
# Usage: B=http://192.168.225.1 tests/mock_api_test.sh   (or B=http://127.0.0.1:8088 for host-mock)
B=${B:-http://192.168.225.1}; J='Content-Type: application/json'; T=/tmp/djagent-mock-t
mkdir -p $T
echo "== static (headers + size)"
for f in / /app.js /app.css /icon.png /icon.svg /manifest.webmanifest; do
  curl -s -m 5 -D $T/h -o $T/b $B$f -w "$f %{http_code} %{size_download}B %{time_total}s " ; grep -i -E "^content-(encoding|type)" $T/h | tr -d '\r' | tr '\n' ' '; echo
done
echo "== gzip decode of index via --compressed"; curl -s -m 5 --compressed $B/ | head -c 60; echo
ET=$(curl -s -m 5 -D - -o /dev/null $B/app.js | tr -d '\r' | awk '/^ETag:/{print $2}')
echo "== etag $ET ->"; curl -s -m 5 -o /dev/null -w '%{http_code}\n' -H "If-None-Match: $ET" $B/app.js
echo "== SSE capture 50 s in background"
curl -s -N -m 50 $B/api/events > $T/sse.txt 2>&1 &
sleep 2
echo "== send ok"; printf '{"to":"+8613800138000","body":"模块上测试 \\ud83d\\ude00 ok"}' > $T/send.json
curl -s -m 70 -w " [%{http_code} %{time_total}s]\n" -H "$J" --data-binary @$T/send.json $B/api/sms/send
echo "== send fail"; curl -s -m 70 -w " [%{http_code}]\n" -H "$J" -d '{"to":"10086","body":"fail on module"}' $B/api/sms/send
echo "== delete"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" -d '{"ids":[1,2,99999]}' $B/api/sms/delete
echo "== bad json"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" -d '{"to":' $B/api/sms/send
echo "== lone surrogate"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" -d '{"to":"10086","body":"\ud83d"}' $B/api/sms/send
echo "== bad number"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" -d '{"to":"12ab","body":"x"}' $B/api/sms/send
dd if=/dev/zero bs=1024 count=20 2>/dev/null | tr '\0' 'a' > $T/big.txt
echo "== 20 KB body"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" --data-binary @$T/big.txt $B/api/sms/send
echo "== wrong ctype"; curl -s -m 5 -w " [%{http_code}]\n" -H 'Content-Type: text/plain' -d '{"ids":[1]}' $B/api/sms/delete
echo "== cross-origin"; curl -s -m 5 -w " [%{http_code}]\n" -H "$J" -H 'Origin: http://evil.example' -d '{"ids":[1]}' $B/api/sms/delete
echo "== rebinding host"; curl -s -m 5 -w " [%{http_code}]\n" -H 'Host: evil.example' $B/api/sms
echo "== unknown"; curl -s -m 5 -w " [%{http_code}]\n" $B/api/nope; curl -s -m 5 -w " [%{http_code}]\n" $B/nope.html
echo "== 405"; curl -s -m 5 -w " [%{http_code}]\n" $B/api/sms/delete
echo "== RSS now"; grep -E "VmRSS|VmHWM" /proc/$(pidof djagent-mock)/status
echo "== 5 SSE clients"
for i in 1 2 3 4 5; do (curl -s -N -m 6 $B/api/events > /dev/null 2>&1; echo "client $i exit $?") & sleep 0.3; done
sleep 7
echo "== RSS after SSE burst"; grep -E "VmRSS|VmHWM" /proc/$(pidof djagent-mock)/status
wait
echo "== SSE capture"; cat $T/sse.txt | cut -c1-150
