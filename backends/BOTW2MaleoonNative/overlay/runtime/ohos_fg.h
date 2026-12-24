// OHOS experimental frame generation hooks shared with exec.c (see ohos_fg.c).
#pragma once

// End of the scene G-buffer pass: copy its depth attachment into the persistent FG depth image.
void ohos_fg_scene_depth(void *cb, void *image, int format, unsigned w, unsigned h, unsigned samples);
// Scene UBO callback (vertex slot 5, 320 bytes): remember the camera view-projection for frame generation.
void ohos_fg_capture_vp(const float *u, unsigned long long size);