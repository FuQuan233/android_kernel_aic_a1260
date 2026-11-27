// SPDX-License-Identifier: GPL-2.0-only
#include <dlfcn.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef unsigned long mali_bool;

#include "mali_utgard_uk_types.h"
#include "mali_utgard_ioctl.h"
#include "r4_mali_utgard_uk_types.h"
#include "r4_mali_utgard_ioctl.h"

static bool mali_fd(int fd)
{
	struct stat fd_stat, path_stat;

	return fstat(fd, &fd_stat) == 0 && S_ISCHR(fd_stat.st_mode) &&
	       stat("/dev/mali", &path_stat) == 0 && fd_stat.st_rdev == path_stat.st_rdev;
}

int z1_mali_open(const char *path, int flags, ...)
{
	int mode = 0;

	if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
		va_list args;

		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}
	if (!strcmp(path, "/dev/mali0"))
		path = "/dev/mali";
	return open(path, flags, mode);
}

void *z1_mali_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
	_mali_uk_alloc_mem_s alloc = {
		.gpu_vaddr = (u32)offset,
		.vsize = size,
		.psize = size,
	};
	_mali_uk_free_mem_s free_args = { .gpu_vaddr = (u32)offset };

	if (!mali_fd(fd))
		return mmap(addr, size, prot, flags, fd, offset);
	if (ioctl(fd, MALI_IOC_MEM_ALLOC, &alloc))
		return MAP_FAILED;

	void *result = mmap64(addr, size, prot, flags, fd, (u32)offset);
	int saved = errno;

	/* The VMA holds its own reference, as in the r4p0 mmap ABI. */
	if (ioctl(fd, MALI_IOC_MEM_FREE, &free_args) && result != MAP_FAILED) {
		saved = errno;
		munmap(result, size);
		result = MAP_FAILED;
	}
	errno = saved;
	return result;
}

#define COPY_FIELDS(dst, src, first, last) do { \
	_Static_assert(offsetof(__typeof__(dst), last) - offsetof(__typeof__(dst), first) == \
		       offsetof(__typeof__(src), last) - offsetof(__typeof__(src), first), \
		       "Mali ABI field ranges differ"); \
	_Static_assert(sizeof((dst).last) == sizeof((src).last), "Mali ABI last field differs"); \
	memcpy(&(dst).first, &(src).first, offsetof(__typeof__(dst), last) - \
	       offsetof(__typeof__(dst), first) + sizeof((dst).last)); \
} while (0)

static void gp_args(_mali_uk_gp_start_job_s *job, const r4__mali_uk_gp_start_job_s *old)
{
	job->user_job_ptr = old->user_job_ptr;
	COPY_FIELDS(*job, *old, priority, flush_id);
	memcpy(&job->fence, &old->fence, sizeof(job->fence));
	job->timeline_point_ptr = (uintptr_t)old->timeline_point_ptr;
}

static void pp_args(_mali_uk_pp_start_job_s *job, const r4__mali_uk_pp_start_job_s *old)
{
	job->user_job_ptr = old->user_job_ptr;
	COPY_FIELDS(*job, *old, priority, num_memory_cookies);
	job->memory_cookies = (uintptr_t)old->memory_cookies;
	memcpy(&job->fence, &old->fence, sizeof(job->fence));
	job->timeline_point_ptr = (uintptr_t)old->timeline_point_ptr;
}

static int wait_for_job(int fd, r4__mali_uk_wait_for_notification_s *old)
{
	_mali_uk_wait_for_notification_s next = {};
	int ret = ioctl(fd, MALI_IOC_WAIT_FOR_NOTIFICATION, &next);

	if (ret)
		return ret;
	old->type = (r4__mali_uk_notification_type)next.type;
	switch (next.type) {
	case _MALI_NOTIFICATION_GP_FINISHED:
		old->data.gp_job_finished.user_job_ptr = next.data.gp_job_finished.user_job_ptr;
		COPY_FIELDS(old->data.gp_job_finished, next.data.gp_job_finished, status,
			    perf_counter1);
		break;
	case _MALI_NOTIFICATION_GP_STALLED:
		old->data.gp_job_suspended.user_job_ptr = next.data.gp_job_suspended.user_job_ptr;
		old->data.gp_job_suspended.cookie = next.data.gp_job_suspended.cookie;
		break;
	case _MALI_NOTIFICATION_PP_FINISHED:
		old->data.pp_job_finished.user_job_ptr = next.data.pp_job_finished.user_job_ptr;
		COPY_FIELDS(old->data.pp_job_finished, next.data.pp_job_finished, status,
			    perf_counter_src1);
		break;
	case _MALI_NOTIFICATION_SOFT_ACTIVATED:
		old->data.soft_job_activated.user_job = next.data.soft_job_activated.user_job;
		break;
	case _MALI_NOTIFICATION_SETTINGS_CHANGED:
		memcpy(&old->data.setting_changed, &next.data.setting_changed,
		       sizeof(old->data.setting_changed));
		break;
	default:
		break;
	}
	return 0;
}

