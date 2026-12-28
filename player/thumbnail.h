#pragma once

#include <stdbool.h>

#include <stdbool.h>
#include <stdint.h>

struct MPContext;
struct mp_cancel;
struct mp_image;
struct mp_sws_context;
struct mpv_node;

void mp_thumbnails_start(struct MPContext *mpctx);
void mp_thumbnails_file_loaded(struct MPContext *mpctx);
void mp_thumbnails_stop(struct MPContext *mpctx);
void mp_thumbnails_uninit(struct MPContext *mpctx);
void mp_thumbnails_update(struct MPContext *mpctx);
int mp_thumbnails_info(struct MPContext *mpctx, int action, void *arg);
void cmd_thumbnail(void *p);
void cmd_thumbnail_reload(void *p);

bool thumb_hdr_prepare(struct mp_image *img);
struct mp_image *thumb_hdr_to_sdr(struct mp_sws_context *sws, struct mp_image *src,
                                  int w, int h);
