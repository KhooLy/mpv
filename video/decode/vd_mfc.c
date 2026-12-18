#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>

#include "common/common.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "video/mp_image.h"

#define FIRST_DEVICE 10
#define LAST_DEVICE 14
#define STAGE_SIZE (8 << 20)
#define DRAIN_MS 400
#define IN_MAX 32
#define OUT_MAX 6

#define CID_MODE 0x991201
#define CID_ALIGN 0x991205
#define CID_START 0x991202
#define EXT_CLASS 0xa20000
#define EXT_RESET 0xa20003
#define EXT_INIT 0xa20001
#define EXT_FRAME 0xa20014

#define FOURCC_WVC1 v4l2_fourcc('W', 'V', 'C', '1')

struct frame {
    int index;
    int64_t pts_us;
    int yoff, uvoff;
    int w, h;
    int ypitch, uvpitch;
};

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct mp_codec_params *codec;
    struct mp_filter *filter;
    struct mp_image_params params;
    int w, h;

    uint8_t *header;
    int header_len;

    int fd;
    int dev;
    uint8_t *pool;
    size_t pool_len;
    uint8_t *stage;
    uint8_t *buf;
    size_t buf_size;
    bool need_header;
    bool queued;

    pthread_t feed_thread, recv_thread;
    atomic_bool eos_sent;
    _Atomic int64_t last_out;
    bool running;
    atomic_bool stop;
    pthread_mutex_t mu;
    struct demux_packet *in[IN_MAX];
    int in_n;
    struct mp_image *out[OUT_MAX];
    int out_n;
    bool eos_req;
    bool drained;
    bool failed;

    bool need_keyframe;
    int emitted;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const uint8_t *find_marker(const uint8_t *d, int size, uint8_t code)
{
    for (int n = 0; n + 4 <= size; n++) {
        if (d[n] == 0 && d[n + 1] == 0 && d[n + 2] == 1 && d[n + 3] == code)
            return d + n;
    }
    return NULL;
}

static bool ctl(int fd, uint32_t id, int value)
{
    struct v4l2_control c = {.id = id, .value = value};
    return ioctl(fd, VIDIOC_S_CTRL, &c) == 0;
}

static bool init_device(struct priv *p, int fd)
{
    static const uint32_t events[] = {
        0x8000001, 0x8000003, 0x8000006, 0x8000007,
        0x8000008, 0x8000009, 0x800000a, 0x8000016,
    };

    struct v4l2_requestbuffers rb = {
        .count = 1,
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(fd, VIDIOC_REQBUFS, &rb) < 0)
        return false;
    for (int n = 0; n < MP_ARRAY_SIZE(events); n++) {
        struct v4l2_event_subscription sub = {.type = events[n]};
        ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    }

    struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    fmt.fmt.pix.pixelformat = FOURCC_WVC1;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0)
        return false;
    ctl(fd, CID_MODE, 6);
    ctl(fd, CID_ALIGN, 128);

    uint32_t init[10] = {0, 0, p->w, p->h, 0x001e0000, 0x00010000, 1, 0, 0, 0};
    struct v4l2_ext_control ec[2];
    memset(ec, 0, sizeof(ec));
    ec[0].id = EXT_RESET;
    ec[1].id = EXT_INIT;
    ec[1].size = sizeof(init);
    ec[1].string = (char *)init;
    struct v4l2_ext_controls ecs = {.ctrl_class = EXT_CLASS, .count = 2, .controls = ec};
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &ecs) < 0)
        return false;

    ctl(fd, CID_START, 0);
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    return ioctl(fd, VIDIOC_STREAMON, &type) == 0;
}

static bool open_device(struct priv *p)
{
    for (int n = FIRST_DEVICE; n <= LAST_DEVICE; n++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/video%d", n);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (init_device(p, fd)) {
            MP_VERBOSE(p, "using %s\n", path);
            p->fd = fd;
            p->dev = n;
            return true;
        }
        close(fd);
    }
    return false;
}

static void close_device(struct priv *p)
{
    if (p->pool) {
        munmap(p->pool, p->pool_len);
        p->pool = NULL;
    }
    if (p->fd >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(p->fd, VIDIOC_STREAMOFF, &type);
        close(p->fd);
        p->fd = -1;
    }
}

