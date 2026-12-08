#ifndef _AETHER_KTEST_SUITES_H
#define _AETHER_KTEST_SUITES_H

/// \file include/aether/ktest/suites.h
///
/// \brief The boot-time kernel self-test suites, in ktest_run_all() order.
///
/// Each suite counts its own assertions through ktest and prints failures
/// with evidence (participant state, diagnostics like ktrace dumps) rather
/// than bare booleans; a single failure panics the boot so CI never
/// half-passes.

/// \brief Run the PMM allocator suite.
void test_pmm_run(void);
/// \brief Run buddy/zone/per-CPU allocator invariants.
void test_buddy_run(void);
/// \brief Run the VMM mapping suite.
void test_vmm_run(void);
/// \brief Run the mm/VMA policy suite (list ops, mmap/brk, fault policy).
void test_mm_run(void);
/// \brief Run the string routine suite.
void test_string_run(void);
/// \brief Run the kernel heap suite.
void test_heap_run(void);
void test_allocators_run(void);
/// \brief Run the scheduler/mutex/SMP suite.
void test_sched_run(void);
/// \brief Run the ring-3 entry suite.
void test_userspace_run(void);
/// \brief Run the process lifecycle suite.
void test_proc_run(void);
/// \brief Run the VFS suite (skips itself when no root filesystem mounted).
void test_vfs_run(void);
/// \brief Run the inode/page-cache coherence suite.
void test_cache_run(void);
/// \brief Run the name-cache suite: resolution, the (parent, name) cache,
/// and the hooks that keep it true.
void test_dcache_run(void);
/// \brief Run the VFS permission suite.
void test_vfsperm_run(void);
/// \brief Run the pipe suite.
void test_pipe_run(void);
/// \brief Run the memory-backed block device suite.
void test_ramblk_run(void);
/// \brief Run the GPT partition-table suite (label parsing + checksums).
void test_gpt_run(void);
/// \brief Run the hermetic ext2 mutation + on-disk oracle suite.
void test_ext2oracle_run(void);
/// \brief Run the credential suite.
void test_cred_run(void);
/// \brief Run every suite in order and report the totals.
void ktest_run_all(void);

#endif
