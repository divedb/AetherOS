#include <aether/pipe_fs_i.h>

#include <stddef.h>

#include <aether/string.h>
#include <aether/sched.h>
#include <aether/spinlock.h>

#define PIPE_BUF  4096
#define MAX_PIPES 8

/// \brief Each end is reference counted rather than flagged closed, because a pipe end
/// is held by more than one process: the shell creates the pipe, hands an end to
/// each stage of a pipeline, then closes its own copies.  With a single
/// `closed` boolean the shell's close tore the end down under the children —
/// the writer got EPIPE and the reader saw EOF before any data moved, so
/// pipelines transferred nothing.
typedef struct {
    bool     in_use;
    uint8_t  buf[PIPE_BUF];
    uint32_t head;          ///< \brief next read position
    uint32_t count;         ///< \brief bytes buffered
    uint32_t readers;       ///< \brief open read ends
    uint32_t writers;       ///< \brief open write ends
} pipe_t;

static pipe_t s_pipes[MAX_PIPES];
static spinlock_t pipe_lock = SPINLOCK_INIT;

static int pipe_alloc(void)
{
    spinlock_acquire(&pipe_lock);
    for (int i = 0; i < MAX_PIPES; i++) {
        if (!s_pipes[i].in_use) {
            memset(&s_pipes[i], 0, sizeof(s_pipes[i]));
            s_pipes[i].in_use = true;
            /// \brief The creator holds both ends; vfs_pipe_pair hands out the two
            /// descriptions.
            s_pipes[i].readers = 1;
            s_pipes[i].writers = 1;
            spinlock_release(&pipe_lock);
            return i;
        }
    }
    spinlock_release(&pipe_lock);
    return -1;
}

static void pipe_free(int idx)
{
    if (idx < 0 || idx >= MAX_PIPES) return;
    spinlock_acquire(&pipe_lock);
    s_pipes[idx].in_use = false;
    spinlock_release(&pipe_lock);
}

/// \brief Returns bytes written (may be less than len if buffer full).
///
/// \param idx Index of the element.
/// \param buf Data buffer.
/// \param len Length in bytes.
/// \return bytes written (may be less than len if buffer full).
static int pipe_write(int idx, const void *buf, uint32_t len)
{
    if (idx < 0 || idx >= MAX_PIPES) return -1;
    spinlock_acquire(&pipe_lock);
    pipe_t *p = &s_pipes[idx];
    /// \brief No reader left anywhere: the data has nowhere to go (EPIPE).
    if (!p->in_use || p->readers == 0) { spinlock_release(&pipe_lock); return -1; }
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t written = 0;
    while (written < len && p->count < PIPE_BUF) {
        uint32_t wp = (p->head + p->count) % PIPE_BUF;
        p->buf[wp] = src[written++];
        p->count++;
    }
    spinlock_release(&pipe_lock);
    return (int)written;
}

/// \brief Returns bytes read; 0 = EOF (write end closed and buffer empty);
/// -2 = EAGAIN (no data yet, retry).
///
/// \param idx Index of the element.
/// \param buf Data buffer.
/// \param len Length in bytes.
/// \return bytes read; 0 = EOF (write end closed and buffer empty); -2 = EAGAIN (no data yet, retry).
static int pipe_read(int idx, void *buf, uint32_t len)
{
    if (idx < 0 || idx >= MAX_PIPES) return -1;
    spinlock_acquire(&pipe_lock);
    pipe_t *p = &s_pipes[idx];
    if (!p->in_use) { spinlock_release(&pipe_lock); return -1; }
    if (p->count == 0) {
        /// \brief EOF only once every writer is gone and the buffer is drained.
        /// \brief EOF
        /// \brief no data yet
        int rv = (p->writers == 0) ? 0   : -2  ;
        spinlock_release(&pipe_lock);
        return rv;
    }
    uint8_t *dst = (uint8_t *)buf;
    uint32_t n = (len < p->count) ? len : p->count;
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = p->buf[p->head];
        p->head = (p->head + 1) % PIPE_BUF;
    }
    p->count -= n;
    spinlock_release(&pipe_lock);
    return (int)n;
}