static int feed(struct priv *p, const uint8_t *data, int len, int64_t pts_us)
{
    if (len > STAGE_SIZE)
        return -EFBIG;
    struct v4l2_buffer db = {
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .memory = V4L2_MEMORY_USERPTR,
    };
    ioctl(p->fd, VIDIOC_DQBUF, &db);
    p->queued = false;
    memcpy(p->stage, data, len);
    struct v4l2_buffer ib = {
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .index = 0,
        .memory = V4L2_MEMORY_USERPTR,
        .length = len,
    };
    ib.m.userptr = (unsigned long)p->stage;
    ib.timestamp.tv_sec = pts_us / 1000000;
    ib.timestamp.tv_usec = pts_us % 1000000;
    if (ioctl(p->fd, VIDIOC_QBUF, &ib) < 0) {
        int err = errno;
        MP_ERR(p, "qbuf failed on video%d: %s, %d bytes, pts %lld us, queued %d, head %02x %02x %02x %02x %02x\n",
               p->dev, strerror(err), len, (long long)pts_us, p->queued, data[0], data[1], data[2], data[3], data[4]);
        return -err;
    }
    p->queued = true;
    return 0;
}

static bool map_pool(struct priv *p)
{
    struct v4l2_plane planes[2];
    struct v4l2_buffer qb = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .index = 0,
        .memory = V4L2_MEMORY_MMAP,
        .length = 2,
        .m.planes = planes,
    };
    memset(planes, 0, sizeof(planes));
    if (ioctl(p->fd, VIDIOC_QUERYBUF, &qb) < 0 || !planes[0].length)
        return false;
    void *map = mmap(NULL, planes[0].length, PROT_READ, MAP_SHARED, p->fd,
                     planes[0].m.mem_offset);
    if (map == MAP_FAILED)
        return false;
    p->pool = map;
    p->pool_len = planes[0].length;
    return true;
}

static int receive(struct priv *p, struct frame *out)
{
    struct v4l2_event ev;
    while (ioctl(p->fd, VIDIOC_DQEVENT, &ev) == 0)
        ;

    struct v4l2_plane planes[2];
    struct v4l2_buffer ob = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .memory = V4L2_MEMORY_MMAP,
        .length = 2,
        .m.planes = planes,
    };
    memset(planes, 0, sizeof(planes));
    if (ioctl(p->fd, VIDIOC_DQBUF, &ob) < 0)
        return errno == EAGAIN ? 0 : -errno;

    uint32_t info[146];
    struct v4l2_ext_control fc = {.id = EXT_FRAME, .size = sizeof(info)};
    fc.string = (char *)info;
    struct v4l2_ext_controls fcs = {.ctrl_class = EXT_CLASS, .count = 1, .controls = &fc};
    memset(info, 0, sizeof(info));
    bool ok = ioctl(p->fd, VIDIOC_G_EXT_CTRLS, &fcs) == 0;

    *out = (struct frame){
        .index = ob.index,
        .pts_us = (int64_t)ob.timestamp.tv_sec * 1000000 + ob.timestamp.tv_usec,
        .yoff = planes[0].data_offset,
        .uvoff = planes[1].data_offset,
        .w = ok ? info[3] : 0,
        .h = ok ? info[4] : 0,
        .ypitch = ok ? info[22] : 0,
        .uvpitch = ok ? info[23] : 0,
    };
    return 1;
}

static void release(struct priv *p, int index)
{
    struct v4l2_buffer rb = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .index = index,
        .memory = V4L2_MEMORY_MMAP,
    };
    ioctl(p->fd, VIDIOC_QBUF, &rb);
}

static struct mp_image *to_image(struct priv *p, const struct frame *fr)
{
    if (!p->pool && !map_pool(p))
        return NULL;
    if (fr->w <= 0 || fr->h <= 0 || !fr->ypitch || !fr->uvpitch)
        return NULL;
    size_t need = MPMAX((size_t)fr->yoff + (size_t)fr->ypitch * fr->h,
                        (size_t)fr->uvoff + (size_t)fr->uvpitch * ((fr->h + 1) / 2));
    if (need > p->pool_len)
        return NULL;

    struct mp_image *mpi = mp_image_alloc(IMGFMT_NV12, fr->w, fr->h);
    if (!mpi)
        return NULL;
    for (int y = 0; y < fr->h; y++)
        memcpy(mpi->planes[0] + y * mpi->stride[0],
               p->pool + fr->yoff + (size_t)y * fr->ypitch, fr->w);
    for (int y = 0; y < (fr->h + 1) / 2; y++)
        memcpy(mpi->planes[1] + y * mpi->stride[1],
               p->pool + fr->uvoff + (size_t)y * fr->uvpitch, fr->w);
    mp_image_set_params(mpi, &p->params);
    mpi->pts = fr->pts_us / 1e6;
    return mpi;
}

