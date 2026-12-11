#!/usr/bin/env bash
# run_e2e.sh —— 端到端测试（构建与运行说明见 README）
#
# 覆盖场景
#   T1 提交作业 -> 完成 -> 结果与串行参考逐像素一致
#   T2 两级优先级调度：高优先级作业插队先被派发（非抢占）
#   T3 故障恢复：运行中 kill 掉 worker，作业仍完成且结果一致
#   T4 服务端崩溃后续跑：重启后只重算未提交的图块
#   T5 权限校验：普通用户不能访问他人作业、不能执行管理命令
#   T6 抢占式策略：高优先级到达时抢占低优先级图块
#   T7 整盘备份与恢复
#   T8 HTTP 接口冒烟（登录/状态/图像/图块/事件/越权拦截）
#
# 用法：bash tests/run_e2e.sh
# 环境变量：E2E_TCP_PORT（默认 9100）、E2E_HTTP_PORT（默认 8100）

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

BIN="build/bin"
WORK="build/e2e"
TCP_PORT="${E2E_TCP_PORT:-9100}"
HTTP_PORT="${E2E_HTTP_PORT:-8100}"
IMG="$WORK/e2e_in.ppm"
SRV_LOG="$WORK/server.log"
SRV_OUT="$WORK/server.out"
SRV_PID=""

PASS=0
FAIL=0
FAILED_NAMES=()

say()  { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }
info() { printf '   %s\n' "$*"; }
ok()   { PASS=$((PASS+1)); printf '   \033[32m✔ %s\033[0m\n' "$*"; }
bad()  { FAIL=$((FAIL+1)); FAILED_NAMES+=("$*"); printf '   \033[31m✘ %s\033[0m\n' "$*"; }

check() { # check <描述> <条件表达式...>
    local desc="$1"; shift
    if "$@"; then ok "$desc"; else bad "$desc"; fi
}

# ---------------------------------------------------------------- 工具

cli() { "$BIN/client" -P "$TCP_PORT" "$@"; }
admins() { cli -u admin -w admin123 "$@"; }
alices() { cli -u alice -w alice123 "$@"; }

start_server() { # start_server [额外参数...]
    "$BIN/server" --image "$WORK/e2e.img" --web web --bind 127.0.0.1 \
        --tcp "$TCP_PORT" --http "$HTTP_PORT" \
        --workers 4 --tile 64 --size 32 \
        --log "$SRV_LOG" "$@" > "$SRV_OUT" 2>&1 &
    SRV_PID=$!
    for _ in $(seq 1 60); do
        if admins ping >/dev/null 2>&1; then return 0; fi
        sleep 0.2
    done
    echo "服务端启动失败，日志：" >&2
    tail -30 "$SRV_LOG" "$SRV_OUT" >&2 2>/dev/null || true
    return 1
}

stop_server() { # 优雅关闭
    if [ -n "$SRV_PID" ]; then
        kill -TERM "$SRV_PID" 2>/dev/null || true
        for _ in $(seq 1 40); do
            kill -0 "$SRV_PID" 2>/dev/null || break
            sleep 0.2
        done
        kill -9 "$SRV_PID" 2>/dev/null || true
        SRV_PID=""
    fi
}

crash_server() { # 模拟服务端异常退出（SIGKILL，不做清理）
    if [ -n "$SRV_PID" ]; then
        kill -9 "$SRV_PID" 2>/dev/null || true
        wait "$SRV_PID" 2>/dev/null || true
        SRV_PID=""
    fi
    sleep 0.5
}

job_state() { # job_state <id>
    admins job "$1" 2>/dev/null | sed -n 's/.*"state": "\([a-z]*\)".*/\1/p' | head -1
}

job_field() { # job_field <id> <字段名>
    admins job "$1" 2>/dev/null | sed -n "s/.*\"$2\": \([0-9]*\).*/\1/p" | head -1
}

wait_job() { # wait_job <id> [超时秒]
    local id="$1" timeout="${2:-60}" i=0
    while [ "$i" -lt $((timeout * 5)) ]; do
        local st
        st="$(job_state "$id")"
        case "$st" in
            completed) return 0 ;;
            failed)    return 2 ;;
        esac
        sleep 0.2
        i=$((i+1))
    done
    return 1
}

metric() { # metric <名称>  从 status 文本里取指标
    admins status 2>/dev/null | sed -n "s/.*$1=\([0-9]*\).*/\1/p" | head -1
}

