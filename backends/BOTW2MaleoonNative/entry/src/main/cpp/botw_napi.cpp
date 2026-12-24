// botwrecomp NAPI bridge: the botwrecomp runtime (libmain.so, loaded by SDL3 when the XComponent surface is created)
// exports its input/boot bridge as hidden symbols; this module resolves them with dlsym(RTLD_NOLOAD) so ArkTS can
// drive the old nx2harmony PhoneControls/gamepad UI without changing the SDL3 XComponent startup path.
#include <napi/native_api.h>
#include <SDL3/SDL.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

extern "C" int botw_probe_movie_decode(const char *path, int max_packets, int disable_hw, char *out, size_t out_size);
extern "C" int botw_probe_codec_caps(char *out, size_t out_size);

namespace {

void *RuntimeHandle() {
    static void *h = nullptr;
    if (!h) h = dlopen("libmain.so", RTLD_LAZY | RTLD_NOLOAD);
    return h;
}

template <typename T>
T RuntimeSym(const char *name) {
    void *h = RuntimeHandle();
    return h ? reinterpret_cast<T>(dlsym(h, name)) : nullptr;
}

napi_value MakeString(napi_env env, const char *s) {
    napi_value out = nullptr;
    napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &out);
    return out;
}

bool ArgString(napi_env env, napi_value v, char *out, size_t cap) {
    size_t len = 0;
    return napi_get_value_string_utf8(env, v, out, cap, &len) == napi_ok;
}

// Reads "key = value" from a small launcher ini (written by BotwSettings.launcherIni()).
void ReadIniValue(const char *path, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    FILE *f = std::fopen(path, "r");
    if (!f) return;
    const size_t keyLen = std::strlen(key);
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (std::strncmp(p, key, keyLen) != 0) continue;
        char *q = p + keyLen;
        while (*q == ' ' || *q == '\t') ++q;
        if (*q != '=') continue;
        ++q;
        while (*q == ' ' || *q == '\t') ++q;
        char *e = q + std::strlen(q);
        while (e > q && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) --e;
        *e = '\0';
        std::snprintf(out, cap, "%s", q);
        break;
    }
    std::fclose(f);
}

napi_value BoolVal(napi_env env, bool b) {
    napi_value out = nullptr;
    napi_get_boolean(env, b, &out);
    return out;
}

napi_value Num(napi_env env, double d) {
    napi_value out = nullptr;
    napi_create_double(env, d, &out);
    return out;
}

napi_value CodecCaps(napi_env env, napi_callback_info) {
    char out[512] = {0};
    botw_probe_codec_caps(out, sizeof out);
    return MakeString(env, out);
}

napi_value SdlVersion(napi_env env, napi_callback_info) {
    const int ver = SDL_GetVersion();
    char buf[256];
    std::snprintf(buf, sizeof buf, "SDL %u.%u.%u | platform %s | video %s | rev %s",
                  SDL_VERSIONNUM_MAJOR(ver), SDL_VERSIONNUM_MINOR(ver), SDL_VERSIONNUM_MICRO(ver),
                  SDL_GetPlatform() ? SDL_GetPlatform() : "?", SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "(not initialized)",
                  SDL_GetRevision());
    return MakeString(env, buf);
}

napi_value MovieSelfTest(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char path[768] = {0};
    if (argc < 1 || !ArgString(env, args[0], path, sizeof path)) return MakeString(env, "{\"ok\":false,\"error\":\"bad path arg\"}");
    int32_t max_packets = 120;
    if (argc >= 2) napi_get_value_int32(env, args[1], &max_packets);
    bool disable_hw = false;
    if (argc >= 3) napi_get_value_bool(env, args[2], &disable_hw);
    char out[1024] = {0};
    botw_probe_movie_decode(path, max_packets, disable_hw ? 1 : 0, out, sizeof out);
    return MakeString(env, out);
}

napi_value SetEnv(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char key[128] = {0}, val[1024] = {0};
    if (argc < 2 || !ArgString(env, args[0], key, sizeof key) || !ArgString(env, args[1], val, sizeof val))
        return MakeString(env, "bad args");
    if (val[0] == '\0') {  // empty value removes the variable (so getenv()-based feature flags are really off)
        int r = unsetenv(key);
        return MakeString(env, r == 0 ? "ok" : "unsetenv failed");
    }
    int r = setenv(key, val, 1);
    return MakeString(env, r == 0 ? "ok" : "setenv failed");
}

