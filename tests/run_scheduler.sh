#!/usr/bin/env bash
# 调度器冒烟测试：在用户态编译 Aura调度引擎，验证 建任务/阻塞/唤醒/自检。
# 用法：bash tests/run_scheduler.sh
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
K="$ROOT/内核源码/Aura内核"

gcc -DUSERLAND_TEST -O1 \
    -I"$K" \
    "$K/Aura调度引擎.c" \
    "$ROOT/tests/scheduler_smoke.c" \
    -o /tmp/aura_sched_smoke

/tmp/aura_sched_smoke
