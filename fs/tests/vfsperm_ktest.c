#include <aether/ktest/ktest.h>
#include <aether/ktest/suites.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "drivers/tty/serial/serial.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include <aether/cred.h>

#define O_CREAT_FLAG VFS_O_CREAT

/// \brief Guards the fix for the privilege escalation where an unprivileged user could
/// unlink /etc/passwd — which sys_open's mode check does not cover, since that
/// check only fires for files that already exist — and recreate it with their
/// own contents to become root.
/// Permission checks take explicit credentials, so the suite just builds two
/// credential sets and passes them straight through: uid 1000 (a plain user,
/// denied) and uid 0 (root, allowed).
///
/// \return No value.
void test_vfsperm_run(void)
{
    ktest_suite("vfsperm");

    if (vfs_file_size("/etc/passwd", NULL) == UINT64_MAX) {
        serial_write("vfsperm: /etc/passwd absent, skipping tests\n");
        return;
    }

    cred_t user, root;
    cred_init(&user, 1000, 1000);
    cred_init(&root, 0, 0);

    /// \brief /etc and / are 0755 root-owned, so uid 1000 has r-x and no write.
    KTEST_ASSERT(vfs_unlink("/etc/passwd", &user) != 0);
    KTEST_ASSERT(vfs_create("/etc/ktest_evil", &user) != 0);
    KTEST_ASSERT(vfs_mkdir("/etc/ktest_evil", &user) != 0);
    KTEST_ASSERT(vfs_rename("/etc/passwd", "/etc/ktest_evil", &user) != 0);
    vfs_file_t *f = (vfs_file_t *)1;
    KTEST_ASSERT(vfs_open_file("/etc/ktest_evil", O_CREAT_FLAG, &user, &f) < 0);
    /// \brief Displacing a setuid binary is the same escalation by another route.
    KTEST_ASSERT(vfs_rename("/bin/sudo", "/bin/ktest_evil", &user) != 0);

    /// \brief The denials above must not have mutated anything.
    KTEST_ASSERT(vfs_file_size("/etc/passwd", NULL) != UINT64_MAX);
    KTEST_ASSERT(vfs_file_size("/etc/ktest_evil", NULL) == UINT64_MAX);

    /// \brief Root is still allowed: create then remove, leaving the tree unchanged.
    KTEST_ASSERT(vfs_create("/etc/ktest_root", &root) == 0);
    KTEST_ASSERT(vfs_file_size("/etc/ktest_root", NULL) != UINT64_MAX);
    KTEST_ASSERT(vfs_unlink("/etc/ktest_root", &root) == 0);

    KTEST_ASSERT(vfs_file_size("/etc/ktest_root", NULL) == UINT64_MAX);
}