napi_value Start(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value arg = nullptr;
    napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr);
    char files[768] = {0};
    if (argc >= 1 && ArgString(env, arg, files, sizeof files) && files[0]) {
        setenv("LARECOMP_DATA_ROOT", files, 1);
        // Host (docked) is the game's default; handheld tells the game (services/am.c GetOperationMode) to render
        // its native 1280x720 mode, while docked keeps its native 1600x900 mode.
        char iniPath[900] = {0};
        char consoleMode[32] = {0};
        char frameRate[32] = {0};
        std::snprintf(iniPath, sizeof iniPath, "%s/botwrecomp_launcher.ini", files);
        ReadIniValue(iniPath, "console_mode", consoleMode, sizeof consoleMode);
        if (consoleMode[0] != '\0') setenv("LARECOMP_HANDHELD", std::strcmp(consoleMode, "handheld") == 0 ? "1" : "0", 1);
        // SDL's OHOS XComponent surface asks ArkUI for this frame-rate range (60/120 Hz display mode).
        ReadIniValue(iniPath, "frame_rate", frameRate, sizeof frameRate);
        if (frameRate[0] != '\0') setenv("BOTWRECOMP_EXPECTED_FPS", frameRate, 1);
    }
    setenv("LARECOMP_NO_LAUNCHER", "1", 1);
    return MakeString(env, "started (SDL3 runtime; libmain.so loads with the XComponent surface)");
}

// Screen capabilities read by ArkTS from @ohos.display (display.getDefaultDisplaySync().supportedRefreshRates):
// the runtime's framepace asks for the fastest rate the panel offers when deciding whether 120 fps is possible.
napi_value SetDisplayMaxHz(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value arg = nullptr;
    napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr);
    int32_t hz = 0;
    if (argc >= 1) napi_get_value_int32(env, arg, &hz);
    if (hz > 0 && hz <= 1000) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%d", (int)hz);
        setenv("BOTWRECOMP_DISPLAY_MAX_HZ", buf, 1);
    }
    return BoolVal(env, hz > 0);
}

napi_value IsStarted(napi_env env, napi_callback_info) { return BoolVal(env, RuntimeHandle() != nullptr); }
napi_value GameVersion(napi_env env, napi_callback_info) { return MakeString(env, "1.9.0"); }

// In-game settings applied without restarting: ArkTS has already saved the ini files; update the frame-rate env
// (SDL XComponent's expected rate) and ask the running runtime to hot-apply the rest (overlay/runtime/hotapply.c).
napi_value HotApplySettings(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value arg = nullptr;
    napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr);
    char files[768] = {0};
    if (argc >= 1 && ArgString(env, arg, files, sizeof files) && files[0]) {
        char iniPath[900] = {0}, frameRate[32] = {0};
        std::snprintf(iniPath, sizeof iniPath, "%s/botwrecomp_launcher.ini", files);
        ReadIniValue(iniPath, "frame_rate", frameRate, sizeof frameRate);
        if (frameRate[0] != '\0') setenv("BOTWRECOMP_EXPECTED_FPS", frameRate, 1);
    }
    using Fn = int (*)(void);
    Fn fn = RuntimeSym<Fn>("ohos_hot_apply_settings");
    if (!fn) return MakeString(env, "runtime not running");
    char out[64];
    std::snprintf(out, sizeof out, "applied %d", fn());
    return MakeString(env, out);
}

napi_value StartLoadTest(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value arg = nullptr;
    napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr);
    int32_t seconds = 60;
    if (argc >= 1) napi_get_value_int32(env, arg, &seconds);
    using Fn = int (*)(int);
    Fn fn = RuntimeSym<Fn>("ohos_loadtest_start");
    if (!fn) return BoolVal(env, false);
    return BoolVal(env, fn(seconds) != 0);
}

napi_value LoadTestRunning(napi_env env, napi_callback_info) {
    using Fn = int (*)(void);
    Fn fn = RuntimeSym<Fn>("ohos_loadtest_running");
    return BoolVal(env, fn && fn() != 0);
}

