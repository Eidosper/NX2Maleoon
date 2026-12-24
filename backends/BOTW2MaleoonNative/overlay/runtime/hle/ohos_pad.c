// HarmonyOS input bridge for botwrecomp: physical controllers through GameControllerKit (API 21, loaded at run time)
// and the on-screen controller from the ArkTS shell (the old nx2harmony PhoneControls contract: per-pointer button mask,
// stick or swipe-camera, guarded by a session epoch). Both are merged here into runtime/ui/touch_controls.mm's
// g_touch_* atomics, which runtime/hle/input.c already folds into the guest Npad state. The upstream ImGui touch
// controls are disabled by the shell (touch_controls = 0), so this bridge is the only writer of g_touch_*.
#include <GameControllerKit/game_device.h>
#include <GameControllerKit/game_pad.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../rt.h"

extern _Atomic uint64_t g_touch_buttons;
extern _Atomic int32_t g_touch_lx, g_touch_ly, g_touch_rx, g_touch_ry;
extern uint64_t renderer_present_count(void);

enum { SW_A = 0, SW_B, SW_X, SW_Y, SW_LS, SW_RS, SW_L, SW_R, SW_ZL, SW_ZR, SW_PLUS, SW_MINUS, SW_LEFT, SW_UP, SW_RIGHT, SW_DOWN };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

// ---- launcher ini (botwrecomp_launcher.ini, in the data root = cwd) ------------------------------------------------
static int ini_get(const char *key, char *out, size_t cap) {
    out[0] = 0;
    FILE *f = fopen("botwrecomp_launcher.ini", "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char k[64], v[256] = "";
        if (sscanf(line, " %63[^= \r\n] = %255[^\r\n]", k, v) < 1) continue;
        if (!strcmp(k, key)) { snprintf(out, cap, "%s", v); found = 1; break; }
    }
    fclose(f);
    return found;
}

static int debug_on(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    const char *e = getenv("BOTWRECOMP_DEBUG");
    if (e && *e) cached = atoi(e) != 0;
    else {
        char v[32];
        cached = ini_get("debug_mode", v, sizeof v) ? atoi(v) != 0 : 1;
    }
    return cached;
}

// ---- physical controllers (ported from the old nx2harmony backend, GameControllerKit) -------------------------------
static uint64_t keys, hat, trig, edges;   // button events, D-pad axis, trigger axes; presses since the last frame tick
static float axes[4];                     // lx, ly, rx, ry in -1..1, up positive
static int seen, devices, available = -1; // available: -1 not tried, 0 no GameControllerKit, 1 monitors registered
static int hw_seen;                        // a physical pad sent input (covers pads the kit reports as unknown type)
static char device_name[96];
static int by_label = 1;
static GameController_ErrorCode (*p_all_devices)(GameDevice_AllDeviceInfos **);
static GameController_ErrorCode (*p_count_devices)(const struct GameDevice_AllDeviceInfos *, int32_t *);
static GameController_ErrorCode (*p_get_device_info)(const struct GameDevice_AllDeviceInfos *, const int32_t,
                                                      GameDevice_DeviceInfo **);
static GameController_ErrorCode (*p_destroy_all_devices)(GameDevice_AllDeviceInfos **);
static uint64_t last_rescan_ns;

// Some Bluetooth pads are reported by GameControllerKit as UNKNOWN type. Falling back to well-known controller
// names keeps the on-screen keys hidden for them until the kit starts reporting their type (or an input arrives).
static int name_looks_like_gamepad(const char *name) {
    if (!name || !*name) return 0;
    char low[sizeof device_name];
    size_t j = 0;
    for (size_t i = 0; name[i] && j + 1 < sizeof low; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        low[j++] = c;
    }
    low[j] = 0;
    static const char *const kw[] = {
        "gamepad", "controller", "joycon", "joy-con", "dualsense", "dualshock", "xbox", "xinput",
        "wireless controller", "pro controller", "switch", "8bitdo", "flydigi", "gamesir", "backbone",
        "\xe6\x89\x8b\xe6\x9f\x84"  /* 手柄 (UTF-8) */
    };
    for (unsigned i = 0; i < sizeof kw / sizeof *kw; i++)
        if (strstr(low, kw[i])) return 1;
    return 0;
}

