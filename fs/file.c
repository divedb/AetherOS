#include <aether/fdtable.h>

#include <aether/string.h>
#include <aether/slab.h>

void fd_table_init(fd_table_t *t)
{
    memset(t, 0, sizeof(*t));
}

/// \brief Allocation always starts at 3: fds 0/1/2 belong to stdin/stdout/stderr,
/// which hold the console by default (installed at process creation) or a
/// pipe end placed there explicitly by fd_install_at.  Handing a socket or
/// file out at fd 0 used to make read() serve it console input instead of the
/// descriptor's real contents.
///
/// \param t T.
/// \param f F.
/// \return Result of type int.
int fd_install(fd_table_t *t, vfs_file_t *f)
{
    if (!f) return -1;
    for (int i = 3; i < MAX_FDS; ++i) {
        if (!t->fds[i]) {
            t->fds[i] = f;
            return i;
        }
    }
    return -1;
}

int fd_install_at(fd_table_t *t, int slot, vfs_file_t *f)
{
    if (!f || slot < 0 || slot >= MAX_FDS) return -1;
    if (t->fds[slot]) vfs_file_put(t->fds[slot]);
    t->fds[slot] = f;
    return slot;
}

vfs_file_t *fd_get(fd_table_t *t, int fd)
{
    if (fd < 0 || fd >= MAX_FDS) return NULL;
    vfs_file_t *f = t->fds[fd];
    return f ? vfs_file_get(f) : NULL;
}

int fd_close(fd_table_t *t, int fd)
{
    if (fd < 0 || fd >= MAX_FDS) return -1;
    vfs_file_t *f = t->fds[fd];
    if (!f) return -1;
    t->fds[fd] = NULL;
    vfs_file_put(f);
    return 0;
}

void fd_table_clone(fd_table_t *dst, const fd_table_t *src)
{
    for (int i = 0; i < MAX_FDS; ++i) {
        vfs_file_t *f = src->fds[i];
        dst->fds[i] = f ? vfs_file_get(f) : NULL;
    }
}

files_struct_t *files_alloc(void)
{
    files_struct_t *f = (files_struct_t *)kmalloc(sizeof(*f));
    if (!f) return NULL;
    f->refs = 1;
    f->refs_lock = (spinlock_t)SPINLOCK_INIT;
    fd_table_init(&f->table);
    return f;
}

files_struct_t *files_clone(const files_struct_t *src)
{
    files_struct_t *f = files_alloc();
    if (!f) return NULL;
    if (src) fd_table_clone(&f->table, &src->table);
    return f;
}

files_struct_t *files_get(files_struct_t *f)
{
    if (!f) return NULL;
    uint64_t fl = spinlock_acquire_irqsave(&f->refs_lock);
    f->refs++;
    spinlock_release_irqrestore(&f->refs_lock, fl);
    return f;
}

void files_put(files_struct_t *f)
{
    if (!f) return;
    uint64_t fl = spinlock_acquire_irqsave(&f->refs_lock);
    uint32_t refs = --f->refs;
    spinlock_release_irqrestore(&f->refs_lock, fl);
    if (refs != 0) return;
    /// \brief Last reference: close every descriptor — this is the point where
    /// EOF propagates to pipe peers and inode/socket references go back.
    for (int i = 0; i < MAX_FDS; ++i) {
        if (f->table.fds[i]) fd_close(&f->table, i);
    }
    kfree(f);
}
