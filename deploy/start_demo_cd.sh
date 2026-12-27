#!/usr/bin/env bash
# Run manually on an already started AutoDL instance. No power or billing changes.
set -eu
umask 077
cd /root/autodl-tmp/sunna_cv3
exec 8>demo-cd.lock
flock -n 8 || exit 1
test -s wss.key
test -f ../glove/backend/demo_voice.py
test -f translate-zh_en-1_9/model/model.bin
test -f translate-en_zh-1_9/model/model.bin
port_ready() { (echo >/dev/tcp/127.0.0.1/"$1") 2>/dev/null; }
if ! port_ready 17864; then
    nohup bash stable.sh >cd-voice.log 2>&1 </dev/null 8>&- &
fi
if ! port_ready 8000; then
    nohup bash ../glove/deploy/start.sh >cd-model.log 2>&1 </dev/null 8>&- &
fi
if ! pgrep -f '^/usr/bin/ssh .*127[.]0[.]0[.]1:18080:127[.]0[.]0[.]1:8000' >/dev/null; then
    nohup bash ../glove/deploy/tunnel.sh >cd-tunnel.log 2>&1 </dev/null 8>&- &
fi
for i in {1..120}; do
    if port_ready 17864 && curl -fsS --max-time 2 http://127.0.0.1:8000/ready >/dev/null 2>&1; then
        echo 'Local TTS and recognition ready. Check Chengdu via glove keys and livecheck.'
        exit 0
    fi
    sleep 1
done
echo 'Check cd-voice.log, cd-model.log and cd-tunnel.log' >&2
exit 1