static uint64_t mono_ns_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

typedef GameController_ErrorCode (*button_reg_fn)(GamePad_ButtonInputMonitorCallback);
typedef GameController_ErrorCode (*axis_reg_fn)(GamePad_AxisInputMonitorCallback);
typedef GameController_ErrorCode (*axis_get_fn)(const struct GamePad_AxisEvent *, double *);
static GameController_ErrorCode (*p_action)(const struct GamePad_ButtonEvent *, GamePad_Button_ActionType *);
static GameController_ErrorCode (*p_source)(const struct GamePad_AxisEvent *, GamePad_AxisSourceType *);
static axis_get_fn p_x, p_y, p_z, p_rz, p_hat_x, p_hat_y, p_brake, p_gas;
static GameController_ErrorCode (*p_dev_type)(const struct GameDevice_DeviceEvent *, GameDevice_StatusChangedType *);
static GameController_ErrorCode (*p_dev_info)(const struct GameDevice_DeviceEvent *, GameDevice_DeviceInfo **);
static GameController_ErrorCode (*p_info_name)(const struct GameDevice_DeviceInfo *, char **);
static GameController_ErrorCode (*p_info_destroy)(GameDevice_DeviceInfo **);
static GameController_ErrorCode (*p_info_type)(const struct GameDevice_DeviceInfo *, GameDevice_DeviceType *);

static void key_locked(int bit, int down) {
    if (down) { if (!(keys >> bit & 1)) edges |= 1ull << bit; keys |= 1ull << bit; }
    else keys &= ~(1ull << bit);
}
static int face(int bit) {   // by position: the pad's bottom button (its A) is the Switch's bottom button (B), and so on
    if (by_label) return bit;
    switch (bit) { case SW_A: return SW_B; case SW_B: return SW_A; case SW_X: return SW_Y; case SW_Y: return SW_X; }
    return bit;
}
static void button(const struct GamePad_ButtonEvent *e, int bit) {
    GamePad_Button_ActionType action = UP;
    if (!e || p_action(e, &action) != GAME_CONTROLLER_SUCCESS) return;
    pthread_mutex_lock(&mu);
    key_locked(bit, action == DOWN);
    seen = 1;
    hw_seen = 1;
    pthread_mutex_unlock(&mu);
}
#define BUTTON(name, bit) static void on_##name(const struct GamePad_ButtonEvent *e) { button(e, bit); }
BUTTON(a, face(SW_A)) BUTTON(b, face(SW_B)) BUTTON(x, face(SW_X)) BUTTON(y, face(SW_Y))
BUTTON(l, SW_L) BUTTON(r, SW_R) BUTTON(zl, SW_ZL) BUTTON(zr, SW_ZR) BUTTON(plus, SW_PLUS)
BUTTON(left, SW_LEFT) BUTTON(up, SW_UP) BUTTON(right, SW_RIGHT) BUTTON(down, SW_DOWN) BUTTON(ls, SW_LS) BUTTON(rs, SW_RS)

