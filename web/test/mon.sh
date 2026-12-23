#!/bin/bash
# run the driver while sampling renderer memory and its busiest threads: mon.sh secs args...
cd "$(dirname "$0")/../.."; T=$1; (web/test/go.sh "$@" &)
for i in $(seq 1 $((T/2))); do sleep 2; P=$(ps -eo pid,rss,args --sort=-rss | grep 'type=renderer' | grep -v grep | head -1 | awk '{print $1}'); [ -z "$P" ] && { echo gone; continue; }
echo "$((i*2))s $(awk '/VmRSS/{print int($2/1024)"MB"}/VmSwap/{print "swap",int($2/1024)}' /proc/$P/status | tr '\n' ' ') $(top -H -b -n1 -p $P | tail -n +8 | head -5 | awk '{printf "%s:%s%% ", $12,$9}')"; done; sleep 6
