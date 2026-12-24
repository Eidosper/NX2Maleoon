// BOTWRecomp OHOS: Adobe .cube 3D LUT loader (CPU side; no Vulkan dependency).
// The imported file lives at files/lut.cube (CWD of the runtime); exec.c uploads it as a 3D texture and applies it
// in the final post pass (Video > 3D LUT).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t size;       // LUT_3D_SIZE (2..64)
    float *rgba;         // size^3 RGBA floats, red fastest, green next, blue slowest (cube file order)
    float domain_min[3];
    float domain_max[3];
} OhosLutData;

// Parses a .cube 3D LUT. Returns false on parse errors (1D LUT, size out of range, bad entry count, IO error).
bool ohos_lut_load_cube(const char *path, OhosLutData *out);
void ohos_lut_free(OhosLutData *d);

#ifdef __cplusplus
}
#endif