"""Materialize the OHOS runtime source tree: upstream + overlay + mobile-guard rewrite.

Usage: python stage_ohos_runtime.py [--out DIR]
  default out: <repo>/work/botwrecomp-ohos/src

Sources:
  - backends/botwrecomp/upstream/           (pinned BOTWRecompAndroid)
  - backends/botwrecomp/overlay/            (files owned by the OHOS port, copied over upstream)
Rules:
  - `#ifdef __ANDROID__` in generic runtime files is widened to `#if defined(__ANDROID__) || defined(__OHOS__)`
    so the mobile feature paths (1.3 feature probing, depth16, fps modes, touch controls, ...) compile on OHOS.
  - Android-only / JNI / adrenotools / lsfg / UI(.mm) files are left untouched (compiled only for Android).
  - Files under overlay/runtime are maintained by hand and never rewritten here.
"""
import argparse
import pathlib
import re
import shutil

HERE = pathlib.Path(__file__).resolve().parent
BACKEND = HERE.parent
REPO = BACKEND.parents[1]

# files whose guards are NOT rewritten
SKIP = {
    "runtime/platform.h",
    "runtime/paths.c",
    "runtime/nvn/vulkan/device.c",
    "runtime/nvn/vulkan/vk.h",
    "runtime/platform/openharmony.c",
    "runtime/platform/android.c",
    "runtime/platform/android_voice_opus.c",
    "runtime/nvn/vulkan/android_driver.c",
    "runtime/hle/motion.c",
    "runtime/watch_map.c",
    "runtime/coop_net.c",
}
SKIP_PREFIX = ("runtime/nvn/vulkan/lsfg/",)
SKIP_SUFFIX = ("runtime/ui/coop_menu.h",)  # header shared with runtime (coop_net.c sees the enum only when widened)


