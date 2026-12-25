#!/bin/bash
# bench.sh [runs] : main-thread cost on a fixed scene (fresh profile -> always the default character on the title screen)
cd "$(dirname "$0")/../.."
for i in $(seq ${1:-2}); do
  rm -rf ${CR_TMP:-/tmp}/crw-bench; : ${CHROME:=}; [ -n "$CHROME" ] && export CHROME; timeout -k 3 100 node web/test/run.mjs --secs 64 --out ${CR_TMP:-/tmp}/crwb --profile ${CR_TMP:-/tmp}/crw-bench --port $((${CR_PORT:-8099}+200)) --size 1280x860 --taps "16:568:416,17:711:416,18.5:734:464" --shots 62 --url "env=CR_PERF=1" > ${CR_TMP:-/tmp}/crwb.log 2>&1
  grep -q 'Restarting game' ${CR_TMP:-/tmp}/crwb.log || { echo 'did not reach the title screen'; continue; }
  grep 'perf:' ${CR_TMP:-/tmp}/crwb.log | tail -4 | sed -E 's/.*avg ([0-9.]+) p50 ([0-9.]+) p90 ([0-9.]+) p99 ([0-9.]+).*/\1 \2 \3 \4/' | awk '{a+=$1;b+=$2;c+=$3;d+=$4;n++} END{printf "avg %.2f  p50 %.2f  p90 %.2f  p99 %.2f ms (%d windows)\n",a/n,b/n,c/n,d/n,n}'
done
