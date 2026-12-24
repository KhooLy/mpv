#pragma once

struct mp_log;

int tizen_dlog_tap_install(struct mp_log *log);
// Test only: hand each message of the TV's VR360 decoder to hear, and to nobody else.
int tizen_omx_tap(void (*hear)(const char *msg));
void tizen_dlog_tap_attach(struct mp_log *log);