def widen_guards(s: str) -> str:
    tail = r"([ \t]*(?://.*)?)$"
    s = re.sub(r"^([ \t]*)#ifdef __ANDROID__" + tail, r"\1#if defined(__ANDROID__) || defined(__OHOS__)\2", s, flags=re.M)
    s = re.sub(r"^([ \t]*)#if defined\(__ANDROID__\)" + tail, r"\1#if defined(__ANDROID__) || defined(__OHOS__)\2", s, flags=re.M)
    s = re.sub(r"^([ \t]*)#ifndef __ANDROID__" + tail, r"\1#if !defined(__ANDROID__) && !defined(__OHOS__)\2", s, flags=re.M)
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(REPO / "work" / "botwrecomp-ohos" / "src"))
    a = ap.parse_args()
    out = pathlib.Path(a.out)
    up = BACKEND / "upstream"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    # upstream tree pieces used by the runtime build
    for part in ("runtime", "third_party", "tools/android/common"):
        src = up / part
        if src.exists():
            shutil.copytree(src, out / part, dirs_exist_ok=True)
    (out / "android").mkdir(parents=True, exist_ok=True)
    shutil.copytree(up / "android" / "common", out / "android" / "common", dirs_exist_ok=True)
    changed = 0
    for p in sorted((out / "runtime").rglob("*")):
        if p.suffix not in (".c", ".h", ".cpp", ".mm"):
            continue
        rel = str(p.relative_to(out)).replace("\\", "/")
        if rel == "runtime/ui/menu.mm":
            # touch_controls.mm (menu button) calls menu_request_close(): keep its definition on OHOS too
            # (only this one guard; the rest of menu.mm's Android blocks use JNI and stay Android-only)
            raw = p.read_text(encoding="utf-8", errors="surrogateescape")
            b_old = '#ifdef __ANDROID__\nstatic void set_open(bool open);\nextern "C" void menu_request_close(void)'
            b_new = '#if defined(__ANDROID__) || defined(__OHOS__)\nstatic void set_open(bool open);\nextern "C" void menu_request_close(void)'
            if b_old in raw:
                raw = raw.replace(b_old, b_new, 1)
            # OHOS: the full performance overlay (perf_overlay.mm) is compiled for OHOS; also enable the two
            # menu.mm guards that show its Show FPS settings block and call perf_overlay_draw(). The other
            # Android-only blocks in menu.mm (JNI touch controls etc.) stay Android-only.
            fps_settings_old = ('#ifdef __ANDROID__\n    opt_toggle("Show FPS", &g_settings.show_fps, false,\n'
                                '               "Shows the performance overlay:')
            fps_settings_new = ('#if defined(__ANDROID__) || defined(__OHOS__)\n'
                                '    opt_toggle("Show FPS", &g_settings.show_fps, false,\n'
                                '               "Shows the performance overlay:')
            fps_draw_old = '#ifdef __ANDROID__\n    // (the full performance overlay: ui/perf_overlay.mm'
            fps_draw_new = '#if defined(__ANDROID__) || defined(__OHOS__)\n    // (the full performance overlay: ui/perf_overlay.mm'
            if fps_settings_old not in raw or fps_draw_old not in raw:
                raise RuntimeError("menu.mm OHOS perf-overlay guard patterns not found (upstream changed?)")
            raw = raw.replace(fps_settings_old, fps_settings_new, 1)
            raw = raw.replace(fps_draw_old, fps_draw_new, 1)
            p.write_text(raw, encoding="utf-8", errors="surrogateescape")
            changed += 1
            continue
        if rel in SKIP or rel.startswith("runtime/nvn/vulkan/lsfg/") or (rel.startswith("runtime/ui/") and rel not in ("runtime/ui/coop_menu.h", "runtime/ui/touch_controls.mm", "runtime/ui/perf_overlay.mm")):
            continue
        if rel == "runtime/nvn/vulkan/shaders.c":
            # OHOS HDR: the final compose/rotate pass uses present.frag with push constants a.z > 0.5 to convert the SDR
            # frame (game + ImGui/overlay) to BT.2020 + PQ. a.w is paper-white nits; tune = {curve_on, gamma,
            # highlight_gain, knee}. curve_on=0 keeps the legacy linear paper-white mapping; curve_on=1 applies a
            # BT.2446 Method B style OOTF gamma + Hermite shoulder from linear knee up to highlight_gain (soft
            # highlight expansion to real HDR peaks; see ohos_hdr.c). Luminance scaling preserves hue/saturation.
            raw = p.read_text(encoding="utf-8", errors="surrogateescape")
            old = r'''    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = vec4(texture(t, uv).rgb, 1.0); }\n";
    }'''
            new = r'''    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; vec4 tune; } pc;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 oh_srgb_to_lin(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "vec3 oh_pq(vec3 v) {\n"
               "    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;\n"
               "    vec3 p = pow(max(v, vec3(0.0)), vec3(m1));\n"
               "    return pow((c1 + c2 * p) / (1.0 + c3 * p), vec3(m2));\n"
               "}\n"
               "void main() {\n"
               "    vec3 c = texture(t, uv).rgb;\n"
               "    if (pc.a.z > 0.5) {\n"
               "        vec3 lin = oh_srgb_to_lin(clamp(c, 0.0, 1.0));\n"
               "        float white = pc.a.w > 1.0 ? pc.a.w : 203.0;\n"
               "        float curve_on = pc.tune.x;\n"
               "        float gamma = pc.tune.y > 0.01 ? pc.tune.y : 1.0;\n"
               "        float gain = pc.tune.z > 0.01 ? pc.tune.z : 1.0;\n"
               "        float knee = clamp(pc.tune.w > 0.01 ? pc.tune.w : 0.60, 0.10, 0.95);\n"
               "        float Y = dot(lin, vec3(0.2126, 0.7152, 0.0722));\n"
               "        float Yout = Y;\n"
               "        if (curve_on > 0.5) {\n"
               "            float Yg = pow(clamp(Y, 0.0, 1.0), gamma);\n"
               "            Yout = Yg;\n"
               "            if (Yg > knee && abs(gain - 1.0) > 0.0001) {\n"
               "                float t = clamp((Yg - knee) / (1.0 - knee), 0.0, 1.0);\n"
               "                float t2 = t * t, t3 = t2 * t;\n"
               "                float h00 = 2.0 * t3 - 3.0 * t2 + 1.0;\n"
               "                float h10 = t3 - 2.0 * t2 + t;\n"
               "                float h01 = -2.0 * t3 + 3.0 * t2;\n"
               "                Yout = h00 * knee + h10 * (1.0 - knee) + h01 * gain;\n"
               "            }\n"
               "        }\n"
               "        float sc = Y > 0.00001 ? Yout / Y : 1.0;\n"
               "        vec3 bt = mat3(0.6274039, 0.0690973, 0.0163914, 0.3292816, 0.9195404, 0.0880132, 0.0433138, 0.0113612, 0.8955953) * (lin * sc);\n"
               "        float lim = curve_on > 0.5 ? gain : 1.0;\n"
               "        float mx = max(bt.r, max(bt.g, bt.b));\n"
               "        if (mx > lim) bt *= lim / mx;\n"
               "        c = oh_pq(max(bt, vec3(0.0)) * (white / 10000.0));\n"
               "    }\n"
               "    o = vec4(c, 1.0);\n"
               "}\n";
    }'''
            if old not in raw:
                raise RuntimeError("shaders.c present.frag pattern not found (upstream changed?)")
            raw = raw.replace(old, new, 1)
            # OHOS perf: fuse Video > Color into the fast FXAA pass. b = (saturation, contrast, 1/brightness);
            # post_process only sets b when both FXAA and color grading are requested (and no LUT is active).
            fx_a_old = r'''               "layout(push_constant) uniform P { highp vec4 a; highp vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float lu(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"'''
            fx_a_new = r'''               "layout(push_constant) uniform P { highp vec4 a; highp vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float lu(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
               "vec3 grade(vec3 c) { float l = dot(c, vec3(0.2126, 0.7152, 0.0722)); vec3 x = mix(vec3(l), c, pc.b.x); x = (x - 0.5) * pc.b.y + 0.5; return pow(clamp(x, 0.0, 1.0), vec3(pc.b.z)); }\n"'''
            fx_b_old = r'''               "  if (range < max(0.0625, mx * 0.125)) { o = vec4(cM, 1.0); return; }\n"'''
            fx_b_new = r'''               "  if (range < max(0.0625, mx * 0.125)) { o = vec4(grade(cM), 1.0); return; }\n"'''
            fx_c_old = r'''               "  o = vec4(at(uv + (isH ? vec2(0.0, stepLen * f) : vec2(stepLen * f, 0.0))), 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "fxaa.frag")) {'''
            fx_c_new = r'''               "  o = vec4(grade(at(uv + (isH ? vec2(0.0, stepLen * f) : vec2(stepLen * f, 0.0)))), 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "fxaa.frag")) {'''
            if fx_a_old not in raw or fx_b_old not in raw or fx_c_old not in raw:
                raise RuntimeError("shaders.c fast fxaa.frag pattern not found (upstream changed?)")
            raw = raw.replace(fx_a_old, fx_a_new, 1).replace(fx_b_old, fx_b_new, 1).replace(fx_c_old, fx_c_new, 1)
            p.write_text(raw, encoding="utf-8", errors="surrogateescape")
            changed += 1
            continue
        raw = p.read_text(encoding="utf-8", errors="surrogateescape")
        new = widen_guards(raw)
        if rel == "runtime/ui/touch_controls.mm":
            # OHOS clang 15: C++ <stdatomic.h> (clang resource header) clashes with libc++'s <atomic>; only the
            # atomic_bool type and the _Atomic qualifier are used here.
            old_inc = "#include <stdatomic.h>\n"
            if old_inc in new:
                new = new.replace(old_inc, "#if !defined(__OHOS__)\n#include <stdatomic.h>\n#else\ntypedef _Atomic bool atomic_bool;\n#endif\n", 1)
            # OHOS perf overlay auto-transparency: a tap on the strip (perf_overlay.mm's gesture area) makes it
            # opaque for a few seconds; see overlay/runtime/ui/perf_overlay.mm (perf_overlay_tap, overlay_auto_transparent).
            decl_old = 'extern float g_perf_rect[4];  // where it was last drawn (pixels)\n'
            decl_new = (decl_old + 'extern "C" void perf_overlay_tap(void);  // OHOS perf_overlay.mm: opaque after a tap\n')
            tap_old = ('        if (e->type == SDL_EVENT_FINGER_UP && moved < slop && now - overlay_down_ms < 300) {  // a tap\n'
                       '            if (overlay_last_tap_ms && now - overlay_last_tap_ms < 350) {')
            tap_new = ('        if (e->type == SDL_EVENT_FINGER_UP && moved < slop && now - overlay_down_ms < 300) {  // a tap\n'
                       '            perf_overlay_tap();  // OHOS: make the perf overlay opaque for a few seconds\n'
                       '            if (overlay_last_tap_ms && now - overlay_last_tap_ms < 350) {')
            # OHOS: a mouse click on the strip does the same as a finger tap (HarmonyOS PC mouse / uitest click).
            sw_old = ('    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED: break;\n'
                      '    default: return false;\n')
            sw_new = ('    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED: break;\n'
                      '    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {  // OHOS: a mouse click on the perf overlay strip\n'
                      '        if (editing || menu_input_captured() || !g_settings.show_fps || e->button.button != SDL_BUTTON_LEFT) return false;\n'
                      '        const float *r = g_perf_rect;\n'
                      '        if (r[2] <= 0 || e->button.x < r[0] || e->button.x > r[0] + r[2] || e->button.y < r[1] || e->button.y > r[1] + r[3]) return false;\n'
                      '        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) perf_overlay_tap();  // OHOS: opaque for a few seconds\n'
                      '        return true;\n'
                      '    }\n'
                      '    default: return false;\n')
            if decl_old not in new or tap_old not in new or sw_old not in new:
                raise RuntimeError("touch_controls.mm OHOS auto-transparency patch patterns not found (upstream changed?)")
            new = new.replace(decl_old, decl_new, 1).replace(tap_old, tap_new, 1).replace(sw_old, sw_new, 1)
        if new != raw:
            p.write_text(new, encoding="utf-8", errors="surrogateescape")
            changed += 1
    # overlay files (owned by the port) copied over upstream last
    ov = BACKEND / "overlay"
    shutil.copytree(ov / "runtime", out / "runtime", dirs_exist_ok=True)
    shutil.copytree(ov / "compat", REPO / "work" / "botwrecomp-ohos" / "compat", dirs_exist_ok=True)
    print(f"staged {out} (guard-rewritten files: {changed})")


if __name__ == "__main__":
    main()