static size_t build(struct priv *p, const struct demux_packet *pkt)
{
    const uint8_t *d = pkt->buffer;
    bool has_start = pkt->len >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 1;
    bool has_header = has_start && d[3] == 0x0f;
    bool add_header = p->need_header && !has_header && p->header_len;
    size_t total = pkt->len + (has_start ? 0 : 4) + (add_header ? p->header_len : 0);

    if (total > p->buf_size) {
        p->buf = talloc_realloc(p, p->buf, uint8_t, total);
        p->buf_size = total;
    }
    size_t pos = 0;
    if (add_header) {
        memcpy(p->buf, p->header, p->header_len);
        pos = p->header_len;
    }
    if (!has_start) {
        static const uint8_t frame_start[] = {0, 0, 1, 0x0d};
        memcpy(p->buf + pos, frame_start, 4);
        pos += 4;
    }
    memcpy(p->buf + pos, d, pkt->len);
    p->need_header = false;
    return total;
}

static void fail(struct priv *p)
{
    pthread_mutex_lock(&p->mu);
    p->failed = true;
    pthread_mutex_unlock(&p->mu);
    mp_filter_wakeup(p->filter);
}

static void *feeder(void *arg)
{
    struct priv *p = arg;
    bool eos_sent = false;
    size_t last_len = 0;

    while (!atomic_load(&p->stop)) {
        struct demux_packet *pkt = NULL;
        bool want_eos = false;
        pthread_mutex_lock(&p->mu);
        if (p->in_n) {
            pkt = p->in[0];
            memmove(p->in, p->in + 1, sizeof(p->in[0]) * --p->in_n);
        } else {
            want_eos = p->eos_req && !eos_sent;
        }
        pthread_mutex_unlock(&p->mu);

        int res = 0;
        if (pkt) {
            mp_filter_wakeup(p->filter);
            size_t len = build(p, pkt);
            double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
            int64_t pts_us = pts == MP_NOPTS_VALUE || pts < 0 ? 0 : (int64_t)(pts * 1e6);
            talloc_free(pkt);
            last_len = len;
            res = feed(p, p->buf, len, pts_us);
        } else if (want_eos) {
            res = feed(p, p->stage, 0, 0);
            eos_sent = true;
            atomic_store(&p->eos_sent, true);
            atomic_store(&p->last_out, now_ms());
        } else {
            struct timespec nap = {.tv_nsec = 1000000};
            nanosleep(&nap, NULL);
        }
        if (res < 0 && !atomic_load(&p->stop)) {
            MP_ERR(p, "feeding a packet failed: %s (%d bytes)\n", strerror(-res), (int)last_len);
            fail(p);
            break;
        }
        pthread_mutex_lock(&p->mu);
        if (!p->eos_req)
            eos_sent = false;
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

static void *receiver(void *arg)
{
    struct priv *p = arg;

    while (!atomic_load(&p->stop)) {
        pthread_mutex_lock(&p->mu);
        bool room = p->out_n < OUT_MAX;
        pthread_mutex_unlock(&p->mu);

        if (room) {
            struct frame fr = {0};
            int r = receive(p, &fr);
            if (r < 0) {
                if (!atomic_load(&p->stop))
                    fail(p);
                break;
            }
            if (r > 0) {
                struct mp_image *mpi = to_image(p, &fr);
                release(p, fr.index);
                atomic_store(&p->last_out, now_ms());
                if (mpi) {
                    pthread_mutex_lock(&p->mu);
                    p->out[p->out_n++] = mpi;
                    pthread_mutex_unlock(&p->mu);
                    mp_filter_wakeup(p->filter);
                }
                continue;
            }
        }

        if (atomic_load(&p->eos_sent) && now_ms() - atomic_load(&p->last_out) >= DRAIN_MS) {
            atomic_store(&p->eos_sent, false);
            pthread_mutex_lock(&p->mu);
            p->drained = true;
            pthread_mutex_unlock(&p->mu);
            mp_filter_wakeup(p->filter);
        }

        struct pollfd pfd = {.fd = p->fd, .events = POLLIN | POLLPRI};
        poll(&pfd, 1, 2);
    }
    return NULL;
}

static bool start_worker(struct priv *p)
{
    atomic_store(&p->stop, false);
    atomic_store(&p->eos_sent, false);
    atomic_store(&p->last_out, now_ms());
    p->need_header = true;
    p->queued = false;
    p->running = pthread_create(&p->feed_thread, NULL, feeder, p) == 0;
    if (p->running && pthread_create(&p->recv_thread, NULL, receiver, p) != 0) {
        atomic_store(&p->stop, true);
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(p->fd, VIDIOC_STREAMOFF, &type);
        pthread_join(p->feed_thread, NULL);
        p->running = false;
    }
    return p->running;
}

static void stop_worker(struct priv *p)
{
    if (!p->running)
        return;
    atomic_store(&p->stop, true);
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    ioctl(p->fd, VIDIOC_STREAMOFF, &type);
    pthread_join(p->feed_thread, NULL);
    pthread_join(p->recv_thread, NULL);
    p->running = false;
}

static void clear_queues(struct priv *p)
{
    for (int n = 0; n < p->in_n; n++)
        talloc_free(p->in[n]);
    for (int n = 0; n < p->out_n; n++)
        talloc_free(p->out[n]);
    p->in_n = p->out_n = 0;
    p->eos_req = false;
    p->drained = false;
    p->failed = false;
}

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    pthread_mutex_lock(&p->mu);
    bool failed = p->failed;
    struct mp_image *mpi = NULL;
    bool eof = false;
    if (mp_pin_in_needs_data(f->ppins[1])) {
        if (p->out_n) {
            mpi = p->out[0];
            memmove(p->out, p->out + 1, sizeof(p->out[0]) * --p->out_n);
        } else if (p->drained) {
            p->drained = false;
            p->eos_req = false;
            eof = true;
        }
    }
    bool room = p->in_n < IN_MAX && !p->eos_req;
    pthread_mutex_unlock(&p->mu);

    if (failed) {
        mp_filter_internal_mark_failed(f);
        return;
    }
    if (mpi) {
        p->emitted++;
        mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
        mp_filter_internal_mark_progress(f);
        return;
    }
    if (eof) {
        MP_VERBOSE(p, "end of stream after %d frames\n", p->emitted);
        p->emitted = 0;
        mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
        return;
    }
    if (!room)
        return;

    struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
    if (frame.type == MP_FRAME_NONE)
        return;
    if (frame.type == MP_FRAME_EOF) {
        pthread_mutex_lock(&p->mu);
        p->eos_req = true;
        pthread_mutex_unlock(&p->mu);
        mp_filter_internal_mark_progress(f);
        return;
    }
    if (frame.type != MP_FRAME_PACKET) {
        mp_frame_unref(&frame);
        return;
    }
    struct demux_packet *pkt = frame.data;
    if (p->need_keyframe && !pkt->keyframe) {
        talloc_free(pkt);
        mp_filter_internal_mark_progress(f);
        return;
    }
    p->need_keyframe = false;
    pthread_mutex_lock(&p->mu);
    p->in[p->in_n++] = pkt;
    pthread_mutex_unlock(&p->mu);
    mp_filter_internal_mark_progress(f);
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;

    stop_worker(p);
    clear_queues(p);
    close_device(p);
    p->need_keyframe = true;
    if (!open_device(p)) {
        MP_ERR(p, "could not reopen the decoder\n");
        p->failed = true;
        return;
    }
    start_worker(p);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    stop_worker(p);
    clear_queues(p);
    close_device(p);
    free(p->stage);
    pthread_mutex_destroy(&p->mu);
}

static const struct mp_filter_info vd_mfc_filter = {
    .name = "vd_mfc",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    if (!codec->codec || strcmp(codec->codec, "vc1") != 0)
        return NULL;

    const uint8_t *extra = codec->extradata;
    int extra_size = codec->extradata_size;
    if (!extra_size && codec->lav_codecpar) {
        extra = codec->lav_codecpar->extradata;
        extra_size = codec->lav_codecpar->extradata_size;
    }
    const uint8_t *seq = extra ? find_marker(extra, extra_size, 0x0f) : NULL;
    if (!seq)
        return NULL;

    int w = codec->lav_codecpar && codec->lav_codecpar->width ? codec->lav_codecpar->width : codec->disp_w;
    int h = codec->lav_codecpar && codec->lav_codecpar->height ? codec->lav_codecpar->height : codec->disp_h;
    if (w <= 0 || h <= 0)
        return NULL;

    struct mp_filter *f = mp_filter_create(parent, &vd_mfc_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->codec = codec;
    p->filter = f;
    p->public.f = f;
    p->fd = -1;
    p->w = w;
    p->h = h;
    p->need_keyframe = true;
    pthread_mutex_init(&p->mu, NULL);
    p->header_len = extra + extra_size - seq;
    p->header = talloc_memdup(p, (void *)seq, p->header_len);
    p->stage = malloc(STAGE_SIZE);
    if (!p->stage || !open_device(p)) {
        talloc_free(f);
        return NULL;
    }

    p->params = (struct mp_image_params){
        .imgfmt = IMGFMT_NV12,
        .w = codec->disp_w > 0 ? codec->disp_w : w,
        .h = codec->disp_h > 0 ? codec->disp_h : h,
        .p_w = codec->par_w > 0 ? codec->par_w : 1,
        .p_h = codec->par_h > 0 ? codec->par_h : 1,
        .color = codec->color,
        .repr = codec->repr,
        .chroma_location = codec->chroma_location,
        .rotate = codec->rotate,
    };

    if (!start_worker(p)) {
        talloc_free(f);
        return NULL;
    }
    MP_VERBOSE(p, "vc1 %dx%d on the MFC decoder\n", w, h);
    return &p->public;
}

const struct mp_decoder_fns vd_mfc = {
    .create = create,
};
