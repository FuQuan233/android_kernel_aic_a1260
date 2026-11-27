// SPDX-License-Identifier: GPL-2.0-only
#include "z1-gralloc-r4.h"

#include <errno.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

struct z1_gralloc_module;

struct z1_gralloc_info {
    uint32_t width, height, stride, format, allocation_height, usage, status;
};

struct z1_gralloc_extra {
    uint32_t tag, version;
    const struct z1_gralloc_module *module;
    uint32_t reserved[12];
    int (*close)(struct z1_gralloc_extra *);
    int (*get_ion_fd)(struct z1_gralloc_extra *, const struct z1_gralloc_r4_handle *, int *, int *);
    int (*get_buffer_info)(struct z1_gralloc_extra *, const struct z1_gralloc_r4_handle *,
                           struct z1_gralloc_info *);
    void *get_secure_buffer;
    int (*get_mva)(struct z1_gralloc_extra *, const struct z1_gralloc_r4_handle *, void **);
    int (*set_parameter)(struct z1_gralloc_extra *, const struct z1_gralloc_r4_handle *,
                         int, int);
};

struct z1_gralloc_methods {
    int (*open)(const struct z1_gralloc_module *, const char *, struct z1_gralloc_extra **);
};

struct z1_gralloc_module {
    uint32_t tag;
    uint16_t version, hal_version;
    const char *id;
    const char *name;
    const char *author;
    const struct z1_gralloc_methods *methods;
    void *dso;
    uint32_t reserved[25];
    void *register_buffer, *unregister_buffer;
    int (*lock)(const struct z1_gralloc_module *, struct z1_gralloc_r4_handle *,
                int, int, int, int, int, void **);
    int (*unlock)(const struct z1_gralloc_module *, struct z1_gralloc_r4_handle *);
};
_Static_assert(offsetof(struct z1_gralloc_module, lock) == 0x88, "gralloc lock ABI");

static pthread_mutex_t buffer_lock = PTHREAD_MUTEX_INITIALIZER;

static int lock_buffer(const struct z1_gralloc_module *module,
                       struct z1_gralloc_r4_handle *handle, int usage,
                       int left, int top, int width, int height, void **address)
{
    (void)module;
    (void)left;
    (void)top;
    (void)width;
    (void)height;
    struct stat statbuf;

    if (handle->version != 12 || handle->num_fds != 1 || handle->num_ints != 19 ||
        handle->magic != Z1_GRALLOC_R4_MAGIC || handle->flags != Z1_GRALLOC_R4_DMA_BUF ||
        fstat(handle->dma_buf_fd, &statbuf) || !handle->size || handle->size > statbuf.st_size)
        return -EINVAL;

    pthread_mutex_lock(&buffer_lock);
    void *mapping = mmap(NULL, handle->size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, handle->dma_buf_fd, 0);
    if (mapping == MAP_FAILED) {
        int error = errno;
        pthread_mutex_unlock(&buffer_lock);
        return -error;
    }

    uint64_t direction = 0;
    if (usage & 0xf)
        direction |= DMA_BUF_SYNC_READ;
    if (usage & 0xf0)
        direction |= DMA_BUF_SYNC_WRITE;
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | direction };
    if (direction && ioctl(handle->dma_buf_fd, DMA_BUF_IOCTL_SYNC, &sync)) {
        int error = errno;
        munmap(mapping, handle->size);
        pthread_mutex_unlock(&buffer_lock);
        return -error;
    }
    handle->cpu_base = (uintptr_t)mapping;
    handle->write_owner = direction;
    if (address)
        *address = mapping;
    return 0;
}

static int unlock_buffer(const struct z1_gralloc_module *module,
                         struct z1_gralloc_r4_handle *handle)
{
    (void)module;
    if (!handle->cpu_base)
        return -EINVAL;
    int result = 0;
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_END | handle->write_owner };

    if (handle->write_owner && ioctl(handle->dma_buf_fd, DMA_BUF_IOCTL_SYNC, &sync))
        result = -errno;
    if (munmap((void *)(uintptr_t)handle->cpu_base, handle->size) && !result)
        result = -errno;
    handle->write_owner = 0;
    handle->cpu_base = 0;
    pthread_mutex_unlock(&buffer_lock);
    return result;
}

static int close_extra(struct z1_gralloc_extra *dev)
{
    (void)dev;
    return 0;
}

static int get_buffer_info(struct z1_gralloc_extra *dev, const struct z1_gralloc_r4_handle *handle,
                           struct z1_gralloc_info *info)
{
    (void)dev;
    *info = (struct z1_gralloc_info) {
        .width = handle->width, .height = handle->height, .stride = handle->stride,
        .format = handle->format, .allocation_height = handle->height, .usage = handle->usage,
    };
    return 0;
}

static int get_ion_fd(struct z1_gralloc_extra *dev, const struct z1_gralloc_r4_handle *handle,
                      int *index, int *count)
{
    (void)dev;
    if (handle->dma_buf_fd < 0)
        return -EINVAL;
    *index = 0;
    *count = 1;
    return 0;
}

static int open_extra(const struct z1_gralloc_module *module, const char *id,
                      struct z1_gralloc_extra **out)
{
    static struct z1_gralloc_extra extra = {
        .tag = 0x48574454,
        .close = close_extra,
        .get_ion_fd = get_ion_fd,
        .get_buffer_info = get_buffer_info,
    };

    if (strcmp(id, "extra"))
        return -ENOENT;
    extra.module = module;
    *out = &extra;
    return 0;
}

int z1_mali_hw_get_module(const char *id, const struct z1_gralloc_module **module)
{
    static const struct z1_gralloc_methods methods = { .open = open_extra };
    static const struct z1_gralloc_module gralloc = {
        .tag = 0x48574d54,
        .id = "gralloc",
        .name = "MT6572 Mali DMA-BUF adapter",
        .methods = &methods,
        .lock = lock_buffer,
        .unlock = unlock_buffer,
    };
    if (strcmp(id, "gralloc"))
        return -ENOENT;
    *module = &gralloc;
    return 0;
}
