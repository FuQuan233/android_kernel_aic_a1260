// SPDX-License-Identifier: GPL-2.0-only
#include "z1-gralloc-r4.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <unistd.h>
#include <sys/stat.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

/* Stable ARM32 vendor-facing prefix of Android native buffers and windows. */
struct native_base {
    int magic, version;
    void *reserved[4];
    void (*inc_ref)(struct native_base *);
    void (*dec_ref)(struct native_base *);
};
struct native_buffer {
    struct native_base common;
    int width, height, stride, format, usage_deprecated;
    uintptr_t layer_count;
    void *reserved;
    const void *handle;
    uint64_t usage;
    void *reserved_proc[6];
};
struct native_window {
    struct native_base common;
    uint32_t flags;
    int min_swap_interval, max_swap_interval;
    float xdpi, ydpi;
    intptr_t oem[4];
    int (*set_swap_interval)(struct native_window *, int);
    int (*dequeue_legacy)(struct native_window *, struct native_buffer **);
    int (*lock_legacy)(struct native_window *, struct native_buffer *);
    int (*queue_legacy)(struct native_window *, struct native_buffer *);
    int (*query)(const struct native_window *, int, int *);
    int (*perform)(struct native_window *, int, ...);
    int (*cancel_legacy)(struct native_window *, struct native_buffer *);
    int (*dequeue)(struct native_window *, struct native_buffer **, int *);
    int (*queue)(struct native_window *, struct native_buffer *, int);
    int (*cancel)(struct native_window *, struct native_buffer *, int);
};
struct mali_buffer {
    struct native_buffer native;
    struct native_buffer *original;
    atomic_uint refs;
    struct z1_gralloc_r4_handle handle;
};
enum { MAX_WINDOW_BUFFERS = 64 };

struct mali_window {
    struct native_window native;
    struct native_window *original;
    atomic_uint refs;
    pthread_mutex_t buffers_lock;
    struct mali_buffer *buffers[MAX_WINDOW_BUFFERS];
};
_Static_assert(sizeof(struct native_buffer) == 96, "Android native buffer ABI");
_Static_assert(sizeof(struct native_window) == 108, "Android native window ABI");
_Static_assert(offsetof(struct native_window, perform) == 88, "perform ABI");
_Static_assert(offsetof(struct mali_window, original) == 108, "arm thunk context offset");

/* ARM tail call preserves all variadic arguments including stack arguments. */
extern int z1_mali_window_perform(struct native_window *window, int operation, ...);
__asm__(".text\n"
        ".arm\n"
        ".type z1_mali_window_perform,%function\n"
        "z1_mali_window_perform:\n"
        "ldr r0, [r0, #108]\n"
        "ldr ip, [r0, #88]\n"
        "bx ip\n");

static void acquire_buffer(struct native_base *base)
{
    struct mali_buffer *buffer = (void *)base;
    atomic_fetch_add_explicit(&buffer->refs, 1, memory_order_relaxed);
}

static void release_buffer(struct native_base *base)
{
    struct mali_buffer *buffer = (void *)base;
    if (atomic_fetch_sub_explicit(&buffer->refs, 1, memory_order_acq_rel) != 1)
        return;
    buffer->original->common.dec_ref(&buffer->original->common);
    free(buffer);
}

static struct mali_buffer *wrap_buffer(struct native_buffer *original)
{
    const uint32_t *handle = original->handle;
    /* Generic minigbm ARM32 handle includes five FD slots. Image plane
     * zero starts at byte 0 and must be the only plane; the other FD
     * may carry mapper metadata. */
    const unsigned minigbm_magic_index = 29;
    struct stat info;

    if (original->common.version != sizeof(*original) ||
        original->width <= 0 || original->height <= 0 ||
        original->stride < original->width || original->layer_count != 1 ||
        !handle || handle[0] != 12 || handle[1] < 1 ||
        (uint64_t)handle[1] + handle[2] < 32 ||
        handle[minigbm_magic_index] != 0xABCDDCBA ||
        handle[12] || handle[34] != 1 || fstat(handle[3], &info) ||
        info.st_size <= 0 || info.st_size > UINT32_MAX)
        return NULL;