cleanup() {
    admins admin resume >/dev/null 2>&1 || true
    stop_server
}
trap cleanup EXIT

# ---------------------------------------------------------------- 准备

say "准备"
rm -rf "$WORK"
mkdir -p "$WORK"
"$BIN/imgtool" gen "$IMG" 400 300 7 >/dev/null || { echo "生成测试图失败" >&2; exit 1; }
info "测试图: $IMG (400x300 RGB)"
check "构建产物齐全" test -x "$BIN/server" -a -x "$BIN/client" -a -x "$BIN/serial_ref" -a -x "$BIN/imgtool"

start_server || exit 1
info "服务端已启动 (pid=$SRV_PID)"

# Stable stage before any jobs are submitted: cross-request bitmap comparisons.
check "Filesystem HTTP API" python3 tests/test_fs_http.py --base "http://127.0.0.1:$HTTP_PORT"

# ---------------------------------------------------------------- T1

say "T1 提交作业并校验结果与串行参考一致"
if admins admin pause; then ok "暂停 T1 调度"; else bad "暂停 T1 调度"; exit 1; fi
OUT="$(alices submit "$IMG" blur normal 2>&1)"
JOB1="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
check "提交成功并拿到作业号" test -n "$JOB1"
if [ -n "$JOB1" ]; then
    check "Filesystem uncommitted tile" python3 tests/test_fs_http.py --base "http://127.0.0.1:$HTTP_PORT" --pending-job "$JOB1" --cache-baseline "$WORK/cache-before.json"
    check "恢复 T1 调度" admins admin resume
    wait_job "$JOB1" 60; rc=$?
    check "作业完成" test "$rc" -eq 0
    check "图块全部提交" test "$(job_field "$JOB1" committed)" = "$(job_field "$JOB1" total)"
    check "Filesystem P2 committed job" python3 tests/test_fs_http.py --base "http://127.0.0.1:$HTTP_PORT" --job "$JOB1" --tile 0 --cache-baseline "$WORK/cache-before.json"
    admins download "$JOB1" result "$WORK/t1.bmp" >/dev/null 2>&1
    "$BIN/serial_ref" "$IMG" blur "$WORK/t1_ref.ppm" >/dev/null 2>&1
    "$BIN/imgtool" cmp "$WORK/t1.bmp" "$WORK/t1_ref.ppm" >/dev/null 2>&1
    check "并行结果与串行参考逐像素一致" test $? -eq 0
fi

admins admin resume >/dev/null 2>&1 || true

# ---------------------------------------------------------------- T2

say "T2 两级优先级调度（非抢占）"
admins admin set_delay ms=250 >/dev/null 2>&1
OUT_N="$(admins submit "$IMG" gray normal 2>&1)"
JOB_N="$(echo "$OUT_N" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
sleep 1
OUT_H="$(admins submit "$IMG" sobel high 2>&1)"
JOB_H="$(echo "$OUT_H" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
sleep 2
Q_HIGH="$(admins status | sed -n 's/.*高优先级=\([0-9]*\).*/\1/p' | head -1)"
BUSY_JOBS="$(admins status | awk '/^ *[0-9]+ +[0-9]+ +busy/ {print $4}' | sort -u | tr '\n' ' ')"
info "普通作业=$JOB_N 高优先级作业=$JOB_H 队列中高优先级图块=$Q_HIGH 正在处理的作业=[$BUSY_JOBS]"
check "高优先级作业已入队" test -n "$JOB_H"
check "调度器优先派发高优先级图块" bash -c "[[ ' $BUSY_JOBS ' == *' $JOB_H '* ]]"
admins admin set_delay ms=0 >/dev/null 2>&1
wait_job "$JOB_H" 60 >/dev/null 2>&1
wait_job "$JOB_N" 60 >/dev/null 2>&1
check "两个作业都已完成" test "$(job_state "$JOB_H")" = "completed" -a "$(job_state "$JOB_N")" = "completed"

# ---------------------------------------------------------------- T3

