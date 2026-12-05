#!/bin/bash
# 在 WSL 里重启 3DDFA 桥接服务（脱离会话运行，wsl.exe 退出后仍存活）
set -u
TOKEN_FILE=/mnt/d/Desktop/FACER/.face_token
LOG=/tmp/bridge.log

# 服务端实际代码：优先 FACER-server（新版，带 /api/retouch），退回 3DDFA-V3 原始目录
APP_DIR=''
for d in /home/syc/FACER-server /home/syc/3DDFA-V3; do
    for n in bridge.py facer_bridge.py; do
        if [ -f "$d/$n" ]; then APP_DIR=$d; APP=$n; break 2; fi
    done
done
[ -n "$APP_DIR" ] || { echo "找不到 bridge.py（FACER-server / 3DDFA-V3）"; exit 1; }
echo "app=$APP_DIR/$APP"

pkill -f '[f]acer_bridge' 2>/dev/null
pkill -f '[b]ridge\.py' 2>/dev/null
sleep 1

TOK=$(tr -d '\r\n' < "$TOKEN_FILE" | tr -d '\357\273\277')
echo "token_len=${#TOK}"

cd "$APP_DIR" || exit 1
setsid .venv/bin/python "$APP" --host 0.0.0.0 --port 5003 --token "$TOK" \
    > "$LOG" 2>&1 < /dev/null &

for i in $(seq 1 30); do
    sleep 2
    if grep -q 'READY' "$LOG" 2>/dev/null; then break; fi
done

echo "--- log tail ---"
tail -4 "$LOG"
echo "--- process ---"
pgrep -af 'facer_bridge' | head -2
echo "--- health ---"
curl -s -m 5 -o /dev/null -w 'local=%{http_code}\n' http://127.0.0.1:5003/api/health
