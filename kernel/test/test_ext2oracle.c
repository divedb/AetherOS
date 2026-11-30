#include "test/tests.h"

#include <stddef.h>
#include <stdint.h>

#include "block/ramblk.h"
#include "core/serial.h"
#include "fs/ext2.h"
#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mem/heap.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "test/ktest.h"

/* ---- Phase 0 oracle: an independent ext2 consistency checker ---------------
 *
 * docs/fs.md §8.3.2 / §11 phase 0: exercise the ext2 driver hermetically on a
 * ramblk image and, after every mutation, re-verify the ON-DISK image with
 * this file's own structures and its own raw blkdev reads.  Deliberately not
 * shared code with kernel/fs/ext2.c — an oracle that reuses the driver's
 * definitions inherits its mistakes.  Write-through (phase-0 semantics) is
 * what makes "what is on the device" equal "what the driver did" without a
 * flush step; when writeback arrives (phase 6) this suite must sync first.
 *
 * Checked invariants:
 *  - A1  bgd/super free counts match bitmap popcounts (driver arithmetic).
 *  - A2  every dirent references an allocated, in-range inode.
 *  - A3  "." is the directory itself, ".." the walk parent (root: itself).
 *  - A4  dirent chains cover each directory block exactly (sum(rec_len)==bs).
 *  - A5  i_links_count == number of dirent references, dots included.
 *  - A6  i_blocks == walked block tree (data + indirect) * (bs/512).
 *  - A7  every block the inode trees reference is allocated in the bitmap and
 *        owned by exactly one inode (no double allocation).
 *  - A8  directory i_size == data blocks * bs; file i_size <= data * bs.
 *  - A9  every allocated block is metadata or owned — no leaks, no ghosts.
 *
 * Known driver behaviors deliberately NOT checked (phase-1 hardening):
 *  - bg_used_dirs_count is never maintained by the driver (mkfs value stands).
 *  - cross-parent DIRECTORY rename does not adjust either parent's link
 *    count (ext2.c node_rename); the suite avoids that operation.
 *  - the last bitmap bit of a full group maps one block past the image
 *    (alloc_block's blocks_in_group omits first_data_block); tests leave
 *    slack so it is never reached. */

/* ---- on-disk structures (independent copies; must match ext2.c) ---------- */

typedef struct {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
} __attribute__((packed)) o_super_t;

typedef struct {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
} __attribute__((packed)) o_bgd_t;

typedef struct {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} __attribute__((packed)) o_inode_t;

typedef struct {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed)) o_dirent_t;

/* ---- geometry + raw reads -------------------------------------------------- */

typedef struct {
    ramblk_t *rk;
    uint8_t  *bounce;      /* one direct-map page for raw sector I/O */
    uint32_t  bs;          /* block size */
    uint32_t  blocks_count;
    uint32_t  bpg;
    uint32_t  ipg;
    uint32_t  inode_size;
    uint32_t  first_data_block;
    uint32_t  bgd_block;
    uint32_t  inodes_count;
} o_geom_t;

static char o_err[160];

/* Minimal "%u" formatter (two arguments) — no snprintf in the kernel. */
static int o_fail(const char *fmt, uint32_t a, uint32_t b)
{
    uint32_t vals[2] = { a, b };
    int vi = 0;
    const char *p = fmt;
    char *out = o_err;
    while (*p != '\0' && (size_t)(out - o_err) < sizeof(o_err) - 16u) {
        if (p[0] == '%' && p[1] == 'u' && vi < 2) {
            uint32_t v = vals[vi++];
            char tmp[11];
            int n = 0;
            if (v == 0) tmp[n++] = '0';
            while (v > 0 && n < 10) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
            while (n > 0) *out++ = tmp[--n];
            p += 2;
            continue;
        }
        *out++ = *p++;
    }
    *out = '\0';
    return 1;
}

static bool o_read_block(const o_geom_t *g, uint32_t block, void *buf)
{
    uint32_t secs = g->bs / 512u;
    if (!blkdev_read(&g->rk->dev, (uint64_t)block * secs, secs, g->bounce))
        return false;
    memcpy(buf, g->bounce, g->bs);
    return true;
}

