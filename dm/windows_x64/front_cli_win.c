// Headless CLI front end for dm/windows_x64 (Phase W2.1 verification).
// SPDX-License-Identifier: MIT
#include "dm.h"
#include "front.h"
#include "nvn_obj.h"

void front_run(void (*guest)(void)) {
    guest();
}
void *front_metal_layer(void) { return NULL; }
int front_has_window(void) { return 0; }
int front_screen_max_fps(void) { return 0; }
int front_ctrl_support(int min, int max) { (void)min; (void)max; return -1; }
void front_screen_match(int fps) { (void)fps; }
void front_progress(const char *title, long done, long total) {
    if (title) LOG("progress: %s %ld / %ld", title, done, total);
}
int front_text_input(const char *title, const char *sub, const char *guide, const char *initial,
                     int max_chars, char *out, int out_cap) {
    (void)title; (void)sub; (void)guide; (void)initial; (void)max_chars; (void)out; (void)out_cap;
    return -1;
}
void front_android_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void front_windows_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
uint64_t front_vsync(uint64_t *refresh) { if (refresh) *refresh = 0; return 0; }
