#ifndef _UAPI_ASM_X86_UNISTD_H
#define _UAPI_ASM_X86_UNISTD_H

/// \file arch/x86/include/uapi/asm/unistd.h
///
/// \brief x86-64 syscall numbers (Linux numbers for standard calls, plus
/// AetherOS-private ranges 500-599 and 600-699).
///
/// Text/binary payload formats for AetherOS-private query syscalls:
/// - __NR_listdir (600): newline-separated entry names (include "."/".." when
///   a3 != 0), NUL-terminated; returns byte count written.
/// - __NR_ps (603): text table of "<pid> <uid> <name>\n" lines, NUL-terminated;
///   returns 0 on success.
/// - __NR_meminfo (604): writes uint64_t[2] = { total_bytes, free_bytes }.
/// - __NR_diskinfo (605): writes uint64_t[2] = { total_bytes, free_bytes }.

/* Standard Linux x86-64 syscall numbers */
#define __NR_read      0
#define __NR_write     1
#define __NR_open      2
#define __NR_close     3
#define __NR_stat      4
#define __NR_mmap      9
#define __NR_mprotect  10
#define __NR_munmap    11
#define __NR_brk       12
#define __NR_pipe      22
#define __NR_msync     26
#define __NR_mincore   27
#define __NR_nanosleep 35
#define __NR_sleep     __NR_nanosleep  /* AetherOS sleep_ms(ms) */
#define __NR_getpid    39
#define __NR_socket    41
#define __NR_connect   42
#define __NR_sendto    44
#define __NR_send      __NR_sendto
#define __NR_recvfrom  45
#define __NR_recv      __NR_recvfrom
#define __NR_fork      57
#define __NR_execve    59
#define __NR_exit      60
#define __NR_wait4     61
#define __NR_waitpid   __NR_wait4
#define __NR_kill      62
#define __NR_getcwd    79
#define __NR_chdir     80
#define __NR_rename    82
#define __NR_mkdir     83
#define __NR_rmdir     84
#define __NR_unlink    87
#define __NR_chmod     90
#define __NR_chown     92
#define __NR_getuid    102
#define __NR_getgid    104
#define __NR_setuid    105
#define __NR_setgid    106
#define __NR_geteuid   107
#define __NR_getegid   108
#define __NR_reboot    169

/* AetherOS-private process and credential syscalls (500-599) */
#define __NR_spawn     500
#define __NR_spawn_as  501
#define __NR_seteuid   502
#define __NR_setegid   503

/* AetherOS-private filesystem, networking, and sysinfo syscalls (600-699) */
#define __NR_listdir   600
#define __NR_creat     601
#define __NR_dns       602
#define __NR_ps        603
#define __NR_meminfo   604
#define __NR_diskinfo  605

#endif
