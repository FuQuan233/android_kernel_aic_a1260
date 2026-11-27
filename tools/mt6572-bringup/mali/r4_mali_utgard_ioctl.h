/*
 * This confidential and proprietary software may be used only as
 * authorised by a licensing agreement from ARM Limited
 * (C) COPYRIGHT 2007-2013 ARM Limited
 * ALL RIGHTS RESERVED
 * The entire notice above must be reproduced on all authorised
 * copies and copies may only be made to the extent permitted
 * by a licensing agreement from ARM Limited.
 */

#ifndef r4___MALI_UTGARD_IOCTL_H__
#define r4___MALI_UTGARD_IOCTL_H__

#include <linux/types.h>
#include <linux/ioctl.h>
#include <linux/fs.h>       /* file system operations */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file r4_mali_kernel_ioctl.h
 * Interface to the Linux device driver.
 * This file describes the interface needed to use the Linux device driver.
 * Its interface is designed to used by the HAL implementation through a thin arch layer.
 */

/**
 * ioctl commands
 */

#define r4_MALI_IOC_BASE           0x82
#define r4_MALI_IOC_CORE_BASE      (r4__MALI_UK_CORE_SUBSYSTEM      + r4_MALI_IOC_BASE)
#define r4_MALI_IOC_MEMORY_BASE    (r4__MALI_UK_MEMORY_SUBSYSTEM    + r4_MALI_IOC_BASE)
#define r4_MALI_IOC_PP_BASE        (r4__MALI_UK_PP_SUBSYSTEM        + r4_MALI_IOC_BASE)
#define r4_MALI_IOC_GP_BASE        (r4__MALI_UK_GP_SUBSYSTEM        + r4_MALI_IOC_BASE)
#define r4_MALI_IOC_PROFILING_BASE (r4__MALI_UK_PROFILING_SUBSYSTEM + r4_MALI_IOC_BASE)
#define r4_MALI_IOC_VSYNC_BASE     (r4__MALI_UK_VSYNC_SUBSYSTEM + r4_MALI_IOC_BASE)

#define r4_MALI_IOC_WAIT_FOR_NOTIFICATION      _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_WAIT_FOR_NOTIFICATION, r4__mali_uk_wait_for_notification_s *)
#define r4_MALI_IOC_GET_API_VERSION            _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_GET_API_VERSION, r4__mali_uk_get_api_version_s *)
#define r4_MALI_IOC_POST_NOTIFICATION          _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_POST_NOTIFICATION, r4__mali_uk_post_notification_s *)
#define r4_MALI_IOC_GET_USER_SETTING           _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_GET_USER_SETTING, r4__mali_uk_get_user_setting_s *)
#define r4_MALI_IOC_GET_USER_SETTINGS          _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_GET_USER_SETTINGS, r4__mali_uk_get_user_settings_s *)
#define r4_MALI_IOC_REQUEST_HIGH_PRIORITY      _IOW (r4_MALI_IOC_CORE_BASE, r4__MALI_UK_REQUEST_HIGH_PRIORITY, r4__mali_uk_request_high_priority_s *)
#define r4_MALI_IOC_TIMELINE_GET_LATEST_POINT  _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_TIMELINE_GET_LATEST_POINT, r4__mali_uk_timeline_get_latest_point_s *)
#define r4_MALI_IOC_TIMELINE_WAIT              _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_TIMELINE_WAIT, r4__mali_uk_timeline_wait_s *)
#define r4_MALI_IOC_TIMELINE_CREATE_SYNC_FENCE _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_TIMELINE_CREATE_SYNC_FENCE, r4__mali_uk_timeline_create_sync_fence_s *)
#define r4_MALI_IOC_SOFT_JOB_START             _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_SOFT_JOB_START, r4__mali_uk_soft_job_start_s *)
#define r4_MALI_IOC_SOFT_JOB_SIGNAL            _IOWR(r4_MALI_IOC_CORE_BASE, r4__MALI_UK_SOFT_JOB_SIGNAL, r4__mali_uk_soft_job_signal_s *)

#define r4_MALI_IOC_MEM_MAP_EXT                _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_MAP_EXT_MEM, r4__mali_uk_map_external_mem_s *)
#define r4_MALI_IOC_MEM_UNMAP_EXT              _IOW (r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_UNMAP_EXT_MEM, r4__mali_uk_unmap_external_mem_s *)
#define r4_MALI_IOC_MEM_ATTACH_DMA_BUF         _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_ATTACH_DMA_BUF, r4__mali_uk_attach_dma_buf_s *)
#define r4_MALI_IOC_MEM_RELEASE_DMA_BUF        _IOW(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_RELEASE_DMA_BUF, r4__mali_uk_release_dma_buf_s *)
#define r4_MALI_IOC_MEM_DMA_BUF_GET_SIZE       _IOR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_DMA_BUF_GET_SIZE, r4__mali_uk_dma_buf_get_size_s *)
#define r4_MALI_IOC_MEM_ATTACH_UMP             _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_ATTACH_UMP_MEM, r4__mali_uk_attach_ump_mem_s *)
#define r4_MALI_IOC_MEM_RELEASE_UMP            _IOW(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_RELEASE_UMP_MEM, r4__mali_uk_release_ump_mem_s *)
#define r4_MALI_IOC_MEM_QUERY_MMU_PAGE_TABLE_DUMP_SIZE _IOR (r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_QUERY_MMU_PAGE_TABLE_DUMP_SIZE, r4__mali_uk_query_mmu_page_table_dump_size_s *)
#define r4_MALI_IOC_MEM_DUMP_MMU_PAGE_TABLE    _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_DUMP_MMU_PAGE_TABLE, r4__mali_uk_dump_mmu_page_table_s *)
#define r4_MALI_IOC_MEM_WRITE_SAFE             _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_MEM_WRITE_SAFE, r4__mali_uk_mem_write_safe_s *)

