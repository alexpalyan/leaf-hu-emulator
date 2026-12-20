/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Expose POSIX threads and signal masks under the strict -std=c11 build. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
/*
 * Software triangle rasterization adapted from albertbm's qy8gl plugin,
 * QEMU PR #5, commit 669b76a47114dc653556b5910b4a62c9c66ed886.
 * The shader-specific fragment-color branches and DU frame overlay are not
 * included; fragment colors are supplied by the qy8r program interpreter.
 */
#include "qy8r_sw_raster.h"

#include <math.h>
#include <string.h>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#define QY8R_SW_HAVE_THREADS 1
#endif

static int wrap_coord(int coord, int size, int mode)
{
    if (mode == 0x2901) {
        coord %= size;
        return coord < 0 ? coord + size : coord;
    }
    if (mode == 0x8370) {
        int period = size * 2;

        coord %= period;
        if (coord < 0) {
            coord += period;
        }
        return coord < size ? coord : period - coord - 1;
    }
    if (coord < 0) {
        return 0;
    }
    return coord >= size ? size - 1 : coord;
}

static float texel(const qy8r_sw_texture *texture, int x, int y, int c)
{
    size_t offset;

    x = wrap_coord(x, texture->width, texture->wrap_s);
    y = wrap_coord(y, texture->height, texture->wrap_t);
    offset = ((size_t)y * texture->width + x) * 4 + c;
    return texture->rgba[offset] / 255.0f;
}

int qy8r_sw_sample_texture(const qy8r_sw_texture *texture, float u, float v,
                           float rgba[4])
{
    int filter;

    if (!texture || !texture->rgba || texture->width < 1 ||
        texture->height < 1 || !rgba) {
        return 0;
    }
    filter = texture->mag_filter;
    if (filter == 0x2600 || filter == 0x2700 || filter == 0x2702) {
        int x = (int)floorf(u * texture->width);
        int y = (int)floorf(v * texture->height);

        for (int c = 0; c < 4; c++) {
            rgba[c] = texel(texture, x, y, c);
        }
        return 1;
    }

    u = u * texture->width - 0.5f;
    v = v * texture->height - 0.5f;
    int x0 = (int)floorf(u);
    int y0 = (int)floorf(v);
    float fx = u - x0;
    float fy = v - y0;
    for (int c = 0; c < 4; c++) {
        float a = texel(texture, x0, y0, c);
        float b = texel(texture, x0 + 1, y0, c);
        float d = texel(texture, x0, y0 + 1, c);
        float e = texel(texture, x0 + 1, y0 + 1, c);

        rgba[c] = (a + (b - a) * fx) * (1.0f - fy) + (d + (e - d) * fx) * fy;
    }
    return 1;
}

static float blend_factor(int factor, const float *src, const float *dst,
                          const float *constant, int channel)
{
    switch (factor) {
    case 0x0000:
        return 0.0f;
    case 0x0001:
        return 1.0f;
    case 0x0300:
        return src[channel];
    case 0x0301:
        return 1.0f - src[channel];
    case 0x0302:
        return src[3];
    case 0x0303:
        return 1.0f - src[3];
    case 0x0304:
        return dst[3];
    case 0x0305:
        return 1.0f - dst[3];
    case 0x0306:
        return dst[channel];
    case 0x0307:
        return 1.0f - dst[channel];
    case 0x8001:
        return constant[channel];
    case 0x8002:
        return 1.0f - constant[channel];
    case 0x8003:
        return constant[3];
    case 0x8004:
        return 1.0f - constant[3];
    default:
        return 1.0f;
    }
}

static uint8_t quantize(float value)
{
    if (!(value > 0.0f)) {
        return 0;
    }
    if (value >= 1.0f) {
        return 255;
    }
    return (uint8_t)(value * 255.0f + 0.5f);
}

/* Run the fragment shader for one pixel and blend it into the surface. */
static int shade_pixel(qy8r_sw_surface *surface, int x, int y,
                       const float *varying, size_t varying_count,
                       qy8r_sw_fragment_fn fragment, void *opaque,
                       const qy8r_sw_blend *blend)
{
    float src[4], dst[4];
    uint8_t *dst8 = surface->rgba + ((size_t)y * surface->width + x) * 4;
    int drawn = fragment(opaque, varying, varying_count, src);

    if (drawn <= 0) {
        return !drawn;
    }
    for (int c = 0; c < 4; c++) {
        dst[c] = dst8[c] / 255.0f;
    }
    for (int c = 0; c < 4; c++) {
        float value = src[c];

        if (blend->enabled) {
            int sf = c < 3 ? blend->src_rgb : blend->src_alpha;
            int df = c < 3 ? blend->dst_rgb : blend->dst_alpha;

            value = src[c] * blend_factor(sf, src, dst, blend->color, c) +
                    dst[c] * blend_factor(df, src, dst, blend->color, c);
        }
        dst8[c] = quantize(value);
    }
    return 1;
}