    struct mali_buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer)
        return NULL;
    buffer->native = *original;
    buffer->native.common.inc_ref = acquire_buffer;
    buffer->native.common.dec_ref = release_buffer;
    buffer->native.handle = &buffer->handle;
    buffer->original = original;
    atomic_init(&buffer->refs, 1);
    original->common.inc_ref(&original->common);
    buffer->handle = (struct z1_gralloc_r4_handle) {
        .version = 12, .num_fds = 1, .num_ints = 19, .dma_buf_fd = handle[3],
        .magic = Z1_GRALLOC_R4_MAGIC, .flags = Z1_GRALLOC_R4_DMA_BUF,
        .usage = original->usage, .size = info.st_size, .width = original->width,
        .height = original->height, .format = original->format, .stride = original->stride,
        .lock_state = 0x40000000, .pid = getpid(),
    };
    return buffer;
}

static void acquire_window(struct native_base *base)
{
    struct mali_window *window = (void *)base;
    atomic_fetch_add_explicit(&window->refs, 1, memory_order_relaxed);
}

static void release_window(struct native_base *base)
{
    struct mali_window *window = (void *)base;
    if (atomic_fetch_sub_explicit(&window->refs, 1, memory_order_acq_rel) != 1)
        return;
    for (unsigned i = 0; i < MAX_WINDOW_BUFFERS; i++) {
        if (window->buffers[i])
            release_buffer(&window->buffers[i]->native.common);
    }
    pthread_mutex_destroy(&window->buffers_lock);
    window->original->common.dec_ref(&window->original->common);
    free(window);
}

static int window_swap_interval(struct native_window *native, int interval)
{
    struct mali_window *window = (void *)native;
    return window->original->set_swap_interval(window->original, interval);
}

static int window_query(const struct native_window *native, int what, int *value)
{
    const struct mali_window *window = (const void *)native;
    return window->original->query(window->original, what, value);
}

static int wait_for_fence(int fence)
{
    if (fence < 0)
        return 0;

    struct pollfd wait = { .fd = fence, .events = POLLIN };
    int ret;
    do {
        ret = poll(&wait, 1, 3000);
    } while (ret < 0 && errno == EINTR);

    if (ret < 0)
        return -errno;
    if (!ret)
        return -ETIMEDOUT;
    return (wait.revents & POLLIN) ? 0 : -EIO;
}

/*
 * The blob caches imported surfaces by native-buffer address. Keep one stable
 * address for each real BufferQueue buffer across dequeues and releases.
 */
static struct mali_buffer *lookup_window_buffer(struct mali_window *window,
                                               struct native_buffer *original)
{
    struct mali_buffer *result = NULL;
    unsigned reuse = MAX_WINDOW_BUFFERS;
    unsigned empty = MAX_WINDOW_BUFFERS;

    pthread_mutex_lock(&window->buffers_lock);
    for (unsigned i = 0; i < MAX_WINDOW_BUFFERS; i++) {
        struct mali_buffer *entry = window->buffers[i];

        if (!entry) {
            if (empty == MAX_WINDOW_BUFFERS)
                empty = i;
            continue;
        }
        if (entry->original == original) {
            result = entry;
            break;
        }
        if (atomic_load_explicit(&entry->refs, memory_order_acquire) == 1)
            reuse = i;
    }

    if (!result && (empty < MAX_WINDOW_BUFFERS || reuse < MAX_WINDOW_BUFFERS)) {
        unsigned slot = empty < MAX_WINDOW_BUFFERS ? empty : reuse;

        result = wrap_buffer(original);
        if (result) {
            if (window->buffers[slot])
                release_buffer(&window->buffers[slot]->native.common);
            window->buffers[slot] = result;
        }
    }
    if (result)
        acquire_buffer(&result->native.common);
    pthread_mutex_unlock(&window->buffers_lock);
    return result;
}

static int window_dequeue(struct native_window *native, struct native_buffer **out, int *fence)
{
    struct mali_window *window = (void *)native;
    struct native_buffer *original;
    int ret = window->original->dequeue(window->original, &original, fence);

    if (ret)
        return ret;
    /* Do not let r4p0 reuse a buffer that the previous owner still reads. */
    ret = wait_for_fence(*fence);
    struct mali_buffer *buffer = ret ? NULL : lookup_window_buffer(window, original);
    if (!buffer) {
        window->original->cancel(window->original, original, *fence);
        *fence = -1;
        return ret ? ret : -EINVAL;
    }
    *out = &buffer->native;
    return 0;
}

