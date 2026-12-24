// OHOS UI shims: parts of the Android UI that are not built on OHOS yet.
// Co-op voice (opus / JNI voice codec) is out of scope for now, so the microphone button on the touch overlay has no
// state and draws nothing; the touch overlay (ui/touch_controls.mm) still links against these.
#include "coop_menu.h"

int coop_voice_touch_state() { return 0; }
void coop_voice_touch_input(int value) { (void)value; }
void coop_voice_mic_icon(ImDrawList *dl, ImVec2 center, float scale, ImU32 color, bool crossed) {
    (void)dl; (void)center; (void)scale; (void)color; (void)crossed;
}