/// \brief Drop one reference to an end.  The slot is recycled only once both ends have
/// no holders left, so a pipe outlives whichever process created it.
///
/// \param idx Index of the element.
/// \return No value.
static void pipe_close_write(int idx)
{
    if (idx < 0 || idx >= MAX_PIPES) return;
    spinlock_acquire(&pipe_lock);
    pipe_t *p = &s_pipes[idx];
    if (p->in_use && p->writers > 0) {
        p->writers--;
        if (p->writers == 0 && p->readers == 0) p->in_use = false;
    }
    spinlock_release(&pipe_lock);
}

static void pipe_close_read(int idx)
{
    if (idx < 0 || idx >= MAX_PIPES) return;
    spinlock_acquire(&pipe_lock);
    pipe_t *p = &s_pipes[idx];
    if (p->in_use && p->readers > 0) {
        p->readers--;
        if (p->readers == 0 && p->writers == 0) p->in_use = false;
    }
    spinlock_release(&pipe_lock);
}

/// \brief as open file descriptions
///
/// \param f F.
/// \return Result of type int.

static int pipe_idx_of(vfs_file_t *f)
{
    return (int)(uintptr_t)f->priv;
}

static int64_t pipe_file_read(vfs_file_t *f, void *buf, uint32_t size)
{
    int n;
    /// \brief Block while empty.  0 = EOF (writers gone), -1 = stale end.
    while ((n = pipe_read(pipe_idx_of(f), buf, size)) == -2)
        SCHED_YIELD();
    return n;
}

static int64_t pipe_file_write(vfs_file_t *f, const void *buf, uint32_t size)
{
    int idx = pipe_idx_of(f);
    uint32_t w = 0;
    while (w < size) {
        int n = pipe_write(idx, (const uint8_t *)buf + w, size - w);
        if (n < 0) {
            /// \brief Reader gone.  Nothing transferred at all is EPIPE; a partial
            /// transfer reports the short count like any other full buffer.
            return (w == 0) ? -VFS_EPIPE : (int64_t)w;
        }
        w += (uint32_t)n;
        if (w < size) SCHED_YIELD();  ///< \brief full: let the reader drain it
    }
    return (int64_t)w;
}

static void pipe_file_close_read(vfs_file_t *f) { pipe_close_read(pipe_idx_of(f)); }
static void pipe_file_close_write(vfs_file_t *f) { pipe_close_write(pipe_idx_of(f)); }

static const vfs_file_ops_t pipe_read_fops = {
    .read  = pipe_file_read,
    .close = pipe_file_close_read,
};

static const vfs_file_ops_t pipe_write_fops = {
    .write = pipe_file_write,
    .close = pipe_file_close_write,
};

int vfs_pipe_pair(vfs_file_t **read_end, vfs_file_t **write_end)
{
    if (!read_end || !write_end) return -1;
    int idx = pipe_alloc();
    if (idx < 0) return -1;

    vfs_file_t *r = vfs_file_alloc(&pipe_read_fops, (void *)(uintptr_t)idx);
    if (!r) { pipe_free(idx); return -1; }
    vfs_file_t *w = vfs_file_alloc(&pipe_write_fops, (void *)(uintptr_t)idx);
    if (!w) {
        vfs_file_put(r);     ///< \brief drops the read side's reader reference
        pipe_free(idx);      ///< \brief the pair was never handed out; reclaim it
        return -1;
    }
    *read_end = r;
    *write_end = w;
    return 0;
}

bool pipe_file_is_read_end(vfs_file_t *f)
{
    return f && f->fops == &pipe_read_fops;
}

bool pipe_file_is_write_end(vfs_file_t *f)
{
    return f && f->fops == &pipe_write_fops;
}
