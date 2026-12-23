# crossyload

Runs the Android build of Crossy Road natively on Apple Silicon macOS: the game's
arm64 `.so` files are loaded by a bionic-compatible ELF linker, with fake
Android/Java layers underneath (JNI via libjnivm, EGL/GLES via ANGLE on Metal,
AAudio via SDL3).

Put your APKs (base + splits, pulled from a device) in `crossyroad/`, then:

    tools/install.sh        # fetch deps, patch libs, build, install ~/Applications/Crossyload.app

Binary patches applied to the game libraries (`tools/`):
- `patch_tpidr.py`: bionic's TLS stack-guard reads (`mrs tpidr_el0`) -> `adrp` to the image base.
- `patch_x18.py`: every use of x18 (zeroed by Darwin on context switch) is moved to a
  per-thread virtual register in TSD slot 6 via trampolines in a new PT_LOAD segment.

Environment knobs: `CR_WINDOW=WxH`, `CR_FPS`, `CR_UI_SCALE` (default 0.7),
`CR_LATENCY=1`, `CR_HITCH=1`, `CR_SHOT=path.bmp`. Logs: `~/Library/Logs/Crossyload.log`.
Saves: `~/Library/Application Support/Crossyload`.

There is also a browser version, see [web/README.md](web/README.md).
