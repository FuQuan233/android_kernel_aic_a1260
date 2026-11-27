// SPDX-License-Identifier: GPL-2.0-only
/* ARM32 layout consumed by the MT6572 Mali r4p0 gralloc client. */
#ifndef Z1_GRALLOC_R4_H
#define Z1_GRALLOC_R4_H
#include <stddef.h>
#include <stdint.h>

#define Z1_GRALLOC_R4_MAGIC 0x03141592
#define Z1_GRALLOC_R4_DMA_BUF 4
struct z1_gralloc_r4_handle {
    int32_t version, num_fds, num_ints, dma_buf_fd;
    uint32_t magic, flags, usage, size;
    uint32_t width, height, format, stride;
    uint32_t cpu_base, lock_state, write_owner, pid;
    uint32_t reserved[5];
    uint32_t ion_handle;
};
_Static_assert(sizeof(struct z1_gralloc_r4_handle) == 0x58, "MT6572 gralloc handle");
_Static_assert(offsetof(struct z1_gralloc_r4_handle, cpu_base) == 0x30, "CPU address ABI");
#endif