#define r4_MALI_IOC_PP_START_JOB               _IOWR(r4_MALI_IOC_PP_BASE, r4__MALI_UK_PP_START_JOB, r4__mali_uk_pp_start_job_s *)
#define r4_MALI_IOC_PP_AND_GP_START_JOB        _IOWR(r4_MALI_IOC_PP_BASE, r4__MALI_UK_PP_AND_GP_START_JOB, r4__mali_uk_pp_and_gp_start_job_s *)
#define r4_MALI_IOC_PP_NUMBER_OF_CORES_GET	    _IOR (r4_MALI_IOC_PP_BASE, r4__MALI_UK_GET_PP_NUMBER_OF_CORES, r4__mali_uk_get_pp_number_of_cores_s *)
#define r4_MALI_IOC_PP_CORE_VERSION_GET	    _IOR (r4_MALI_IOC_PP_BASE, r4__MALI_UK_GET_PP_CORE_VERSION, r4__mali_uk_get_pp_core_version_s * )
#define r4_MALI_IOC_PP_DISABLE_WB              _IOW (r4_MALI_IOC_PP_BASE, r4__MALI_UK_PP_DISABLE_WB, r4__mali_uk_pp_disable_wb_s * )

#define r4_MALI_IOC_GP2_START_JOB              _IOWR(r4_MALI_IOC_GP_BASE, r4__MALI_UK_GP_START_JOB, r4__mali_uk_gp_start_job_s *)
#define r4_MALI_IOC_GP2_NUMBER_OF_CORES_GET    _IOR (r4_MALI_IOC_GP_BASE, r4__MALI_UK_GET_GP_NUMBER_OF_CORES, r4__mali_uk_get_gp_number_of_cores_s *)
#define r4_MALI_IOC_GP2_CORE_VERSION_GET	    _IOR (r4_MALI_IOC_GP_BASE, r4__MALI_UK_GET_GP_CORE_VERSION, r4__mali_uk_get_gp_core_version_s *)
#define r4_MALI_IOC_GP2_SUSPEND_RESPONSE	    _IOW (r4_MALI_IOC_GP_BASE, r4__MALI_UK_GP_SUSPEND_RESPONSE,r4__mali_uk_gp_suspend_response_s *)

#define r4_MALI_IOC_PROFILING_START            _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_START, r4__mali_uk_profiling_start_s *)
#define r4_MALI_IOC_PROFILING_ADD_EVENT        _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_ADD_EVENT, r4__mali_uk_profiling_add_event_s*)
#define r4_MALI_IOC_PROFILING_STOP             _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_STOP, r4__mali_uk_profiling_stop_s *)
#define r4_MALI_IOC_PROFILING_GET_EVENT        _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_GET_EVENT, r4__mali_uk_profiling_get_event_s *)
#define r4_MALI_IOC_PROFILING_CLEAR            _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_CLEAR, r4__mali_uk_profiling_clear_s *)
#define r4_MALI_IOC_PROFILING_GET_CONFIG       _IOWR(r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_GET_CONFIG, r4__mali_uk_get_user_settings_s *)
#define r4_MALI_IOC_PROFILING_REPORT_SW_COUNTERS  _IOW (r4_MALI_IOC_PROFILING_BASE, r4__MALI_UK_PROFILING_REPORT_SW_COUNTERS, r4__mali_uk_sw_counters_report_s *)

#define r4_MALI_IOC_VSYNC_EVENT_REPORT         _IOW (r4_MALI_IOC_VSYNC_BASE, r4__MALI_UK_VSYNC_EVENT_REPORT, r4__mali_uk_vsync_event_report_s *)

/* Deprecated ioctls */
#define r4_MALI_IOC_MEM_GET_BIG_BLOCK          _IOWR(r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_GET_BIG_BLOCK, void *)
#define r4_MALI_IOC_MEM_FREE_BIG_BLOCK         _IOW (r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_FREE_BIG_BLOCK, void *)
#define r4_MALI_IOC_MEM_INIT                   _IOR (r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_INIT_MEM, void *)
#define r4_MALI_IOC_MEM_TERM                   _IOW (r4_MALI_IOC_MEMORY_BASE, r4__MALI_UK_TERM_MEM, void *)

#ifdef __cplusplus
}
#endif

#endif /* r4___MALI_UTGARD_IOCTL_H__ */
