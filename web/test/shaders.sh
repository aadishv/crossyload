#!/bin/bash
# Export the shader programs recorded by the last soak (work/www-data/shaders.json), so that first launches prelink them too.
cd "$(dirname "$0")/../.."; T=$(mktemp)
timeout -k 3 40 node web/test/run.mjs --secs 9 --out ${CR_TMP:-/tmp}/crwsx --profile ${CR_TMP:-/tmp}/crwsoak-prof --port $((${CR_PORT:-8099}+100)) --url "stop" --save "7:crw.shaders():$T" | grep -E 'saved|ERR'
node -e 'const a=JSON.parse(require("fs").readFileSync(process.argv[1]));console.log(a.length,"programs")' $T && mv $T work/www-data/shaders.json
