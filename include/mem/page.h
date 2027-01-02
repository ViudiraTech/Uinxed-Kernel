/*
 *
 *      page.h
 *      Memory page header file
 *
 *      2025/2/16 By XIAOYI12
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_PAGE_H_
#define INCLUDE_PAGE_H_

#include <libs/std/stdint.h>
#include <sync/spin_lock.h>

#define MSR_IA32_PAT 0x277 // IA32_PAT model-specific register

#define PTE_PRESENT      (0x1 << 0)                                                  // Page present in memory
#define PTE_WRITEABLE    (0x1 << 1)                                                  // Page writable
#define PTE_USER         (0x1 << 2)                                                  // Accessible from user mode
#define PTE_PWT          (0x1 << 3)                                                  // Page Write-Through
#define PTE_PCD          (0x1 << 4)                                                  // Page Cache Disable
#define PTE_ACCESSED     (0x1 << 5)                                                  // Hardware accessed/young bit
#define PTE_HUGE         (0x1 << 7)                                                  // 2 MiB or 1 GiB large page
#define PTE_GLOBAL       (0x1 << 8)                                                  // Retain kernel leaf across CR3 switches
#define PTE_COW          (0x1 << 9)                                                  // Software: private copy-on-write leaf
#define PTE_SHARED       (0x1 << 10)                                                 // Software: shared mapping leaf
#define PTE_NO_EXECUTE   (((uint64_t)0x1) << 63)                                     // Execute-disable (NX) bit
#define KERNEL_PTE_FLAGS (PTE_PRESENT | PTE_WRITEABLE | PTE_GLOBAL | PTE_NO_EXECUTE) // Flags for kernel-mapped pages

/* MMIO flags: uncacheable and no-execute, required for PCI BAR mappings. */
#define PTE_MMIO_FLAGS (PTE_PRESENT | PTE_WRITEABLE | PTE_PCD | PTE_NO_EXECUTE)

/* Page size constants */
#define PAGE_4K_SIZE 0x1000ULL     // (1ULL << 12)
#define PAGE_2M_SIZE 0x200000ULL   // (1ULL << 21)
#define PAGE_1G_SIZE 0x40000000ULL // (1ULL << 30)

/* Page size masks */
#define PAGE_4K_MASK 0x000ffffffffff000ULL // ((PAGE_4K_SIZE - 1) ^ ((1ULL << 52) - 1))
#define PAGE_2M_MASK 0x000fffffffe00000ULL // (~(PAGE_2M_SIZE - 1) & PAGE_4K_MASK)
#define PAGE_1G_MASK 0x000fffffc0000000ULL // (~(PAGE_1G_SIZE - 1) & PAGE_4K_MASK)

struct process;

typedef struct {
        uint64_t value;
} page_table_entry_t;

_Static_assert(sizeof(page_table_entry_t) == 8, "x86-64 page table entry size");

typedef struct {
        page_table_entry_t entries[512];
} page_table_t;

_Static_assert(sizeof(page_table_t) == 4096, "a page table must occupy exactly one 4 KiB frame");

typedef struct page_directory {
        page_table_t *table;
        spinlock_t    lock;
        uint64_t      resident_pages;
} page_directory_t;

typedef struct {
        char    pat_str[64];
        uint8_t entries[8];
        uint8_t types[8];
} pat_config_t;

typedef struct {
        uint64_t mapped_2m;
        uint64_t faults_2m;
        uint64_t fallback_2m;
        uint64_t splits_2m;
} page_huge_stats_t;

/* Update transparent huge-page statistics from the fault path. */
void page_huge_stat_fault(void);
void page_huge_stat_fallback(void);

/* Determine whether the page table entry maps a huge page */
int is_huge_page(page_table_entry_t *entry);

/* Enable paging with a phys page directory address */
void enable_paging(uintptr_t page_directory_phys);

/* Clear all entries in a memory page table */
void page_table_clear(page_table_t *table);

