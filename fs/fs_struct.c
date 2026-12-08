#include <aether/fs_struct.h>

#include <stdbool.h>

#include <aether/string.h>
#include <aether/slab.h>

/// \file fs/fs_struct.c
///
/// \brief fs_struct allocation, clone, and refcounting — see the header.

/// \brief The kernel-wide context used when no process is running: never
/// freed, its reference is never taken or put.
static fs_struct_t s_kernel_fs = {
    .refs      = 1,
    .refs_lock = SPINLOCK_INIT,
    .cwd       = "/",
};

fs_struct_t *fs_alloc(void)
{
    fs_struct_t *f = (fs_struct_t *)kmalloc(sizeof(*f));
    if (!f) return NULL;
    f->refs = 1;
    f->refs_lock = (spinlock_t)SPINLOCK_INIT;
    f->cwd[0] = '/';
    f->cwd[1] = '\0';
    return f;
}

fs_struct_t *fs_clone(const fs_struct_t *src)
{
    fs_struct_t *f = fs_alloc();
    if (!f) return NULL;
    if (src) {
        strncpy(f->cwd, src->cwd, sizeof(f->cwd) - 1);
        f->cwd[sizeof(f->cwd) - 1] = '\0';
    }
    return f;
}

fs_struct_t *fs_get(fs_struct_t *f)
{
    if (!f) return NULL;
    uint64_t fl = spinlock_acquire_irqsave(&f->refs_lock);
    f->refs++;
    spinlock_release_irqrestore(&f->refs_lock, fl);
    return f;
}

void fs_put(fs_struct_t *f)
{
    if (!f || f == &s_kernel_fs) return;
    uint64_t fl = spinlock_acquire_irqsave(&f->refs_lock);
    uint32_t refs = --f->refs;
    spinlock_release_irqrestore(&f->refs_lock, fl);
    if (refs == 0) kfree(f);
}

fs_struct_t *fs_kernel(void)
{
    return &s_kernel_fs;
}
