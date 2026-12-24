// botwrecomp NAPI bridge (NX2Maleoon minimal shell). The runtime (libmain.so) is loaded by SDL3 when the XComponent
// surface is created; this module finds it with dlopen(RTLD_NOLOAD) and exposes only what the shell needs:
// setEnv / start / setDisplayMaxHz / hotApplySettings / isStarted / gameVersion / bootStatus.
#include <napi/native_api.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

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

// Reads "key = value" from a small launcher ini (botwrecomp_launcher.ini written by the shell).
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

// The panel's fastest refresh rate (ArkTS display.getDefaultDisplaySync().supportedRefreshRates): the runtime's
// framepace asks for the fastest rate the panel offers when deciding whether 120 fps is possible.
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

// Applies runtime settings from the saved ini files without restarting the game (refresh-rate env + hotapply.c).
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

napi_value Init(napi_env env, napi_value exports) {
    // The runtime must never show its own Android start screen: this shell's page is the start screen, and
    // libmain.so is loaded later by SDL3 when the game page's XComponent surface is created.
    setenv("LARECOMP_NO_LAUNCHER", "1", 1);
    napi_property_descriptor desc[] = {
        {"setEnv", nullptr, SetEnv, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setDisplayMaxHz", nullptr, SetDisplayMaxHz, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hotApplySettings", nullptr, HotApplySettings, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"isStarted", nullptr, IsStarted, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"gameVersion", nullptr, GameVersion, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"bootStatus", nullptr, BootStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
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