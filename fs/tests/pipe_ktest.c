#include <aether/ktest/ktest.h>
#include <aether/ktest/suites.h>

#include <stddef.h>
#include <stdint.h>

#include <aether/fs.h>
#include <aether/pipe_fs_i.h>

/// \brief Guards the reference counting that makes shell pipelines work.  The shell
/// creates a pipe, hands an end to each stage, then closes its own copies while
/// the children are still running — so a close must drop one reference, not tear
/// the end down.  With the old boolean flags the parent's close ended the pipe
/// immediately and `ls | wc` transferred nothing.
///
/// \return No value.
void test_pipe_run(void)
{
    ktest_suite("pipe");

    char buf[16];

    vfs_file_t *r = NULL, *w = NULL;
    KTEST_ASSERT(vfs_pipe_pair(&r, &w) == 0);
    if (!r || !w) return;

    /// \brief A child inherits the write end (an extra reference on the shared
    /// description), then the parent closes its own copy.
    vfs_file_t *w_child = vfs_file_get(w);
    KTEST_ASSERT(w_child != NULL);
    vfs_file_put(w);

    /// \brief The inherited write end still works, and its data arrives in order.
    KTEST_ASSERT(vfs_file_write(w_child, "hi", 2) == 2);
    KTEST_ASSERT(vfs_file_read(r, buf, 2) == 2);
    KTEST_ASSERT(buf[0] == 'h' && buf[1] == 'i');

    /// \brief Buffered data must drain before EOF is reported, even with no writers.
    KTEST_ASSERT(vfs_file_write(w_child, "xy", 2) == 2);
    vfs_file_put(w_child);                  ///< \brief last writer gone
    KTEST_ASSERT(vfs_file_read(r, buf, 2) == 2);
    KTEST_ASSERT(buf[0] == 'x' && buf[1] == 'y');
    KTEST_ASSERT(vfs_file_read(r, buf, sizeof(buf)) == 0);   ///< \brief now EOF

    vfs_file_put(r);

    /// \brief With every reader gone a write reports EPIPE rather than buffering.
    vfs_file_t *r2 = NULL, *w2 = NULL;
    KTEST_ASSERT(vfs_pipe_pair(&r2, &w2) == 0);
    vfs_file_put(r2);
    KTEST_ASSERT(vfs_file_write(w2, "z", 1) < 0);
    vfs_file_put(w2);

    /// \brief Both ends released, so the table must keep handing out pipes.
    vfs_file_t *ra = NULL, *wa = NULL;
    KTEST_ASSERT(vfs_pipe_pair(&ra, &wa) == 0);
    vfs_file_put(ra);
    vfs_file_put(wa);
}