#define TRANSLATE_WORDS(oldtype, newtype, request, first, last) do { \
	const oldtype *old = arg; \
	newtype modern = {}; \
	COPY_FIELDS(modern, *old, first, last); \
	int ret = ioctl(fd, request, &modern); \
	if (!ret) { \
		oldtype *out = arg; \
		COPY_FIELDS(*out, modern, first, last); \
	} \
	return ret; \
} while (0)

int z1_mali_ioctl(int fd, unsigned long cmd, void *arg)
{
	if (!mali_fd(fd))
		return ioctl(fd, cmd, arg);
	switch (cmd) {
	case r4_MALI_IOC_GET_API_VERSION: {
		r4__mali_uk_get_api_version_s *old = arg;
		_mali_uk_get_api_version_v2_s v = { .version = _MALI_UK_API_VERSION };
		int ret = ioctl(fd, MALI_IOC_GET_API_VERSION_V2, &v);

		if (!ret) {
			old->compatible = v.compatible && old->version == r4__MALI_UK_API_VERSION;
			old->version = r4__MALI_UK_API_VERSION;
		}
		return ret;
	}
	case r4_MALI_IOC_GET_USER_SETTINGS: {
		r4__mali_uk_get_user_settings_s *old = arg;
		_mali_uk_get_user_settings_s modern = {};
		int ret = ioctl(fd, MALI_IOC_GET_USER_SETTINGS, &modern);

		_Static_assert(sizeof(old->settings) <= sizeof(modern.settings), "r4 settings mismatch");
		if (!ret)
			memcpy(old->settings, modern.settings, sizeof(old->settings));
		return ret;
	}
	case r4_MALI_IOC_WAIT_FOR_NOTIFICATION:
		return wait_for_job(fd, arg);
	case r4_MALI_IOC_PP_NUMBER_OF_CORES_GET:
		TRANSLATE_WORDS(r4__mali_uk_get_pp_number_of_cores_s,
				_mali_uk_get_pp_number_of_cores_s, MALI_IOC_PP_NUMBER_OF_CORES_GET,
				number_of_total_cores, number_of_enabled_cores);
	case r4_MALI_IOC_PP_CORE_VERSION_GET:
		TRANSLATE_WORDS(r4__mali_uk_get_pp_core_version_s, _mali_uk_get_pp_core_version_s,
				MALI_IOC_PP_CORE_VERSION_GET, version, version);
	case r4_MALI_IOC_GP2_NUMBER_OF_CORES_GET:
		TRANSLATE_WORDS(r4__mali_uk_get_gp_number_of_cores_s,
				_mali_uk_get_gp_number_of_cores_s, MALI_IOC_GP2_NUMBER_OF_CORES_GET,
				number_of_cores, number_of_cores);
	case r4_MALI_IOC_GP2_CORE_VERSION_GET:
		TRANSLATE_WORDS(r4__mali_uk_get_gp_core_version_s, _mali_uk_get_gp_core_version_s,
				MALI_IOC_GP2_CORE_VERSION_GET, version, version);
	case r4_MALI_IOC_GP2_START_JOB: {
		_mali_uk_gp_start_job_s job = {};

		gp_args(&job, arg);
		return ioctl(fd, MALI_IOC_GP2_START_JOB, &job);
	}
	case r4_MALI_IOC_PP_START_JOB: {
		_mali_uk_pp_start_job_s job = {};

		pp_args(&job, arg);
		return ioctl(fd, MALI_IOC_PP_START_JOB, &job);
	}
	case r4_MALI_IOC_PP_AND_GP_START_JOB: {
		const r4__mali_uk_pp_and_gp_start_job_s *old = arg;
		_mali_uk_gp_start_job_s gp = {};
		_mali_uk_pp_start_job_s pp = {};
		_mali_uk_pp_and_gp_start_job_s both = {
			.gp_args = (uintptr_t)&gp,
			.pp_args = (uintptr_t)&pp,
		};

		gp_args(&gp, old->gp_args);
		pp_args(&pp, old->pp_args);
		return ioctl(fd, MALI_IOC_PP_AND_GP_START_JOB, &both);
	}
	case r4_MALI_IOC_POST_NOTIFICATION:
		TRANSLATE_WORDS(r4__mali_uk_post_notification_s, _mali_uk_post_notification_s,
				MALI_IOC_POST_NOTIFICATION, type, type);
	case r4_MALI_IOC_REQUEST_HIGH_PRIORITY: {
		_mali_uk_request_high_priority_s high = {};

		return ioctl(fd, MALI_IOC_REQUEST_HIGH_PRIORITY, &high);
	}
	case r4_MALI_IOC_TIMELINE_GET_LATEST_POINT:
		TRANSLATE_WORDS(r4__mali_uk_timeline_get_latest_point_s,
				_mali_uk_timeline_get_latest_point_s, MALI_IOC_TIMELINE_GET_LATEST_POINT,
				timeline, point);
	case r4_MALI_IOC_TIMELINE_WAIT:
		TRANSLATE_WORDS(r4__mali_uk_timeline_wait_s, _mali_uk_timeline_wait_s,
				MALI_IOC_TIMELINE_WAIT, fence, status);
	case r4_MALI_IOC_TIMELINE_CREATE_SYNC_FENCE:
		TRANSLATE_WORDS(r4__mali_uk_timeline_create_sync_fence_s, _mali_uk_timeline_create_sync_fence_s,
				MALI_IOC_TIMELINE_CREATE_SYNC_FENCE, fence, sync_fd);
	case r4_MALI_IOC_SOFT_JOB_START: {
		r4__mali_uk_soft_job_start_s *old = arg;
		_mali_uk_soft_job_start_s modern = {
			.type = old->type,
			.user_job = old->user_job,
			.job_id_ptr = (uintptr_t)old->job_id_ptr,
		};
		memcpy(&modern.fence, &old->fence, sizeof(modern.fence));
		int ret = ioctl(fd, MALI_IOC_SOFT_JOB_START, &modern);
		if (!ret)
			old->point = modern.point;
		return ret;
	}
	case r4_MALI_IOC_SOFT_JOB_SIGNAL:
		TRANSLATE_WORDS(r4__mali_uk_soft_job_signal_s, _mali_uk_soft_job_signal_s,
				MALI_IOC_SOFT_JOB_SIGNAL, job_id, job_id);
	case r4_MALI_IOC_GP2_SUSPEND_RESPONSE:
		TRANSLATE_WORDS(r4__mali_uk_gp_suspend_response_s, _mali_uk_gp_suspend_response_s,
				MALI_IOC_GP2_SUSPEND_RESPONSE, cookie, arguments);
	case r4_MALI_IOC_MEM_WRITE_SAFE: {
		r4__mali_uk_mem_write_safe_s *old = arg;
		_mali_uk_mem_write_safe_s modern = {
			.src = (uintptr_t)old->src,
			.dest = (uintptr_t)old->dest,
			.size = old->size,
		};
		int ret = ioctl(fd, MALI_IOC_MEM_WRITE_SAFE, &modern);
		if (!ret)
			old->size = modern.size;
		return ret;
	}
	case r4_MALI_IOC_MEM_DMA_BUF_GET_SIZE:
		TRANSLATE_WORDS(r4__mali_uk_dma_buf_get_size_s, _mali_uk_dma_buf_get_size_s,
				MALI_IOC_MEM_DMA_BUF_GET_SIZE, mem_fd, size);
	case r4_MALI_IOC_MEM_ATTACH_DMA_BUF: {
		r4__mali_uk_attach_dma_buf_s *old = arg;
		_mali_uk_bind_mem_s modern = {
			.vaddr = old->r4_mali_address,
			.size = old->size,
			.flags = _MALI_MEMORY_BIND_BACKEND_DMA_BUF,
			.mem_union.bind_dma_buf = {
				.mem_fd = old->mem_fd,
				.rights = old->rights,
				.flags = old->flags,
			},
		};
		int ret = ioctl(fd, MALI_IOC_MEM_BIND, &modern);
		if (!ret)
			old->cookie = modern.vaddr;
		return ret;
	}
	case r4_MALI_IOC_MEM_RELEASE_DMA_BUF: {
		const r4__mali_uk_release_dma_buf_s *old = arg;
		_mali_uk_unbind_mem_s modern = {
			.flags = _MALI_MEMORY_BIND_BACKEND_DMA_BUF,
			.vaddr = old->cookie,
		};
		return ioctl(fd, MALI_IOC_MEM_UNBIND, &modern);
	}
	default:
		__android_log_print(ANDROID_LOG_WARN, "Z1Mali", "r4p0 Mali ioctl %#lx is unsupported\n", cmd);
		errno = ENOTTY;
		return -1;
	}
}

void *z1_mali_dlopen(const char *name, int flags)
{
	if (name && !strcmp(name, "libMali.so"))
		name = "libz1_r4_Mali.so";
	else if (name && !strcmp(name, "/system/lib/egl/libGLESv1_CM_mali.so"))
		name = "libz1_r4_GLESv1_CM_mali.so";
	else if (name && !strcmp(name, "/system/lib/egl/libGLESv2_mali.so"))
		name = "libz1_r4_GLESv2_mali.so";
	return dlopen(name, flags);
}