static double get(axis_get_fn f, const struct GamePad_AxisEvent *e) {
    double v = 0;
    if (!f || f(e, &v) != GAME_CONTROLLER_SUCCESS || !isfinite(v)) return 0;
    return v;
}
static float unit(double v, double full) { if (fabs(v) > 1.0001) v /= full; return (float)(v > 1 ? 1 : v < -1 ? -1 : v); }
static float trigger_unit(double v) { return unit(fabs(v), fabs(v) <= 255.5 ? 255.0 : 1023.0); }
static void on_axis(const struct GamePad_AxisEvent *e) {
    GamePad_AxisSourceType source;
    if (!e || p_source(e, &source) != GAME_CONTROLLER_SUCCESS) return;
    double x = get(p_x, e), y = get(p_y, e), z = get(p_z, e), rz = get(p_rz, e), hx = get(p_hat_x, e), hy = get(p_hat_y, e);
    double brake = get(p_brake, e), gas = get(p_gas, e);
    if (debug_on()) {
        static unsigned logged;
        if ((unsigned)source < 8 && !(logged >> source & 1)) {
            logged |= 1u << source;
            fprintf(stderr, "[botw-ohos] controller axis source %d first values: x %.3f y %.3f z %.3f rz %.3f hat %.3f %.3f brake %.3f gas %.3f\n",
                    (int)source, x, y, z, rz, hx, hy, brake, gas);
        }
    }
    pthread_mutex_lock(&mu);
    switch (source) {
        case LEFT_THUMBSTICK: axes[0] = unit(x, 32767); axes[1] = -unit(y, 32767); break;   // kit down is +y, Switch up is +
        case RIGHT_THUMBSTICK:
            if (z || rz) { x = z; y = rz; }   // some pads report the right stick on Z / RZ
            axes[2] = unit(x, 32767); axes[3] = -unit(y, 32767); break;
        case LEFT_TRIGGER: case RIGHT_TRIGGER: {
            double v = fmax(fmax(fabs(brake), fabs(gas)), fmax(fmax(fabs(z), fabs(rz)), fmax(fabs(x), fabs(y))));
            uint64_t bit = 1ull << (source == LEFT_TRIGGER ? SW_ZL : SW_ZR);
            uint64_t now = trigger_unit(v) > 0.5f ? bit : 0;
            if (now && !(trig & bit)) edges |= bit;
            trig = (trig & ~bit) | now;
            break;
        }
        case DPAD: {
            if (!hx && !hy) { hx = x; hy = y; }
            uint64_t h = (hx < -0.5 ? 1ull << SW_LEFT : 0) | (hx > 0.5 ? 1ull << SW_RIGHT : 0) |
                         (hy < -0.5 ? 1ull << SW_UP : 0) | (hy > 0.5 ? 1ull << SW_DOWN : 0);
            edges |= h & ~hat; hat = h;
            break;
        }
        default: break;
    }
    seen = 1;
    hw_seen = 1;
    pthread_mutex_unlock(&mu);
}
static void clear_hw_locked(void) { keys = hat = trig = edges = 0; memset(axes, 0, sizeof axes); hw_seen = 0; }
static void on_device(const struct GameDevice_DeviceEvent *e) {
    GameDevice_StatusChangedType change = OFFLINE;
    if (!e || !p_dev_type || p_dev_type(e, &change) != GAME_CONTROLLER_SUCCESS) return;
    char name[sizeof device_name] = "";
    int type = -1;   // GameDevice_DeviceType: 1 gamepad, 0 unknown; -1 not reported
    GameDevice_DeviceInfo *info = NULL;
    if (p_dev_info && p_dev_info(e, &info) == GAME_CONTROLLER_SUCCESS && info) {
        char *n = NULL;
        if (p_info_name && p_info_name(info, &n) == GAME_CONTROLLER_SUCCESS && n) snprintf(name, sizeof name, "%s", n);
        GameDevice_DeviceType dt;
        if (p_info_type && p_info_type(info, &dt) == GAME_CONTROLLER_SUCCESS) type = (int)dt;
        if (p_info_destroy) p_info_destroy(&info);
    }
    // Only gamepads hide the on-screen controls: a Bluetooth watch is reported as an unknown-type device.
    // Accept an unknown-type device when its name clearly says it is a controller (some third-party pads).
    int is_pad = type != 0;
    if (!is_pad && name_looks_like_gamepad(name)) is_pad = 1;
    if (!is_pad) {
        if (change != ONLINE) {  // an unknown device went away: forget its input if no gamepad is known
            pthread_mutex_lock(&mu);
            if (!devices) hw_seen = 0;
            pthread_mutex_unlock(&mu);
        }
        if (debug_on())
            fprintf(stderr, "[botw-ohos] input device %s: %s (not a gamepad: the on-screen controls stay)\n",
                    change == ONLINE ? "connected" : "disconnected", name[0] ? name : "unnamed");
        return;
    }
    pthread_mutex_lock(&mu);
    if (change == ONLINE) { devices++; if (name[0]) memcpy(device_name, name, sizeof device_name); }
    else { if (devices > 0) devices--; if (!devices) { clear_hw_locked(); device_name[0] = 0; } }
    int n = devices;
    pthread_mutex_unlock(&mu);
    fprintf(stderr, "[botw-ohos] controller %s: %s (type %d, %d connected)\n", change == ONLINE ? "connected" : "disconnected",
            name[0] ? name : "unnamed", type, n);
}

