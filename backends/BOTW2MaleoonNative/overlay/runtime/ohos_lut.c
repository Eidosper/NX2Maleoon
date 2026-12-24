// BOTWRecomp OHOS: Adobe .cube 3D LUT parser (see ohos_lut.h).
#include "ohos_lut.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__OHOS__)
#include "rt.h"
#define LUT_LOG(...) LOG(__VA_ARGS__)
#else
#define LUT_LOG(...) ((void)0)
#endif

void ohos_lut_free(OhosLutData *d) {
    if (!d) return;
    free(d->rgba);
    memset(d, 0, sizeof *d);
}

static void trim_line(char *s) {
    char *h = strchr(s, '#');
    if (h) *h = '\0';
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static bool parse_three(const char *s, float out[3]) {
    return sscanf(s, "%f %f %f", &out[0], &out[1], &out[2]) == 3;
}

bool ohos_lut_load_cube(const char *path, OhosLutData *out) {
    if (!path || !out) return false;
    memset(out, 0, sizeof *out);
    out->domain_min[0] = out->domain_min[1] = out->domain_min[2] = 0.0f;
    out->domain_max[0] = out->domain_max[1] = out->domain_max[2] = 1.0f;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long bytes = ftell(f);
    if (bytes <= 0 || bytes > 32 * 1024 * 1024) {
        fclose(f);
        LUT_LOG("[lut] file rejected (size %ld)\n", bytes);
        return false;
    }
    rewind(f);

    uint32_t n = 0;
    size_t count = 0;
    float *rgba = NULL;
    char line[4096];
    bool bad = false;
    while (fgets(line, sizeof line, f)) {
        trim_line(line);
        if (line[0] == '\0') continue;
        if (!strncasecmp(line, "LUT_3D_SIZE", 11)) {
            char *p = line + 11;
            while (*p && isspace((unsigned char)*p)) p++;
            int v = atoi(p);
            if (v < 2 || v > 64) { bad = true; break; }
            if (n != 0 && (uint32_t)v != n) { bad = true; break; }
            n = (uint32_t)v;
            rgba = (float *)malloc((size_t)n * n * n * 4 * sizeof(float));
            if (!rgba) { bad = true; break; }
            continue;
        }
        if (!strncasecmp(line, "LUT_3D_INPUT_RANGE", 18)) {
            float r[2];
            if (sscanf(line + 18, "%f %f", &r[0], &r[1]) == 2 && r[0] != r[1]) {
                // (input range in file order: red, green, blue; handled below per channel)
            }
            continue;
        }
        if (!strncasecmp(line, "LUT_1D_SIZE", 11)) { bad = true; break; }  // 1D LUT not supported
        if (!strncasecmp(line, "DOMAIN_MIN", 10)) {
            float r[3];
            if (parse_three(line + 10, r)) memcpy(out->domain_min, r, sizeof r);
            continue;
        }
        if (!strncasecmp(line, "DOMAIN_MAX", 10)) {
            float r[3];
            if (parse_three(line + 10, r)) memcpy(out->domain_max, r, sizeof r);
            continue;
        }
        if (!strncasecmp(line, "TITLE", 5) || !strncasecmp(line, "LUT_3D_INPUT_RANGE", 18)) continue;
        if (!strncasecmp(line, "LUT_", 4)) continue;  // other metadata
        float rgb[3];
        if (!parse_three(line, rgb)) {
            // Non-numeric and not a known keyword: ignore compatible metadata lines.
            if (isalpha((unsigned char)line[0])) continue;
            continue;
        }
        if (n == 0) { bad = true; break; }  // entries before LUT_3D_SIZE
        if (count >= (size_t)n * n * n) { bad = true; break; }
        rgba[count * 4 + 0] = rgb[0];
        rgba[count * 4 + 1] = rgb[1];
        rgba[count * 4 + 2] = rgb[2];
        rgba[count * 4 + 3] = 1.0f;
        count++;
    }
    fclose(f);
    if (bad || !rgba || n == 0 || count != (size_t)n * n * n) {
        LUT_LOG("[lut] parse failed: n=%u entries=%zu/%zu bad=%d\n", n, count, (size_t)n * n * n, bad ? 1 : 0);
        free(rgba);
        return false;
    }
    // Validate domain.
    for (int i = 0; i < 3; i++) {
        if (!(out->domain_max[i] > out->domain_min[i])) {
            out->domain_min[i] = 0.0f;
            out->domain_max[i] = 1.0f;
        }
    }
    out->size = n;
    out->rgba = rgba;
    LUT_LOG("[lut] loaded %s: %ux%ux%u domain %.2f..%.2f\n", path, n, n, n, out->domain_min[0], out->domain_max[0]);
    return true;
}