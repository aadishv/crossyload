#!/bin/bash
# usage: tools/run.sh <seconds> <logfile>
cd "$(dirname "$0")/.."
CR_NOFOCUS=1 CR_LOG_STDERR=1 CR_DATA=${CR_DATA:-/tmp/cr/testdata} ./build/crossyloader > "$2" 2>&1 &
pid=$!
( sleep "$1"; kill -9 $pid 2>/dev/null ) &
killer=$!
wait $pid
echo "exit $?" >> "$2"
kill $killer 2>/dev/null
