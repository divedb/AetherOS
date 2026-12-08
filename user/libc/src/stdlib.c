#include <stdlib.h>
#include <stddef.h>
#include <asm/unistd.h>

/* Free-list allocator over a heap that grows through brk(2) (SYS_BRK).
   Each block has a header: [size_t total_size | size_t in_use]
   `total_size` includes the header itself. `in_use` is 0 or 1.

   The static 256 KiB arena is gone: the kernel records the program break
   one page past the highest ELF segment, and this arena starts there and
   extends on demand.  The block layout and the free/coalesce rules are
   the previous allocator's, so behaviour is unchanged apart from the
   missing cap. */

#define HDR_SZ     (2 * sizeof(size_t))
#define ALIGN      16UL
#define ALIGN_UP(n) (((n) + ALIGN - 1) & ~(ALIGN - 1))
#define CHUNK_MIN  (64UL * 1024UL)   /* grow in 64 KiB steps like a real brk heap */

static char *s_base;   /* first byte of the arena (the initial program break) */
static char *s_end;    /* one past the last byte handed out by brk */
static int   s_init;

static long brk_syscall(long addr)
{
    long r;
    __asm__ volatile("syscall"
        : "=a"(r) : "0"((long)__NR_brk), "D"(addr)
        : "rcx", "r11", "memory");
    return r;
}

/// \brief Query/extend the program break.  Returns the old break on success
/// (like sbrk) or (void *)-1 when the kernel refused the growth.
static void *sbrk(long incr)
{
    static long cur;   /* cached current break; 0 = query on first use */
    if (cur == 0) {
        cur = brk_syscall(0);
        if (cur == 0) return (void *)-1;
    }
    long target = cur + incr;
    long got = brk_syscall(target);
    if (got != target) return (void *)-1;   /* kernel returned the old break */
    void *ret = (void *)cur;
    cur = target;
    return ret;
}

static void heap_init(void)
{
    s_base = (char *)sbrk(0);
    s_end  = s_base;
    s_init = 1;
}

/// \brief Grow the arena by at least `need` bytes.  Returns the new arena
/// end, or NULL when brk refused.
static char *heap_grow(size_t need)
{
    size_t chunk = need > CHUNK_MIN ? need : CHUNK_MIN;
    char *got = (char *)sbrk((long)chunk);
    if (got == (void *)-1) {
        got = (char *)sbrk((long)need);   /* exact request as a fallback */
        if (got == (void *)-1) return NULL;
        chunk = need;
    }
    if (got != s_end) return NULL;        /* arena must stay contiguous */
    s_end = s_end + chunk;
    return s_end;
}

typedef struct blk {
    size_t total; /* size of this block in bytes, including header */
    size_t used;  /* 1 = allocated, 0 = free */
} blk_t;

void *malloc(size_t n)
{
    if (!s_init) heap_init();
    if (n == 0) return (void *)0;

    size_t need = ALIGN_UP(n + HDR_SZ);
    if (need < HDR_SZ + ALIGN) need = HDR_SZ + ALIGN;

    int grown = 0;
    for (;;) {
        char *p = s_base;
        while (p < s_end) {
            blk_t *b = (blk_t *)p;
            if (!b->used && b->total >= need) {
                /* Split if there's room for a second free block. */
                if (b->total >= need + HDR_SZ + ALIGN) {
                    blk_t *rest = (blk_t *)(p + need);
                    rest->total = b->total - need;
                    rest->used  = 0;
                    b->total    = need;
                }
                b->used = 1;
                return (void *)(p + HDR_SZ);
            }
            p += b->total;
        }

        /* No free block fits: extend the arena with fresh space and retry
           the walk once.  heap_grow guarantees at least `need` bytes, so a
           second miss means fragmentation, not shortage. */
        if (grown || heap_grow(need) == NULL) return (void *)0;
        grown = 1;
    }
}

void free(void *ptr)
{
    if (!ptr) return;
    blk_t *b = (blk_t *)((char *)ptr - HDR_SZ);
    b->used = 0;

    /* Coalesce forward. */
    char *next = (char *)b + b->total;
    while (next < s_end) {
        blk_t *nb = (blk_t *)next;
        if (nb->used) break;
        b->total += nb->total;
        next      = (char *)b + b->total;
    }
}

void *calloc(size_t nmemb, size_t size)
{
    size_t n = nmemb * size;
    void *p = malloc(n);
    if (p) {
        char *c = (char *)p;
        for (size_t i = 0; i < n; i++) c[i] = 0;
    }
    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return (void *)0; }
    blk_t *b = (blk_t *)((char *)ptr - HDR_SZ);
    size_t cur = b->total - HDR_SZ;
    if (cur >= size) return ptr;
    void *np = malloc(size);
    if (!np) return (void *)0;
    char *src = (char *)ptr;
    char *dst = (char *)np;
    for (size_t i = 0; i < cur; i++) dst[i] = src[i];
    free(ptr);
    return np;
}

int atoi(const char *s)
{
    int n = 0, neg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') n = n * 10 + (*s++ - '0');
    return neg ? -n : n;
}