napi_value GetTouchEpoch(napi_env env, napi_callback_info) {
    using Fn = unsigned (*)(void);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_epoch");
    return Num(env, fn ? (double)fn() : 0.0);
}

napi_value SetTouchButton(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value a[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 4) return BoolVal(env, false);
    int32_t id = 0;
    bool down = false;
    double mask = 0, epoch = 0;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_double(env, a[1], &mask);
    napi_get_value_bool(env, a[2], &down);
    napi_get_value_double(env, a[3], &epoch);
    using Fn = int (*)(int, uint64_t, int, unsigned);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_button");
    return BoolVal(env, fn && fn(id, (uint64_t)mask, down ? 1 : 0, (unsigned)epoch));
}

napi_value SetTouchStick(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value a[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 5) return BoolVal(env, false);
    int32_t id = 0, side = 0;
    double x = 0, y = 0, epoch = 0;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_int32(env, a[1], &side);
    napi_get_value_double(env, a[2], &x);
    napi_get_value_double(env, a[3], &y);
    napi_get_value_double(env, a[4], &epoch);
    using Fn = int (*)(int, int, float, float, unsigned);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_stick");
    return BoolVal(env, fn && fn(id, side, (float)x, (float)y, (unsigned)epoch));
}

napi_value AddTouchLook(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value a[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 4) return BoolVal(env, false);
    int32_t id = 0;
    double dx = 0, dy = 0, epoch = 0;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_double(env, a[1], &dx);
    napi_get_value_double(env, a[2], &dy);
    napi_get_value_double(env, a[3], &epoch);
    using Fn = int (*)(int, float, float, unsigned);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_look");
    return BoolVal(env, fn && fn(id, (float)dx, (float)dy, (unsigned)epoch));
}

napi_value ReleaseTouchPointer(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    int32_t id = 0; double epoch = 0;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_double(env, a[1], &epoch);
    using Fn = int (*)(int, unsigned, int);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_release");
    return BoolVal(env, fn && fn(id, (unsigned)epoch, 0));
}

napi_value CancelTouchPointer(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    int32_t id = 0; double epoch = 0;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_double(env, a[1], &epoch);
    using Fn = int (*)(int, unsigned, int);
    Fn fn = RuntimeSym<Fn>("botw_ohos_touch_release");
    return BoolVal(env, fn && fn(id, (unsigned)epoch, 1));
}

napi_value SetPadKey(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return MakeString(env, "");
    int32_t bit = 0;
    bool down = false;
    napi_get_value_int32(env, a[0], &bit);
    napi_get_value_bool(env, a[1], &down);
    using Fn = void (*)(int, int);
    Fn fn = RuntimeSym<Fn>("botw_ohos_pad_key");
    if (fn) fn(bit, down ? 1 : 0);
    return MakeString(env, "");
}

napi_value GamepadStatus(napi_env env, napi_callback_info) {
    char name[96] = "";
    int count = -1;
    using Fn = int (*)(char *, size_t);
    Fn fn = RuntimeSym<Fn>("botw_ohos_gamepad_status");
    if (fn) count = fn(name, sizeof name);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_set_named_property(env, obj, "count", Num(env, count));
    napi_set_named_property(env, obj, "name", MakeString(env, name));
    return obj;
}

napi_value BootStatus(napi_env env, napi_callback_info) {
    char stage[192] = "", detail[256] = "";
    double done = 0, total = 0, frames = 0, elapsed = 0;
    int items = 0;
    using Fn = void (*)(char *, size_t, char *, size_t, double *, double *, int *, double *, double *);
    Fn fn = RuntimeSym<Fn>("botw_ohos_boot_status");
    if (fn) fn(stage, sizeof stage, detail, sizeof detail, &done, &total, &items, &frames, &elapsed);
    else { std::snprintf(stage, sizeof stage, "initializing game modules"); std::snprintf(detail, sizeof detail, "waiting for runtime"); }
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_set_named_property(env, obj, "stage", MakeString(env, stage));
    napi_set_named_property(env, obj, "detail", MakeString(env, detail));
    napi_set_named_property(env, obj, "done", Num(env, done));
    napi_set_named_property(env, obj, "total", Num(env, total));
    napi_set_named_property(env, obj, "items", BoolVal(env, items != 0));
    napi_set_named_property(env, obj, "frames", Num(env, frames));
    napi_set_named_property(env, obj, "elapsed", Num(env, elapsed));
    return obj;
}

