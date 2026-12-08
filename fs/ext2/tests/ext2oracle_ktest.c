#include <aether/ktest/suites.h>

#include <stddef.h>
#include <stdint.h>

#include "drivers/block/ramblk.h"
#include "drivers/tty/serial/serial.h"
#include "fs/ext2/ext2.h"
#include "mm/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include <asm/vmm.h>
#include <aether/ktest/ktest.h>

/// \brief Phase 0 oracle: an independent ext2 consistency checker
/// docs/fs.md §8.3.2 / §11 phase 0: exercise the ext2 driver hermetically on a
/// ramblk image and, after every mutation, re-verify the ON-DISK image with
/// this file's own structures and its own raw blkdev reads.  Deliberately not
/// shared code with fs/ext2/ext2.c — an oracle that reuses the driver's
/// definitions inherits its mistakes.  Write-through (phase-0 semantics) is
/// what makes "what is on the device" equal "what the driver did" without a
/// flush step; when writeback arrives (phase 6) this suite must sync first.
/// Checked invariants:
/// - A1  bgd/super free counts match bitmap popcounts (driver arithmetic).
/// - A2  every dirent references an allocated, in-range inode.
/// - A3  "." is the directory itself, ".." the walk parent (root: itself).
/// - A4  dirent chains cover each directory block exactly (sum(rec_len)==bs).
/// - A5  i_links_count == number of dirent references, dots included.
/// - A6  i_blocks == walked block tree (data + indirect) * (bs/512).
/// - A7  every block the inode trees reference is allocated in the bitmap and
/// owned by exactly one inode (no double allocation, none out of range).
/// - A8  a file's i_size never runs past its last allocated block (holes may
/// precede it); a file without blocks has size 0.
/// - A9  every allocated block is metadata or owned — no leaks, no ghosts.
/// - A10 bg_used_dirs_count == allocated directory inodes in the group.
/// - A11 an inode whose bitmap bit is clear is an all-zero slot.  That is what
/// makes a freed inode read as unused to Linux and e2fsck (which else
/// report "deleted inode has zero dtime"), and what keeps a reused
/// inode number from inheriting anything from its predecessor.
/// Known driver behaviors deliberately NOT checked:
/// - timestamps are never written (no clock): a/m/ctime and dtime stay 0.
/// - the external attribute block (i_file_acl) of a deleted file is not
/// released.  Nothing here creates one; a host image that did would leak it.
/// - a directory another kernel has hashed (DIR_INDEX) is grown linearly,
/// leaving its hash index stale until e2fsck rebuilds it.

/// \brief on-disk structures (independent copies; must match ext2.c)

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
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
} __attribute__((packed)) o_super_t;

/// \brief Superblock feature bits (v6.12 fs/ext2/ext2.h).
#define O_FEAT_COMPAT_HAS_JOURNAL      0x0004u
#define O_FEAT_COMPAT_EXT_ATTR         0x0008u
#define O_FEAT_COMPAT_RESIZE_INODE     0x0010u
#define O_FEAT_COMPAT_DIR_INDEX        0x0020u
#define O_FEAT_INCOMPAT_FILETYPE       0x0002u
#define O_FEAT_INCOMPAT_RECOVER        0x0004u
#define O_FEAT_INCOMPAT_META_BG        0x0010u
#define O_FEAT_INCOMPAT_EXTENTS        0x0040u
#define O_FEAT_RO_COMPAT_SPARSE_SUPER  0x0001u
#define O_FEAT_RO_COMPAT_LARGE_FILE    0x0002u
#define O_FEAT_RO_COMPAT_HUGE_FILE     0x0008u
#define O_FEAT_RO_COMPAT_EXTRA_ISIZE   0x0040u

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
    uint8_t  i_osd2[12];   ///< \brief [4..5] uid high, [6..7] gid high (Linux)
} __attribute__((packed)) o_inode_t;

typedef struct {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed)) o_dirent_t;

/// \brief geometry + raw reads

typedef struct {
    ramblk_t *rk;
    uint8_t  *bounce;      ///< \brief one direct-map page for raw sector I/O
    uint32_t  bs;          ///< \brief block size
    uint32_t  blocks_count;
    uint32_t  bpg;
    uint32_t  ipg;
    uint32_t  inode_size;
    uint32_t  first_data_block;
    uint32_t  bgd_block;
    uint32_t  inodes_count;
} o_geom_t;

static char o_err[160];

/// \brief Minimal "%u" formatter (two arguments) — no snprintf in the kernel.
///
/// \param fmt Fmt.
/// \param a A.
/// \param b B.
/// \return Result of type int.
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