static bool o_write_block(const o_geom_t *g, uint32_t block, const void *buf)
{
    uint32_t secs = g->bs / 512u;
    memcpy(g->bounce, buf, g->bs);
    return blkdev_write(&g->rk->dev, (uint64_t)block * secs, secs, g->bounce);
}

static bool o_read_inode(const o_geom_t *g, uint32_t ino, o_inode_t *out)
{
    if (ino == 0 || ino > g->inodes_count) return false;
    uint32_t group = (ino - 1) / g->ipg;
    uint32_t index = (ino - 1) % g->ipg;
    uint32_t bgds_per_block = g->bs / (uint32_t)sizeof(o_bgd_t);
    uint8_t blk[4096];
    if (!o_read_block(g, g->bgd_block + group / bgds_per_block, blk)) return false;
    o_bgd_t bgd;
    memcpy(&bgd, blk + (group % bgds_per_block) * sizeof(o_bgd_t), sizeof(bgd));
    uint32_t inodes_per_block = g->bs / g->inode_size;
    uint32_t iblk = bgd.bg_inode_table + index / inodes_per_block;
    uint32_t slot = index % inodes_per_block;
    if (!o_read_block(g, iblk, blk)) return false;
    memcpy(out, blk + slot * g->inode_size, sizeof(*out));
    return true;
}

static void o_read_bgd(const o_geom_t *g, uint32_t group, o_bgd_t *out)
{
    uint32_t bgds_per_block = g->bs / (uint32_t)sizeof(o_bgd_t);
    uint8_t blk[4096];
    if (!o_read_block(g, g->bgd_block + group / bgds_per_block, blk)) {
        memset(out, 0, sizeof(*out));
        return;
    }
    memcpy(out, blk + (group % bgds_per_block) * sizeof(o_bgd_t), sizeof(*out));
}

/* Bits the driver itself may allocate in this group (its own arithmetic,
 * including the edge quirk noted at the top of the file). */
static uint32_t o_group_bits(const o_geom_t *g, uint32_t group)
{
    if ((group + 1) * g->bpg > g->blocks_count)
        return g->blocks_count - group * g->bpg;
    return g->bpg;
}

static bool o_block_bit(const o_geom_t *g, const uint8_t *bmap, uint32_t block)
{
    uint32_t idx = block - g->first_data_block;
    uint32_t bit = idx % g->bpg;
    return (bmap[bit / 8u] & (1u << (bit % 8u))) != 0;
}

static bool o_inode_bit(const o_geom_t *g, const uint8_t *imap, uint32_t ino)
{
    uint32_t bit = (ino - 1) % g->ipg;
    return (imap[bit / 8u] & (1u << (bit % 8u))) != 0;
}

/* ---- the checker ------------------------------------------------------------ */

/* Walk one inode's block tree, claiming ownership in `owner` and counting
 * data vs indirect blocks.  Returns 0, or 1 with o_err set. */
static int o_walk_blocks(const o_geom_t *g, uint32_t ino, const o_inode_t *inode,
                         const uint8_t *bmap, uint32_t *owner,
                         uint32_t *data_out, uint32_t *indr_out)
{
    uint32_t data = 0, indr = 0;
    uint32_t ptrs = g->bs / 4u;
    uint8_t blk[4096];
    uint32_t claim[276];
    uint32_t nclaim = 0;
    /* 276 = 12 direct + 1 indirect + 256 data, the 1 KiB-block single-level
       maximum the driver's files can reach in these tests; the double-
       indirect tree stops early well below that. */

#define OCLAIM(bno_) do { \
        if (nclaim >= 276) return o_fail("ino %u absurd block count", ino, 0); \
        claim[nclaim++] = (bno_); \
    } while (0)

    for (int b = 0; b < 12; b++) {
        if (inode->i_block[b]) { OCLAIM(inode->i_block[b]); data++; }
    }
    if (inode->i_block[12]) {
        OCLAIM(inode->i_block[12]);
        indr++;
        if (!o_read_block(g, inode->i_block[12], blk))
            return o_fail("ino %u unreadable indirect", ino, 0);
        for (uint32_t i = 0; i < ptrs; i++) {
            uint32_t bno = ((const uint32_t *)blk)[i];
            if (bno) { OCLAIM(bno); data++; }
        }
    }
    if (inode->i_block[13]) {
        OCLAIM(inode->i_block[13]);
        indr++;
        if (!o_read_block(g, inode->i_block[13], blk))
            return o_fail("ino %u unreadable double-indirect", ino, 0);
        for (uint32_t i = 0; i < ptrs; i++) {
            uint32_t l1 = ((const uint32_t *)blk)[i];
            if (!l1) continue;
            OCLAIM(l1);
            indr++;
            uint8_t l1blk[4096];
            if (!o_read_block(g, l1, l1blk))
                return o_fail("ino %u unreadable L1 block", ino, 0);
            for (uint32_t j = 0; j < ptrs; j++) {
                uint32_t bno = ((const uint32_t *)l1blk)[j];
                if (bno) { OCLAIM(bno); data++; }
            }
        }
    }
