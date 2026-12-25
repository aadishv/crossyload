#!/bin/bash
# run the driver with a hard timeout and always clean up
cd "$(dirname "$0")/../.."; T=$1; shift
timeout -k 2 $((T+25)) node web/test/run.mjs --secs $T "$@" > ${CR_TMP:-/tmp}/crw/run.log 2>&1
python3 web/test/sym.py < ${CR_TMP:-/tmp}/crw/run.log > ${CR_TMP:-/tmp}/crw/run.sym