static void gamepad_start_once(void) {
    pthread_mutex_lock(&mu);
    if (available >= 0) { pthread_mutex_unlock(&mu); return; }
    available = 0;
    pthread_mutex_unlock(&mu);
    const char *f = getenv("BOTW_FACE_BUTTONS");
    char inv[32] = "";
    if (!f && ini_get("face_buttons", inv, sizeof inv)) f = inv;
    by_label = !(f && !strcmp(f, "position"));
    void *lib = dlopen("libohgame_controller.z.so", RTLD_NOW);
    if (!lib) { fprintf(stderr, "[botw-ohos] controllers: GameControllerKit not available (%s); on-screen controls only\n", dlerror()); return; }
#define SYM(var, name) (*(void **)&var = dlsym(lib, name))
    SYM(p_action, "OH_GamePad_ButtonEvent_GetButtonAction"); SYM(p_source, "OH_GamePad_AxisEvent_GetAxisSourceType");
    SYM(p_x, "OH_GamePad_AxisEvent_GetXAxisValue"); SYM(p_y, "OH_GamePad_AxisEvent_GetYAxisValue");
    SYM(p_z, "OH_GamePad_AxisEvent_GetZAxisValue"); SYM(p_rz, "OH_GamePad_AxisEvent_GetRZAxisValue");
    SYM(p_hat_x, "OH_GamePad_AxisEvent_GetHatXAxisValue"); SYM(p_hat_y, "OH_GamePad_AxisEvent_GetHatYAxisValue");
    SYM(p_brake, "OH_GamePad_AxisEvent_GetBrakeAxisValue"); SYM(p_gas, "OH_GamePad_AxisEvent_GetGasAxisValue");
    SYM(p_dev_type, "OH_GameDevice_DeviceEvent_GetChangedType"); SYM(p_dev_info, "OH_GameDevice_DeviceEvent_GetDeviceInfo");
    SYM(p_info_name, "OH_GameDevice_DeviceInfo_GetName"); SYM(p_info_destroy, "OH_GameDevice_DestroyDeviceInfo");
    SYM(p_info_type, "OH_GameDevice_DeviceInfo_GetDeviceType");
    if (!p_action || !p_source) { fprintf(stderr, "[botw-ohos] controllers: GameControllerKit lacks its event accessors; on-screen controls only\n"); return; }
    static const struct { const char *name; GamePad_ButtonInputMonitorCallback cb; } buttons[] = {
        {"OH_GamePad_ButtonA_RegisterButtonInputMonitor", on_a}, {"OH_GamePad_ButtonB_RegisterButtonInputMonitor", on_b},
        {"OH_GamePad_ButtonX_RegisterButtonInputMonitor", on_x}, {"OH_GamePad_ButtonY_RegisterButtonInputMonitor", on_y},
        {"OH_GamePad_LeftShoulder_RegisterButtonInputMonitor", on_l}, {"OH_GamePad_RightShoulder_RegisterButtonInputMonitor", on_r},
        {"OH_GamePad_LeftTrigger_RegisterButtonInputMonitor", on_zl}, {"OH_GamePad_RightTrigger_RegisterButtonInputMonitor", on_zr},
        {"OH_GamePad_ButtonMenu_RegisterButtonInputMonitor", on_plus},
        {"OH_GamePad_Dpad_LeftButton_RegisterButtonInputMonitor", on_left}, {"OH_GamePad_Dpad_UpButton_RegisterButtonInputMonitor", on_up},
        {"OH_GamePad_Dpad_RightButton_RegisterButtonInputMonitor", on_right}, {"OH_GamePad_Dpad_DownButton_RegisterButtonInputMonitor", on_down},
        {"OH_GamePad_LeftThumbstick_RegisterButtonInputMonitor", on_ls}, {"OH_GamePad_RightThumbstick_RegisterButtonInputMonitor", on_rs}};
    static const char *const axis_monitors[] = {"OH_GamePad_LeftThumbstick_RegisterAxisInputMonitor", "OH_GamePad_RightThumbstick_RegisterAxisInputMonitor",
        "OH_GamePad_LeftTrigger_RegisterAxisInputMonitor", "OH_GamePad_RightTrigger_RegisterAxisInputMonitor", "OH_GamePad_Dpad_RegisterAxisInputMonitor"};
    int ok = 0, total = 0;
    for (unsigned i = 0; i < sizeof buttons / sizeof *buttons; i++, total++) {
        button_reg_fn reg; SYM(reg, buttons[i].name);
        if (reg && reg(buttons[i].cb) == GAME_CONTROLLER_SUCCESS) ok++;
        else fprintf(stderr, "[botw-ohos] controllers: %s failed\n", buttons[i].name);
    }
    for (unsigned i = 0; i < sizeof axis_monitors / sizeof *axis_monitors; i++, total++) {
        axis_reg_fn reg; SYM(reg, axis_monitors[i]);
        if (reg && reg(on_axis) == GAME_CONTROLLER_SUCCESS) ok++;
        else fprintf(stderr, "[botw-ohos] controllers: %s failed\n", axis_monitors[i]);
    }
    GameController_ErrorCode (*reg_device)(GameDevice_DeviceMonitorCallback); SYM(reg_device, "OH_GameDevice_RegisterDeviceMonitor");
    int monitor = reg_device && reg_device(on_device) == GAME_CONTROLLER_SUCCESS;
    GameController_ErrorCode (*all)(GameDevice_AllDeviceInfos **) = NULL;
    GameController_ErrorCode (*count)(const struct GameDevice_AllDeviceInfos *, int32_t *) = NULL;
    GameController_ErrorCode (*all_destroy)(GameDevice_AllDeviceInfos **) = NULL;
    SYM(all, "OH_GameDevice_GetAllDeviceInfos"); SYM(count, "OH_GameDevice_AllDeviceInfos_GetCount");
    SYM(all_destroy, "OH_GameDevice_DestroyAllDeviceInfos");
    p_all_devices = all; p_count_devices = count; p_destroy_all_devices = all_destroy;
    GameDevice_AllDeviceInfos *list = NULL; int32_t n = 0;
    GameController_ErrorCode (*get_info)(const struct GameDevice_AllDeviceInfos *, const int32_t, GameDevice_DeviceInfo **) = NULL;
    SYM(get_info, "OH_GameDevice_AllDeviceInfos_GetDeviceInfo");
    p_get_device_info = get_info;
    if (all && count && all(&list) == GAME_CONTROLLER_SUCCESS && list) {
        int32_t total_devices = 0; if (count(list, &total_devices) != GAME_CONTROLLER_SUCCESS) total_devices = 0;
        for (int32_t i = 0; i < total_devices; i++) {   // gamepads only
            GameDevice_DeviceInfo *info = NULL; GameDevice_DeviceType dt = GAME_PAD; int pad = 1;
            if (get_info && get_info(list, i, &info) == GAME_CONTROLLER_SUCCESS && info) {
                if (p_info_type && p_info_type(info, &dt) == GAME_CONTROLLER_SUCCESS && dt == UNKNOWN) {
                    char *nm = NULL;
                    pad = p_info_name && p_info_name(info, &nm) == GAME_CONTROLLER_SUCCESS &&
                          name_looks_like_gamepad(nm);
                }
                if (pad && !device_name[0] && p_info_name) {
                    char *nm = NULL;
                    if (p_info_name(info, &nm) == GAME_CONTROLLER_SUCCESS && nm)
                        snprintf(device_name, sizeof device_name, "%s", nm);
                }
                if (p_info_destroy) p_info_destroy(&info);
            }
            n += pad;
        }
        if (all_destroy) all_destroy(&list);
    }
#undef SYM
    pthread_mutex_lock(&mu);
    if (n > devices) devices = n;
    available = ok > 0;
    pthread_mutex_unlock(&mu);
    fprintf(stderr, "[botw-ohos] controllers: %d of %d monitors, device monitor %s, %d connected; face buttons %s\n", ok, total,
            monitor ? "on" : "unavailable", (int)n, by_label ? "by label" : "by position");
}