/* Create a memory page table */
page_table_t *page_table_create(page_table_entry_t *entry);

/* Returns the kernel's page directory */
page_directory_t *get_kernel_pagedir(void);

/* Returns the page directory of the current process */
page_directory_t *get_current_directory(void);

/* Recursively copy memory page tables using an explicit stack */
void copy_page_table_recursive(page_table_t *source_table, page_table_t *new_table, int level);

/* Recursively free memory page tables using an explicit stack */
void free_page_table_recursive(page_table_t *table, int level);

/* Clone a page directory */
page_directory_t *clone_directory(page_directory_t *src);

/* Free a page directory */
void free_directory(page_directory_t *dir);

/* Maps a virtual address to a physical frame using 4KB pages */
void page_map_to(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags);

/* Map a new 4 KiB leaf, returning failure if the address is occupied or allocation fails. */
int page_map_new_to(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags);

/* Test whether a present user leaf permits the requested access. */
int page_user_accessible(page_directory_t *directory, uintptr_t addr, int write, int exec);

/* Count present user pages in a virtual range, skipping empty page-table spans. */
uint64_t page_count_present_range(page_directory_t *directory, uintptr_t start, uintptr_t end);

/* Return the maintained number of resident 4 KiB user pages. */
uint64_t page_count_resident(page_directory_t *directory);

/* Unmap a 4KB page and return its physical frame, or zero if unmapped */
uint64_t page_unmap(page_directory_t *directory, uint64_t addr);

/* Unmap a user leaf and release its physical ownership reference. */
int page_unmap_release(page_directory_t *directory, uint64_t addr);

/* Unmap a page-aligned range, batching frame and TLB operations for ordinary 4 KiB mappings. */
int page_unmap_range_release(page_directory_t *directory, uintptr_t start, size_t length);

/* Maps a virtual address to a physical frame using 2MB huge pages */
void page_map_to_2M(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags);

int page_map_new_to_2M(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags);

void page_huge_get_stats(page_huge_stats_t *stats);

/* Maps a virtual address using a 1GB huge page, falling back to 2MB pages if unavailable. */
void page_map_to_1G(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags);

/* Switch the page directory of the current process */
void switch_page_directory(page_directory_t *dir);

/* Maps a contiguous physical memory range to the specified virtual address range */
void page_map_range(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t length, uint64_t flags);

/* Maps a contiguous physical memory range to virtual memory */
void page_map_range_to(page_directory_t *directory, uint64_t frame, uint64_t length, uint64_t flags);

/* Maps random non-contiguous physical pages to the virtual address range using 4K page */
void page_map_range_to_random_4K(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags);

/* Maps random non-contiguous physical pages to the virtual address range using 2M page */
void page_map_range_to_random_2M(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags);

/* Maps random non-contiguous physical pages using 1G pages, falling back to 2M pages if unavailable. */
void page_map_range_to_random_1G(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags);

/* Intelligently maps random non-contiguous physical pages to the virtual address range */
void page_map_range_to_random(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags);

/* Clone the lower user half into an empty directory using COW leaves. */
int page_clone_user_cow(page_directory_t *child, page_directory_t *parent);

/* Flush other CPUs' user TLB entries if they use this directory. */
void page_sync_remote_user_mappings(page_directory_t *directory);

/* Reconcile a protection fault with a writable VMA, including COW and stale TLBs. */
int page_resolve_write_fault(struct process *proc, uintptr_t addr);

/* Historical name retained for uaccess and ptrace callers. */
int page_resolve_cow_fault(struct process *proc, uintptr_t addr);

/* Release all user leaves/tables and the PML4 frame, preserving kernel mappings. */
void page_destroy_user_space(page_directory_t *directory);

/* Get the PAT configuration */
pat_config_t get_pat_config(void);

/* Initialize memory page table */
void page_init(void);

#endif // INCLUDE_PAGE_H_
