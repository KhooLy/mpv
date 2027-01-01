#pragma once

struct mp_log;

int tizen_dlog_tap_install(struct mp_log *log);
void tizen_dlog_tap_attach(struct mp_log *log);
unsigned tizen_dlog_tap_late_pictures(void);