// ---- on-screen controls (ported from nx2harmony frontend_ohos.c) ---------------------------------------------------
#define TOUCH_MAX 16
static struct { int used, id, stick; unsigned epoch; uint64_t mask; float x, y; } touches[TOUCH_MAX];
static unsigned touch_epoch = 1;
static int32_t touch_axis(float v) { if (v > 1) v = 1; if (v < -1) v = -1; return (int32_t)(v * 32767.0f); }
static int32_t hw_stick(float v) {   // the Android app's stick(): 12 % dead zone, rescaled to the Switch's range
    const float dz = 0.12f; float m = v < 0 ? -v : v;
    if (m <= dz) return 0;
    if (m > 1) m = 1;
    int32_t r = (int32_t)((m - dz) / (1 - dz) * 32767.0f);
    return v < 0 ? -r : r;
}

#define LOOK_MAX 0.35
static struct { int id; unsigned epoch; double pending[2]; float out[2]; uint64_t last_ns; } look = {.id = -1};
static float look_speed = -1, look_dz;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void look_config(void) {
    if (look_speed >= 0) return;
    const char *e = getenv("BOTW_LOOK_SPEED");
    char v[32] = "";
    if (!e && ini_get("look_speed", v, sizeof v)) e = v;
    look_speed = e && *e ? strtof(e, NULL) : 1.2f;
    if (!(look_speed > 0.05f && look_speed < 20)) look_speed = 1.2f;
    e = getenv("BOTW_LOOK_DEADZONE"); look_dz = e && *e ? strtof(e, NULL) : 0.12f;
    if (!(look_dz >= 0 && look_dz < 0.6f)) look_dz = 0.12f;
    fprintf(stderr, "[botw-ohos] swipe camera: %.2f stick-seconds per swipe-area height, dead zone %.2f\n", look_speed, look_dz);
}