napi_value SetForeground(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value arg = nullptr;
    napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr);
    return MakeString(env, "");
}

// ---- Cheats: built-in 1.9.0 cheats (runtime/cheats.h, coop_cheats.inc) and Atmosphere cheat files
// (runtime/cheatvm.h). Both live in the runtime and run on the game's own thread; this bridge only lists/toggles.
struct CheatInfoC { const char *name; const char *help; const char *section; };

napi_value CheatList(napi_env env, napi_callback_info) {
    using AnyFn = bool (*)(void);
    using InfoFn = const CheatInfoC *(*)(int);
    using AvailFn = bool (*)(int);
    using OnFn = bool (*)(int);
    AnyFn any = RuntimeSym<AnyFn>("rt_cheats_available");
    InfoFn info = RuntimeSym<InfoFn>("rt_cheat_info");
    AvailFn avail = RuntimeSym<AvailFn>("rt_cheat_available");
    OnFn on = RuntimeSym<OnFn>("rt_cheat_on");
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_value arr = nullptr;
    int n = 0;
    if (info) {
        for (int i = 0; i < 32; i++) {
            const CheatInfoC *ci = info(i);
            if (!ci || !ci->name) break;
            n++;
        }
    }
    napi_create_array_with_length(env, (size_t)n, &arr);
    for (int i = 0; i < n; i++) {
        const CheatInfoC *ci = info(i);
        napi_value it = nullptr;
        napi_create_object(env, &it);
        napi_set_named_property(env, it, "id", Num(env, i));
        napi_set_named_property(env, it, "name", MakeString(env, ci && ci->name ? ci->name : ""));
        napi_set_named_property(env, it, "help", MakeString(env, ci && ci->help ? ci->help : ""));
        napi_set_named_property(env, it, "section", MakeString(env, ci && ci->section ? ci->section : ""));
        napi_set_named_property(env, it, "available", BoolVal(env, avail && avail(i)));
        napi_set_named_property(env, it, "on", BoolVal(env, on && on(i)));
        napi_set_element(env, arr, (uint32_t)i, it);
    }
    napi_set_named_property(env, obj, "available", BoolVal(env, any && any()));
    napi_set_named_property(env, obj, "cheats", arr);
    return obj;
}

napi_value CheatSet(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    int32_t id = 0; bool on = false;
    napi_get_value_int32(env, a[0], &id);
    napi_get_value_bool(env, a[1], &on);
    using SetFn = void (*)(int, bool);
    using OnFn = bool (*)(int);
    SetFn fn = RuntimeSym<SetFn>("rt_cheat_set");
    OnFn get = RuntimeSym<OnFn>("rt_cheat_on");
    if (!fn) return BoolVal(env, false);
    fn(id, on);
    return BoolVal(env, get ? get(id) : false);
}

// SavageWindRecomp-style direct modifiers: item catalog (from the game's own ActorInfo/message files) and queued
// actions (set rupees / hearts / time / weather, blood moon, give item). The runtime handles them on the game thread.
napi_value CheatCatalog(napi_env env, napi_callback_info) {
    using ReadyFn = bool (*)(void);
    using CountFn = int (*)(void);
    using StrFn = const char *(*)(int);
    using CatFn = int (*)(int);
    ReadyFn ready = RuntimeSym<ReadyFn>("rt_cheat_items_ready");
    CountFn count = RuntimeSym<CountFn>("rt_cheat_items_count");
    StrFn actor = RuntimeSym<StrFn>("rt_cheat_item_actor");
    StrFn name = RuntimeSym<StrFn>("rt_cheat_item_name");
    CatFn cat = RuntimeSym<CatFn>("rt_cheat_item_cat");
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    bool isReady = ready && ready();
    int n = isReady && count ? count() : 0;
    if (n < 0) n = 0;
    if (n > 2048) n = 2048;
    napi_value arr = nullptr;
    napi_create_array_with_length(env, (size_t)n, &arr);
    for (int i = 0; i < n; i++) {
        napi_value it = nullptr;
        napi_create_object(env, &it);
        napi_set_named_property(env, it, "actor", MakeString(env, actor ? actor(i) : ""));
        napi_set_named_property(env, it, "name", MakeString(env, name ? name(i) : ""));
        napi_set_named_property(env, it, "cat", Num(env, cat ? cat(i) : -1));
        napi_set_element(env, arr, (uint32_t)i, it);
    }
    napi_set_named_property(env, obj, "ready", BoolVal(env, isReady));
    napi_set_named_property(env, obj, "items", arr);
    return obj;
}

