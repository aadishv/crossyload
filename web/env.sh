# Sourced from the repo's root by the scripts here. With CROSSYLOAD_SHARED=<dir>, worktrees use that folder's APKs
# (crossyroad/), toolchain (deps/) and finished translations (cache/) instead of each making its own.
if [ -n "$CROSSYLOAD_SHARED" ]; then
    mkdir -p "$CROSSYLOAD_SHARED/deps" "$CROSSYLOAD_SHARED/cache"
    for d in deps crossyroad; do [ -e $d ] || ln -s "$CROSSYLOAD_SHARED/$d" $d; done
fi
sha() { { sha256sum "$@" 2>/dev/null || shasum -a 256 "$@"; } | cut -c1-64; }
# locked <name> <command>: one at a time among all worktrees
locked() { local n=$1; shift; if [ -n "$CROSSYLOAD_SHARED" ] && command -v flock >/dev/null; then ( flock 9; "$@" ) 9>"$CROSSYLOAD_SHARED/$n.lock"; else "$@"; fi; }