/// \brief Assert what an operation made the device do, printing the real numbers
/// when it did more than it may.
///
/// \param what What.
/// \param reads Reads.
/// \param writes Writes.
/// \param max_reads Max reads.
/// \param max_writes Max writes.
/// \return No value.
static void cost_is(const char *what, uint64_t reads, uint64_t writes,
                    uint64_t max_reads, uint64_t max_writes)
{
    if (reads > max_reads || writes > max_writes) {
        serial_write("ktest:   "); serial_write(what);
        serial_write(": reads="); serial_write_dec(reads);
        serial_write(" writes="); serial_write_dec(writes);
        serial_write(" (allowed "); serial_write_dec(max_reads);
        serial_write("/"); serial_write_dec(max_writes); serial_write(")\n");
    }
    ktest_check("device reads within bound", reads <= max_reads);
    ktest_check("device writes within bound", writes <= max_writes);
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

/// \brief Where inode `ino` lives: its inode-table block, and the byte offset of its
/// slot inside that block.
///
/// \param g G.
/// \param ino Inode number.
/// \param block Block.
/// \param offset Offset.
/// \return Result of type bool.
static bool o_locate_inode(const o_geom_t *g, uint32_t ino, uint32_t *block,
                            uint32_t *offset)
{
    if (ino == 0 || ino > g->inodes_count) return false;
    uint32_t group = (ino - 1) / g->ipg;
    uint32_t index = (ino - 1) % g->ipg;
    o_bgd_t bgd;
    o_read_bgd(g, group, &bgd);
    uint32_t inodes_per_block = g->bs / g->inode_size;
    if (inodes_per_block == 0) return false;
    *block = bgd.bg_inode_table + index / inodes_per_block;
    *offset = (index % inodes_per_block) * g->inode_size;
    return true;
}

static bool o_read_inode(const o_geom_t *g, uint32_t ino, o_inode_t *out)
{
    uint32_t iblk, off;
    if (!o_locate_inode(g, ino, &iblk, &off)) return false;
    uint8_t blk[4096];
    if (!o_read_block(g, iblk, blk)) return false;
    memcpy(out, blk + off, sizeof(*out));
    return true;
}

/// \brief Read, or rewrite, `len` bytes of inode `ino`'s slot starting `from` bytes
/// into it.  Lets a test edit the image the way another kernel would have
/// left it, or look at bytes this driver never interprets.
///
/// \param g G.
/// \param ino Inode number.
/// \param from From.
/// \param buf Data buffer.
/// \param len Length in bytes.
/// \return Result of type bool.
static bool o_read_slot(const o_geom_t *g, uint32_t ino, uint32_t from,
                        void *buf, uint32_t len)
{
    uint32_t iblk, off;
    if (from > g->inode_size || len > g->inode_size - from) return false;
    if (!o_locate_inode(g, ino, &iblk, &off)) return false;
    uint8_t blk[4096];
    if (!o_read_block(g, iblk, blk)) return false;
    memcpy(buf, blk + off + from, len);
    return true;
}

static bool o_write_slot(const o_geom_t *g, uint32_t ino, uint32_t from,
                         const void *buf, uint32_t len)
{
    uint32_t iblk, off;
    if (from > g->inode_size || len > g->inode_size - from) return false;
    if (!o_locate_inode(g, ino, &iblk, &off)) return false;
    uint8_t blk[4096];
    if (!o_read_block(g, iblk, blk)) return false;
    memcpy(blk + off + from, buf, len);
    return o_write_block(g, iblk, blk);
}

/// \brief Rewrite the superblock's three feature words.
///
/// \param g G.
/// \param compat Compat.
/// \param incompat Incompat.
/// \param ro_compat Ro compat.
/// \return Result of type bool.
static bool o_set_features(const o_geom_t *g, uint32_t compat,
                           uint32_t incompat, uint32_t ro_compat)
{
    uint8_t blk[4096];
    if (!o_read_block(g, 1, blk)) return false;
    o_super_t *sb = (o_super_t *)blk;
    sb->s_feature_compat    = compat;
    sb->s_feature_incompat  = incompat;
    sb->s_feature_ro_compat = ro_compat;
    return o_write_block(g, 1, blk);
}

/// \brief Rewrite the two geometry fields every inode and block lookup divides by.
///
/// \param g G.
/// \param blocks_per_group Blocks per group.
/// \param inode_size Inode size.
/// \return Result of type bool.
static bool o_set_geometry(const o_geom_t *g, uint32_t blocks_per_group,
                           uint16_t inode_size)
{
    uint8_t blk[4096];
    if (!o_read_block(g, 1, blk)) return false;
    o_super_t *sb = (o_super_t *)blk;
    sb->s_blocks_per_group = blocks_per_group;
    sb->s_inode_size       = inode_size;
    return o_write_block(g, 1, blk);
}

static uint32_t o_free_blocks(const o_geom_t *g)
{
    uint8_t blk[4096];
    if (!o_read_block(g, 1, blk)) return 0xffffffffu;
    return ((o_super_t *)blk)->s_free_blocks_count;
}

static uint32_t o_free_inodes(const o_geom_t *g)
{
    uint8_t blk[4096];
    if (!o_read_block(g, 1, blk)) return 0xffffffffu;
    return ((o_super_t *)blk)->s_free_inodes_count;
}

static uint16_t o_links_of(const o_geom_t *g, uint32_t ino)
{
    o_inode_t inode;
    if (!o_read_inode(g, ino, &inode)) return 0xffffu;
    return inode.i_links_count;
}

/// \brief The lowest inode number whose bitmap bit is clear: the one the next
/// create takes.  0 when none is left.
///
/// \param g G.
/// \return Result of type uint32_t.
static uint32_t o_first_free_ino(const o_geom_t *g)
{
    o_bgd_t bgd;
    uint8_t blk[4096];
    o_read_bgd(g, 0, &bgd);
    if (!o_read_block(g, bgd.bg_inode_bitmap, blk)) return 0;
    for (uint32_t i = 0; i < g->ipg; i++)
        if (!(blk[i / 8u] & (1u << (i % 8u)))) return i + 1u;
    return 0;
}

/// \brief Bits the driver may allocate in this group: bit i is block
/// first_data_block + i, so the last group stops short of s_blocks_count by
/// exactly first_data_block.
///
/// \param g G.
/// \param group Group.
/// \return Result of type uint32_t.
static uint32_t o_group_bits(const o_geom_t *g, uint32_t group)
{
    uint32_t bits = g->blocks_count - g->first_data_block - group * g->bpg;
    return bits > g->bpg ? g->bpg : bits;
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

/// \brief the checker

/// \brief Walk one inode's block tree, claiming ownership in `owner`, counting data
/// vs indirect blocks, and reporting the highest file block it references.
/// Returns 0, or 1 with o_err set.
///
/// \param g G.
/// \param ino Inode number.
/// \param inode Inode to operate on.
/// \param bmap Bmap.
/// \param owner Owner.
/// \param data_out Data out.
/// \param indr_out Indr out.
/// \param last_blk_out Last blk out.
/// \return 0, or 1 with o_err set.
static int o_walk_blocks(const o_geom_t *g, uint32_t ino, const o_inode_t *inode,
                         const uint8_t *bmap, uint32_t *owner,
                         uint32_t *data_out, uint32_t *indr_out,
                         uint32_t *last_blk_out)
{
    uint32_t data = 0, indr = 0, last_blk = 0;
    uint32_t ptrs = g->bs / 4u;
    uint8_t blk[4096];
    uint32_t claim[600];
    uint32_t nclaim = 0;
    /// \brief 600 covers every file these suites build: 12 direct, a single-indirect
    /// tree (1 + 256), and the doubly-indirect files, which put one data
    /// block in each of up to 140 second-level pointer blocks (1 + 140 +
    /// 140).
    const uint32_t claim_max = 600;

#define OCLAIM(bno_) do { \
        if (nclaim >= claim_max) return o_fail("ino %u absurd block count", ino, 0); \
        claim[nclaim++] = (bno_); \
    } while (0)

/// \brief A data block: claimed like any other, and it fixes how far the file runs.
#define ODATA(bno_, file_blk_) do { \
        OCLAIM(bno_); \
        data++; \
        if ((file_blk_) > last_blk) last_blk = (file_blk_); \
    } while (0)

    for (uint32_t b = 0; b < 12; b++) {
        if (inode->i_block[b]) ODATA(inode->i_block[b], b);
    }
    if (inode->i_block[12]) {
        OCLAIM(inode->i_block[12]);
        indr++;
        if (!o_read_block(g, inode->i_block[12], blk))
            return o_fail("ino %u unreadable indirect", ino, 0);
        for (uint32_t i = 0; i < ptrs; i++) {
            uint32_t bno = ((const uint32_t *)blk)[i];
            if (bno) ODATA(bno, 12u + i);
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
                if (bno) ODATA(bno, 12u + ptrs + i * ptrs + j);
            }
        }
    }
#undef ODATA
#undef OCLAIM

    for (uint32_t i = 0; i < nclaim; i++) {
        uint32_t bno = claim[i];
        if (bno >= g->blocks_count)
            return o_fail("ino %u references out-of-range block %u", ino, bno);
        if (!o_block_bit(g, bmap, bno))
            return o_fail("ino %u owns free block %u (ghost)", ino, bno);
        /// \brief Re-claiming with the same owner is legitimate: the checker walks
        /// directories once in the BFS and again in the per-inode pass.  A
        /// different owner, or a duplicate within this walk's own claim
        /// list below, is the real double-allocation.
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
    *last_blk_out = last_blk;
    return 0;
}