napi_value CheatAction(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    int32_t what = 0, arg = 0;
    napi_get_value_int32(env, a[0], &what);
    napi_get_value_int32(env, a[1], &arg);
    using Fn = int (*)(int, int);
    Fn fn = RuntimeSym<Fn>("rt_cheat_action");
    return BoolVal(env, fn && fn(what, arg));
}

napi_value CheatGive(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    char actor[64] = {0};
    if (!ArgString(env, a[0], actor, sizeof actor)) return BoolVal(env, false);
    int32_t count = 1;
    napi_get_value_int32(env, a[1], &count);
    using Fn = int (*)(const char *, int);
    Fn fn = RuntimeSym<Fn>("rt_cheat_give");
    return BoolVal(env, fn && fn(actor, count));
}

napi_value CheatVmStatus(napi_env env, napi_callback_info) {
    using LoadedFn = bool (*)(void);
    using CountFn = int (*)(void);
    using NameFn = const char *(*)(int);
    using OnFn = bool (*)(int);
    using UsableFn = bool (*)(int, const char **);
    using StrFn = const char *(*)(void);
    LoadedFn loaded = RuntimeSym<LoadedFn>("cheatvm_loaded");
    CountFn count = RuntimeSym<CountFn>("cheatvm_count");
    NameFn name = RuntimeSym<NameFn>("cheatvm_name");
    OnFn on = RuntimeSym<OnFn>("cheatvm_on");
    UsableFn usable = RuntimeSym<UsableFn>("cheatvm_usable");
    StrFn file = RuntimeSym<StrFn>("cheatvm_file");
    StrFn folder = RuntimeSym<StrFn>("cheatvm_folder");
    StrFn bid = RuntimeSym<StrFn>("cheatvm_build_id");
    StrFn moved = RuntimeSym<StrFn>("cheatvm_moved_from");
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    bool isLoaded = loaded && loaded();
    int n = (isLoaded && count) ? count() : 0;
    if (n < 0) n = 0;
    if (n > 256) n = 256;
    napi_set_named_property(env, obj, "loaded", BoolVal(env, isLoaded));
    napi_set_named_property(env, obj, "file", MakeString(env, file && file() ? file() : ""));
    napi_set_named_property(env, obj, "folder", MakeString(env, folder && folder() ? folder() : ""));
    napi_set_named_property(env, obj, "buildId", MakeString(env, bid && bid() ? bid() : ""));
    napi_set_named_property(env, obj, "movedFrom", MakeString(env, moved && moved() ? moved() : ""));
    napi_set_named_property(env, obj, "count", Num(env, n));
    napi_value arr = nullptr;
    napi_create_array_with_length(env, (size_t)n, &arr);
    for (int i = 0; i < n; i++) {
        napi_value it = nullptr;
        napi_create_object(env, &it);
        const char *why = "";
        bool ok = usable ? usable(i, &why) : false;
        napi_set_named_property(env, it, "index", Num(env, i));
        napi_set_named_property(env, it, "name", MakeString(env, name && name(i) ? name(i) : ""));
        napi_set_named_property(env, it, "usable", BoolVal(env, ok));
        napi_set_named_property(env, it, "why", MakeString(env, why ? why : ""));
        napi_set_named_property(env, it, "on", BoolVal(env, on && on(i)));
        napi_set_element(env, arr, (uint32_t)i, it);
    }
    napi_set_named_property(env, obj, "entries", arr);
    return obj;
}

