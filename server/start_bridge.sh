#!/bin/bash
# 在 WSL 里重启 3DDFA 桥接服务（脱离会话运行，wsl.exe 退出后仍存活）
set -u
TOKEN_FILE=/mnt/d/Desktop/FACER/.face_token
LOG=/tmp/bridge.log

# 服务端只有一处：WSL 里的 FACER-server/bridge.py（本机即服务器）
APP_DIR=/home/syc/FACER-server
APP=bridge.py

pkill -f '[b]ridge\.py' 2>/dev/null
sleep 1

TOK=$(tr -d '\r\n' < "$TOKEN_FILE" | tr -d '\357\273\277')
echo "token_len=${#TOK}"

cd "$APP_DIR" || exit 1
setsid .venv/bin/python "$APP" --host 0.0.0.0 --port 5003 --token "$TOK" \
    > "$LOG" 2>&1 < /dev/null &

for i in $(seq 1 30); do
    sleep 2
    if grep -q '模型就绪\|READY' "$LOG" 2>/dev/null; then break; fi
done

echo "--- log tail ---"
tail -4 "$LOG"
echo "--- process ---"
pgrep -af 'bridge.py' | head -2
echo "--- health ---"
curl -s -m 5 -o /dev/null -w 'local=%{http_code}\n' http://127.0.0.1:5003/api/health