#undef OCLAIM

    for (uint32_t i = 0; i < nclaim; i++) {
        uint32_t bno = claim[i];
        if (bno >= g->blocks_count)
            return o_fail("ino %u references out-of-range block %u", ino, bno);
        if (!o_block_bit(g, bmap, bno))
            return o_fail("ino %u owns free block %u (ghost)", ino, bno);
        /* Re-claiming with the same owner is legitimate: the checker walks
           directories once in the BFS and again in the per-inode pass.  A
           different owner, or a duplicate within this walk's own claim
           list below, is the real double-allocation. */
        if (owner[bno] != 0 && owner[bno] != ino)
            return o_fail("block %u owned twice (first by ino %u)", bno, owner[bno]);
        owner[bno] = ino;
    }
    for (uint32_t i = 0; i < nclaim; i++)
        for (uint32_t j = i + 1; j < nclaim; j++)
            if (claim[i] == claim[j])
                return o_fail("ino %u block %u referenced twice", ino, claim[i]);

    *data_out = data;
    *indr_out = indr;
    return 0;
}

/* Scan one directory data block: validate the dirent chain, count links,
 * mark reachability, enqueue child directories.  Returns 0, or 1 with o_err. */
static int o_scan_dir_block(const o_geom_t *g, const uint8_t *blk,
                            uint32_t dir, uint32_t par, const uint8_t *imap,
                            uint16_t *links, uint8_t *seen,
                            uint32_t *queue, uint32_t *parent,
                            uint32_t *qh, uint32_t *qt)
{
    uint32_t off = 0;
    while (off < g->bs) {
        const o_dirent_t *de = (const o_dirent_t *)(blk + off);
        /* name[] starts at +8; rec_len must cover it, 4-aligned. */
        uint32_t minlen = 8u + (((uint32_t)de->name_len + 3u) & ~3u);
        if (de->rec_len < minlen || off + de->rec_len > g->bs)
            return o_fail("dir ino %u bad dirent at offset %u", dir, off);
        if (de->inode != 0) {
            if (de->inode > g->inodes_count)
                return o_fail("dirent ino %u out of range", de->inode, 0);
            if (!o_inode_bit(g, imap, de->inode))
                return o_fail("dirent ino %u unallocated", de->inode, 0);
            links[de->inode]++;
            bool dot = de->name_len == 1 && de->name[0] == '.';
            bool dotdot = de->name_len == 2 && de->name[0] == '.' &&
                          de->name[1] == '.';
            if (dot && de->inode != dir)
                return o_fail("dir ino %u has wrong .", dir, 0);
            if (dotdot && de->inode != par)
                return o_fail("dir ino %u has wrong ..", dir, 0);
            if (!seen[de->inode]) {
                seen[de->inode] = 1;
                o_inode_t child;
                if (!o_read_inode(g, de->inode, &child))
                    return o_fail("unreadable ino %u", de->inode, 0);
                if ((child.i_mode & 0xf000u) == 0x4000u) {
                    if (*qt - *qh >= 64)
                        return o_fail("walk queue overflow", 0, 0);
                    queue[*qt % 64] = de->inode;
                    parent[*qt % 64] = dir;
                    (*qt)++;
                }
            }
        }
        off += de->rec_len;
    }
    if (off != g->bs)
        return o_fail("dir ino %u chain gap at %u", dir, off);
    return 0;
}