/*
 * Triangles are rasterized row by row.  Every pixel is shaded independently
 * and writes only its own destination bytes, so rows can be handed to
 * several host threads without changing a single output value.  Large
 * triangles (full-screen UI quads, big glyph runs) dominate the guest GPU
 * workload, so they are shared with a small worker pool; the calling thread
 * always takes part and the call returns only when every row is done.
 */
typedef struct raster_job {
    qy8r_sw_surface *surface;
    const qy8r_sw_vertex *vertices;
    size_t varying_count;
    qy8r_sw_fragment_fn fragment;
    void *opaque;
    const qy8r_sw_blend *blend;
    float area;
    int x0, x1, y0, y1;
#ifdef QY8R_SW_HAVE_THREADS
    atomic_int next_row;
    atomic_int failed;
#else
    int next_row;
    int failed;
#endif
} raster_job;

static int raster_row(const raster_job *job, int y)
{
    const qy8r_sw_vertex *vertices = job->vertices;
    float area = job->area;

    for (int x = job->x0; x <= job->x1; x++) {
        float px = x + 0.5f;
        float py = y + 0.5f;
        float w0 = ((vertices[1].x - px) * (vertices[2].y - py) -
                    (vertices[2].x - px) * (vertices[1].y - py)) /
                   area;
        float w1 = ((vertices[2].x - px) * (vertices[0].y - py) -
                    (vertices[0].x - px) * (vertices[2].y - py)) /
                   area;
        float w2 = 1.0f - w0 - w1;
        float varying[QY8R_SW_MAX_VARYINGS];

        if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) {
            continue;
        }
        for (size_t i = 0; i < job->varying_count; i++) {
            varying[i] = w0 * vertices[0].varying[i] +
                         w1 * vertices[1].varying[i] +
                         w2 * vertices[2].varying[i];
        }
        if (!shade_pixel(job->surface, x, y, varying, job->varying_count,
                         job->fragment, job->opaque, job->blend)) {
            return 0;
        }
    }
    return 1;
}

#ifdef QY8R_SW_HAVE_THREADS

/* Below this bounding-box size the hand-off costs more than it saves. */
#define QY8R_SW_PARALLEL_MIN_PIXELS 4096
#define QY8R_SW_MAX_POOL_THREADS 7

static struct {
    pthread_mutex_t lock;
    pthread_cond_t start;
    pthread_cond_t done;
    raster_job *job;
    unsigned generation;
    int active;
    int workers;
} pool = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER,
    PTHREAD_COND_INITIALIZER, NULL, 0, 0, 0
};
static pthread_once_t pool_once = PTHREAD_ONCE_INIT;

static void raster_rows(raster_job *job)
{
    for (;;) {
        int y;

        if (atomic_load_explicit(&job->failed, memory_order_relaxed)) {
            return;
        }
        y = atomic_fetch_add_explicit(&job->next_row, 1, memory_order_relaxed);
        if (y > job->y1) {
            return;
        }
        if (!raster_row(job, y)) {
            atomic_store_explicit(&job->failed, 1, memory_order_relaxed);
            return;
        }
    }
}

static void *pool_worker(void *unused)
{
    unsigned seen = 0;

    (void)unused;
    pthread_mutex_lock(&pool.lock);
    for (;;) {
        raster_job *job;

        while (pool.generation == seen) {
            pthread_cond_wait(&pool.start, &pool.lock);
        }
        seen = pool.generation;
        job = pool.job;
        pthread_mutex_unlock(&pool.lock);
        raster_rows(job);
        pthread_mutex_lock(&pool.lock);
        if (--pool.active == 0) {
            pthread_cond_signal(&pool.done);
        }
    }
    return NULL;
}

