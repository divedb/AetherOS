#include <aether/ktest/suites.h>

#include <aether/panic.h>
#include <aether/ktest/ktest.h>

void ktest_run_all(void)
{
	test_string_run();
	test_pmm_run();
	test_buddy_run();
	test_vmm_run();
	test_mm_run();
	test_heap_run();
	test_allocators_run();
	test_sched_run();
	test_userspace_run();
	test_proc_run();
	test_vfs_run();
	test_cache_run();
	test_dcache_run();
	test_vfsperm_run();
	test_pipe_run();
	test_ramblk_run();
	test_gpt_run();
	test_ext2oracle_run();
	test_cred_run();
	ktest_report();

	if (ktest_fail_count() != 0U) {
		panic("kernel self-tests failed");
	}
}
