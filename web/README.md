# crossyload, web version

Runs the Android build of the game in a browser by translating its arm64 libraries to WebAssembly ahead of
time. Nothing from the game is in this repo: you build it from your own APKs, and all output stays in `work/`.

    # base.apk and split_config.arm64_v8a.apk in crossyroad/
    web/build.sh            # toolchain, translate, compress (about 10 minutes the first time)
    node web/serve.mjs      # http://localhost:8080

The page needs `SharedArrayBuffer`, so it must be served from `localhost` or over HTTPS with the COOP/COEP headers
`serve.mjs` sends. It uses WebAssembly threads, SIMD, tail calls and `exnref` exceptions (current Chrome/Edge;
other browsers are untested). Arrow keys or WASD, or tap and swipe. Saves live in IndexedDB;
where the browser refuses it, the game starts empty and keeps nothing.

URL options: `?fps`, `?dpr=1` (render scale cap, default 2), `?ui=0.7` (UI scale), `?net=0` (no remote config),
`?gldebug` (check every GL call, slow), `?softetc` (force software ETC2), `?env=CR_PERF=1` (frame cost log),
`?env=CR_LANG=fr_FR` (first visit in another language than the browser's).

`web/deploy.sh` uploads the three large files to S3 (`BUCKET`, needs public `GetObject` and CORS for the site) under
content-hashed keys and deploys the page to Vercel, e.g. `web/deploy.sh --prod`. `SKIP_PACK=1` reuses the last compression.

## How it works

- `xlate/`: arm64 to wasm translator (Rust). Links the libraries at fixed addresses, recovers control flow, gives
  registers typed wasm locals, and emits one module. Guest addresses are linear memory addresses; a function's
  first word holds its table index, so function pointers just work.
- `runtime/`: the loader's fake Android layer compiled for arm64 Android with static bionic and translated along
  with the game. `sys.cpp` implements the Linux syscalls (memory, threads as workers, futexes, signals for the GC,
  an in-memory filesystem). `gl_web.cpp` encodes GLES calls into a ring.
- `www/`: `thread.js` runs one guest thread per worker, `gl.js` replays the ring on WebGL2, `audio.js` is the worklet.
- Loading (`main.js`): a required file that breaks off, or sends nothing for 20 s, is fetched again up to three times, then
  the page says so and offers to try again. The start waits at most 10 s for each of `shaders.json`, `warm.bin` and `firebase.conf`.
- C++ exceptions are wasm exceptions; `eh.cpp` picks the handler from the compiler's own tables.
- `patches.txt`: addresses of the functions the loader patches, for one specific `libil2cpp.so` and `libunity.so`. For another
  game version run `web/all.sh` on arm64 Linux, which runs the loader natively to find them again.
- `warm.txt`: functions compiled in parallel during loading, so first use does not stutter. `warmlist.py` extends it.

## Testing

- `xlate/test/`: runs real instructions (`gen.py`, `native.c`, `cmp.mjs`) and whole functions (`fn_native.c`,
  `fn_cmp.mjs`) on the CPU and in wasm and compares registers and memory. Needs arm64 Linux.
- `web/native.sh`: runs the same runtime natively with GL stubbed, the quickest way to debug it.
- `test/go.sh SECS [--keys t:code,..] [--taps t:x:y,..] [--shots t,..]`: headless Chromium driver;
  `test/prof.py` and `test/hitch.py` summarise `--profile_at start:secs`; `test/soak.sh` plays at random.

`patches.txt` also carries single-instruction patches (`insn`), which the translator applies before reading the code. Unity's clock is driven by whole display refreshes in `main_web.cpp`; `?env=CR_PERF=1` logs how evenly it advances along with main-thread cost. The game's share button opens the browser's share sheet, or downloads the picture where there is none.