static void pool_init(void)
{
    const char *env = getenv("QY8R_SW_THREADS");
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int want = cpus > 1 ? (int)cpus - 1 : 0;
    sigset_t all, old;
    pthread_attr_t attr;
    int i;

    if (want > QY8R_SW_MAX_POOL_THREADS) {
        want = QY8R_SW_MAX_POOL_THREADS;
    }
    if (env && *env) {
        want = atoi(env);
        if (want < 0) {
            want = 0;
        }
        if (want > QY8R_SW_MAX_POOL_THREADS) {
            want = QY8R_SW_MAX_POOL_THREADS;
        }
    }
    if (!want) {
        return;
    }
    /* Workers must never take process-directed signals meant for QEMU. */
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    for (i = 0; i < want; i++) {
        pthread_t thread;

        if (pthread_create(&thread, &attr, pool_worker, NULL)) {
            break;
        }
        pool.workers++;
    }
    pthread_attr_destroy(&attr);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

/* Returns 1 when the job ran on the pool, 0 if the caller should do it. */
static int pool_run(raster_job *job)
{
    pthread_once(&pool_once, pool_init);
    if (!pool.workers) {
        return 0;
    }
    pthread_mutex_lock(&pool.lock);
    pool.job = job;
    pool.active = pool.workers;
    pool.generation++;
    pthread_cond_broadcast(&pool.start);
    pthread_mutex_unlock(&pool.lock);

    raster_rows(job);

    pthread_mutex_lock(&pool.lock);
    while (pool.active) {
        pthread_cond_wait(&pool.done, &pool.lock);
    }
    pool.job = NULL;
    pthread_mutex_unlock(&pool.lock);
    return 1;
}

#endif /* QY8R_SW_HAVE_THREADS */

int qy8r_sw_raster_triangle(qy8r_sw_surface *surface,
                            const qy8r_sw_vertex vertices[3],
                            size_t varying_count, qy8r_sw_fragment_fn fragment,
                            void *opaque, const qy8r_sw_blend *blend)
{
    raster_job job;
    float area;
    int x0, x1, y0, y1;

    if (!surface || !surface->rgba || surface->width < 1 ||
        surface->height < 1 || !vertices || !fragment || !blend ||
        varying_count > QY8R_SW_MAX_VARYINGS) {
        return 0;
    }
    area = (vertices[1].x - vertices[0].x) * (vertices[2].y - vertices[0].y) -
           (vertices[2].x - vertices[0].x) * (vertices[1].y - vertices[0].y);
    if (fabsf(area) < 0.000001f) {
        return 1;
    }
    x0 = (int)floorf(fminf(vertices[0].x, fminf(vertices[1].x, vertices[2].x)));
    x1 = (int)ceilf(fmaxf(vertices[0].x, fmaxf(vertices[1].x, vertices[2].x)));
    y0 = (int)floorf(fminf(vertices[0].y, fminf(vertices[1].y, vertices[2].y)));
    y1 = (int)ceilf(fmaxf(vertices[0].y, fmaxf(vertices[1].y, vertices[2].y)));
    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 >= surface->width) {
        x1 = surface->width - 1;
    }
    if (y1 >= surface->height) {
        y1 = surface->height - 1;
    }

    job.surface = surface;
    job.vertices = vertices;
    job.varying_count = varying_count;
    job.fragment = fragment;
    job.opaque = opaque;
    job.blend = blend;
    job.area = area;
    job.x0 = x0;
    job.x1 = x1;
    job.y0 = y0;
    job.y1 = y1;
#ifdef QY8R_SW_HAVE_THREADS
    atomic_init(&job.next_row, y0);
    atomic_init(&job.failed, 0);
    if (y1 - y0 >= 3 &&
        (long)(x1 - x0 + 1) * (y1 - y0 + 1) >= QY8R_SW_PARALLEL_MIN_PIXELS &&
        pool_run(&job)) {
        return !atomic_load(&job.failed);
    }
#endif
    for (int y = y0; y <= y1; y++) {
        if (!raster_row(&job, y)) {
            return 0;
        }
    }
    return 1;
}

/* One pixel wide: one pixel per step along the longer axis, end excluded. */
int qy8r_sw_raster_line(qy8r_sw_surface *surface,
                        const qy8r_sw_vertex vertices[2], size_t varying_count,
                        qy8r_sw_fragment_fn fragment, void *opaque,
                        const qy8r_sw_blend *blend)
{
    float dx, dy, start, length;
    int x_major, from, to, step;

    if (!surface || !surface->rgba || surface->width < 1 ||
        surface->height < 1 || !vertices || !fragment || !blend ||
        varying_count > QY8R_SW_MAX_VARYINGS) {
        return 0;
    }
    dx = vertices[1].x - vertices[0].x;
    dy = vertices[1].y - vertices[0].y;
    if (!isfinite(dx) || !isfinite(dy)) {
        return 1;
    }
    x_major = fabsf(dx) >= fabsf(dy);
    start = x_major ? vertices[0].x : vertices[0].y;
    length = x_major ? dx : dy;
    if (length == 0.0f || fabsf(start) > 1.0e6f || fabsf(length) > 1.0e6f) {
        return 1;
    }
    step = length > 0.0f ? 1 : -1;
    /* Pixel centres in [start, end) when stepping up, (end, start] down. */
    if (step > 0) {
        from = (int)ceilf(start - 0.5f);
        to = (int)ceilf(start + length - 0.5f);
    } else {
        from = (int)floorf(start - 0.5f);
        to = (int)floorf(start + length - 0.5f);
    }
    for (int major = from; major != to; major += step) {
        float t = (major + 0.5f - start) / length;
        float minor_at = x_major ? vertices[0].y + t * dy
                                 : vertices[0].x + t * dx;
        int minor = (int)floorf(minor_at);
        int x = x_major ? major : minor;
        int y = x_major ? minor : major;
        float varying[QY8R_SW_MAX_VARYINGS];

        if (x < 0 || y < 0 || x >= surface->width || y >= surface->height) {
            continue;
        }
        for (size_t i = 0; i < varying_count; i++) {
            varying[i] = vertices[0].varying[i] +
                         t * (vertices[1].varying[i] - vertices[0].varying[i]);
        }
        if (!shade_pixel(surface, x, y, varying, varying_count, fragment,
                         opaque, blend)) {
            return 0;
        }
    }
    return 1;
}
