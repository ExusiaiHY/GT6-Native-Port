/*
 * ps3recomp - lv2 memory objects and page-fault notification
 *
 * sys_mmapper_allocate_memory / map / unmap / free over real memory objects,
 * and sys_mmapper_enable_page_fault_notification (lv2 327) with the PPU
 * thread's recovery (lv2 57). See sys_mmapper_pf.c.
 */
#ifndef SYS_MMAPPER_PF_H
#define SYS_MMAPPER_PF_H

#include <stdint.h>
#include "lv2_syscall_table.h"
#include "../ppu/ppu_context.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The event lv2 sends for a page fault (sys_memory.h in the SDK). */
#define SYS_MEMORY_PAGE_FAULT_EVENT_KEY        0xFFFE000000000000ULL
#define SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD  0x0ULL
#define SYS_MEMORY_PAGE_FAULT_TYPE_SPU_THREAD  0x1ULL
#define SYS_MEMORY_PAGE_FAULT_TYPE_RAW_SPU     0x2ULL
#define SYS_MEMORY_PAGE_FAULT_CAUSE_NON_MAPPED 0x2ULL
#define SYS_MEMORY_PAGE_FAULT_CAUSE_READ_ONLY  0x1ULL

/* Memory objects (sys_memory_t ids, dense from 0x1000). 0 if none is left. */
uint32_t ps3_mm_object_create(uint32_t size);
uint32_t ps3_mm_object_size(uint32_t mem_id);     /* 0 for an unknown id */
int32_t  ps3_mm_map(uint32_t addr, uint32_t mem_id);
int32_t  ps3_mm_unmap(uint32_t addr, uint32_t* mem_id_out);
int32_t  ps3_mm_free(uint32_t mem_id);

/* lv2 327, 57 and 198. */
int64_t sys_mmapper_enable_page_fault_notification(ppu_context* ctx);
int64_t sys_ppu_thread_recover_page_fault(ppu_context* ctx);
int64_t sys_spu_thread_recover_page_fault(ppu_context* ctx);

/* Is the guest page holding addr inside a page-fault area and not mapped? */
int ps3_pf_page_unmapped(uint32_t addr);

/* sys_event_queue_destroy tells the page-fault areas their queue is gone. */
void ps3_pf_queue_destroyed(uint32_t queue_id);

#ifdef PS3_PF_TEST
/* Test builds only (built with -DPS3_PF_TEST; not in a title's build): lv2 57
 * calls it between its two scans (0, slot -1) and in its second scan between
 * reading a slot's state and its CAS (1, the slot's index), so a test can
 * force a host thread's detach into exactly those windows. */
extern void (*ps3_pf_test_57_hook)(int where, int slot);
/* The fault id holding a slot (0 = free), for a test hook to name the slot. */
uint64_t ps3_pf_test_slot_tid(int slot);
#endif

void sys_mmapper_pf_init(lv2_syscall_table* tbl);

#ifdef _WIN32
/* Reserve the flat 4 GB+64 KB guest VM using Windows 10/11 VirtualAlloc2
 * placeholders for [0x30000000..0xC0000000) so sys_mmapper_pf can perform
 * 100% atomic, zero-copy MapViewOfFile3/UnmapViewOfFile2 page swaps (matching
 * macOS XNU mach_vm_remap). Falls back cleanly to plain VirtualAlloc if the
 * host OS lacks VirtualAlloc2/MapViewOfFile3. */
uint8_t* ps3_win_vm_alloc_arena(size_t vm_size);
void     ps3_win_vm_materialize_range(uint32_t addr, uint32_t size);
#endif

#ifdef __cplusplus
}
#endif
#endif