say "T3 故障恢复：运行中终止 worker"
admins admin set_delay ms=200 >/dev/null 2>&1
OUT="$(admins submit "$IMG" invert normal 2>&1)"
JOB3="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
sleep 1
admins admin kill_worker slot=1 >/dev/null 2>&1
admins admin kill_worker slot=2 >/dev/null 2>&1
info "已终止 worker #1 #2"
wait_job "$JOB3" 90; rc=$?
check "作业在 worker 被杀后仍完成" test "$rc" -eq 0
check "发生过重试" test "$(job_field "$JOB3" retries)" != "0"
check "记录到 worker 死亡" test "$(metric 死亡)" != "0"
check "补充了新进程" test "$(metric 补充)" != "0"
admins download "$JOB3" result "$WORK/t3.bmp" >/dev/null 2>&1
"$BIN/serial_ref" "$IMG" invert "$WORK/t3_ref.ppm" >/dev/null 2>&1
"$BIN/imgtool" cmp "$WORK/t3.bmp" "$WORK/t3_ref.ppm" >/dev/null 2>&1
check "恢复后的结果与串行参考一致" test $? -eq 0
admins admin set_delay ms=0 >/dev/null 2>&1

# ---------------------------------------------------------------- T4

say "T4 服务端异常退出后的重启续跑"
admins admin set_delay ms=1200 >/dev/null 2>&1
OUT="$(admins submit "$IMG" gray normal 2>&1)"
JOB4="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
sleep 2
BEFORE="$(job_field "$JOB4" committed)"
TOTAL="$(job_field "$JOB4" total)"
info "崩溃前已提交 $BEFORE / $TOTAL 个图块"
crash_server
info "已强制杀死服务端（模拟异常退出）"
start_server || { bad "重启服务端"; }
sleep 1
RECOVERED="$(sed -n "s/.*恢复作业 ${JOB4}：\([0-9]*\)\/.*/\1/p" "$SRV_LOG" | tail -1)"
if [[ -n "$BEFORE" && -n "$RECOVERED" && -n "$TOTAL" ]] &&
   (( BEFORE > 0 && RECOVERED >= BEFORE && RECOVERED < TOTAL )); then
    ok "重启后识别出未完成作业并保留已提交图块"
else
    bad "重启后识别出未完成作业并保留已提交图块"
fi
admins admin set_delay ms=0 >/dev/null 2>&1
wait_job "$JOB4" 90; rc=$?
check "续跑后作业完成" test "$rc" -eq 0
DISPATCHED="$(metric 派发)"
info "本次启动共派发 $DISPATCHED 个图块（总数 ${TOTAL}，启动时恢复 ${RECOVERED:-未知}）"
if [[ -n "$DISPATCHED" && -n "$RECOVERED" && -n "$TOTAL" ]] &&
   (( DISPATCHED == TOTAL - RECOVERED )); then
    ok "只重算未提交的图块（不重复计算）"
else
    bad "只重算未提交的图块（不重复计算）"
fi
admins download "$JOB4" result "$WORK/t4.bmp" >/dev/null 2>&1
"$BIN/serial_ref" "$IMG" gray "$WORK/t4_ref.ppm" >/dev/null 2>&1
"$BIN/imgtool" cmp "$WORK/t4.bmp" "$WORK/t4_ref.ppm" >/dev/null 2>&1
check "续跑结果与串行参考一致" test $? -eq 0

# ---------------------------------------------------------------- T5

say "T5 权限校验"
BOB_OUT="$(cli -u bob -w bob123 job "$JOB1" 2>&1)"
check "普通用户不能查看他人作业" bash -c "echo '$BOB_OUT' | grep -q '无权访问'"
ADMIN_OUT="$(alices admin pause 2>&1)"
check "普通用户不能执行管理命令" bash -c "echo '$ADMIN_OUT' | grep -q '管理员权限'"
BADLOGIN="$(cli -u admin -w wrongpass ping 2>&1)"
check "错误密码被拒绝" bash -c "echo '$BADLOGIN' | grep -q '错误'"

# ---------------------------------------------------------------- T6

say "T6 抢占式优先级调度"
admins admin set_policy policy=preempt >/dev/null 2>&1
admins admin set_delay ms=2500 >/dev/null 2>&1
OUT="$(admins submit "$IMG" gray normal 2>&1)"
JOB_LOW="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
RUNNING=0
for _ in $(seq 1 30); do
    RUNNING="$(job_field "$JOB_LOW" running)"
    [[ "${RUNNING:-0}" -eq 4 ]] && break
    sleep 0.1
