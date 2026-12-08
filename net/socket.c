#include <aether/net/sock.h>
#include <aether/net/tcp.h>

#include <stddef.h>
#include <stdint.h>

#include <aether/sched.h>
#include <aether/spinlock.h>

static tcp_conn_t *s_socks[MAX_SOCKETS];
/// \brief Reservation flags: a slot is busy from sock_alloc() until sock_free()/close,
/// even before sock_connect() installs the tcp_conn_t. Without this, two
/// concurrent sock_alloc() calls could hand out the same index.
static bool        s_used[MAX_SOCKETS];
static spinlock_t  sock_lock = SPINLOCK_INIT;

int sock_alloc(void)
{
    spinlock_acquire(&sock_lock);
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!s_used[i]) {
            s_used[i]  = true;
            s_socks[i] = (tcp_conn_t *)0;
            spinlock_release(&sock_lock);
            return i;
        }
    }
    spinlock_release(&sock_lock);
    return -1;
}

void sock_free(int idx)
{
    if (idx < 0 || idx >= MAX_SOCKETS) return;
    spinlock_acquire(&sock_lock);
    s_socks[idx] = (tcp_conn_t *)0;
    s_used[idx]  = false;
    spinlock_release(&sock_lock);
}

int sock_connect(int idx, uint32_t ip, uint16_t port)
{
    if (idx < 0 || idx >= MAX_SOCKETS) return -1;
    tcp_conn_t *c = tcp_connect(ip, port);
    if (!c) return -1;
    spinlock_acquire(&sock_lock);
    s_socks[idx] = c;
    spinlock_release(&sock_lock);
    return 0;
}

int sock_send(int idx, const void *buf, uint32_t len)
{
    if (idx < 0 || idx >= MAX_SOCKETS || !s_socks[idx]) return -1;
    if (len > 65535) len = 65535;
    if (!tcp_send(s_socks[idx], buf, (uint16_t)len)) return -1;
    return (int)len;
}

int sock_recv(int idx, void *buf, uint32_t len)
{
    if (idx < 0 || idx >= MAX_SOCKETS || !s_socks[idx]) return -1;
    if (len > 65535) len = 65535;
    uint16_t n = tcp_recv(s_socks[idx], buf, (uint16_t)len);
    if (n == 0 && !tcp_is_established(s_socks[idx])) return -1; ///< \brief EOF
    return (int)n;
}

void sock_close(int idx)
{
    if (idx < 0 || idx >= MAX_SOCKETS) return;
    spinlock_acquire(&sock_lock);
    tcp_conn_t *c = s_socks[idx];
    s_socks[idx] = (tcp_conn_t *)0;
    s_used[idx]  = false;
    spinlock_release(&sock_lock);
    if (c) tcp_close(c);
}

bool sock_is_connected(int idx)
{
    if (idx < 0 || idx >= MAX_SOCKETS) return false;
    return s_socks[idx] != (tcp_conn_t *)0;
}

/// \brief as an open file description

/// \brief How long a socket read waits for the peer before giving up, and how long it
/// sleeps between polls.  There is no non-blocking mode and no SO_RCVTIMEO, so
/// this is the only thing standing between a silent peer and a stuck process.
#define SOCK_RECV_TIMEOUT_MS 30000U
#define SOCK_POLL_MS             1U

static int sock_idx_of(vfs_file_t *f)
{
    return (int)(uintptr_t)f->priv;
}

/// \brief Send is one shot per call, like the raw sock_send the syscall layer used to
/// call directly: the TCP stack takes what fits and the caller retries.
///
/// \param f F.
/// \param buf Data buffer.
/// \param len Length in bytes.
/// \return Result of type int64_t.
static int64_t sock_file_write(vfs_file_t *f, const void *buf, uint32_t len)
{
    int n = sock_send(sock_idx_of(f), buf, len);
    return (int64_t)n;
}

/// \brief Bounded wait for data: 0-with-no-connection means EOF, a timeout reports
/// EAGAIN, and anything else is a chunk of bytes.
///
/// \param f F.
/// \param buf Data buffer.
/// \param len Length in bytes.
/// \return Result of type int64_t.
static int64_t sock_file_read(vfs_file_t *f, void *buf, uint32_t len)
{
    int idx = sock_idx_of(f);
    int n;
    uint64_t waited = 0;
    while ((n = sock_recv(idx, buf, len)) == 0) {
        if (waited >= SOCK_RECV_TIMEOUT_MS) return -VFS_EAGAIN;
        sched_sleep_ms(SOCK_POLL_MS);
        waited += SOCK_POLL_MS;
    }
    if (n < 0) return 0; ///< \brief EOF
    return (int64_t)n;
}

static void sock_file_close(vfs_file_t *f)
{
    sock_close(sock_idx_of(f));
}

static const vfs_file_ops_t sock_file_fops = {
    .read  = sock_file_read,
    .write = sock_file_write,
    .close = sock_file_close,
};

vfs_file_t *sock_file_create(void)
{
    int idx = sock_alloc();
    if (idx < 0) return NULL;
    vfs_file_t *f = vfs_file_alloc(&sock_file_fops, (void *)(uintptr_t)idx);
    if (!f) {
        sock_free(idx);
        return NULL;
    }
    return f;
}

bool sock_file_is(vfs_file_t *f)
{
    return f && f->fops == &sock_file_fops;
}

int sock_file_idx(vfs_file_t *f)
{
    return sock_file_is(f) ? sock_idx_of(f) : -1;
}
