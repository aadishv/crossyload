#!/bin/bash
# soak.sh minutes : random play with periodic restarts, reports memory, frame times and crashes
cd "$(dirname "$0")/../.."; exec 9>${CR_TMP:-/tmp}/crwsoak.lock; flock -n 9 || { echo 'a soak is already running'; exit 1; }
M=${1:-15}; S=$((M*60))
read K T < <(python3 - $S <<'P'
import random,sys
S=int(sys.argv[1]); random.seed(int(__import__('os').environ.get('SEED','5'))); k=[];t=45.0;taps=['16:568:416','17:711:416','18.5:734:464'] # first-run age prompt
while t<S-5:
    for _ in range(random.randint(8,30)):
        k.append('%.1f:%d'%(t,random.choice([19,19,19,19,21,22,20]))); t+=random.uniform(.35,.9)
    t+=5; taps.append('%.1f:632:560'%t); t+=2.5; taps.append('%.1f:632:560'%t); t+=2.5
print(','.join(k),','.join(taps))
P
)
mkdir -p ${CR_TMP:-/tmp}/crwsoak; rm -rf ${CR_TMP:-/tmp}/crwsoak-prof # always a first-time user (storage is per origin, so per port)
export CHROME; timeout -k 3 $((S+40)) node web/test/run.mjs --secs $S --out ${CR_TMP:-/tmp}/crwsoak --profile ${CR_TMP:-/tmp}/crwsoak-prof --port $((${CR_PORT:-8099}+100)) --size 1280x860 --keys "$K" --taps "$T" --shots "$((S/2)),$((S-3))" --url "env=CR_PERF=1" ${SLOW:+--profile_slow $SLOW} > ${CR_TMP:-/tmp}/crwsoak/run.log 2>&1 &
D=$!; while kill -0 $D 2>/dev/null; do sleep 30; P=$(pgrep -f 'type=renderer.*crwsoak-prof' | head -1); [ -n "$P" ] && echo "$(date +%T) $(awk '/VmRSS/{print int($2/1024)"MB"}/VmSwap/{print "swap",int($2/1024)}' /proc/$P/status | tr '\n' ' ')"; done > ${CR_TMP:-/tmp}/crwsoak/mem.log
R=$(grep -c 'Restarting game' ${CR_TMP:-/tmp}/crwsoak/run.log); echo "runs played: $R, errors: $(grep -cE ' ERR |abort\(\)' ${CR_TMP:-/tmp}/crwsoak/run.log)" | tee -a ${CR_TMP:-/tmp}/crwsoak/mem.log; [ "$R" -gt 3 ]