done
check "四个 worker 正在执行普通图块" test "${RUNNING:-0}" -eq 4
admins admin pause >/dev/null 2>&1
PREEMPT_BEFORE="$(metric 抢占)"
OUT="$(admins submit "$IMG" sobel high 2>&1)"
JOB_HIGH="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
check "高优先级作业在暂停期间成功入队" test "$(job_state "$JOB_HIGH")" = queued
check "暂停期间没有抢占" test "$(metric 抢占)" = "$PREEMPT_BEFORE"
admins admin set_delay ms=0 >/dev/null 2>&1
admins admin resume >/dev/null 2>&1
PREEMPT="$(metric 抢占)"
info "抢占次数=$PREEMPT"
check "恢复调度时重新检查并触发抢占" test "${PREEMPT:-0}" -gt "${PREEMPT_BEFORE:-0}"
admins admin set_policy policy=priority >/dev/null 2>&1
check "恢复调度后高优先级作业完成" wait_job "$JOB_HIGH" 30
check "恢复调度后普通作业完成" wait_job "$JOB_LOW" 30

# ---------------------------------------------------------------- T7

say "T7 整盘备份与恢复"
BACKUP="$WORK/backup.img"
admins admin set_delay ms=500 >/dev/null 2>&1
OUT="$(admins submit "$IMG" gray normal 2>&1)"
JOB7="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
RUNNING=0
for _ in $(seq 1 30); do
    RUNNING="$(job_field "$JOB7" running)"
    [[ "${RUNNING:-0}" -gt 0 ]] && break
    sleep 0.1
done
check "备份前有图块在运行" test "${RUNNING:-0}" -gt 0
check "运行中可备份" admins admin backup "path=$BACKUP"
check "备份文件已生成" test -s "$BACKUP"
check "备份镜像通过文件系统一致性检查" "$BIN/fsck" "$BACKUP"
admins admin set_delay ms=0 >/dev/null 2>&1
check "原服务继续处理并完成作业" wait_job "$JOB7" 60
check "整盘恢复成功" admins admin restore "path=$BACKUP"
check "恢复后读得到备份时已完成的作业" admins download "$JOB1" result "$WORK/t7_old.bmp"
check "已完成作业的结果像素未变" "$BIN/imgtool" cmp "$WORK/t1_ref.ppm" "$WORK/t7_old.bmp"
check "快照中运行的作业重建后完成" wait_job "$JOB7" 60
check "镜像恢复确实重建了作业" test "$(job_field "$JOB7" resumed)" = 1
check "下载续跑结果" admins download "$JOB7" result "$WORK/t7.bmp"
check "备份续跑后的图像与串行参考一致" "$BIN/imgtool" cmp "$WORK/t4_ref.ppm" "$WORK/t7.bmp"

# Keep the magic and superblock, but truncate the rest of the backup image.
dd if="$BACKUP" of="$WORK/truncated.img" bs=4096 count=1 2>/dev/null
if admins admin restore "path=$WORK/truncated.img"; then
    bad "拒绝发布仅含超级块的截断镜像"
else
    ok "拒绝发布仅含超级块的截断镜像"
fi
check "恢复失败后原镜像仍能导出结果" admins download "$JOB1" result "$WORK/t7_preserved.bmp"
check "被保留的原镜像结果像素未变" "$BIN/imgtool" cmp "$WORK/t1_ref.ppm" "$WORK/t7_preserved.bmp"
OUT="$(admins submit "$IMG" gray normal 2>&1)"
JOB_AFTER_FAIL="$(echo "$OUT" | sed -n 's/.*作业号 \([0-9]*\).*/\1/p' | head -1)"
check "恢复失败后原服务仍能处理新作业" wait_job "$JOB_AFTER_FAIL" 30

# ---------------------------------------------------------------- T8