napi_value CheatVmSet(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value a[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 2) return BoolVal(env, false);
    int32_t index = 0; bool on = false;
    napi_get_value_int32(env, a[0], &index);
    napi_get_value_bool(env, a[1], &on);
    using SetFn = void (*)(int, bool);
    using OnFn = bool (*)(int);
    SetFn fn = RuntimeSym<SetFn>("cheatvm_set");
    OnFn get = RuntimeSym<OnFn>("cheatvm_on");
    if (!fn) return BoolVal(env, false);
    fn(index, on);
    return BoolVal(env, get ? get(index) : false);
}

napi_value CheatVmReload(napi_env env, napi_callback_info) {
    using ReloadFn = void (*)(void);
    ReloadFn fn = RuntimeSym<ReloadFn>("cheatvm_reload");
    if (!fn) return BoolVal(env, false);
    fn();
    return BoolVal(env, true);
}
// ---- OHOS in-process memory scanner (runtime/ohos_memscan.c; solo world only, executed on the game thread)
napi_value MemScanStart(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value a[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 4) return BoolVal(env, false);
    int32_t type = 0, mode = 0;
    double v1 = 0, v2 = 0;
    napi_get_value_int32(env, a[0], &type);
    napi_get_value_int32(env, a[1], &mode);
    napi_get_value_double(env, a[2], &v1);
    napi_get_value_double(env, a[3], &v2);
    using Fn = int (*)(int, int, double, double);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_start");
    return BoolVal(env, fn ? fn(type, mode, v1, v2) != 0 : false);
}

napi_value MemScanNext(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value a[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 3) return BoolVal(env, false);
    int32_t mode = 0;
    double v1 = 0, v2 = 0;
    napi_get_value_int32(env, a[0], &mode);
    napi_get_value_double(env, a[1], &v1);
    napi_get_value_double(env, a[2], &v2);
    using Fn = int (*)(int, double, double);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_next");
    return BoolVal(env, fn ? fn(mode, v1, v2) != 0 : false);
}

napi_value MemScanStatus(napi_env env, napi_callback_info) {
    using Fn = int (*)(int *, int *, int *, char *, int);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_status");
    int scanning = 0, count = 0, pct = 0;
    char msg[128] = "";
    if (fn) fn(&scanning, &count, &pct, msg, (int)sizeof msg);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_set_named_property(env, obj, "scanning", BoolVal(env, scanning != 0));
    napi_set_named_property(env, obj, "count", Num(env, count));
    napi_set_named_property(env, obj, "pct", Num(env, pct));
    napi_set_named_property(env, obj, "message", MakeString(env, msg));
    return obj;
}

napi_value MemScanGet(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value a[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 1) return BoolVal(env, false);
    int32_t index = 0;
    napi_get_value_int32(env, a[0], &index);
    using Fn = int (*)(int, uint64_t *, double *, int *, int *);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_get");
    uint64_t addr = 0; double value = 0; int type = 0, frozen = 0;
    if (!fn || !fn(index, &addr, &value, &type, &frozen)) return BoolVal(env, false);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_set_named_property(env, obj, "index", Num(env, index));
    napi_set_named_property(env, obj, "addr", Num(env, (double)addr));
    napi_set_named_property(env, obj, "value", Num(env, value));
    napi_set_named_property(env, obj, "type", Num(env, type));
    napi_set_named_property(env, obj, "frozen", BoolVal(env, frozen != 0));
    return obj;
}