/// \brief Scan one directory data block: validate the dirent chain, count links,
/// mark reachability, enqueue child directories.  Returns 0, or 1 with o_err.
///
/// \param g G.
/// \param blk Blk.
/// \param dir Directory to operate on.
/// \param par Par.
/// \param imap Imap.
/// \param links Links.
/// \param seen Seen.
/// \param queue Queue.
/// \param parent Parent object.
/// \param qh Qh.
/// \param qt Qt.
/// \return 0, or 1 with o_err.
static int o_scan_dir_block(const o_geom_t *g, const uint8_t *blk,
                            uint32_t dir, uint32_t par, const uint8_t *imap,
                            uint16_t *links, uint8_t *seen,
                            uint32_t *queue, uint32_t *parent,
                            uint32_t *qh, uint32_t *qt)
{
    uint32_t off = 0;
    while (off < g->bs) {
        const o_dirent_t *de = (const o_dirent_t *)(blk + off);
        /// \brief name[] starts at +8; rec_len must cover it, 4-aligned.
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

/// \brief Returns NULL when the image is consistent, else a static error string.
///
/// \param g G.
/// \return NULL when the image is consistent, else a static error string.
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

    /// \brief A1: free counts vs bitmaps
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

    /// \brief BFS from the root over the directories (A2-A4)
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
            uint32_t data = 0, indr = 0, last = 0;
            if (o_walk_blocks(g, dir, &inode, bmap, owner, &data, &indr, &last))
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

    /// \brief per-inode checks + reachability (A5-A8, A10, A11)
    {
        uint32_t dirs = 0;
        uint8_t slot[256];
        if (g->inode_size > sizeof(slot)) { o_fail("oracle slot buffer too small", 0, 0); goto out; }
        for (uint32_t ino = 1; ino <= g->inodes_count; ino++) {
            if (!o_inode_bit(g, imap, ino)) {
                /// \brief A11: unused means unused, the whole slot.
                if (!o_read_slot(g, ino, 0, slot, g->inode_size))
                    { o_fail("unreadable free ino %u", ino, 0); goto out; }
                for (uint32_t i = 0; i < g->inode_size; i++) {
                    if (slot[i] != 0) { o_fail("freed ino %u not cleared (byte %u)", ino, i); goto out; }
                }
                continue;
            }
            bool reserved = ino < 11u && ino != 2u;
            if (reserved) continue;   ///< \brief mkfs reserves 1,3..10 with empty slots
            o_inode_t inode;
            if (!o_read_inode(g, ino, &inode)) { o_fail("unreadable ino %u", ino, 0); goto out; }
            if (!seen[ino]) { o_fail("allocated ino %u unreachable", ino, 0); goto out; }
            if (links[ino] != inode.i_links_count) {
                o_fail("ino %u i_links %u", ino, inode.i_links_count);
                goto out;
            }
            uint32_t data = 0, indr = 0, last = 0;
            if (o_walk_blocks(g, ino, &inode, bmap, owner, &data, &indr, &last))
                goto out;
            if (inode.i_blocks != (data + indr) * (g->bs / 512u)) {
                o_fail("ino %u i_blocks %u", ino, inode.i_blocks);
                goto out;
            }
            if ((inode.i_mode & 0xf000u) == 0x8000u) {
                if (data == 0 && inode.i_size != 0) {
                    o_fail("file ino %u size %u without blocks", ino, inode.i_size);
                    goto out;
                }
                if (data != 0 && (uint64_t)(last + 1u) * g->bs < inode.i_size) {
                    o_fail("file ino %u size beyond last block", ino, 0);
                    goto out;
                }
            }
            if ((inode.i_mode & 0xf000u) == 0x4000u) dirs++;
        }
        /// \brief A10
        if (bgd.bg_used_dirs_count != dirs) {
            o_fail("bgd used dirs %u != recount %u", bgd.bg_used_dirs_count, dirs);
            goto out;
        }
    }

    /// \brief A9: leak / ghost scan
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

/// \brief tiny mkfs

/// \brief Layout for a 1 KiB-block, single-group image:
/// b1 super | b2 bgd | b3 block bitmap | b4 inode bitmap |
/// b5.. inode table (ipg inodes of inode_size) | then the root directory
/// block.  Inodes 1..10 are reserved, root = 2.  Free counts count every
/// bit the driver may lawfully allocate: blocks first_data_block ..
/// blocks-1, less the ones used here.
///
/// \param rk Rk.
/// \param g G.
/// \param blocks Blocks.
/// \param bpg Bpg.
/// \param ipg Ipg.
/// \param inode_size Inode size.
/// \return Result of type int.
static int mkfs_tiny(ramblk_t *rk, o_geom_t *g, uint32_t blocks, uint32_t bpg,
                     uint32_t ipg, uint32_t inode_size)
{
    memset(g, 0, sizeof(*g));
    g->rk = rk;
    g->bs = 1024;
    g->blocks_count = blocks;
    g->bpg = bpg;
    g->ipg = ipg;
    g->inode_size = inode_size;
    g->first_data_block = 1;
    g->bgd_block = 2;
    g->inodes_count = ipg;   ///< \brief single group only

    uint32_t itable_blocks = (ipg * inode_size + g->bs - 1u) / g->bs;
    uint32_t root_block = 5u + itable_blocks;
    uint32_t used = root_block;                 ///< \brief blocks 1 .. root_block
    uint32_t free_blocks = blocks - g->first_data_block - used;
    uint32_t free_inodes = ipg - 10u;

    uint64_t p = pmm_alloc_page();
    if (p == PMM_ALLOC_FAILED) return -1;
    g->bounce = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + p);

    uint8_t blk[4096];

    memset(blk, 0, sizeof(blk));
    o_super_t *sb = (o_super_t *)blk;
    sb->s_inodes_count = g->inodes_count;
    sb->s_blocks_count = blocks;
    sb->s_free_blocks_count = free_blocks;
    sb->s_free_inodes_count = free_inodes;
    sb->s_first_data_block = g->first_data_block;
    sb->s_log_block_size = 0;
    sb->s_blocks_per_group = bpg;
    sb->s_inodes_per_group = g->ipg;
    sb->s_magic = 0xef53;
    sb->s_rev_level = 1;
    sb->s_first_ino = 11;
    sb->s_inode_size = (uint16_t)inode_size;
    if (!o_write_block(g, 1, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    o_bgd_t *bgd = (o_bgd_t *)blk;
    bgd->bg_block_bitmap = 3;
    bgd->bg_inode_bitmap = 4;
    bgd->bg_inode_table = 5;
    bgd->bg_free_blocks_count = (uint16_t)free_blocks;
    bgd->bg_free_inodes_count = (uint16_t)free_inodes;
    bgd->bg_used_dirs_count = 1;
    if (!o_write_block(g, 2, blk)) return -1;

    /// \brief Bit i is block first_data_block + i: blocks 1..root_block.
    memset(blk, 0, sizeof(blk));
    for (uint32_t i = 0; i < used; i++) blk[i / 8] |= (uint8_t)(1u << (i % 8));
    if (!o_write_block(g, 3, blk)) return -1;

    memset(blk, 0, sizeof(blk));
    for (uint32_t i = 0; i < 10; i++) blk[i / 8] |= (uint8_t)(1u << (i % 8));
    if (!o_write_block(g, 4, blk)) return -1;

    /// \brief Only the first table block holds anything: the root, at index 1.  The
    /// rest must be zero, or every image would start with "free" inodes whose
    /// slots are not empty.
    for (uint32_t b = 5; b < 5u + itable_blocks; b++) {
        memset(blk, 0, sizeof(blk));
        if (b == 5) {
            o_inode_t *root = (o_inode_t *)(blk + 1 * g->inode_size);
            root->i_mode = 0x41EDu;         ///< \brief DIR | 0755
            root->i_links_count = 2;
            root->i_size = 1024;
            root->i_blocks = 2;
            root->i_block[0] = root_block;
        }
        if (!o_write_block(g, b, blk)) return -1;
    }

    memset(blk, 0, sizeof(blk));
    o_dirent_t *dot = (o_dirent_t *)blk;
    dot->inode = 2; dot->rec_len = 12; dot->name_len = 1; dot->file_type = 2;
    ((char *)blk)[8] = '.';
    o_dirent_t *dotdot = (o_dirent_t *)(blk + 12);
    dotdot->inode = 2; dotdot->rec_len = 1012; dotdot->name_len = 2;
    dotdot->file_type = 2;
    ((char *)blk)[12 + 8] = '.';
    ((char *)blk)[12 + 9] = '.';
    if (!o_write_block(g, root_block, blk)) return -1;

    return 0;
}

static void geom_free(o_geom_t *g)
{
    if (g->bounce) {
        pmm_free_page((uint64_t)(g->bounce - vmm_direct_map_base()));
        g->bounce = NULL;
    }
}

/// \brief Mirror of vfs.c kill_trial_mount: evict every cached node (dropping pages)
/// and hand the mount back to the driver.
///
/// \param sb Sb.
/// \return No value.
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

/// \brief Mount and discard right away: the question is only whether it mounts.
///
/// \param rk Rk.
/// \return Result of type bool.
static bool mounts(ramblk_t *rk)
{
    vfs_sb_t *sb = ext2_fs_type.mount(&rk->dev, 0);
    if (!sb) return false;
    unmount_private(sb);
    return true;
}

/// \brief Oracle assertion with the failure reason printed.
///
/// \param g G.
/// \param step Step.
/// \return Result of type int.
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

    /// \brief pristine image + corruption canaries
    ramblk_t *rk = ramblk_create(2048);
    KTEST_ASSERT(rk != NULL);
    o_geom_t g;
    KTEST_ASSERT(mkfs_tiny(rk, &g, 1024, 1024, 32, 128) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs"));

    /// \brief Canary 1: free-count corruption must be detected (A1).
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
    /// \brief Canary 2: broken dirent chain must be detected (A4).
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 9, blk));
        uint16_t saved = ((o_dirent_t *)blk)->rec_len;
        ((o_dirent_t *)blk)->rec_len = 7;      ///< \brief below minimum
        KTEST_ASSERT(o_write_block(&g, 9, blk));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        ((o_dirent_t *)blk)->rec_len = saved;
        KTEST_ASSERT(o_write_block(&g, 9, blk));
        KTEST_ASSERT(oracle_ok(&g, "canary2 restore"));
    }
    /// \brief Canary 3: an allocated-but-unowned block is a leak (A9).
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 3, blk));
        blk[100 / 8] |= (uint8_t)(1u << (100 % 8));   ///< \brief block 101
        KTEST_ASSERT(o_write_block(&g, 3, blk));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        blk[100 / 8] &= (uint8_t)~(1u << (100 % 8));
        KTEST_ASSERT(o_write_block(&g, 3, blk));
        KTEST_ASSERT(oracle_ok(&g, "canary3 restore"));
    }
    /// \brief Canary 4: a freed inode left looking allocated is a defect (A11).
    /// Inode 20 is free; give its slot the shape a deleted file used to
    /// keep -- zero link count, zero deletion time, everything else intact.
    {
        o_inode_t ghost;
        memset(&ghost, 0, sizeof(ghost));
        ghost.i_mode = 0x81A4u;
        ghost.i_uid = 1000;
        KTEST_ASSERT(o_write_slot(&g, 20, 0, &ghost, sizeof(ghost)));
        KTEST_ASSERT(oracle_check(&g) != NULL);
        memset(&ghost, 0, sizeof(ghost));
        KTEST_ASSERT(o_write_slot(&g, 20, 0, &ghost, sizeof(ghost)));
        KTEST_ASSERT(oracle_ok(&g, "canary4 restore"));
    }

    /// \brief the feature gate: refuse what this driver cannot honor
    {
        /// \brief An ext4 volume read as ext2 keeps an extent tree where this driver
        /// writes block pointers: mount it read-write and the data is gone.
        KTEST_ASSERT(o_set_features(&g, 0, O_FEAT_INCOMPAT_EXTENTS, 0));
        KTEST_ASSERT(!mounts(rk));
        /// \brief A journal waiting to be replayed, and a group-descriptor layout
        /// the BGD code does not know.
        KTEST_ASSERT(o_set_features(&g, 0, O_FEAT_INCOMPAT_RECOVER, 0));
        KTEST_ASSERT(!mounts(rk));
        KTEST_ASSERT(o_set_features(&g, 0, O_FEAT_INCOMPAT_META_BG, 0));
        KTEST_ASSERT(!mounts(rk));
        /// \brief "Read-only compatible" still means read-write is unsafe without
        /// understanding them: both change what inode bytes mean.
        KTEST_ASSERT(o_set_features(&g, 0, 0, O_FEAT_RO_COMPAT_EXTRA_ISIZE));
        KTEST_ASSERT(!mounts(rk));
        KTEST_ASSERT(o_set_features(&g, 0, 0, O_FEAT_RO_COMPAT_HUGE_FILE));
        KTEST_ASSERT(!mounts(rk));
        /// \brief Linux mounts over any compat bit; here a clean journal is still a
        /// journal this driver would write past.
        KTEST_ASSERT(o_set_features(&g, O_FEAT_COMPAT_HAS_JOURNAL, 0, 0));
        KTEST_ASSERT(!mounts(rk));
        /// \brief What mke2fs puts on an ext2 volume by default is accepted.
        KTEST_ASSERT(o_set_features(&g,
                       O_FEAT_COMPAT_EXT_ATTR | O_FEAT_COMPAT_RESIZE_INODE |
                       O_FEAT_COMPAT_DIR_INDEX,
                       O_FEAT_INCOMPAT_FILETYPE,
                       O_FEAT_RO_COMPAT_SPARSE_SUPER | O_FEAT_RO_COMPAT_LARGE_FILE));
        KTEST_ASSERT(mounts(rk));
        KTEST_ASSERT(oracle_ok(&g, "feature gate"));   ///< \brief probing wrote nothing
        KTEST_ASSERT(o_set_features(&g, 0, 0, 0));
    }

    /// \brief mount and mutate
    vfs_sb_t *sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL && sb->root != NULL);
    vfs_node_t *root = sb->root;

    /// \brief what an operation costs the device
    /// Counted on the ramblk device, so this is what actually reached it.
    /// Since the metadata cache, an operation on a warm filesystem reads
    /// nothing: its metadata is already in memory.  Before it, a create read
    /// the device 14 times and wrote it 6, and writing 20 KiB to a new file
    /// read 79 times and wrote 101.  The write bounds are one write per run
    /// of dirty blocks on this layout: superblock, descriptor and block
    /// bitmap share a page, and so do the inode bitmap and the inode table.
    {
        vfs_node_t *p = NULL;
        vfs_stat_t st;
        static uint8_t buf4096[4096];
        uint64_t cost_r, cost_w;
#define COST(stmt) do { \
            uint64_t r0 = ramblk_read_count(rk), w0 = ramblk_write_count(rk); \
            stmt; \
            cost_r = ramblk_read_count(rk) - r0; \
            cost_w = ramblk_write_count(rk) - w0; \
        } while (0)

        /// \brief Brings in the pages everything below touches.
        KTEST_ASSERT(root->ops->create(root, "probe1", 6, 0, 0, &p) == 0);
        vfs_node_put(p);

        COST((KTEST_ASSERT(root->ops->lookup(root, "probe1", 6, &p) == 0),
              vfs_node_put(p)));
        cost_is("lookup", cost_r, cost_w, 0, 0);
        COST(KTEST_ASSERT(root->ops->lookup(root, "f1", 2, &p) == -VFS_ENOENT));
        cost_is("lookup of a missing name", cost_r, cost_w, 0, 0);

        /// \brief The directory's block, then one write per dirty run: superblock and
        /// descriptor, the inode bitmap, the inode's table block.
        COST((KTEST_ASSERT(root->ops->create(root, "probe2", 6, 0, 0, &p) == 0),
              vfs_node_put(p)));
        cost_is("create", cost_r, cost_w, 0, 4);

        KTEST_ASSERT(root->ops->lookup(root, "probe2", 6, &p) == 0);
        COST(KTEST_ASSERT(p->ops->stat(p, &st) == 0));
        cost_is("stat", cost_r, cost_w, 0, 0);
        /// \brief Four blocks: four data writes, then the free counts and the inode.
        COST(KTEST_ASSERT(p->ops->write(p, 0, buf4096, sizeof(buf4096)) == 4096));
        cost_is("write 4 KiB", cost_r, cost_w, 0, 6);
        /// \brief Past the direct blocks: twenty data writes, the new pointer block
        /// zeroed, and the flush.  The one read is the page it lands in.
        COST(KTEST_ASSERT(p->ops->write(p, 0, bigbuf, sizeof(bigbuf)) ==
                           (int64_t)sizeof(bigbuf)));
        cost_is("write 20 KiB", cost_r, cost_w, 1, 24);
        vfs_node_put(p);
        /// \brief Freeing twenty-one blocks touches the bitmap twenty-one times and
        /// writes it once.
        COST(KTEST_ASSERT(root->ops->unlink(root, "probe2", 6) == 0));
        cost_is("unlink", cost_r, cost_w, 0, 4);
        COST(KTEST_ASSERT(root->ops->unlink(root, "probe1", 6) == 0));
        cost_is("unlink an empty file", cost_r, cost_w, 0, 4);
        KTEST_ASSERT(oracle_ok(&g, "I/O cost cleanup"));