// Publish the union of hardware and on-screen controls to runtime/hle/input.c's g_touch_* atomics. Called with mu held.
// consume_edges: a new presentation frame has started, so pressed-then-released hardware buttons have been delivered.
static void publish_locked(int consume_edges) {
    uint64_t b = keys | hat | trig | edges;
    if (consume_edges) edges = 0;
    int32_t lx = hw_stick(axes[0]), ly = hw_stick(axes[1]), rx = hw_stick(axes[2]), ry = hw_stick(axes[3]);
    float s[2][2] = {{0, 0}, {0, 0}};
    for (int i = 0; i < TOUCH_MAX; i++) {
        if (!touches[i].used) continue;
        if (touches[i].stick < 0) b |= touches[i].mask;
        else { s[touches[i].stick][0] = touches[i].x; s[touches[i].stick][1] = touches[i].y; }
    }
    int32_t tlx = touch_axis(s[0][0]), tly = touch_axis(s[0][1]), trx = touch_axis(s[1][0]), try_ = touch_axis(s[1][1]);
    if (abs(tlx) + abs(tly) > abs(lx) + abs(ly)) { lx = tlx; ly = tly; }
    if (abs(trx) + abs(try_) > abs(rx) + abs(ry)) { rx = trx; ry = try_; }
    // swipe camera: the pending distance is handed out over the time since the last presentation frame, with the
    // deflection pushed past the game's radial dead zone so slow swipes still turn the camera
    if (look.pending[0] || look.pending[1] || look.out[0] || look.out[1]) {
        uint64_t t = now_ns();
        double dt = look.last_ns ? (double)(t - look.last_ns) / 1e9 : 1.0 / 30;
        if (dt >= 0.004) {
            if (dt > 0.1) dt = 0.1;
            for (int k = 0; k < 2; k++) {
                double v = look.pending[k] / dt; if (v > 1) v = 1; if (v < -1) v = -1;
                look.pending[k] -= v * dt; if (fabs(look.pending[k]) < 1e-4) look.pending[k] = 0;
                look.out[k] = (float)v;
            }
            look.last_ns = t;
        }
        float m = hypotf(look.out[0], look.out[1]);
        if (m > 0) {
            float scale = (look_dz + (1 - look_dz) * fminf(m, 1)) / m;
            int32_t lrx = touch_axis(look.out[0] * scale), lry = touch_axis(look.out[1] * scale);
            if (abs(lrx) > abs(rx)) rx = lrx;
            if (abs(lry) > abs(ry)) ry = lry;
        }
    }
    atomic_store(&g_touch_buttons, b);
    atomic_store(&g_touch_lx, lx);
    atomic_store(&g_touch_ly, ly);
    atomic_store(&g_touch_rx, rx);
    atomic_store(&g_touch_ry, ry);
}
static int touch_slot_locked(int id, unsigned epoch, int create) {
    if (epoch != touch_epoch) return -1;
    for (int i = 0; i < TOUCH_MAX; i++) if (touches[i].used && touches[i].id == id) return i;
    if (!create) return -1;
    for (int i = 0; i < TOUCH_MAX; i++)
        if (!touches[i].used) { memset(&touches[i], 0, sizeof touches[i]); touches[i].used = 1; touches[i].id = id; touches[i].epoch = epoch; touches[i].stick = -1; return i; }
    return -1;
}

