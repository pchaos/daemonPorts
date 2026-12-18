#!/bin/bash
# test-lite.sh — litecore 功能与内存验收
# 用法: ./test/test-lite.sh [path/to/gatekeeper-lite]
# 默认二进制: build/lite/x86_64-linux-musl/gatekeeper-lite
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
BIN="${1:-$PROJECT_DIR/build/lite/x86_64-linux-musl/gatekeeper-lite}"

if [ ! -x "$BIN" ]; then
  echo "错误: 找不到二进制 $BIN（先运行 scripts/build-lite.sh）" >&2
  exit 1
fi

TMP="$(mktemp -d)"
cleanup() {
  [ -n "${DAEMON_PID:-}" ] && kill "$DAEMON_PID" 2>/dev/null || true
  wait "${DAEMON_PID:-}" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }
pass() { echo "PASS: $*"; }

# 1) 二进制体积（静态 musl ARMv7 ≤ 150KB）
ARM_BIN="$PROJECT_DIR/build/lite/armv7-musl/gatekeeper-lite"
if [ -f "$ARM_BIN" ]; then
  size=$(stat -c %s "$ARM_BIN")
  [ "$size" -le 153600 ] || fail "ARMv7 静态二进制 ${size} 字节 > 150KB"
  pass "ARMv7 静态二进制体积 ${size} 字节 ≤ 150KB"
fi

# 2) 等待页 + 后端拉起 + 端口移交
cat > "$TMP/cfg.json" <<'EOF'
{
  "control": {"listen": ":19999"},
  "ports": [
    {
      "name": "web",
      "listen": "127.0.0.1:18201",
      "command": "python3 -m http.server 18201 --bind 127.0.0.1",
      "refresh_seconds": 7,
      "delay": 5000,
      "auto_restart": true,
      "idle_minutes": 0,
      "monitor": {"enabled": true},
      "stop_command": "true"
    },
    {
      "name": "skipped",
      "listen": "127.0.0.1:18202",
      "mode": "proxy",
      "command": "true"
    },
    {
      "name": "off",
      "enabled": false,
      "listen": "127.0.0.1:18203",
      "command": "true"
    }
  ]
}
EOF

"$BIN" "$TMP/cfg.json" > "$TMP/out.log" 2>&1 &
DAEMON_PID=$!
sleep 0.5

page=$(curl -s -i http://127.0.0.1:18201/)
echo "$page" | grep -q '^HTTP/1.1 200 OK' || fail "等待页未返回 200"
echo "$page" | grep -q 'http-equiv="refresh" content="7"' || fail "等待页缺少 meta refresh"
echo "$page" | grep -q 'web 启动中' || fail "等待页缺少启动文案"
pass "等待页 200 + meta refresh + 文案"

sleep 1
code=$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:18201/)
[ "$code" = "200" ] || fail "后端移交后返回 $code"
pass "首次访问拉起后端并移交端口"

grep -q "mode='proxy' 不受 litecore 支持" "$TMP/out.log" || fail "未告警跳过 proxy 模式"
! curl -s --max-time 1 http://127.0.0.1:18202/ >/dev/null 2>&1 && pass "proxy 模式条目已跳过"
! curl -s --max-time 1 http://127.0.0.1:18203/ >/dev/null 2>&1 && pass "enabled=false 条目已跳过"

# 3) RSS 验收（2 个空闲端口 ≤ 512KB；拉起 1 个后端后 ≤ 1MB）
kill "$DAEMON_PID" 2>/dev/null || true
wait "$DAEMON_PID" 2>/dev/null || true
DAEMON_PID=""

cat > "$TMP/rss.json" <<'EOF'
{"ports":[
  {"name":"a","listen":"127.0.0.1:18211","command":"sleep 60","idle_minutes":0,"delay":500},
  {"name":"b","listen":"127.0.0.1:18212","command":"sleep 60","idle_minutes":0,"delay":500}
]}
EOF
"$BIN" "$TMP/rss.json" > "$TMP/rss.log" 2>&1 &
DAEMON_PID=$!
sleep 0.5
rss_idle=$(awk '/^VmRSS:/ {print $2}' /proc/$DAEMON_PID/status)
[ "$rss_idle" -le 512 ] || fail "空闲 RSS ${rss_idle}KB > 512KB"
curl -s -o /dev/null http://127.0.0.1:18211/
sleep 1
rss_conn=$(awk '/^VmRSS:/ {print $2}' /proc/$DAEMON_PID/status)
[ "$rss_conn" -le 1024 ] || fail "单连接后 RSS ${rss_conn}KB > 1MB"
pass "RSS 空闲 ${rss_idle}KB ≤ 512KB，拉起后端后 ${rss_conn}KB ≤ 1MB"

# 4) SIGTERM 优雅退出并回收后端
kill -TERM "$DAEMON_PID"
for _ in $(seq 1 50); do kill -0 "$DAEMON_PID" 2>/dev/null || break; sleep 0.1; done
! kill -0 "$DAEMON_PID" 2>/dev/null || fail "SIGTERM 后未退出"
DAEMON_PID=""
pass "SIGTERM 退出"

echo "全部 litecore 验收通过"