napi_value MemScanSet(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value a[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    if (argc < 3) return BoolVal(env, false);
    int32_t index = 0, mode = 0; double value = 0;
    napi_get_value_int32(env, a[0], &index);
    napi_get_value_double(env, a[1], &value);
    napi_get_value_int32(env, a[2], &mode);
    using Fn = int (*)(int, double, int);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_set");
    return BoolVal(env, fn ? fn(index, value, mode) != 0 : false);
}

// One bridge call returns up to `limit` candidates as an array (avoids repeated dlsym/property setup per row).
napi_value MemScanList(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value a[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, a, nullptr, nullptr);
    int32_t limit = 24;
    if (argc >= 1) napi_get_value_int32(env, a[0], &limit);
    if (limit < 0) limit = 0;
    if (limit > 256) limit = 256;
    using CountFn = int (*)(int *, int *, int *, char *, int);
    CountFn status = RuntimeSym<CountFn>("ohos_memscan_status");
    using GetFn = int (*)(int, uint64_t *, double *, int *, int *);
    GetFn get = RuntimeSym<GetFn>("ohos_memscan_get");
    int scanning = 0, count = 0, pct = 0; char msg[8] = "";
    if (status) status(&scanning, &count, &pct, msg, (int)sizeof msg);
    if (!get || scanning || count < 0) count = 0;
    if (count > limit) count = limit;
    napi_value arr = nullptr;
    napi_create_array(env, &arr);
    uint32_t out = 0;
    for (int i = 0; i < count; i++) {
        uint64_t addr = 0; double value = 0; int type = 0, frozen = 0;
        if (!get(i, &addr, &value, &type, &frozen)) continue;
        napi_value obj = nullptr;
        napi_create_object(env, &obj);
        napi_set_named_property(env, obj, "index", Num(env, i));
        napi_set_named_property(env, obj, "addr", Num(env, (double)addr));
        napi_set_named_property(env, obj, "value", Num(env, value));
        napi_set_named_property(env, obj, "type", Num(env, type));
        napi_set_named_property(env, obj, "frozen", BoolVal(env, frozen != 0));
        napi_set_element(env, arr, out++, obj);
    }
    return arr;
}

napi_value MemScanClear(napi_env env, napi_callback_info) {
    using Fn = void (*)(void);
    Fn fn = RuntimeSym<Fn>("ohos_memscan_clear");
    if (fn) fn();
    return BoolVal(env, fn != nullptr);
}

napi_value OnTextInput(napi_env env, napi_callback_info) { return BoolVal(env, false); }
napi_value TextInputDone(napi_env env, napi_callback_info) { return BoolVal(env, false); }

napi_value Init(napi_env env, napi_value exports) {
    // The runtime must never show its own Android start screen: the ArkTS launcher is the only start screen, and
    // libmain.so is loaded later by SDL3 when the game page's XComponent surface is created.
    setenv("LARECOMP_NO_LAUNCHER", "1", 1);
    napi_property_descriptor desc[] = {
        {"sdlVersion", nullptr, SdlVersion, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"movieSelfTest", nullptr, MovieSelfTest, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"codecCaps", nullptr, CodecCaps, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setEnv", nullptr, SetEnv, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setDisplayMaxHz", nullptr, SetDisplayMaxHz, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hotApplySettings", nullptr, HotApplySettings, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startLoadTest", nullptr, StartLoadTest, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"loadTestRunning", nullptr, LoadTestRunning, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"isStarted", nullptr, IsStarted, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"gameVersion", nullptr, GameVersion, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getTouchInputEpoch", nullptr, GetTouchEpoch, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setTouchButton", nullptr, SetTouchButton, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setTouchStick", nullptr, SetTouchStick, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"addTouchLook", nullptr, AddTouchLook, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"releaseTouchPointer", nullptr, ReleaseTouchPointer, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelTouchPointer", nullptr, CancelTouchPointer, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setPadKey", nullptr, SetPadKey, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"gamepadStatus", nullptr, GamepadStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"bootStatus", nullptr, BootStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setForeground", nullptr, SetForeground, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"onTextInput", nullptr, OnTextInput, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"textInputDone", nullptr, TextInputDone, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatList", nullptr, CheatList, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatSet", nullptr, CheatSet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatCatalog", nullptr, CheatCatalog, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatAction", nullptr, CheatAction, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatGive", nullptr, CheatGive, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatVmStatus", nullptr, CheatVmStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatVmSet", nullptr, CheatVmSet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cheatVmReload", nullptr, CheatVmReload, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanStart", nullptr, MemScanStart, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanNext", nullptr, MemScanNext, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanStatus", nullptr, MemScanStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanGet", nullptr, MemScanGet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanList", nullptr, MemScanList, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanSet", nullptr, MemScanSet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"memScanClear", nullptr, MemScanClear, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof desc / sizeof *desc, desc);
    return exports;
}

napi_module botwrecomp_module = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "botwrecomp",
    .nm_priv = nullptr,
    .reserved = {0},
};

}  // namespace

__attribute__((constructor)) static void RegisterBotwRecompModule(void) {
    napi_module_register(&botwrecomp_module);
}