#undef COST
    }

    /// \brief a block's next life
    /// Blocks are not zeroed when they are allocated: whoever takes one
    /// writes it whole before anything can read it.  Each case here hands a
    /// block to a new owner while the metadata cache still remembers what it
    /// was, and checks that nothing of its previous life survives.
    {
        static uint8_t other[20 * 1024];
        for (uint32_t i = 0; i < sizeof(other); i++) other[i] = (uint8_t)(i * 7u + 3u);

        /// \brief A pointer block, taken as a pointer block again.  The cache still
        /// holds it as the first file's when the second file takes it.
        vfs_node_t *a = NULL, *b = NULL;
        o_inode_t raw_a, raw_b;
        KTEST_ASSERT(root->ops->create(root, "reuse_a", 7, 0, 0, &a) == 0);
        KTEST_ASSERT(a->ops->write(a, 0, bigbuf, sizeof(bigbuf)) ==
                     (int64_t)sizeof(bigbuf));
        KTEST_ASSERT(o_read_inode(&g, a->ino, &raw_a));
        KTEST_ASSERT(raw_a.i_block[12] != 0);           ///< \brief past the direct blocks
        KTEST_ASSERT(root->ops->unlink(root, "reuse_a", 7) == 0);
        vfs_node_put(a);

        KTEST_ASSERT(root->ops->create(root, "reuse_b", 7, 0, 0, &b) == 0);
        KTEST_ASSERT(b->ops->write(b, 0, other, sizeof(other)) ==
                     (int64_t)sizeof(other));
        KTEST_ASSERT(o_read_inode(&g, b->ino, &raw_b));
        /// \brief Same block, so the case is the one described.
        KTEST_ASSERT(raw_b.i_block[12] == raw_a.i_block[12]);
        KTEST_ASSERT(b->ops->read(b, 0, rb, sizeof(other)) == (int64_t)sizeof(other));
        KTEST_ASSERT(memcmp(rb, other, sizeof(other)) == 0);
        KTEST_ASSERT(oracle_ok(&g, "pointer block reused"));
        KTEST_ASSERT(root->ops->unlink(root, "reuse_b", 7) == 0);
        vfs_node_put(b);

        /// \brief A data block, taken with a hole in front of it.  reuse_s's fifth
        /// block held its bytes; reuse_t's does too, but only from byte 5000
        /// on, and what a reader sees before that must be the hole.
        vfs_node_t *s = NULL, *t = NULL;
        KTEST_ASSERT(root->ops->create(root, "reuse_s", 7, 0, 0, &s) == 0);
        KTEST_ASSERT(s->ops->write(s, 0, bigbuf, sizeof(bigbuf)) ==
                     (int64_t)sizeof(bigbuf));
        KTEST_ASSERT(root->ops->unlink(root, "reuse_s", 7) == 0);
        vfs_node_put(s);
        KTEST_ASSERT(root->ops->create(root, "reuse_t", 7, 0, 0, &t) == 0);
        const uint8_t one = 0x5a;
        KTEST_ASSERT(t->ops->write(t, 5000, &one, 1) == 1);
        memset(rb, 0xa5, 8192);
        KTEST_ASSERT(t->ops->read(t, 0, rb, 8192) == 5001);
        for (uint32_t i = 0; i < 5000; i++) KTEST_ASSERT(rb[i] == 0);
        KTEST_ASSERT(rb[5000] == one);
        KTEST_ASSERT(oracle_ok(&g, "data block reused"));
        KTEST_ASSERT(root->ops->unlink(root, "reuse_t", 7) == 0);
        vfs_node_put(t);

        /// \brief A directory block, taken by another directory.  Entries of 200
        /// bytes fit five to a block beside "." and "..", so the sixth forces
        /// a second one -- which is the block the first directory lost.
        static char dname[200];
        memset(dname, 'q', sizeof(dname));
        dname[190] = '\0';
        uint32_t d1_second = 0, d2_second = 0;
        for (int round = 0; round < 2; round++) {
            const char *dirname = round == 0 ? "reuse_d1" : "reuse_d2";
            dname[0] = (char)(round == 0 ? 'f' : 'g');
            KTEST_ASSERT(root->ops->mkdir(root, dirname, 8, 0, 0) == 0);
            vfs_node_t *d = NULL;
            KTEST_ASSERT(root->ops->lookup(root, dirname, 8, &d) == 0);
            for (int i = 0; i < 6; i++) {
                dname[1] = (char)('0' + i);
                vfs_node_t *f = NULL;
                KTEST_ASSERT(d->ops->create(d, dname, 190, 0, 0, &f) == 0);
                vfs_node_put(f);
            }
            o_inode_t rd;
            KTEST_ASSERT(o_read_inode(&g, d->ino, &rd));
            KTEST_ASSERT(rd.i_block[1] != 0);
            if (round == 0) d1_second = rd.i_block[1];
            else            d2_second  = rd.i_block[1];

            if (round == 1) {
                /// \brief The second directory's listing is its own six names, and
                /// nothing left over from the first.
                static char names[4096];
                uint32_t n = d->ops->listdir(d, names, sizeof(names), 0);
                KTEST_ASSERT(n == 6u * 191u);
                for (uint32_t i = 0; i < n; i += 191u) {
                    KTEST_ASSERT(names[i] == 'g');
                    KTEST_ASSERT(names[i + 190] == '\n');
                }
            }
            for (int i = 0; i < 6; i++) {
                dname[1] = (char)('0' + i);
                KTEST_ASSERT(d->ops->unlink(d, dname, 190) == 0);
            }
            KTEST_ASSERT(root->ops->rmdir(root, dirname, 8) == 0);
            KTEST_ASSERT(oracle_ok(&g, round == 0 ? "directory 1 removed" : "directory block reused"));
            vfs_node_put(d);
        }
        KTEST_ASSERT(d2_second == d1_second);         ///< \brief the case is the one described
    }

    /// \brief create + write + read back
    vfs_node_t *f1 = NULL;
    KTEST_ASSERT(root->ops->create(root, "f1", 2, 0, 0, &f1) == 0);
    int64_t n = f1->ops->write(f1, 0, pattern, sizeof(pattern));
    KTEST_ASSERT(n == (int64_t)sizeof(pattern));
    KTEST_ASSERT(oracle_ok(&g, "create+write f1"));
    n = f1->ops->read(f1, 0, rb, sizeof(pattern));
    KTEST_ASSERT(n == (int64_t)sizeof(pattern));
    KTEST_ASSERT(memcmp(rb, pattern, sizeof(pattern)) == 0);

    /// \brief a file past the twelve direct blocks: single-indirect tree (A6/A7)
    vfs_node_t *big = NULL;
    KTEST_ASSERT(root->ops->create(root, "big", 3, 0, 0, &big) == 0);
    n = big->ops->write(big, 0, bigbuf, sizeof(bigbuf));
    KTEST_ASSERT(n == (int64_t)sizeof(bigbuf));
    KTEST_ASSERT(oracle_ok(&g, "write big (indirect)"));
    n = big->ops->read(big, sizeof(bigbuf) - 512, rb, 512);
    KTEST_ASSERT(n == 512);
    KTEST_ASSERT(memcmp(rb, bigbuf + sizeof(bigbuf) - 512, 512) == 0);

    /// \brief mkdir + nested create: link counts move (A5)
    KTEST_ASSERT(root->ops->mkdir(root, "d", 1, 0, 0) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkdir d"));
    vfs_node_t *dn = NULL;
    KTEST_ASSERT(root->ops->lookup(root, "d", 1, &dn) == 0);
    vfs_node_t *inner = NULL;
    KTEST_ASSERT(dn->ops->create(dn, "g", 1, 0, 0, &inner) == 0);
    KTEST_ASSERT(inner->ops->write(inner, 0, pattern, 1000) == 1000);
    KTEST_ASSERT(oracle_ok(&g, "create d/g"));

    /// \brief sparse write, then a hole filled: size against i_blocks
    {
        vfs_node_t *sp = NULL;
        KTEST_ASSERT(root->ops->create(root, "sp", 2, 0, 0, &sp) == 0);
        n = sp->ops->write(sp, 100u * 1024u, pattern, 100);
        KTEST_ASSERT(n == 100);
        KTEST_ASSERT(sp->size == 100u * 1024u + 100u);
        KTEST_ASSERT(oracle_ok(&g, "sparse write sp"));
        /// \brief The hole reads as zeros.
        memset(rb, 0xA5, 64);
        n = sp->ops->read(sp, 0, rb, 64);
        KTEST_ASSERT(n == 64);
        for (int i = 0; i < 64; i++) KTEST_ASSERT(rb[i] == 0);
        /// \brief Writing into the hole claims a block without moving the size, and
        /// i_blocks has to follow the block, not the size.
        n = sp->ops->write(sp, 0, pattern + 4096, 1024);
        KTEST_ASSERT(n == 1024);
        KTEST_ASSERT(sp->size == 100u * 1024u + 100u);
        KTEST_ASSERT(oracle_ok(&g, "hole fill sp"));
        n = sp->ops->read(sp, 0, rb, 1024);
        KTEST_ASSERT(n == 1024);
        KTEST_ASSERT(memcmp(rb, pattern + 4096, 1024) == 0);
        /// \brief Past the doubly-indirect tree (12 + 256 + 65536 blocks of 1 KiB)
        /// nothing can be mapped: a file-size limit, not a full disk.
        n = sp->ops->write(sp, 65804u * 1024u, pattern, 1);
        KTEST_ASSERT(n == -VFS_EFBIG);
        KTEST_ASSERT(sp->size == 100u * 1024u + 100u);
        KTEST_ASSERT(oracle_ok(&g, "EFBIG sp"));
        KTEST_ASSERT(root->ops->unlink(root, "sp", 2) == 0);
        KTEST_ASSERT(oracle_ok(&g, "unlink sp"));
        vfs_node_put(sp);
    }

    /// \brief 32-bit owner ids: both halves on disk, both halves back
    {
        vfs_node_t *own = NULL;
        KTEST_ASSERT(root->ops->create(root, "own", 3, 0x00abcdefu, 0x00123456u,
                                       &own) == 0);
        KTEST_ASSERT(own != NULL);
        KTEST_ASSERT(own->uid == 0x00abcdefu && own->gid == 0x00123456u);
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, own->ino, &raw));
        /// \brief Low halves in i_uid/i_gid, high halves in osd2 (little-endian).
        KTEST_ASSERT(raw.i_uid == 0xcdefu);
        KTEST_ASSERT(raw.i_osd2[4] == 0xab && raw.i_osd2[5] == 0x00);
        KTEST_ASSERT(raw.i_gid == 0x3456u);
        KTEST_ASSERT(raw.i_osd2[6] == 0x12 && raw.i_osd2[7] == 0x00);
        vfs_stat_t st;
        KTEST_ASSERT(own->ops->stat(own, &st) == 0);
        KTEST_ASSERT(st.uid == 0x00abcdefu && st.gid == 0x00123456u);
        /// \brief An id that lives entirely in the high half.
        KTEST_ASSERT(own->ops->chown(own, 0x00010000u, 0) == 0);
        KTEST_ASSERT(o_read_inode(&g, own->ino, &raw));
        KTEST_ASSERT(raw.i_uid == 0 && raw.i_osd2[4] == 0x01 && raw.i_osd2[5] == 0x00);
        KTEST_ASSERT(raw.i_gid == 0 && raw.i_osd2[6] == 0 && raw.i_osd2[7] == 0);
        KTEST_ASSERT(own->ops->stat(own, &st) == 0);
        KTEST_ASSERT(st.uid == 0x00010000u && st.gid == 0);
        KTEST_ASSERT(own->ops->chown(own, 0, 0) == 0);
        KTEST_ASSERT(root->ops->unlink(root, "own", 3) == 0);
        KTEST_ASSERT(oracle_ok(&g, "unlink own"));
        vfs_node_put(own);
    }

    /// \brief cross-parent FILE rename.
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
        vfs_node_put(f1);   ///< \brief our reference to the renamed-away node
        f1 = NULL;
    }

    /// \brief cross-parent DIRECTORY rename: the ".." link moves with it
    {
        KTEST_ASSERT(root->ops->mkdir(root, "p", 1, 0, 0) == 0);
        vfs_node_t *pn = NULL, *qn = NULL;
        KTEST_ASSERT(root->ops->lookup(root, "p", 1, &pn) == 0);
        KTEST_ASSERT(pn->ops->mkdir(pn, "q", 1, 0, 0) == 0);
        KTEST_ASSERT(pn->ops->lookup(pn, "q", 1, &qn) == 0);
        KTEST_ASSERT(root->ops->mkdir(root, "mv", 2, 0, 0) == 0);
        KTEST_ASSERT(oracle_ok(&g, "mkdir p, p/q, mv"));

        uint16_t root_links = o_links_of(&g, 2u);
        uint16_t p_links    = o_links_of(&g, pn->ino);
        uint32_t mv_ino = 0;
        {
            vfs_node_t *mv = NULL;
            KTEST_ASSERT(root->ops->lookup(root, "mv", 2, &mv) == 0);
            KTEST_ASSERT(mv != NULL);
            mv_ino = mv->ino;
            vfs_node_put(mv);
        }

        KTEST_ASSERT(root->ops->rename(root, "mv", 2, pn, "mv", 2) == 0);
        /// \brief A3 checks "..", A5 the two link counts that used to stay stale.
        KTEST_ASSERT(oracle_ok(&g, "rename mv -> p/mv"));
        KTEST_ASSERT(o_links_of(&g, 2u) == root_links - 1u);
        KTEST_ASSERT(o_links_of(&g, pn->ino) == p_links + 1u);
        {
            vfs_node_t *mv = NULL, *dd = NULL;
            KTEST_ASSERT(pn->ops->lookup(pn, "mv", 2, &mv) == 0);
            KTEST_ASSERT(mv != NULL && mv->ino == mv_ino);
            KTEST_ASSERT(mv->ops->lookup(mv, "..", 2, &dd) == 0);
            KTEST_ASSERT(dd != NULL && dd->ino == pn->ino);
            vfs_node_put(dd);
            vfs_node_put(mv);
        }

        /// \brief A directory cannot move into itself or into its own subtree: that
        /// would detach it from the root and close a loop of ".." links.
        KTEST_ASSERT(root->ops->rename(root, "p", 1, pn, "self", 4) == -VFS_EINVAL);
        KTEST_ASSERT(root->ops->rename(root, "p", 1, qn, "deep", 4) == -VFS_EINVAL);
        KTEST_ASSERT(oracle_ok(&g, "subtree renames refused"));
        {
            vfs_node_t *chk = NULL;
            KTEST_ASSERT(root->ops->lookup(root, "p", 1, &chk) == 0);
            KTEST_ASSERT(chk != NULL && chk->ino == pn->ino);
            vfs_node_put(chk);
        }

        /// \brief Moving it back restores both counts.
        KTEST_ASSERT(pn->ops->rename(pn, "mv", 2, root, "mv", 2) == 0);
        KTEST_ASSERT(o_links_of(&g, 2u) == root_links);
        KTEST_ASSERT(o_links_of(&g, pn->ino) == p_links);
        KTEST_ASSERT(oracle_ok(&g, "rename p/mv -> mv"));

        KTEST_ASSERT(root->ops->rmdir(root, "mv", 2) == 0);
        KTEST_ASSERT(pn->ops->rmdir(pn, "q", 1) == 0);
        KTEST_ASSERT(root->ops->rmdir(root, "p", 1) == 0);
        KTEST_ASSERT(oracle_ok(&g, "rmdir mv, p/q, p"));
        /// \brief mv's name and p's name are gone from the root; q's was inside p.
        KTEST_ASSERT(o_links_of(&g, 2u) == root_links - 2u);
        vfs_node_put(qn);
        vfs_node_put(pn);
    }

    /// \brief unlink, rmdir, truncate: everything returns to the free pools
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
    /// \brief After truncate: hole read returns nothing past the new size.
    KTEST_ASSERT(big->ops->read(big, 0, rb, 64) == 0);
    vfs_node_put(big);
    big = NULL;
    /// \brief And the inode itself goes back to the pool too.
    KTEST_ASSERT(root->ops->unlink(root, "big", 3) == 0);
    KTEST_ASSERT(oracle_ok(&g, "unlink big"));

    /// \brief Free counts must be back to the pristine values.
    {
        uint8_t blk[4096];
        KTEST_ASSERT(o_read_block(&g, 1, blk));
        o_super_t *s = (o_super_t *)blk;
        KTEST_ASSERT(s->s_free_blocks_count == 1024u - 1u - 9u);
        KTEST_ASSERT(s->s_free_inodes_count == 32u - 10u);
    }

    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /// \brief size-high word, and inode reuse with a tail (256-byte inodes)
    /// A file another kernel made larger than 4 GiB carries its size in two
    /// words; with 256-byte inodes the bytes this driver never reads are
    /// where Linux keeps in-inode attributes.
    rk = ramblk_create(2048);
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 1024, 1024, 32, 256) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs 256-byte inodes"));

    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;
    vfs_node_t *large = NULL;
    uint32_t large_ino = 0, dac_ino = 0, fresh_ino = 0;
    KTEST_ASSERT(root->ops->create(root, "large", 5, 0, 0, &large) == 0);
    KTEST_ASSERT(large != NULL);
    large_ino = large->ino;
    KTEST_ASSERT(large->ops->write(large, 0, pattern, 1024) == 1024);
    KTEST_ASSERT(root->ops->mkdir(root, "dac", 3, 0, 0) == 0);
    {
        vfs_node_t *dac = NULL;
        KTEST_ASSERT(root->ops->lookup(root, "dac", 3, &dac) == 0);
        KTEST_ASSERT(dac != NULL);
        dac_ino = dac->ino;
        vfs_node_put(dac);
    }
    fresh_ino = o_first_free_ino(&g);      ///< \brief where the next create lands
    KTEST_ASSERT(fresh_ino != 0);
    vfs_node_put(large);
    unmount_private(sb);

    /// \brief Edit the image the way another kernel would have left it.
    {
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, large_ino, &raw));
        raw.i_dir_acl = 1;                     ///< \brief size: 4 GiB + 1024
        KTEST_ASSERT(o_write_slot(&g, large_ino, 0, &raw, sizeof(raw)));
        KTEST_ASSERT(o_read_inode(&g, dac_ino, &raw));
        raw.i_dir_acl = 7;                     ///< \brief a directory's ACL block
        KTEST_ASSERT(o_write_slot(&g, dac_ino, 0, &raw, sizeof(raw)));
        /// \brief Leftovers in the tail of the next free inode.
        uint8_t junk[128];
        memset(junk, 0xEE, sizeof(junk));
        KTEST_ASSERT(o_write_slot(&g, fresh_ino, 128, junk, sizeof(junk)));
    }

    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;
    large = NULL;
    KTEST_ASSERT(root->ops->lookup(root, "large", 5, &large) == 0);
    KTEST_ASSERT(large != NULL && large->ino == large_ino);
    KTEST_ASSERT(large->size == (1ull << 32) + 1024u);
    {
        vfs_stat_t st;
        /// \brief The stat ABI has a 32-bit size word; the node has the whole size.
        KTEST_ASSERT(large->ops->stat(large, &st) == 0);
        KTEST_ASSERT(st.size == 1024u);
        /// \brief EOF is where the two size words put it, 4 GiB + 1024 -- not where
        /// the low word alone would.
        n = large->ops->read(large, (1ull << 32) + 1000u, rb, 64);
        KTEST_ASSERT(n == 24);
        n = large->ops->read(large, (1ull << 32) + 1024u, rb, 16);
        KTEST_ASSERT(n == 0);
        /// \brief The four gibibytes in between are a hole.
        memset(rb, 0xA5, 16);
        n = large->ops->read(large, 1ull << 32, rb, 16);
        KTEST_ASSERT(n == 16);
        for (int i = 0; i < 16; i++) KTEST_ASSERT(rb[i] == 0);
        /// \brief The first block still holds what was written into it.
        n = large->ops->read(large, 0, rb, 64);
        KTEST_ASSERT(n == 64);
        KTEST_ASSERT(memcmp(rb, pattern, 64) == 0);
        /// \brief A write inside the file leaves both size words as it found them.
        n = large->ops->write(large, 0, pattern + 2048, 512);
        KTEST_ASSERT(n == 512);
        KTEST_ASSERT(large->size == (1ull << 32) + 1024u);
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, large_ino, &raw));
        KTEST_ASSERT(raw.i_size == 1024u && raw.i_dir_acl == 1u);
    }
    /// \brief i_dir_acl is a size only for a regular file.
    {
        vfs_node_t *dac = NULL;
        KTEST_ASSERT(root->ops->lookup(root, "dac", 3, &dac) == 0);
        KTEST_ASSERT(dac != NULL && dac->size == 1024u);
        vfs_node_put(dac);
    }
    /// \brief A reused inode number starts clean, tail included, and leaves clean.
    {
        vfs_node_t *fresh = NULL;
        uint8_t slot[256];
        KTEST_ASSERT(root->ops->create(root, "fresh", 5, 0, 0, &fresh) == 0);
        KTEST_ASSERT(fresh != NULL && fresh->ino == fresh_ino);
        KTEST_ASSERT(o_read_slot(&g, fresh_ino, 0, slot, sizeof(slot)));
        KTEST_ASSERT(((o_inode_t *)slot)->i_mode == (0x8000u | 0644u));
        for (uint32_t i = 128; i < sizeof(slot); i++) KTEST_ASSERT(slot[i] == 0);
        KTEST_ASSERT(root->ops->unlink(root, "fresh", 5) == 0);
        KTEST_ASSERT(o_read_slot(&g, fresh_ino, 0, slot, sizeof(slot)));
        for (uint32_t i = 0; i < sizeof(slot); i++) KTEST_ASSERT(slot[i] == 0);
        vfs_node_put(fresh);
    }
    KTEST_ASSERT(oracle_ok(&g, "256: reuse + free"));
    /// \brief Truncating takes the high size word with the low one.
    KTEST_ASSERT(large->ops->truncate(large) == 0);
    KTEST_ASSERT(large->size == 0);
    {
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, large_ino, &raw));
        KTEST_ASSERT(raw.i_size == 0 && raw.i_dir_acl == 0);
    }
    KTEST_ASSERT(oracle_ok(&g, "256: truncate large"));
    vfs_node_put(large);
    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /// \brief block exhaustion: short writes, ENOSPC, and a full disk's effect
    /// on names (128-block image: 118 free, inodes 11..32)
    rk = ramblk_create(256);
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 128, 128, 32, 128) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs tiny"));
    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;

    /// \brief "v" takes two blocks; its content is what a failed rename must keep.
    vfs_node_t *v = NULL;
    KTEST_ASSERT(root->ops->create(root, "v", 1, 0, 0, &v) == 0);
    KTEST_ASSERT(v != NULL);
    n = v->ops->write(v, 0, pattern, 2048);
    KTEST_ASSERT(n == 2048);

    /// \brief A 190-character name is a 200-byte entry.  Four of them fit beside the
    /// four 12-byte entries in the root's only block, and need no block, so
    /// they land just as well on an empty disk as on a full one.
    char lname[200];
    memset(lname, 'q', sizeof(lname));
    lname[0] = 'f';
    lname[190] = '\0';
    for (int i = 0; i < 4; i++) {
        vfs_node_t *f = NULL;
        lname[1] = (char)('0' + i);
        KTEST_ASSERT(root->ops->create(root, lname, 190, 0, 0, &f) == 0);
        KTEST_ASSERT(f != NULL);
        vfs_node_put(f);
    }
    KTEST_ASSERT(o_free_blocks(&g) == 116u);
    KTEST_ASSERT(oracle_ok(&g, "tiny: v + four long names"));

    /// \brief Fill the disk a page at a time.
    vfs_node_t *fill = NULL;
    KTEST_ASSERT(root->ops->create(root, "fill", 4, 0, 0, &fill) == 0);
    KTEST_ASSERT(fill != NULL);
    static uint8_t chunk[4096];
    memset(chunk, 0xC7, sizeof(chunk));
    uint64_t wrote = 0;
    int64_t r = 0;
    for (;;) {
        uint32_t free_before = o_free_blocks(&g);
        if (free_before == 0) break;
        r = fill->ops->write(fill, wrote, chunk, sizeof(chunk));
        /// \brief Whole blocks only, and never more than was free.
        KTEST_ASSERT(r > 0 && r <= 4096 && r % 1024 == 0);
        KTEST_ASSERT((uint64_t)r <= (uint64_t)free_before * 1024u);
        wrote += (uint64_t)r;
    }
    /// \brief 116 free blocks: one goes to "fill"'s indirect block, leaving 115 data
    /// blocks -- 28 full pages and three blocks of the 29th.
    KTEST_ASSERT(wrote == 115u * 1024u);
    KTEST_ASSERT(r == 3072);
    KTEST_ASSERT(o_free_blocks(&g) == 0);
    KTEST_ASSERT(fill->size == wrote);
    {
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, fill->ino, &raw));
        KTEST_ASSERT(raw.i_size == wrote);
    }
    /// \brief What was reported is what is there, byte for byte, and nothing more.
    n = fill->ops->read(fill, wrote - 3072u, rb, 3072);
    KTEST_ASSERT(n == 3072);
    KTEST_ASSERT(memcmp(rb, chunk, 3072) == 0);
    n = fill->ops->read(fill, wrote, rb, 16);
    KTEST_ASSERT(n == 0);
    /// \brief Every block owned, none past block 127 -- the last of the image.  The
    /// old allocator's final bit named block 128 instead.
    KTEST_ASSERT(oracle_ok(&g, "block exhaustion"));
    {
        uint8_t blk[4096];
        o_bgd_t bgd;
        o_read_bgd(&g, 0, &bgd);
        KTEST_ASSERT(o_read_block(&g, bgd.bg_block_bitmap, blk));
        KTEST_ASSERT((blk[126 / 8] & (1u << (126 % 8))) != 0);
    }
    /// \brief Nothing left: further writes fail outright and change nothing -- a
    /// sparse one included, which must not grow the file by a hole.
    n = fill->ops->write(fill, wrote, chunk, 4096);
    KTEST_ASSERT(n == -VFS_ENOSPC);
    n = fill->ops->write(fill, 300u * 1024u, chunk, 100);
    KTEST_ASSERT(n == -VFS_ENOSPC);
    KTEST_ASSERT(fill->size == wrote);
    KTEST_ASSERT(oracle_ok(&g, "ENOSPC writes"));

    /// \brief The root block is full now (176 bytes of slack, 200 needed), so the
    /// fifth long name needs a new directory block, and none is left.
    {
        vfs_node_t *f = NULL;
        lname[1] = '4';
        KTEST_ASSERT(root->ops->create(root, lname, 190, 0, 0, &f) == -VFS_ENOSPC);
        KTEST_ASSERT(f == NULL);
        /// \brief The refused create gave its inode straight back.
        KTEST_ASSERT(o_free_inodes(&g) == 32u - 10u - 6u);
    }
    KTEST_ASSERT(oracle_ok(&g, "ENOSPC create"));

    /// \brief A rename that fails must cost nothing.  "v" under a name that does not
    /// fit: the 176 bytes of slack are 24 short.
    lname[1] = '4';
    KTEST_ASSERT(root->ops->rename(root, "v", 1, root, lname, 190) == -VFS_ENOSPC);
    {
        vfs_node_t *chk = NULL;
        KTEST_ASSERT(root->ops->lookup(root, "v", 1, &chk) == 0);
        KTEST_ASSERT(chk != NULL);
        n = chk->ops->read(chk, 0, rb, 2048);
        KTEST_ASSERT(n == 2048);
        KTEST_ASSERT(memcmp(rb, pattern, 2048) == 0);
        vfs_node_put(chk);
    }
    KTEST_ASSERT(oracle_ok(&g, "failed rename of v"));

    /// \brief Renaming over a file fits even on a full disk: the entry being replaced
    /// is the entry being added, so it is always big enough.  The file that
    /// was there gives up its inode; the one that moves keeps its blocks.
    {
        vfs_node_t *chk = NULL;
        uint32_t free_inodes_before = o_free_inodes(&g);
        lname[1] = '0';
        KTEST_ASSERT(root->ops->rename(root, "v", 1, root, lname, 190) == 0);
        KTEST_ASSERT(root->ops->lookup(root, "v", 1, &chk) == -VFS_ENOENT);
        KTEST_ASSERT(root->ops->lookup(root, lname, 190, &chk) == 0);
        KTEST_ASSERT(chk != NULL);
        n = chk->ops->read(chk, 0, rb, 2048);
        KTEST_ASSERT(n == 2048);
        KTEST_ASSERT(memcmp(rb, pattern, 2048) == 0);
        vfs_node_put(chk);
        KTEST_ASSERT(o_free_inodes(&g) == free_inodes_before + 1u);
        KTEST_ASSERT(oracle_ok(&g, "rename v over long name"));
    }

    vfs_node_put(fill);
    vfs_node_put(v);
    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /// \brief inode exhaustion: every remaining inode allocated, the next create
    /// fails cleanly, and the image stays consistent
    rk = ramblk_create(256);
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 128, 128, 32, 128) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs tiny"));
    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;

    int created = 0;
    int rc = 0;
    char nm[16];
    for (int i = 0; i < 40; i++) {
        /// \brief "iN" names, NUL-terminated for the ops helpers' name_copy.
        nm[0] = 'i'; nm[1] = '0' + (i / 10); nm[2] = '0' + (i % 10); nm[3] = 0;
        vfs_node_t *f = NULL;
        rc = root->ops->create(root, nm, 3, 0, 0, &f);
        if (rc != 0) break;
        vfs_node_put(f);
        created++;
    }
    KTEST_ASSERT(created > 0);
    /// \brief A full inode table is a full filesystem, not a failed kernel allocation.
    KTEST_ASSERT(rc == -VFS_ENOSPC);
    KTEST_ASSERT(o_free_inodes(&g) == 0);
    KTEST_ASSERT(oracle_ok(&g, "inode exhaustion"));

    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /// \brief more pointer blocks than the cache holds pages
    /// The metadata cache holds 64 pages.  A file sparse enough gets a
    /// second-level pointer block of its own for every block it owns -- one
    /// byte every 256 KiB does it -- so with more of those than the cache
    /// holds, walking the file evicts pointer pages as it goes, among them
    /// the ones the walk itself is reading through.  Every byte must still
    /// come back, and the file must still let go of every block it took.
    rk = ramblk_create(16384);                     ///< \brief 8 MiB
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 8192, 8192, 32, 128) == 0);
    KTEST_ASSERT(oracle_ok(&g, "mkfs 8 MiB"));
    sb = ext2_fs_type.mount(&rk->dev, 0);
    KTEST_ASSERT(sb != NULL);
    root = sb->root;

    enum { SPREAD = 140 };
    vfs_node_t *sp = NULL;
    KTEST_ASSERT(root->ops->create(root, "spread", 6, 0, 0, &sp) == 0);
    for (uint32_t i = 0; i < SPREAD; i++) {
        /// \brief File block 12 + 256 + i*256 is the first one named by the i'th
        /// second-level pointer block.
        uint8_t v = (uint8_t)(0x11u * i + 7u);
        uint64_t off = (uint64_t)(268u + i * 256u) * 1024u;
        KTEST_ASSERT(sp->ops->write(sp, off, &v, 1) == 1);
    }
    KTEST_ASSERT(oracle_ok(&g, "spread written"));
    {
        o_inode_t raw;
        KTEST_ASSERT(o_read_inode(&g, sp->ino, &raw));
        KTEST_ASSERT(raw.i_block[13] != 0);        ///< \brief doubly indirect, as planned
    }
    for (uint32_t i = 0; i < SPREAD; i++) {
        uint8_t v = 0;
        uint64_t off = (uint64_t)(268u + i * 256u) * 1024u;
        KTEST_ASSERT(sp->ops->read(sp, off, &v, 1) == 1);
        KTEST_ASSERT(v == (uint8_t)(0x11u * i + 7u));
    }
    KTEST_ASSERT(root->ops->unlink(root, "spread", 6) == 0);
    KTEST_ASSERT(oracle_ok(&g, "spread unlinked"));
    KTEST_ASSERT(o_free_blocks(&g) == 8192u - 1u - 9u);
    vfs_node_put(sp);

    unmount_private(sb);
    geom_free(&g);
    ramblk_destroy(rk);

    /// \brief geometry every lookup divides by (last: a zero inode size used to
    /// fault the kernel on the first inode it touched)
    rk = ramblk_create(256);
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(mkfs_tiny(rk, &g, 128, 128, 32, 128) == 0);
    KTEST_ASSERT(o_set_geometry(&g, 128, 0));      ///< \brief revision 1: honored
    KTEST_ASSERT(!mounts(rk));
    KTEST_ASSERT(o_set_geometry(&g, 128, 200));    ///< \brief not a power of two
    KTEST_ASSERT(!mounts(rk));
    KTEST_ASSERT(o_set_geometry(&g, 0, 128));      ///< \brief nothing per group
    KTEST_ASSERT(!mounts(rk));
    KTEST_ASSERT(o_set_geometry(&g, 128, 128));
    KTEST_ASSERT(mounts(rk));

    geom_free(&g);
    ramblk_destroy(rk);
}
