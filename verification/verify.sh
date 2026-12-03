#!/usr/bin/env bash
# 五平台通用验收：启动 jsrt → drpy-node → 等预热 → curl /config 出数据
# 用法：
#   PLATFORM=linux-x86_64 JSRT=/path/jsrt RUN="" bash verify.sh
#   PLATFORM=win64 JSRT=/path/jsrt.exe RUN="wine" bash verify.sh
#   PLATFORM=android-arm64 JSRT=/path/jsrt RUN="qemu-aarch64-static -L /tmp/aosp-bionic" bash verify.sh
# 环境变量：BOOT_TIMEOUT(默认120) WARMUP_TIMEOUT(默认300) PORT(默认5757)
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
APP="$HERE/drpy-node"
PLATFORM="${PLATFORM:-unknown}"
JSRT="${JSRT:?需要 JSRT 路径}"
RUN="${RUN:-}"                       # 运行器前缀，如 wine / qemu-...
BOOT_TIMEOUT="${BOOT_TIMEOUT:-120}"
WARMUP_TIMEOUT="${WARMUP_TIMEOUT:-300}"
PORT="${PORT:-5757}"
LOGDIR="$HERE/logs"; mkdir -p "$LOGDIR"
LOG="$LOGDIR/${PLATFORM}-boot.log"
CURL_OUT="$LOGDIR/${PLATFORM}-config.txt"

cd "$APP"
rm -f index.json
: > "$LOG"
echo "[$PLATFORM] 启动: $RUN $JSRT index.js"

# 启动服务（后台）
if [ -n "$RUN" ]; then
  $RUN "$JSRT" index.js > "$LOG" 2>&1 &
else
  "$JSRT" index.js > "$LOG" 2>&1 &
fi
PID=$!

cleanup(){ kill $PID 2>/dev/null; wait $PID 2>/dev/null; }
trap cleanup EXIT

# 1) 等 Server started
boot_ms=""
for i in $(seq 1 $BOOT_TIMEOUT); do
  if ! kill -0 $PID 2>/dev/null; then echo "[$PLATFORM] 进程提前退出"; tail -20 "$LOG"; exit 1; fi
  boot_ms=$(grep -oE 'Server started in [0-9.]+ms' "$LOG" | head -1 | grep -oE '[0-9.]+' || true)
  [ -n "$boot_ms" ] && break
  sleep 1
done
if [ -z "$boot_ms" ]; then echo "[$PLATFORM] 启动超时(${BOOT_TIMEOUT}s)"; tail -20 "$LOG"; exit 2; fi
echo "[$PLATFORM] Server started in ${boot_ms}ms ✓"

# 2) 等预热完成（也可能 index.json 先出现）
warm_ms=""
for i in $(seq 1 $WARMUP_TIMEOUT); do
  if ! kill -0 $PID 2>/dev/null; then echo "[$PLATFORM] 预热中进程退出"; tail -20 "$LOG"; exit 3; fi
  sites=$(grep -oE '预热完成：[0-9]+ 个站点' "$LOG" | head -1 | grep -oE '[0-9]+' || true)
  if [ -n "$sites" ]; then
    warm_ms=$(grep -oE '预热完成：[0-9]+ 个站点，耗时 [0-9]+ms' "$LOG" | head -1 | grep -oE '耗时 [0-9]+ms' | grep -oE '[0-9]+' || true)
    break
  fi
  sleep 1
done
[ -z "$sites" ] && sites=$(grep -oE '预热完成：[0-9]+ 个站点' "$LOG" | head -1 | grep -oE '[0-9]+' || true)
if [ -z "$sites" ]; then echo "[$PLATFORM] 预热超时(${WARMUP_TIMEOUT}s)"; tail -20 "$LOG"; exit 4; fi
echo "[$PLATFORM] 预热完成 ${sites} 站点，耗时 ${warm_ms}ms ✓"

# 3) curl /config 出数据
http_ok=0
for i in $(seq 1 10); do
  curl -s --max-time 30 "http://127.0.0.1:${PORT}/config?sub=all" -o "$CURL_OUT" 2>/dev/null
  sz=$(stat -c%s "$CURL_OUT" 2>/dev/null || echo 0)
  if [ "$sz" -gt 100 ]; then http_ok=1; break; fi
  sleep 2
done
if [ "$http_ok" -eq 0 ]; then echo "[$PLATFORM] /config 无数据"; tail -20 "$LOG"; exit 5; fi
echo "[$PLATFORM] /config 返回 $(stat -c%s "$CURL_OUT") 字节 ✓"

# 4) 判定订阅内容含站点标记
if grep -qE 'spider|名称|name|url|http' "$CURL_OUT"; then
  echo "[$PLATFORM] RESULT PASS boot=${boot_ms}ms sites=${sites} warm=${warm_ms}ms config=$(stat -c%s "$CURL_OUT")B"
else
  echo "[$PLATFORM] RESULT FAIL /config 内容无站点标记"; head -5 "$CURL_OUT"; exit 6
fi