say "T8 HTTP 接口冒烟"
HTTP_BASE="http://127.0.0.1:$HTTP_PORT"
TOKEN="$(curl -s -m 5 "$HTTP_BASE/api/login?user=admin&pass=admin123" | tr -d '\n' | sed -n 's/.*"token": "\([^"]*\)".*/\1/p')"
check "HTTP 登录返回令牌" test -n "$TOKEN"
CODE="$(curl -s -m 5 -o /dev/null -w '%{http_code}' "$HTTP_BASE/")"
check "静态首页可访问" test "$CODE" = "200"
CODE="$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H "Authorization: Bearer $TOKEN" "$HTTP_BASE/api/state")"
check "/api/state 返回 200" test "$CODE" = "200"
CODE="$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H "Authorization: Bearer $TOKEN" "$HTTP_BASE/api/image?job=$JOB1&which=1")"
check "/api/image 返回结果图" test "$CODE" = "200"
CODE="$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H "Authorization: Bearer $TOKEN" "$HTTP_BASE/api/tile?job=$JOB1&idx=0")"
check "/api/tile 返回图块像素" test "$CODE" = "200"
CODE="$(curl -s -m 5 -o /dev/null -w '%{http_code}' "$HTTP_BASE/api/state")"
check "无令牌访问被拒绝（401）" test "$CODE" = "401"
TOKEN2="$(curl -s -m 5 "$HTTP_BASE/api/login?user=alice&pass=alice123" | tr -d '\n' | sed -n 's/.*"token": "\([^"]*\)".*/\1/p')"
BODY="$(curl -s -m 5 -H "Authorization: Bearer $TOKEN2" "$HTTP_BASE/api/admin?cmd=pause")"
check "HTTP 侧越权管理被拒绝" bash -c "echo '$BODY' | grep -q '管理员权限'"

# 前端静态资源的回归防护：这两条曾因「hidden 被作者样式覆盖」和
# 「启动时不画提示也不自动选作业」导致登录卡片残留、画布空白。
# 注意：不要把 JS/CSS 源码塞进 bash -c 的 echo 里，源码中的引号和尖括号会破坏 shell 解析；
# 一律先落到临时文件再用 grep。
E2E_TMP_JS="$WORK/app.snapshot.js"
E2E_TMP_CSS="$WORK/style.snapshot.css"
curl -s -m 5 -o "$E2E_TMP_JS" "$HTTP_BASE/app.js"
curl -s -m 5 -o "$E2E_TMP_CSS" "$HTTP_BASE/style.css"
check "style.css 含有 [hidden] 覆盖规则" grep -q '\[hidden\]' "$E2E_TMP_CSS"
check "app.js 含自动选中作业逻辑" grep -q 'selectJob' "$E2E_TMP_JS"
check "app.js 启动时绘制画布提示" grep -q 'drawCanvas();' "$E2E_TMP_JS"
if command -v node >/dev/null 2>&1; then
    check "app.js 语法检查通过" node --check "$E2E_TMP_JS"
fi

# ---------------------------------------------------------------- T9

say "T9 网页接口上传 PNG / JPEG"
if "$BIN/test_image" "$WORK" >"$WORK/image-tests.log"; then
    for EXT in png jpg; do
        SOURCE="$WORK/input.$EXT"
        RESPONSE="$(curl -fsS -m 5 -H "Authorization: Bearer $TOKEN" --data-binary "@$SOURCE" \
            "$HTTP_BASE/api/submit?op=invert&priority=0")"
        JOB_ID="$(echo "$RESPONSE" | sed -n 's/.*"job_id": \([0-9][0-9]*\).*/\1/p')"
        if [ -z "$JOB_ID" ]; then
            bad "$EXT 上传成功"
            continue
        fi
        ok "$EXT 上传成功"
        check "$EXT 作业完成" wait_job "$JOB_ID" 15
        check "$EXT 结果可从网页接口下载" curl -fsS -m 5 \
            -H "Authorization: Bearer $TOKEN" -o "$WORK/result-$EXT.bmp" \
            "$HTTP_BASE/api/image?job=$JOB_ID&which=1"
        check "$EXT 串行参考可运行" "$BIN/serial_ref" "$SOURCE" invert "$WORK/ref-$EXT.ppm"
        check "$EXT 并行结果与串行参考逐像素一致" "$BIN/imgtool" cmp \
            "$WORK/result-$EXT.bmp" "$WORK/ref-$EXT.ppm"
    done
else
    bad "生成 PNG/JPEG 测试图（见 $WORK/image-tests.log）"
fi

# ---------------------------------------------------------------- 汇总

say "汇总"
printf '   通过 %d 项，失败 %d 项\n' "$PASS" "$FAIL"
if [ "$FAIL" -gt 0 ]; then
    printf '   失败项:\n'
    for n in "${FAILED_NAMES[@]}"; do printf '     - %s\n' "$n"; done
    exit 1
fi
printf '   \033[32m全部端到端测试通过\033[0m\n'
exit 0