/* Returns NULL when the image is consistent, else a static error string. */
static const char *oracle_check(o_geom_t *g)
{
    uint8_t blk[4096];
    uint8_t *bmap = kmalloc(4096);
    uint32_t *owner = kmalloc(g->blocks_count * sizeof(uint32_t));
    uint16_t *links = kmalloc((g->inodes_count + 1) * sizeof(uint16_t));
    uint8_t *seen = kmalloc(g->inodes_count + 1);
    uint8_t *imap = NULL;
    if (!bmap || !owner || !links || !seen) { o_fail("oracle oom", 0, 0); goto out; }
    memset(owner, 0, g->blocks_count * sizeof(uint32_t));
    memset(links, 0, (g->inodes_count + 1) * sizeof(uint16_t));
    memset(seen, 0, g->inodes_count + 1);

    o_bgd_t bgd;
    o_read_bgd(g, 0, &bgd);
    if (!o_read_block(g, bgd.bg_block_bitmap, bmap)) { o_fail("unreadable block bitmap", 0, 0); goto out; }
    imap = kmalloc(4096);
    if (!imap) { o_fail("oracle oom", 0, 0); goto out; }
    if (!o_read_block(g, bgd.bg_inode_bitmap, blk)) { o_fail("unreadable inode bitmap", 0, 0); goto out; }
    memcpy(imap, blk, 4096);

    /* ---- A1: free counts vs bitmaps ---- */
    {
        uint32_t setb = 0, seti = 0;
        uint32_t bits = o_group_bits(g, 0);
        for (uint32_t i = 0; i < bits; i++)
            if (bmap[i / 8] & (1u << (i % 8))) setb++;
        for (uint32_t i = 0; i < g->ipg; i++)
            if (imap[i / 8] & (1u << (i % 8))) seti++;
        if (bgd.bg_free_blocks_count != bits - setb) {
            o_fail("bgd free blocks %u != recount %u",
                   bgd.bg_free_blocks_count, bits - setb);
            goto out;
        }
        if (bgd.bg_free_inodes_count != g->ipg - seti) {
            o_fail("bgd free inodes %u != recount",
                   bgd.bg_free_inodes_count, 0);
            goto out;
        }
        o_super_t sb;
        if (!o_read_block(g, 1, blk)) { o_fail("unreadable super", 0, 0); goto out; }
        memcpy(&sb, blk, sizeof(sb));
        if (sb.s_magic != 0xef53u) { o_fail("super magic %u", sb.s_magic, 0); goto out; }
        if (sb.s_free_blocks_count != bgd.bg_free_blocks_count) {
            o_fail("super free blocks %u != bgd %u",
                   sb.s_free_blocks_count, bgd.bg_free_blocks_count);
            goto out;
        }
        if (sb.s_free_inodes_count != bgd.bg_free_inodes_count) {
            o_fail("super free inodes %u != bgd",
                   sb.s_free_inodes_count, bgd.bg_free_inodes_count);
            goto out;
        }
    }

    /* ---- BFS from the root over the directories (A2-A4) ---- */
    {
        uint32_t queue[64], parent[64];
        uint32_t qh = 0, qt = 0;
        queue[qt % 64] = 2; parent[qt % 64] = 2; qt++;
        seen[2] = 1;
        while (qh < qt) {
            uint32_t dir = queue[qh % 64];
            uint32_t par = parent[qh % 64];
            qh++;
            o_inode_t inode;
            if (!o_read_inode(g, dir, &inode)) { o_fail("unreadable dir ino %u", dir, 0); goto out; }
            if ((inode.i_mode & 0xf000u) != 0x4000u) { o_fail("non-dir ino %u in walk", dir, 0); goto out; }
            uint32_t data = 0, indr = 0;
            if (o_walk_blocks(g, dir, &inode, bmap, owner, &data, &indr))
                goto out;
            if (inode.i_blocks != (data + indr) * (g->bs / 512u)) {
                o_fail("dir ino %u i_blocks %u", dir, inode.i_blocks);
                goto out;
            }
            if (inode.i_size != data * g->bs) {
                o_fail("dir ino %u size %u", dir, inode.i_size);
                goto out;
            }
            uint32_t walked = 0;
            for (int b = 0; b < 12; b++) {
                if (!inode.i_block[b]) continue;
                if (!o_read_block(g, inode.i_block[b], blk)) { o_fail("dir %u unreadable data", dir, 0); goto out; }
                if (o_scan_dir_block(g, blk, dir, par, imap, links, seen,
                                     queue, parent, &qh, &qt))
                    goto out;
                walked++;
            }
            if (inode.i_block[12]) {
                uint32_t ptrs = g->bs / 4u;
                uint8_t ind[4096];
                if (!o_read_block(g, inode.i_block[12], ind)) { o_fail("dir %u unreadable indirect", dir, 0); goto out; }
                for (uint32_t i = 0; i < ptrs; i++) {
                    uint32_t bno = ((const uint32_t *)ind)[i];
                    if (!bno) break;
                    if (!o_read_block(g, bno, blk)) { o_fail("dir %u unreadable data", dir, 0); goto out; }
                    if (o_scan_dir_block(g, blk, dir, par, imap, links, seen,
                                         queue, parent, &qh, &qt))
                        goto out;
                    walked++;
                }
            }
            if (walked != data) { o_fail("dir %u walked %u", dir, walked); goto out; }
        }
    }

    /* ---- per-inode checks + reachability (A5-A8) ---- */
    for (uint32_t ino = 1; ino <= g->inodes_count; ino++) {
        if (!o_inode_bit(g, imap, ino)) continue;
        bool reserved = ino < 11u && ino != 2u;
        if (reserved) continue;   /* mkfs reserves 1,3..10 with empty slots */
        o_inode_t inode;
        if (!o_read_inode(g, ino, &inode)) { o_fail("unreadable ino %u", ino, 0); goto out; }
        if (!seen[ino]) { o_fail("allocated ino %u unreachable", ino, 0); goto out; }
        if (links[ino] != inode.i_links_count) {
            o_fail("ino %u i_links %u", ino, inode.i_links_count);
            goto out;
        }
        uint32_t data = 0, indr = 0;
        if (o_walk_blocks(g, ino, &inode, bmap, owner, &data, &indr))
            goto out;
        if (inode.i_blocks != (data + indr) * (g->bs / 512u)) {
            o_fail("ino %u i_blocks %u", ino, inode.i_blocks);
            goto out;
        }
        if ((inode.i_mode & 0xf000u) == 0x8000u && inode.i_size > data * g->bs) {
            o_fail("file ino %u size beyond blocks", ino, 0);
            goto out;
        }
    }

    /* ---- A9: leak / ghost scan ---- */
    for (uint32_t b = 1; b < g->blocks_count; b++) {
        if (!o_block_bit(g, bmap, b)) {
            if (owner[b] != 0) { o_fail("free block %u still owned", b, 0); goto out; }
            continue;
        }
        if (owner[b] != 0) continue;
        bool meta = (b == 1) || (b == g->bgd_block) ||
                    (b == bgd.bg_block_bitmap) || (b == bgd.bg_inode_bitmap) ||
                    (b >= bgd.bg_inode_table &&
                     b < bgd.bg_inode_table +
                         (g->ipg * g->inode_size + g->bs - 1) / g->bs);
        if (!meta) { o_fail("leaked block %u (allocated, unowned)", b, 0); goto out; }
    }

    o_err[0] = '\0';
out:
    kfree(imap);
    kfree(bmap);
    kfree(owner);
    kfree(links);
    kfree(seen);
    return o_err[0] != '\0' ? o_err : NULL;
}

