#pragma once
#include <cstdio>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <atomic>

#define LOGI(...) do { fprintf(stderr, "[loader] " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGW(...) do { fprintf(stderr, "[loader:warn] " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGE(...) do { fprintf(stderr, "[loader:error] " __VA_ARGS__); fputc('\n', stderr); } while (0)

using SymbolMap = std::unordered_map<std::string, void*>;

namespace paths {
    extern std::string root;       // read-only game files (bundle Resources/game in the .app)
    extern std::string support;    // writable: ~/Library/Application Support/Crossyload
    extern std::string libDir;     // game/lib/arm64-v8a
    extern std::string apkDir;     // game/apk
    extern std::string dataDir;    // support/data/<pkg>  (== /data/data/<pkg>)
    extern std::string extDir;     // support/sdcard/Android/data/<pkg> (external files)
}

// window.mm
struct HostWindow {
    void* metalLayer = nullptr;    // CAMetalLayer*
    std::atomic<int> widthPx{0};
    std::atomic<int> heightPx{0};
    std::atomic<float> scale{1.0f};
    std::atomic<float> refreshHz{60.0f};
};
extern HostWindow g_window;
bool window_create(int w, int h);
void window_run_event_loop(); // main thread, returns on quit
void window_request_quit();
// Any thread: show the macOS share menu at the cursor. path may be empty.
void window_share(const std::string& path, const std::string& subject, const std::string& text);

// main.cpp
void frame_pacer_wake();

// android_libs.cpp
void android_libs_register();
void* looper_prepare_current();
void looper_wake(void* alooper);
void looper_poll(int timeoutMs);
void looper_pump();

// egl_gles.cpp
void egl_gles_register(const std::string& angleDir);

// audio.cpp
void audio_register();

// remote_config.cpp
std::string load_file(const std::string& p); // "" if missing

// jni_unity.cpp
struct _JavaVM;
struct _JNIEnv;
void jni_init();
_JavaVM* jni_vm();
_JNIEnv* jni_env();      // env for current thread
void jni_start_unity();  // runs on game thread: libmain + NativeLoader.load + initJni + surface
bool jni_render_frame();
void jni_set_paused(bool paused); // the app goes to the background or comes back; between frames, on the game thread
void jni_post_touch(int action, float x, float y, uint64_t eventNs = 0);
void jni_post_key(int action, int keycode, uint64_t eventNs = 0);
void jni_on_resize();
void jni_save_prefs();