// ---- exported bridge (called by libbotwrecomp.so through dlsym) ----------------------------------------------------
__attribute__((visibility("default"))) void botw_ohos_tick(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, gamepad_start_once);
    pthread_mutex_lock(&mu);
    publish_locked(1);
    pthread_mutex_unlock(&mu);
}
__attribute__((visibility("default"))) unsigned botw_ohos_touch_epoch(void) {
    pthread_mutex_lock(&mu); unsigned e = touch_epoch; pthread_mutex_unlock(&mu); return e;
}
__attribute__((visibility("default"))) int botw_ohos_touch_button(int id, uint64_t mask, int down, unsigned epoch) {
    pthread_mutex_lock(&mu);
    int i = touch_slot_locked(id, epoch, down);
    if (i >= 0) { if (down) { touches[i].stick = -1; touches[i].mask = mask; } else touches[i].used = 0; publish_locked(0); }
    pthread_mutex_unlock(&mu);
    return i >= 0 || !down;
}
__attribute__((visibility("default"))) int botw_ohos_touch_stick(int id, int side, float x, float y, unsigned epoch) {
    pthread_mutex_lock(&mu);
    int i = side == 0 || side == 1 ? touch_slot_locked(id, epoch, 1) : -1;
    if (i >= 0) { touches[i].stick = side; touches[i].mask = 0; touches[i].x = x; touches[i].y = y; publish_locked(0); }
    pthread_mutex_unlock(&mu);
    return i >= 0;
}
__attribute__((visibility("default"))) int botw_ohos_touch_look(int id, float dx, float dy, unsigned epoch) {
    if (!isfinite(dx) || !isfinite(dy)) return 0;
    pthread_mutex_lock(&mu);
    int ok = epoch == touch_epoch;
    if (ok) {
        look_config();
        if (look.id != id || look.epoch != epoch) { look.id = id; look.epoch = epoch; }
        if (!look.pending[0] && !look.pending[1] && !look.out[0] && !look.out[1]) look.last_ns = now_ns() - 33000000ull;
        look.pending[0] = fmax(-LOOK_MAX, fmin(LOOK_MAX, look.pending[0] + (double)dx * look_speed));
        look.pending[1] = fmax(-LOOK_MAX, fmin(LOOK_MAX, look.pending[1] + (double)dy * look_speed));
    }
    pthread_mutex_unlock(&mu);
    return ok;
}
__attribute__((visibility("default"))) int botw_ohos_touch_release(int id, unsigned epoch, int cancel) {
    pthread_mutex_lock(&mu);
    if (id == look.id && epoch == look.epoch) {
        look.id = -1;
        if (cancel) { look.pending[0] = look.pending[1] = 0; look.out[0] = look.out[1] = 0; }
        pthread_mutex_unlock(&mu);
        return 1;
    }
    int i = touch_slot_locked(id, epoch, 0);
    if (i >= 0) { touches[i].used = 0; publish_locked(0); }
    pthread_mutex_unlock(&mu);
    return i >= 0;
}
__attribute__((visibility("default"))) void botw_ohos_pad_key(int bit, int down) {
    if (bit < 0 || bit > SW_DOWN) return;
    pthread_mutex_lock(&mu); key_locked(bit, down); seen = 1; publish_locked(0); pthread_mutex_unlock(&mu);
}
// The kit's connect callback is missed occasionally when a pad connects just before or during startup. Poll the
// connected-device list at most once a second while no pad is known so the virtual controls still hide within ~1 s.
static void gamepad_rescan_if_needed(void) {
    if (available <= 0) return;
    pthread_mutex_lock(&mu);
    int need = devices == 0 && !hw_seen;
    pthread_mutex_unlock(&mu);
    if (!need) return;
    uint64_t now = mono_ns_now();
    if (last_rescan_ns && now - last_rescan_ns < 1000000000ull) return;
    last_rescan_ns = now;
    int n = 0;
    char first[sizeof device_name] = "";
    GameDevice_AllDeviceInfos *list = NULL;
    if (p_all_devices && p_count_devices && p_all_devices(&list) == GAME_CONTROLLER_SUCCESS && list) {
        int32_t total = 0;
        if (p_count_devices(list, &total) != GAME_CONTROLLER_SUCCESS) total = 0;
        for (int32_t i = 0; i < total; i++) {
            GameDevice_DeviceInfo *info = NULL;
            if (!p_get_device_info || p_get_device_info(list, i, &info) != GAME_CONTROLLER_SUCCESS || !info) continue;
            int pad = 1;
            GameDevice_DeviceType dt = GAME_PAD;
            if (p_info_type && p_info_type(info, &dt) == GAME_CONTROLLER_SUCCESS && dt == UNKNOWN) {
                char *nm = NULL;
                pad = p_info_name && p_info_name(info, &nm) == GAME_CONTROLLER_SUCCESS && name_looks_like_gamepad(nm);
            }
            if (pad) {
                n++;
                if (!first[0] && p_info_name) {
                    char *nm = NULL;
                    if (p_info_name(info, &nm) == GAME_CONTROLLER_SUCCESS && nm)
                        snprintf(first, sizeof first, "%s", nm);
                }
            }
            if (p_info_destroy) p_info_destroy(&info);
        }
        if (p_destroy_all_devices) p_destroy_all_devices(&list);
    }
    if (n > 0) {
        pthread_mutex_lock(&mu);
        if (devices == 0) {
            devices = n;
            if (first[0]) memcpy(device_name, first, sizeof device_name);
        }
        pthread_mutex_unlock(&mu);
    }
}

__attribute__((visibility("default"))) int botw_ohos_gamepad_status(char *name, size_t cap) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, gamepad_start_once);
    gamepad_rescan_if_needed();
    pthread_mutex_lock(&mu);
    int n = available > 0 ? (devices > 0 ? devices : (hw_seen ? 1 : 0)) : -1;
    if (cap) snprintf(name, cap, "%s", device_name);
    pthread_mutex_unlock(&mu);
    return n;
}
__attribute__((visibility("default"))) void botw_ohos_boot_status(char *stage, size_t stage_cap, char *detail, size_t detail_cap,
                                                                 double *done, double *total, int *items, double *frames, double *elapsed) {
    static struct timespec t0;
    if (!t0.tv_sec) clock_gettime(CLOCK_MONOTONIC, &t0);
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    double sec = (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) / 1e9;
    double fr = (double)renderer_present_count();
    snprintf(stage, stage_cap, "%s", fr > 0 ? "shader warm-up" : "initializing game modules");
    snprintf(detail, detail_cap, "%s", fr > 0 ? "" : "runtime boot");
    *done = 0; *total = 0; *items = 0;
    *frames = fr; *elapsed = sec > 0 ? sec : 0;
}