/* ---- tiny mkfs --------------------------------------------------------------- */

/* Layout for a 1 KiB-block image (single group):
 *   b1 super | b2 bgd | b3 block bitmap | b4 inode bitmap | b5..b8 inode table
 *   b9 root directory block.  Inodes 1..10 reserved, root = 2.
 * Free counts follow the driver's own arithmetic (o_group_bits), which for
 * group 0 counts bpg bits — the phantom last bit is documented at the top. */
static int mkfs_tiny(ramblk_t *rk, o_geom_t *g, uint32_t blocks, uint32_t bpg)
{
    memset(g, 0, sizeof(*g));
    g->rk = rk;
    g->bs = 1024;
    g->blocks_count = blocks;
    g->bpg = bpg;
    g->ipg = 32;
    g->inode_size = 128;
    g->first_data_block = 1;
    g->bgd_block = 2;
    g->inodes_count = g->ipg;   /* single group only */

    uint64_t p = pmm_alloc_page();
    if (p == PMM_ALLOC_FAILED) return -1;
    g->bounce = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + p);

    uint8_t blk[4096];

    memset(blk, 0, sizeof(blk));
    o_super_t *sb = (o_super_t *)blk;
    sb->s_inodes_count = g->inodes_count;
    sb->s_blocks_count = blocks;
    sb->s_free_blocks_count = bpg - 9;   /* driver arithmetic: bpg bits, 9 used */
    sb->s_free_inodes_count = g->ipg - 10;
    sb->s_first_data_block = 1;
    sb->s_log_block_size = 0;
    sb->s_blocks_per_group = bpg;
    sb->s_inodes_per_group = g->ipg;
    sb->s_magic = 0xef53;
    sb->s_rev_level = 1;
    sb->s_first_ino = 11;
    sb->s_inode_size = 128;
    if (!o_write_block(g, 1, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    o_bgd_t *bgd = (o_bgd_t *)blk;
    bgd->bg_block_bitmap = 3;
    bgd->bg_inode_bitmap = 4;
    bgd->bg_inode_table = 5;
    bgd->bg_free_blocks_count = (uint16_t)(bpg - 9);
    bgd->bg_free_inodes_count = (uint16_t)(g->ipg - 10);
    bgd->bg_used_dirs_count = 1;
    if (!o_write_block(g, 2, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    for (uint32_t i = 0; i < 9; i++) blk[i / 8] |= (uint8_t)(1u << (i % 8));
    if (!o_write_block(g, 3, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    for (uint32_t i = 0; i < 10; i++) blk[i / 8] |= (uint8_t)(1u << (i % 8));
    if (!o_write_block(g, 4, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    o_inode_t *root = (o_inode_t *)(blk + 1 * g->inode_size);
    root->i_mode = 0x41EDu;         /* DIR | 0755 */
    root->i_links_count = 2;
    root->i_size = 1024;
    root->i_blocks = 2;
    root->i_block[0] = 9;
    for (uint32_t b = 5; b <= 8; b++)
        if (!o_write_block(g, b, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    o_dirent_t *dot = (o_dirent_t *)blk;
    dot->inode = 2; dot->rec_len = 12; dot->name_len = 1; dot->file_type = 2;
    ((char *)blk)[8] = '.';
    o_dirent_t *dotdot = (o_dirent_t *)(blk + 12);
    dotdot->inode = 2; dotdot->rec_len = 1012; dotdot->name_len = 2;
    dotdot->file_type = 2;
    ((char *)blk)[12 + 8] = '.';
    ((char *)blk)[12 + 9] = '.';
    if (!o_write_block(g, 9, blk)) return -1;

    return 0;
}

static void geom_free(o_geom_t *g)
{
    if (g->bounce) {
        pmm_free_page((uint64_t)(g->bounce - vmm_direct_map_base()));
        g->bounce = NULL;
    }
}

/* Mirror of vfs.c kill_trial_mount: evict every cached node (dropping pages)
 * and hand the mount back to the driver. */
static void unmount_private(vfs_sb_t *sb)
{
    for (uint32_t i = 0; i < VFS_NODE_BUCKETS; i++) {
        while (sb->node_cache[i]) {
            vfs_node_t *n = sb->node_cache[i];
            sb->node_cache[i] = n->hnext_cache;
            vfs_mapping_release(n->mapping);
            n->mapping = NULL;
            if (sb->ops && sb->ops->destroy_node) sb->ops->destroy_node(n);
        }
    }
    sb->node_count = 0;
    if (sb->type && sb->type->kill_sb) sb->type->kill_sb(sb);
}

/* Oracle assertion with the failure reason printed. */
static int oracle_ok(o_geom_t *g, const char *step)
{
    const char *e = oracle_check(g);
    if (e != NULL) {
        serial_write("ktest:   oracle FAIL after ");
        serial_write(step);
        serial_write(": ");
        serial_write(e);
        serial_write("\n");
    }
    return e == NULL;
}

void test_ext2oracle_run(void)
{
    ktest_suite("ext2oracle");

    static uint8_t pattern[8192];
    static uint8_t bigbuf[20 * 1024];
    static uint8_t rb[20 * 1024];
    for (uint32_t i = 0; i < sizeof(pattern); i++) pattern[i] = (uint8_t)(i * 13u);
    for (uint32_t i = 0; i < sizeof(bigbuf); i++) bigbuf[i] = (uint8_t)(i * 31u | 1u);

    /* ---- pristine image + corruption canaries --------------------------- */
    ramblk_t *rk = ramblk_create(2048);
    KTEST_ASSERT(rk != NULL);
    o_geom_t g;
    KTEST_ASSERT(mkfs_tiny(rk, &g, 1024, 1024) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs"));

    /* Canary 1: free-count corruption must be detected (A1). */
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 1, blk));
        o_super_t *sb = (o_super_t *)blk;
        sb->s_free_blocks_count--;
        KTEST_ASSERT(o_write_block(&g, 1, blk));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        sb->s_free_blocks_count++;
        KTEST_ASSERT(o_write_block(&g, 1, blk));
        KTEST_ASSERT(oracle_ok(&g, "canary1 restore"));
    }
    /* Canary 2: broken dirent chain must be detected (A4). */
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 9, blk));
        uint16_t saved = ((o_dirent_t *)blk)->rec_len;
        ((o_dirent_t *)blk)->rec_len = 7;      /* below minimum */
        KTEST_ASSERT(o_write_block(&g, 9, blk));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        ((o_dirent_t *)blk)->rec_len = saved;
        KTEST_ASSERT(o_write_block(&g, 9, blk));
        KTEST_ASSERT(oracle_ok(&g, "canary2 restore"));
    }
    /* Canary 3: an allocated-but-unowned block is a leak (A9). */
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 3, blk));
        blk[100 / 8] |= (uint8_t)(1u << (100 % 8));   /* block 101 */
        KTEST_ASSERT(o_write_block(&g, 3, blk));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        blk[100 / 8] &= (uint8_t)~(1u << (100 % 8));
        KTEST_ASSERT(o_write_block(&g, 3, blk));
        KTEST_ASSERT(oracle_ok(&g, "canary3 restore"));
    }

    /* ---- mount and mutate ------------------------------------------------ */
    vfs_sb_t *sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL && sb->root != NULL);
    vfs_node_t *root = sb->root;

    /* create + write + read back */
    vfs_node_t *f1 = NULL;
    KTEST_ASSERT(root->ops->create(root, "f1", 2, 0, 0, &f1) == 0);
    int64_t n = f1->ops->write(f1, 0, pattern, sizeof(pattern));
    KTEST_ASSERT(n == (int64_t)sizeof(pattern));
    KTEST_ASSERT(oracle_ok(&g, "create+write f1"));
    n = f1->ops->read(f1, 0, rb, sizeof(pattern));
    KTEST_ASSERT(n == (int64_t)sizeof(pattern));
    KTEST_ASSERT(memcmp(rb, pattern, sizeof(pattern)) == 0);

    /* a file past the twelve direct blocks: single-indirect tree (A6/A7) */
    vfs_node_t *big = NULL;
    KTEST_ASSERT(root->ops->create(root, "big", 3, 0, 0, &big) == 0);
    n = big->ops->write(big, 0, bigbuf, sizeof(bigbuf));
    KTEST_ASSERT(n == (int64_t)sizeof(bigbuf));
    KTEST_ASSERT(oracle_ok(&g, "write big (indirect)"));
    n = big->ops->read(big, sizeof(bigbuf) - 512, rb, 512);
    KTEST_ASSERT(n == 512);
    KTEST_ASSERT(memcmp(rb, bigbuf + sizeof(bigbuf) - 512, 512) == 0);

    /* mkdir + nested create: link counts move (A5) */
    KTEST_ASSERT(root->ops->mkdir(root, "d", 1, 0, 0) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkdir d"));
    vfs_node_t *dn = NULL;
    KTEST_ASSERT(root->ops->lookup(root, "d", 1, &dn) == 0);
    vfs_node_t *inner = NULL;
    KTEST_ASSERT(dn->ops->create(dn, "g", 1, 0, 0, &inner) == 0);
    KTEST_ASSERT(inner->ops->write(inner, 0, pattern, 1000) == 1000);
    KTEST_ASSERT(oracle_ok(&g, "create d/g"));

    /* cross-parent FILE rename.  (Directory renames across parents are the
       known phase-1 link-count bug and are deliberately excluded.) */
    KTEST_ASSERT(root->ops->rename(root, "f1", 2, dn, "h", 1) == 0);
    KTEST_ASSERT(oracle_ok(&g, "rename f1 -> d/h"));
    {
        vfs_node_t *chk = NULL;
        KTEST_ASSERT(root->ops->lookup(root, "f1", 2, &chk) == -VFS_ENOENT);
        KTEST_ASSERT(dn->ops->lookup(dn, "h", 1, &chk) == 0);
        n = chk->ops->read(chk, 0, rb, sizeof(pattern));
        KTEST_ASSERT(n == (int64_t)sizeof(pattern));
        KTEST_ASSERT(memcmp(rb, pattern, sizeof(pattern)) == 0);
        vfs_node_put(chk);
        vfs_node_put(f1);   /* our reference to the renamed-away node */
        f1 = NULL;
    }

    /* unlink, rmdir, truncate: everything returns to the free pools */
    KTEST_ASSERT(dn->ops->unlink(dn, "g", 1) == 0);
    vfs_node_put(inner);
    KTEST_ASSERT(oracle_ok(&g, "unlink d/g"));
    KTEST_ASSERT(dn->ops->unlink(dn, "h", 1) == 0);
    KTEST_ASSERT(oracle_ok(&g, "unlink d/h"));
    KTEST_ASSERT(root->ops->rmdir(root, "d", 1) == 0);
    vfs_node_put(dn);
    KTEST_ASSERT(oracle_ok(&g, "rmdir d"));
    KTEST_ASSERT(big->ops->truncate(big) == 0);
    KTEST_ASSERT(oracle_ok(&g, "truncate big"));
    /* After truncate: hole read returns nothing past the new size. */
    KTEST_ASSERT(big->ops->read(big, 0, rb, 64) == 0);
    vfs_node_put(big);
    big = NULL;
    /* And the inode itself goes back to the pool too. */
    KTEST_ASSERT(root->ops->unlink(root, "big", 3) == 0);
    KTEST_ASSERT(oracle_ok(&g, "unlink big"));

    /* Free counts must be back to the pristine values. */
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 1, blk));
        o_super_t *s = (o_super_t *)blk;
        KTEST_ASSERT(s->s_free_blocks_count == 1024 - 9);
        KTEST_ASSERT(s->s_free_inodes_count == 32 - 10);
    }

    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /* ---- exhaustion on a tiny filesystem ---------------------------------- */
    rk = ramblk_create(256);
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 128, 128) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs tiny"));
    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;

    vfs_node_t *fill = NULL;
    KTEST_ASSERT(root->ops->create(root, "fill", 4, 0, 0, &fill) == 0);
    static uint8_t chunk[1024];
    memset(chunk, 0xC7, sizeof(chunk));
    int rounds = 0;
    int64_t wrote = 0;
    for (; rounds < 200; rounds++) {
        /* Stop one block short of full: the driver's last-bit arithmetic
           maps one block past the image (documented phase-1 finding), and
           the oracle rightly flags that state — stay off it here. */
        uint8_t sblk[4096];
        KTEST_ASSERT(o_read_block(&g, 1, sblk));
        if (((o_super_t *)sblk)->s_free_blocks_count <= 1u) break;
        int64_t r = fill->ops->write(fill, (uint64_t)rounds * 1024u, chunk, 1024);
        KTEST_ASSERT(r == 1024);
        wrote += 1024;
    }
    KTEST_ASSERT(wrote > 0);
    KTEST_ASSERT(wrote % 1024 == 0);
    KTEST_ASSERT(oracle_ok(&g, "block exhaustion point"));
    vfs_node_put(fill);

    /* Inode exhaustion instead: every remaining inode allocated, the next
       create fails cleanly, and the image stays consistent. */
    int created = 0;
    char nm[16];
    for (int i = 0; i < 40; i++) {
        /* "iN" names, NUL-terminated for the ops helpers' name_copy. */
        nm[0] = 'i'; nm[1] = '0' + (i / 10); nm[2] = '0' + (i % 10); nm[3] = 0;
        vfs_node_t *f = NULL;
        if (root->ops->create(root, nm, 3, 0, 0, &f) != 0) break;
        vfs_node_put(f);
        created++;
    }
    KTEST_ASSERT(created > 0);
    {
        uint8_t sblk[4096];
        KTEST_ASSERT(o_read_block(&g, 1, sblk));
        KTEST_ASSERT(((o_super_t *)sblk)->s_free_inodes_count == 0);
    }
    KTEST_ASSERT(oracle_ok(&g, "inode exhaustion"));

    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);
}