static int window_queue(struct native_window *native, struct native_buffer *buffer, int fence)
{
    struct mali_window *window = (void *)native;
    struct mali_buffer *wrapped = (void *)buffer;
    /* r4p0 can queue before scanout has a chance to import the fence. */
    int ret = wait_for_fence(fence);
    if (!ret)
        ret = window->original->queue(window->original, wrapped->original, fence);
    else
        window->original->cancel(window->original, wrapped->original, fence);
    release_buffer(&buffer->common);
    return ret;
}

static int window_cancel(struct native_window *native, struct native_buffer *buffer, int fence)
{
    struct mali_window *window = (void *)native;
    struct mali_buffer *wrapped = (void *)buffer;
    int ret = window->original->cancel(window->original, wrapped->original, fence);
    release_buffer(&buffer->common);
    return ret;
}

static int window_dequeue_legacy(struct native_window *native, struct native_buffer **out)
{
    int fence = -1;
    int ret = window_dequeue(native, out, &fence);
    if (ret || fence < 0)
        return ret;
    struct pollfd wait = { .fd = fence, .events = POLLIN };
    do {
        ret = poll(&wait, 1, -1);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0 || !(wait.revents & POLLIN)) {
        window_cancel(native, *out, fence);
        *out = NULL;
        return -EIO;
    }
    close(fence);
    return 0;
}

static int window_lock_legacy(struct native_window *native, struct native_buffer *buffer)
{
    struct mali_window *window = (void *)native;
    struct mali_buffer *wrapped = (void *)buffer;
    return window->original->lock_legacy(window->original, wrapped->original);
}

static int window_queue_legacy(struct native_window *native, struct native_buffer *buffer)
{
    return window_queue(native, buffer, -1);
}

static int window_cancel_legacy(struct native_window *native, struct native_buffer *buffer)
{
    return window_cancel(native, buffer, -1);
}

EGLSurface shim_eglCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
EGLImageKHR shim_eglCreateImageKHR(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);

EGLSurface z1_eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType native,
                                    const EGLint *attrs)
{
    struct native_window *original = (void *)native;

    if (!original || original->common.version != sizeof(*original))
        return EGL_NO_SURFACE;
    struct mali_window *window = calloc(1, sizeof(*window));
    if (!window)
        return EGL_NO_SURFACE;
    int ret = pthread_mutex_init(&window->buffers_lock, NULL);
    if (ret) {
        free(window);
        return EGL_NO_SURFACE;
    }
    window->original = original;
    window->native = *original;
    atomic_init(&window->refs, 1);
    original->common.inc_ref(&original->common);
    window->native.common.inc_ref = acquire_window;
    window->native.common.dec_ref = release_window;
    window->native.set_swap_interval = window_swap_interval;
    window->native.dequeue_legacy = window_dequeue_legacy;
    window->native.lock_legacy = window_lock_legacy;
    window->native.queue_legacy = window_queue_legacy;
    window->native.query = window_query;
    window->native.perform = z1_mali_window_perform;
    window->native.cancel_legacy = window_cancel_legacy;
    window->native.dequeue = window_dequeue;
    window->native.queue = window_queue;
    window->native.cancel = window_cancel;
    EGLSurface surface = shim_eglCreateWindowSurface(display, config,
                                                    (EGLNativeWindowType)&window->native, attrs);
    release_window(&window->native.common);
    return surface;
}

EGLImageKHR z1_eglCreateImageKHR(EGLDisplay display, EGLContext context, EGLenum target,
                                EGLClientBuffer client_buffer, const EGLint *attrs)
{
    if (target != EGL_NATIVE_BUFFER_ANDROID || !client_buffer)
        return shim_eglCreateImageKHR(display, context, target, client_buffer, attrs);
    struct mali_buffer *buffer = wrap_buffer((struct native_buffer *)client_buffer);
    if (!buffer)
        return EGL_NO_IMAGE_KHR;
    EGLImageKHR image = shim_eglCreateImageKHR(display, context, target, &buffer->native, attrs);
    release_buffer(&buffer->native.common);
    return image;
}

EGLBoolean shim_eglSwapBuffers(EGLDisplay, EGLSurface);

/* The legacy framework dependency also exports this name. Register the
 * driver's implementation first so Android does not dispatch into the
 * legacy framework's independent EGL display table. */
EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay display, EGLSurface surface,
                                      const EGLint *rects, EGLint count)
{
    (void)rects;
    (void)count;
    return shim_eglSwapBuffers(display, surface);
}
