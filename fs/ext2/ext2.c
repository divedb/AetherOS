#include "fs/ext2/ext2.h"

#include <stddef.h>
#include <stdint.h>

#include "drivers/tty/serial/serial.h"
#include "fs/pagecache/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

/// \brief on-disk structures

#define EXT2_SUPER_MAGIC  0xef53U
#define EXT2_ROOT_INO     2U
#define EXT2_FT_REG_FILE  1U
#define EXT2_FT_DIR       2U

/// \brief Superblock feature bits (v6.12 fs/ext2/ext2.h).
#define EXT2_FEAT_COMPAT_EXT_ATTR        0x0008U
#define EXT2_FEAT_COMPAT_RESIZE_INODE    0x0010U
#define EXT2_FEAT_COMPAT_DIR_INDEX       0x0020U
#define EXT2_FEAT_INCOMPAT_FILETYPE      0x0002U
#define EXT2_FEAT_RO_COMPAT_SPARSE_SUPER 0x0001U
#define EXT2_FEAT_RO_COMPAT_LARGE_FILE   0x0002U

/// \brief The only feature bits this driver may mount on.  Linux refuses unknown
/// incompat bits outright and unknown ro_compat bits for a read-write mount,
/// but ignores every compat bit.  Here all three sets are explicit allowlists
/// instead, because "ext2 supports it" does not mean this driver can safely
/// ignore it: a journal (HAS_JOURNAL) or an extent tree (EXTENTS) belongs to a
/// volume that another kernel keeps consistent, and writing past either
/// corrupts it.  What is listed is either honored (FILETYPE, LARGE_FILE) or
/// unused by every path this driver takes: RESIZE_INODE's blocks stay owned by
/// their reserved inode, and attributes are never created nor inherited by a
/// reused inode.  DIR_INDEX is the one caveat: directories are read and
/// written linearly, which is valid for hashed directories too, but growing a
/// directory another kernel has hashed leaves its index stale (e2fsck
/// rebuilds it; no entry is lost).
#define EXT2_COMPAT_SUPP \
    (EXT2_FEAT_COMPAT_EXT_ATTR | EXT2_FEAT_COMPAT_RESIZE_INODE | \
     EXT2_FEAT_COMPAT_DIR_INDEX)
#define EXT2_INCOMPAT_SUPP  (EXT2_FEAT_INCOMPAT_FILETYPE)
#define EXT2_RO_COMPAT_SUPP \
    (EXT2_FEAT_RO_COMPAT_SPARSE_SUPER | EXT2_FEAT_RO_COMPAT_LARGE_FILE)

/// \brief Size of the parent/name buffers every path_split caller declares.  path_split
/// bounds both of its outputs against this, so the two must stay in step.
#define PATH_SPLIT_MAX    256U

typedef struct {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;    ///< \brief block_size = 1024 << s_log_block_size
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
    /// \brief EXT2_DYNAMIC_REV fields:
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    /// \brief (rest ignored)
    uint8_t  _pad[1024 - 104];
} __attribute__((packed)) ext2_super_t;

typedef struct {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint8_t  bg_reserved[12];
} __attribute__((packed)) ext2_bgd_t;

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
    uint32_t i_blocks;   ///< \brief 512-byte blocks
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15]; ///< \brief 12 direct + 1 indirect + 1 dbl + 1 triple
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl; ///< \brief high 32 bits of size for regular files rev>=1
    uint32_t i_faddr;
    union {
        struct {                 ///< \brief Linux layout (v6.12 fs/ext2/ext2.h)
            uint8_t  l_i_frag;
            uint8_t  l_i_fsize;
            uint16_t i_pad1;
            uint16_t l_i_uid_high; ///< \brief high 16 bits of i_uid, rev >= 1
            uint16_t l_i_gid_high; ///< \brief high 16 bits of i_gid, rev >= 1
            uint32_t l_i_reserved2;
        } linux2;
        uint8_t  raw[12];
    } i_osd2;
} __attribute__((packed)) ext2_inode_t;

typedef struct {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed)) ext2_dirent_t;

/// \brief filesystem handle

/// \brief Cache size for filesystem metadata, in pages.  The hot set is small: the
/// first page (superblock, descriptors, a bitmap), an inode-bitmap page and a
/// handful of inode-table pages.  64 leaves room to walk a large directory
/// tree without turning over the pages every operation touches.
#define EXT2_META_PAGES 64u

/// \brief One cached page of the partition: VFS_PAGE_SIZE bytes holding as many
/// filesystem blocks as fit.  It is PMM memory in the direct map, so the
/// device reads and writes it in place; nothing bounces.
typedef struct {
    uint64_t   first_block;   ///< \brief first filesystem block in the page
    uint64_t   phys;          ///< \brief the PMM page, 0 until first used
    uint8_t   *data;          ///< \brief its direct-map address
    uint8_t    dirty;         ///< \brief bit per block: changed here, not yet on disk
    bool       valid;
    uint64_t   used;          ///< \brief LRU stamp
} ext2_meta_t;

/// \brief vfs_sb is deliberately the FIRST member: the driver casts a vfs_sb_t*
/// back to the enclosing ext2_fs_t (fs_of, and the sb ops).
struct ext2_fs {
    vfs_sb_t    vfs_sb;
    vfs_node_t *vfs_root_node;   ///< \brief persistent root; never released
    blkdev_t    *dev;
    uint64_t     part_lba;          ///< \brief partition start in device sectors
    uint32_t     block_size;        ///< \brief bytes
    uint32_t     inodes_per_group;
    uint32_t     blocks_per_group;
    uint32_t     inode_size;
    uint32_t     first_data_block;
    uint64_t     bgd_block;         ///< \brief first block of BGD table
    uint32_t     sb_block;          ///< \brief the block that holds the superblock
    ext2_super_t *sb;               ///< \brief the superblock, inside cached page 0
    ext2_meta_t  meta[EXT2_META_PAGES];
    uint32_t     meta_bpp;          ///< \brief filesystem blocks per cached page
    uint64_t     meta_tick;         ///< \brief LRU clock
    uint8_t     *bounce;            ///< \brief one PMM page, for a directory's new block
};

/// \brief Data blocks -- file contents and directory blocks -- belong to the page
/// cache and go to the device straight from its pages.  The one path that
/// still builds a block by hand, a directory's new block, does it on a bounce
/// page owned by the mount: no call allocates one any more, and the caller is
/// done with it before returning.

static uint64_t dmap_base;

static void *pv(uint64_t phys) {
    return (void *)(uintptr_t)(dmap_base + phys);
}

/// \brief metadata cache
/// Everything on the volume that is not file or directory data -- the
/// superblock, the group descriptors, both bitmaps, the inode table, and the
/// blocks of block pointers -- is read through a small cache of partition
/// pages.  Before this existed each of those reads went to the device: two
/// for every inode touched, at 22 call sites, so every path component, stat,
/// create and write paid for them, and a file past its direct blocks re-read
/// its pointer block for each block of each page.
/// Mutators edit the cached page and mark the block dirty; nothing reaches
/// the device until the operation's single flush (op_flush, below).  That
/// is write-through per operation instead of per field: where allocating one
/// block used to write the bitmap, the descriptor and the superblock in
/// three separate synchronous writes, a whole operation now costs one write
/// per dirty page, with neighbouring blocks of a page in the same write.

/// \brief Read partition page `first` (its first filesystem block) into `e`.  The
/// page is read whole, in one 8-sector command, unless the filesystem ends
/// inside it; then only the blocks that exist are read.
///
/// \param fs Fs.
/// \param e E.
/// \param first First.
/// \return Result of type bool.
static bool meta_fill(ext2_fs_t *fs, ext2_meta_t *e, uint64_t first)
{
    uint32_t spb = fs->block_size / 512;
    if (e->phys == 0) {
        uint64_t p = pmm_alloc_page();
        if (p == PMM_ALLOC_FAILED) return false;
        e->phys = p;
        e->data = pv(p);
    }
    uint64_t lba = fs->part_lba + first * spb;
    uint8_t *data = e->data;
    bool ok;
    /// \brief Before the superblock has been read the block size is unknown: the
    /// first page is simply a page.
    uint32_t secs = fs->meta_bpp != 0 ? spb * fs->meta_bpp : 8;
    if (fs->sb == NULL || first + fs->meta_bpp <= fs->sb->s_blocks_count) {
        ok = blkdev_read(fs->dev, lba, secs, data);
    } else {
        ok = true;
        for (uint32_t i = 0; i < fs->meta_bpp && ok; i++) {
            if (first + i >= fs->sb->s_blocks_count) break;
            ok = blkdev_read(fs->dev, lba + i * spb, spb, data + i * fs->block_size);
        }
    }
    if (!ok) return false;
    e->first_block = first;
    e->dirty = 0;
    e->valid = true;
    return true;
}

/// \brief Write the dirty blocks of one cached page back, each run of neighbouring
/// dirty blocks in a single command.  A block that fails stays dirty, so the
/// next flush tries it again.
///
/// \param fs Fs.
/// \param e E.
/// \return Result of type bool.
static bool meta_flush_page(ext2_fs_t *fs, ext2_meta_t *e)
{
    uint32_t spb = fs->block_size / 512;
    bool ok = true;
    while (e->dirty != 0) {
        uint32_t i = (uint32_t)__builtin_ctz(e->dirty);
        uint32_t run = 0;
        while (run < fs->meta_bpp && (e->dirty & (1u << (i + run))) != 0) run++;
        uint8_t mask = (uint8_t)(((run >= 8) ? 0xffu : (1u << run) - 1u) << i);
        if (!blkdev_write(fs->dev, fs->part_lba + (e->first_block + i) * spb,
                          run * spb, e->data + i * fs->block_size)) {
            ok = false;
            break;
        }
        e->dirty &= (uint8_t)~mask;
    }
    return ok;
}

/// \brief Write every dirty metadata block to the device.
///
/// \param fs Fs.
/// \return Result of type bool.
static bool meta_flush(ext2_fs_t *fs)
{
    bool ok = true;
    for (uint32_t i = 0; i < EXT2_META_PAGES; i++) {
        if (fs->meta[i].valid && fs->meta[i].dirty != 0) {
            ok = meta_flush_page(fs, &fs->meta[i]) && ok;
        }
    }
    return ok;
}

/// \brief The cached page holding filesystem block `bno`, brought in if need be.
/// NULL when the device read fails.  Page 0 is never evicted: fs->sb points
/// into it.
///
/// \param fs Fs.
/// \param bno Bno.
/// \return Result of type uint8_t *.
static uint8_t *meta_page(ext2_fs_t *fs, uint64_t bno)
{
    uint64_t first = bno & ~(uint64_t)(fs->meta_bpp - 1u);
    ext2_meta_t *e = NULL, *victim = NULL;
    for (uint32_t i = 1; i < EXT2_META_PAGES; i++) {
        ext2_meta_t *m = &fs->meta[i];
        if (m->valid && m->first_block == first) { e = m; break; }
        if (victim == NULL || m->used < victim->used) victim = m;
    }
    if (e == NULL) {
        if (first == 0) e = &fs->meta[0];
        else {
            e = victim;
            if (e->valid && e->dirty != 0 && !meta_flush_page(fs, e)) return NULL;
            e->valid = false;
            if (!meta_fill(fs, e, first)) return NULL;
        }
    }
    e->used = ++fs->meta_tick;
    return e->data;
}

/// \brief Address of filesystem block `bno` in the cache, or NULL.
///
/// \param fs Fs.
/// \param bno Bno.
/// \return Result of type uint8_t *.
static uint8_t *meta_block(ext2_fs_t *fs, uint64_t bno)
{
    uint8_t *page = meta_page(fs, bno);
    return page ? page + (bno & (uint64_t)(fs->meta_bpp - 1u)) * fs->block_size : NULL;
}

/// \brief Block `bno` has been changed in the cache: write it back at the next flush.
///
/// \param fs Fs.
/// \param bno Bno.
/// \return No value.
static void meta_dirty(ext2_fs_t *fs, uint64_t bno)
{
    uint64_t first = bno & ~(uint64_t)(fs->meta_bpp - 1u);
    for (uint32_t i = 0; i < EXT2_META_PAGES; i++) {
        ext2_meta_t *e = &fs->meta[i];
        if (e->valid && e->first_block == first) {
            e->dirty |= (uint8_t)(1u << (bno - first));
            return;
        }
    }
}

/// \brief Release the cache.  Nothing is dirty by the time an unmount happens --
/// every operation flushes -- but write back rather than assume.
///
/// \param fs Fs.
/// \return No value.
static void meta_destroy(ext2_fs_t *fs)
{
    (void)meta_flush(fs);
    for (uint32_t i = 0; i < EXT2_META_PAGES; i++) {
        if (fs->meta[i].phys != 0) pmm_free_page(fs->meta[i].phys);
    }
}

/// \brief group descriptors and inodes

/// \brief The block holding group `g`'s descriptor.
///
/// \param fs Fs.
/// \param g G.
/// \return Result of type uint64_t.
static uint64_t bgd_block_of(ext2_fs_t *fs, uint32_t g)
{
    return fs->bgd_block + g / (fs->block_size / sizeof(ext2_bgd_t));
}

/// \brief Group `g`'s descriptor, in the cache.  Callers edit it in place and mark
/// its block dirty.  NULL when it cannot be brought in.
///
/// \param fs Fs.
/// \param g G.
/// \return Result of type ext2_bgd_t *.
static ext2_bgd_t *bgd_at(ext2_fs_t *fs, uint32_t g)
{
    uint8_t *b = meta_block(fs, bgd_block_of(fs, g));
    return b ? (ext2_bgd_t *)(b + (g % (fs->block_size / sizeof(ext2_bgd_t))) *
                                sizeof(ext2_bgd_t))
             : NULL;
}

/// \brief Locate inode `ino`: the inode-table block holding it, and its slot in
/// that block.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param block Block.
/// \param slot Slot index.
/// \return Result of type bool.
static bool inode_slot(ext2_fs_t *fs, uint32_t ino, uint64_t *block,
                       uint32_t *slot)
{
    if (ino == 0 || ino > fs->sb->s_inodes_count) return false;
    uint32_t group = (ino - 1) / fs->inodes_per_group;
    uint32_t index = (ino - 1) % fs->inodes_per_group;

    ext2_bgd_t *bgd = bgd_at(fs, group);
    if (!bgd) return false;
    uint32_t table = bgd->bg_inode_table;   ///< \brief copied: the page may go
    uint32_t inodes_per_block = fs->block_size / fs->inode_size;
    *block = table + index / inodes_per_block;
    *slot = index % inodes_per_block;
    return true;
}

/// \brief Read the inode for inode number `ino` into `out`.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param out Output storage for the result.
/// \return Result of type bool.
static bool read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out)
{
    uint64_t block;
    uint32_t slot;
    if (!inode_slot(fs, ino, &block, &slot)) return false;
    uint8_t *b = meta_block(fs, block);
    if (!b) return false;
    memcpy(out, b + slot * fs->inode_size, sizeof(ext2_inode_t));
    return true;
}

/// \brief Defined below, next to the block-freeing walkers it mirrors.
///
/// \param fs Fs.
/// \param inode Inode to operate on.
/// \return Result of type uint32_t.
static uint32_t count_inode_blocks(ext2_fs_t *fs, const ext2_inode_t *inode);

/// \brief Write helpers

#define EXT2_IMODE_REG  0x8000U
#define EXT2_IMODE_DIR  0x4000U

/// \brief Owner ids are 32 bits wide, split between the inode's low halves and the
/// high halves in osd2.  v6.12 reads and writes both halves unconditionally
/// (fs/ext2/inode.c, short of a `nouid32` mount option).  Reading only the low
/// halves mis-reported every owner at or above 65536, and writing only them
/// turned a chown to such an id into a grant to the wrong user.
///
/// \param inode Inode to operate on.
/// \return Result of type uint32_t.
static uint32_t inode_uid(const ext2_inode_t *inode)
{
    return (uint32_t)inode->i_uid |
           ((uint32_t)inode->i_osd2.linux2.l_i_uid_high << 16);
}

static uint32_t inode_gid(const ext2_inode_t *inode)
{
    return (uint32_t)inode->i_gid |
           ((uint32_t)inode->i_osd2.linux2.l_i_gid_high << 16);
}

static void inode_set_owner(ext2_inode_t *inode, uint32_t uid, uint32_t gid)
{
    inode->i_uid = (uint16_t)(uid & 0xffffU);
    inode->i_gid = (uint16_t)(gid & 0xffffU);
    inode->i_osd2.linux2.l_i_uid_high = (uint16_t)(uid >> 16);
    inode->i_osd2.linux2.l_i_gid_high = (uint16_t)(gid >> 16);
}

/// \brief File size in bytes.  For a regular file i_dir_acl holds the high 32 bits of
/// i_size (v6.12 fs/ext2/ext2.h: `#define i_size_high i_dir_acl`); for every
/// other file type the field is a directory ACL, so it must not be read as
/// size.  The high word is honored on read only: this driver's block mapping
/// stops at the doubly-indirect tree, short of 4 GiB even at 4 KiB blocks, so
/// a size that needs it can only have come from another kernel, and nothing
/// here writes the field except to clear it with the rest of the inode.
///
/// \param inode Inode to operate on.
/// \return Result of type uint64_t.
static uint64_t inode_size_get(const ext2_inode_t *inode)
{
    uint64_t size = inode->i_size;
    if ((inode->i_mode & 0xf000U) == EXT2_IMODE_REG) {
        size |= (uint64_t)inode->i_dir_acl << 32;
    }
    return size;
}

/// \brief Write inode `ino` from `in` back to the inode table; the change reaches
/// the device at the operation's flush.  A NULL `in` zeroes the inode's whole
/// slot instead; see clear_inode.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param in In.
/// \return Result of type bool.
static bool write_inode(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in)
{
    uint64_t block;
    uint32_t slot;
    if (!inode_slot(fs, ino, &block, &slot)) return false;
    uint8_t *b = meta_block(fs, block);
    if (!b) return false;
    uint8_t *at = b + slot * fs->inode_size;
    if (in) memcpy(at, in, sizeof(ext2_inode_t));
    else    memset(at, 0, fs->inode_size);
    meta_dirty(fs, block);
    return true;
}

/// \brief Make inode `ino` read as unused on disk: an all-zero slot, the state mkfs
/// leaves and both Linux and e2fsck accept as deleted (v6.12 fs/ext2/inode.c
/// reads a zero link count with a zero mode as deleted, no deletion time
/// needed).  The whole slot is cleared, not just the 128 bytes this driver
/// interprets, so a reused inode number inherits nothing -- in particular no
/// in-inode extended attributes -- from its predecessor.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \return Result of type bool.
static bool clear_inode(ext2_fs_t *fs, uint32_t ino)
{
    return write_inode(fs, ino, NULL);
}

/// \brief The superblock is edited in place, in the cache (it is fs->sb); this
/// records that it changed.
///
/// \param fs Fs.
/// \return No value.
static void write_super(ext2_fs_t *fs)
{
    meta_dirty(fs, fs->sb_block);
}

/// \brief Allocate a data block.  Returns block number or 0 on failure.
/// The bitmap, the descriptor and the superblock are changed in the cache and
/// go to the device together, at the operation's flush: with 1 KiB blocks all
/// three sit in the first page, which makes one write where allocating a
/// block used to make three.
/// The block is not zeroed.  Every caller initializes what it takes, in full,
/// before anything can read it: the write path writes whole blocks and fills
/// a partially written page with zeros wherever it has no block, and new
/// directory blocks and pointer blocks are zeroed by the code that attaches
/// them.  Zeroing here used to cost a synchronous write per block, for
/// something no reader could ever have seen.
///
/// \param fs Fs.
/// \return block number or 0 on failure.
static uint32_t alloc_block(ext2_fs_t *fs)
{
    uint32_t num_groups = (fs->sb->s_blocks_count +
                           fs->blocks_per_group - 1) / fs->blocks_per_group;

    for (uint32_t g = 0; g < num_groups; g++) {
        ext2_bgd_t *bgd = bgd_at(fs, g);
        if (!bgd || bgd->bg_free_blocks_count == 0) continue;
        uint64_t bitmap = bgd->bg_block_bitmap;   ///< \brief copied: bringing the bitmap in may evict this page
        uint8_t *bmap = meta_block(fs, bitmap);
        if (!bmap) continue;

        /// \brief Bit i of the group's bitmap is block first_data_block + i -- the same
        /// arithmetic the return below uses -- so the last group holds only
        /// s_blocks_count - first_data_block bits in total.  Leaving
        /// first_data_block out let the final bit name one block past the
        /// image.
        uint32_t blocks_in_group = fs->sb->s_blocks_count -
                                   fs->first_data_block -
                                   g * fs->blocks_per_group;
        if (blocks_in_group > fs->blocks_per_group) {
            blocks_in_group = fs->blocks_per_group;
        }

        uint32_t bit = UINT32_MAX;
        for (uint32_t i = 0; i < blocks_in_group; i++) {
            if (!(bmap[i / 8] & (1U << (i % 8)))) { bit = i; break; }
        }
        if (bit == UINT32_MAX) continue;

        bmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
        meta_dirty(fs, bitmap);
        bgd->bg_free_blocks_count--;
        meta_dirty(fs, bgd_block_of(fs, g));
        fs->sb->s_free_blocks_count--;
        write_super(fs);
        return g * fs->blocks_per_group + fs->first_data_block + bit;
    }
    return 0;
}

/// \brief Free a data block.  Changed in the cache, written at the flush: freeing a
/// file's worth of blocks is one write however many there are.
///
/// \param fs Fs.
/// \param block_no Block no.
/// \return No value.
static void free_block(ext2_fs_t *fs, uint32_t block_no)
{
    if (block_no < fs->first_data_block ||
        block_no >= fs->sb->s_blocks_count) return;
    uint32_t idx = block_no - fs->first_data_block;
    uint32_t g   = idx / fs->blocks_per_group;
    uint32_t bit = idx % fs->blocks_per_group;

    ext2_bgd_t *bgd = bgd_at(fs, g);
    if (!bgd) return;
    uint64_t bitmap = bgd->bg_block_bitmap;
    uint8_t *bmap = meta_block(fs, bitmap);
    bgd = bgd_at(fs, g);
    if (!bmap || !bgd) return;

    bmap[bit / 8] &= (uint8_t)~(1U << (bit % 8));
    meta_dirty(fs, bitmap);
    bgd->bg_free_blocks_count++;
    meta_dirty(fs, bgd_block_of(fs, g));
    fs->sb->s_free_blocks_count++;
    write_super(fs);
}

/// \brief Allocate an inode.  Returns inode number (1-based) or 0 on failure.
///
/// \param fs Fs.
/// \return inode number (1-based) or 0 on failure.
static uint32_t alloc_inode(ext2_fs_t *fs)
{
    uint32_t num_groups = (fs->sb->s_inodes_count +
                           fs->inodes_per_group - 1) / fs->inodes_per_group;

    for (uint32_t g = 0; g < num_groups; g++) {
        ext2_bgd_t *bgd = bgd_at(fs, g);
        if (!bgd || bgd->bg_free_inodes_count == 0) continue;
        uint64_t bitmap = bgd->bg_inode_bitmap;
        uint8_t *bmap = meta_block(fs, bitmap);
        bgd = bgd_at(fs, g);
        if (!bmap || !bgd) continue;

        uint32_t bit = UINT32_MAX;
        for (uint32_t i = 0; i < fs->inodes_per_group; i++) {
            if (!(bmap[i / 8] & (1U << (i % 8)))) { bit = i; break; }
        }
        if (bit == UINT32_MAX) continue;

        bmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
        meta_dirty(fs, bitmap);
        bgd->bg_free_inodes_count--;
        meta_dirty(fs, bgd_block_of(fs, g));
        fs->sb->s_free_inodes_count--;
        write_super(fs);

        return g * fs->inodes_per_group + bit + 1;
    }
    return 0;
}

/// \brief Free inode `ino`.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \return No value.
static void free_inode(ext2_fs_t *fs, uint32_t ino)
{
    if (ino < 2 || ino > fs->sb->s_inodes_count) return;
    uint32_t g   = (ino - 1) / fs->inodes_per_group;
    uint32_t bit = (ino - 1) % fs->inodes_per_group;

    ext2_bgd_t *bgd = bgd_at(fs, g);
    if (!bgd) return;
    uint64_t bitmap = bgd->bg_inode_bitmap;
    uint8_t *bmap = meta_block(fs, bitmap);
    bgd = bgd_at(fs, g);
    if (!bmap || !bgd) return;

    bmap[bit / 8] &= (uint8_t)~(1U << (bit % 8));
    meta_dirty(fs, bitmap);
    bgd->bg_free_inodes_count++;
    meta_dirty(fs, bgd_block_of(fs, g));
    fs->sb->s_free_inodes_count++;
    write_super(fs);
}

/// \brief Return an inode that was allocated but never linked: its slot is cleared
/// first, so it does not linger on disk as an allocated-looking file that no
/// directory names.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \return No value.
static void discard_inode(ext2_fs_t *fs, uint32_t ino)
{
    clear_inode(fs, ino);
    free_inode(fs, ino);
}

/// \brief pointer blocks
/// A file's or directory's blocks past the twelfth are named by a block of
/// block numbers, itself named by an inode's i_block[12] or [13].  These are
/// metadata like any other here: read through the cache, written at the
/// flush.  They were the expensive part of every large file -- each block of
/// each page re-read its pointer block from the device.

/// \brief Write block `bno` back now, if its page is dirty.
///
/// \param fs Fs.
/// \param bno Bno.
/// \return Result of type bool.
static bool meta_sync_block(ext2_fs_t *fs, uint64_t bno)
{
    uint64_t first = bno & ~(uint64_t)(fs->meta_bpp - 1u);
    for (uint32_t i = 0; i < EXT2_META_PAGES; i++) {
        ext2_meta_t *e = &fs->meta[i];
        if (e->valid && e->first_block == first) {
            return e->dirty == 0 || meta_flush_page(fs, e);
        }
    }
    return true;
}

/// \brief A brand-new block of block numbers, all zero and already zero on the
/// device.  It is zeroed before anything can name it because a crash must
/// never leave an inode pointing at a pointer block that still holds its
/// previous owner's block numbers.
/// This is also the one place a block starts being read as metadata, and the
/// memset is what makes the cache safe across a block's changes of role.
/// The cache may still hold what a block was last read as through it -- say,
/// the pointer block of a file that has since been deleted -- while the
/// block is handed out again and written as data behind the cache's back.
/// That copy is never consulted: data is only ever read through the page
/// cache, straight from the device, and by the time the block becomes a
/// pointer block once more it is zeroed here, in the cache.  So no block
/// has to be dropped from the cache when it is freed or allocated.
/// Returns 0 when none can be had.
///
/// \param fs Fs.
/// \return 0 when none can be had.
static uint32_t new_pointer_block(ext2_fs_t *fs)
{
    uint32_t nb = alloc_block(fs);
    if (!nb) return 0;
    uint8_t *b = meta_block(fs, nb);
    if (b) {
        memset(b, 0, fs->block_size);
        meta_dirty(fs, nb);
        if (meta_sync_block(fs, nb)) return nb;
    }
    free_block(fs, nb);
    return 0;
}

/// \brief The block that pointer `idx` of pointer block `ind_bno` names.  With
/// `create`, an empty pointer is filled: with a data block or, when `pointer`
/// is set, with a new pointer block.  Returns the block number, 0 for a hole,
/// or UINT32_MAX when a block was wanted and could not be had.
///
/// \param fs Fs.
/// \param ind_bno Ind bno.
/// \param idx Index of the element.
/// \param create Create.
/// \param pointer Pointer.
/// \return the block number, 0 for a hole, or UINT32_MAX when a block was wanted and could not be had.
static uint32_t pointer_get(ext2_fs_t *fs, uint32_t ind_bno, uint32_t idx,
                            bool create, bool pointer)
{
    uint32_t *ind = (uint32_t *)meta_block(fs, ind_bno);
    if (!ind) return UINT32_MAX;
    uint32_t bno = ind[idx];
    if (bno != 0 || !create) return bno;

    bno = pointer ? new_pointer_block(fs) : alloc_block(fs);
    if (!bno) return UINT32_MAX;
    ind[idx] = bno;
    meta_dirty(fs, ind_bno);
    return bno;
}

/// \brief Filesystem handle helpers

/// \brief vfs_sb is the first member of ext2_fs, so the containing filesystem is
/// reachable from the superblock pointer alone.
///
/// \param n N.
/// \return Result of type ext2_fs_t *.
static ext2_fs_t *fs_of(vfs_node_t *n) { return (ext2_fs_t *)n->sb; }

/// \brief Directory block layout
/// Directories may span more than the twelve direct blocks.  These three
/// helpers are the only code that knows how a directory's blocks are laid out;
/// every walker below iterates by index through them instead of reaching into
/// i_block[] directly.  Reaching in directly is what capped a directory at 12
/// blocks -- about 12 KiB, or roughly 300-500 entries.  Past that limit
/// dir_add_entry freed the block it had just allocated and returned false, and
/// lookup and listing could not see anything beyond the twelfth block, so files
/// appeared to be created and then were simply invisible.
///
/// \param fs Fs.
/// \param dir Directory to operate on.
/// \return Result of type uint32_t.

static uint32_t dir_block_count(ext2_fs_t *fs, const ext2_inode_t *dir)
{
    uint32_t n = 0;
    for (int b = 0; b < 12; b++) {
        if (!dir->i_block[b]) return n;
        n++;
    }
    if (!dir->i_block[12]) return n;

    uint32_t *ind = (uint32_t *)meta_block(fs, dir->i_block[12]);
    if (!ind) return n;
    for (uint32_t i = 0; i < fs->block_size / 4; i++) {
        if (!ind[i]) break;
        n++;
    }
    return n;
}

/// \brief Physical block behind the idx'th block of a directory, or 0 if absent.
///
/// \param fs Fs.
/// \param dir Directory to operate on.
/// \param idx Index of the element.
/// \return Result of type uint32_t.
static uint32_t dir_block_at(ext2_fs_t *fs, const ext2_inode_t *dir, uint32_t idx)
{
    if (idx < 12) return dir->i_block[idx];

    uint32_t i = idx - 12U;
    if (i >= fs->block_size / 4 || !dir->i_block[12]) return 0;
    uint32_t *ind = (uint32_t *)meta_block(fs, dir->i_block[12]);
    return ind ? ind[i] : 0;
}

/// \brief Attach `bno` as the directory's next block, allocating the pointer block
/// on the transition past the twelfth.  Does not write the inode; the caller
/// does.  Returns 0, -VFS_ENOSPC when a block is needed and none is left, or
/// -VFS_EIO on a device or cache failure.
///
/// \param fs Fs.
/// \param dir Directory to operate on.
/// \param bno Bno.
/// \return 0, -VFS_ENOSPC when a block is needed and none is left, or -VFS_EIO on a device or cache failure.
static int dir_block_append(ext2_fs_t *fs, ext2_inode_t *dir, uint32_t bno)
{
    for (int b = 0; b < 12; b++) {
        if (dir->i_block[b] == 0) {
            dir->i_block[b] = bno;
            return 0;
        }
    }

    if (dir->i_block[12] == 0) {
        uint32_t ind_bno = new_pointer_block(fs);
        if (!ind_bno) return -VFS_ENOSPC;
        dir->i_block[12] = ind_bno;
    }
    uint32_t ind_bno = dir->i_block[12];
    uint32_t *ind = (uint32_t *)meta_block(fs, ind_bno);
    if (!ind) return -VFS_EIO;

    for (uint32_t i = 0; i < fs->block_size / 4; i++) {
        if (ind[i] == 0) {
            ind[i] = bno;
            meta_dirty(fs, ind_bno);
            return 0;
        }
    }
    /// \brief The singly-indirect block is as far as this driver grows a directory:
    /// full means too big, not broken.
    return -VFS_EFBIG;
}

/// \brief Validate an on-disk directory entry at p within a block ending at end.
/// Guards against a corrupt or hostile filesystem: the 8-byte header must fit,
/// rec_len must be large enough to hold the (4-byte aligned) name, and must not
/// advance p past the end of the block.  Returns false for an invalid or
/// terminating entry, which callers treat as end-of-block.
///
/// \param p P.
/// \param end End.
/// \return false for an invalid or terminating entry, which callers treat as end-of-block.
static bool dirent_valid(const uint8_t *p, const uint8_t *end)
{
    if (p > end || (uint64_t)(end - p) < 8U) return false;
    const ext2_dirent_t *de = (const ext2_dirent_t *)p;
    uint32_t min_len = (uint32_t)(8U + (((uint32_t)de->name_len + 3U) & ~3U));
    if (de->rec_len < min_len) return false;
    if ((uint64_t)de->rec_len > (uint64_t)(end - p)) return false;
    return true;
}

/// \brief Add a directory entry to dir_ino.  Returns 0, -VFS_ENOSPC when the entry
/// needs a new directory block and the filesystem has none left, or -VFS_EIO
/// on a device error.
/// Existing blocks are reached through the directory's own page cache and
/// edited in place there, so the write-back leaves nothing stale behind and
/// no copy has to be dropped afterwards.  Reading each block raw and then
/// invalidating the cache, as before, cost a device read per entry.
///
/// \param dir_node Dir node.
/// \param name Name to look up or assign.
/// \param child_ino Child ino.
/// \param ftype Ftype.
/// \return 0, -VFS_ENOSPC when the entry needs a new directory block and the filesystem has none left, or -VFS_EIO on a device error.
static int dir_add_entry(vfs_node_t *dir_node,
                         const char *name, uint32_t child_ino, uint8_t ftype)
{
    ext2_fs_t *fs = fs_of(dir_node);
    uint8_t  name_len = (uint8_t)strlen(name);
    uint32_t needed   = (uint32_t)(8 + ((name_len + 3) & ~3U));

    ext2_inode_t dir_inode;
    if (!read_inode(fs, dir_node->ino, &dir_inode)) return -VFS_EIO;

    /// \brief Search existing blocks for slack space.
    uint32_t nblocks = dir_block_count(fs, &dir_inode);
    for (uint32_t b = 0; b < nblocks; b++) {
        if (dir_block_at(fs, &dir_inode, b) == 0) break;
        uint8_t *data = dir_block_data(dir_node, b);
        if (!data) continue;

        uint8_t *p = data;
        uint8_t *end = data + fs->block_size;
        while (p < end) {
            ext2_dirent_t *de = (ext2_dirent_t *)p;
            if (!dirent_valid(p, end)) break;
            uint32_t actual = (uint32_t)(8 + ((de->name_len + 3) & ~3U));
            if (de->inode == 0 && de->rec_len >= needed) {
                /// \brief Reuse a deleted slot.
                de->inode     = child_ino;
                de->name_len  = name_len;
                de->file_type = ftype;
                memcpy(de->name, name, name_len);
                return dir_block_dirty(dir_node, b);
            }
            /// \brief Check if last entry has enough slack.
            uint8_t *next = p + de->rec_len;
            if (next >= end && de->inode != 0) {
                uint32_t slack = de->rec_len - actual;
                if (slack >= needed) {
                    /// \brief Shrink current, append new entry.
                    de->rec_len = (uint16_t)actual;
                    ext2_dirent_t *ne = (ext2_dirent_t *)(p + actual);
                    ne->inode     = child_ino;
                    ne->rec_len   = (uint16_t)slack;
                    ne->name_len  = name_len;
                    ne->file_type = ftype;
                    memcpy(ne->name, name, name_len);
                    return dir_block_dirty(dir_node, b);
                }
            }
            p += de->rec_len;
        }
    }

    /// \brief Need a new block for the directory.  It is written whole, straight
    /// from the bounce page, so whatever the block held before is gone
    /// whatever the allocator did to it.
    uint32_t new_bno = alloc_block(fs);
    if (!new_bno) return -VFS_ENOSPC;

    uint8_t *blk = fs->bounce;
    memset(blk, 0, fs->block_size);
    ext2_dirent_t *ne = (ext2_dirent_t *)blk;
    ne->inode     = child_ino;
    ne->rec_len   = (uint16_t)fs->block_size;
    ne->name_len  = name_len;
    ne->file_type = ftype;
    memcpy(ne->name, name, name_len);
    uint32_t secs = fs->block_size / 512;
    if (!blkdev_write(fs->dev, fs->part_lba + (uint64_t)new_bno * secs,
                      secs, blk)) {
        free_block(fs, new_bno);
        return -VFS_EIO;
    }

    /// \brief Attach it to the directory inode.  dir_block_append grows into the
    /// pointer block once the twelve direct slots are used.
    int r = dir_block_append(fs, &dir_inode, new_bno);
    if (r) { free_block(fs, new_bno); return r; }
    dir_inode.i_size += fs->block_size;
    /// \brief Recomputed rather than incremented: appending may also have allocated
    /// the pointer block, which counts toward i_blocks too.
    dir_inode.i_blocks = count_inode_blocks(fs, &dir_inode) *
                         (fs->block_size / 512);
    if (!write_inode(fs, dir_node->ino, &dir_inode)) return -VFS_EIO;
    dir_node->size = inode_size_get(&dir_inode);
    /// \brief A block the directory did not have before: no cached page should
    /// describe it, but drop them rather than rely on that.
    vfs_mapping_invalidate(dir_node);
    return 0;
}

/// \brief True if `dir_node` holds nothing but "." and "..".  Used by node_rmdir,
/// which must refuse a populated directory rather than orphan its contents.
///
/// \param dir_node Dir node.
/// \return True if `dir_node` holds nothing but "." and "..".
static bool dir_is_empty(vfs_node_t *dir_node)
{
    ext2_fs_t *fs = fs_of(dir_node);
    ext2_inode_t dir_inode;
    if (!read_inode(fs, dir_node->ino, &dir_inode)) return false;

    bool empty = true;
    uint32_t nblocks = dir_block_count(fs, &dir_inode);
    for (uint32_t b = 0; b < nblocks && empty; b++) {
        uint8_t *data = dir_block_data(dir_node, b);
        if (!data) break;

        uint8_t *p = data, *end = data + fs->block_size;
        while (p < end) {
            ext2_dirent_t *de = (ext2_dirent_t *)p;
            if (!dirent_valid(p, end)) break;
            if (de->inode != 0) {
                bool dot    = (de->name_len == 1 && de->name[0] == '.');
                bool dotdot = (de->name_len == 2 && de->name[0] == '.' &&
                               de->name[1] == '.');
                if (!dot && !dotdot) { empty = false; break; }
            }
            p += de->rec_len;
        }
    }
    return empty;
}

/// \brief Remove a directory entry by name: marks its slot free (inode 0).
///
/// \param dir_node Dir node.
/// \param name Name to look up or assign.
/// \return Result of type bool.
static bool dir_remove_entry(vfs_node_t *dir_node, const char *name)
{
    ext2_fs_t *fs = fs_of(dir_node);
    uint8_t   name_len = (uint8_t)strlen(name);
    ext2_inode_t dir_inode;
    if (!read_inode(fs, dir_node->ino, &dir_inode)) return false;

    uint32_t nblocks = dir_block_count(fs, &dir_inode);
    for (uint32_t b = 0; b < nblocks; b++) {
        if (dir_block_at(fs, &dir_inode, b) == 0) break;
        uint8_t *data = dir_block_data(dir_node, b);
        if (!data) continue;

        uint8_t *p = data, *end = data + fs->block_size;
        while (p < end) {
            ext2_dirent_t *de = (ext2_dirent_t *)p;
            if (!dirent_valid(p, end)) break;
            if (de->inode != 0 && de->name_len == name_len &&
                memcmp(de->name, name, name_len) == 0) {
                de->inode = 0;
                return dir_block_dirty(dir_node, b) == 0;
            }
            p += de->rec_len;
        }
    }
    return false;
}

/// \brief Public API
///
/// \param dev Device handle.
/// \param part_offset_lba Part offset lba.
/// \return Result of type ext2_fs_t *.

static ext2_fs_t *ext2_mount(blkdev_t *dev, uint64_t part_offset_lba)
{
    dmap_base = vmm_direct_map_base();

    ext2_fs_t *fs = kmalloc(sizeof(ext2_fs_t));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(*fs));          ///< \brief zeroes vfs_sb incl. node cache
    fs->dev      = dev;
    fs->part_lba = part_offset_lba;

    /// \brief The first page of the partition holds the superblock at byte 1024
    /// whatever the block size, so it is read before the block size is known.
    /// With 1 KiB blocks the group descriptor and the block bitmap sit in the
    /// same page, so the mount brings them in for free.  The page is never
    /// evicted: fs->sb points into it.
    if (!meta_fill(fs, &fs->meta[0], 0)) { kfree(fs); return NULL; }
    fs->meta[0].used = ++fs->meta_tick;
    ext2_super_t *sb = (ext2_super_t *)(fs->meta[0].data + 1024);

    if (sb->s_magic != EXT2_SUPER_MAGIC) goto fail;

    /// \brief A volume carrying a feature this driver does not know is refused before
    /// a single block of it is written: ext4 shares the 0xEF53 magic, and
    /// writing an extents volume through classic block pointers destroys it
    /// (audit P19).  Checked whatever the revision level says, as Linux does,
    /// because feature flags were backported to revision-0 images.
    uint32_t unsupported = (sb->s_feature_compat & ~EXT2_COMPAT_SUPP) |
                           (sb->s_feature_incompat & ~EXT2_INCOMPAT_SUPP) |
                           (sb->s_feature_ro_compat & ~EXT2_RO_COMPAT_SUPP);
    if (unsupported) {
        serial_write("ext2: refusing volume with unsupported features ");
        serial_write_hex(unsupported);
        serial_write("\n");
        goto fail;
    }

    /// \brief A block is never larger than a page: the metadata cache holds whole
    /// pages of them, and the bounce page is one page.  Reject anything
    /// outside the supported 1024..4096 range (the rest of the driver also
    /// assumes 1024-byte blocks). s_log_block_size is clamped so the shift
    /// cannot overflow.
    if (sb->s_log_block_size > 2U) goto fail;   ///< \brief >4096-byte blocks
    uint32_t block_size = 1024U << sb->s_log_block_size;

    /// \brief Geometry the rest of the driver divides by or indexes with.  A zero
    /// per-group count or inode size would otherwise fault the kernel on the
    /// first inode or block it looks up; an inode larger than a block or not a
    /// power of two mis-places every entry of the inode table.
    uint32_t inode_size = (sb->s_rev_level >= 1) ? sb->s_inode_size : 128U;
    if (sb->s_blocks_per_group == 0 || sb->s_inodes_per_group == 0 ||
        inode_size < sizeof(ext2_inode_t) || inode_size > block_size ||
        (inode_size & (inode_size - 1U)) != 0U) {
        goto fail;
    }

    fs->block_size       = block_size;
    fs->inodes_per_group = sb->s_inodes_per_group;
    fs->blocks_per_group = sb->s_blocks_per_group;
    fs->inode_size       = inode_size;
    fs->first_data_block = sb->s_first_data_block;
    fs->bgd_block        = (block_size == 1024) ? 2U : 1U;
    fs->sb_block         = 1024U / block_size;
    fs->meta_bpp         = VFS_PAGE_SIZE / block_size;
    fs->sb               = sb;

    uint64_t bounce = pmm_alloc_page();
    if (bounce == PMM_ALLOC_FAILED) goto fail;
    fs->bounce = pv(bounce);
    return fs;

fail:
    meta_destroy(fs);
    kfree(fs);
    return NULL;
}

static void ext2_unmount(ext2_fs_t *fs)
{
    if (!fs) return;
    meta_destroy(fs);
    if (fs->bounce) {
        pmm_free_page((uint64_t)((uintptr_t)fs->bounce - dmap_base));
    }
    kfree(fs);
}

/// \brief Walk a directory block to find `name` (length `name_len`).
/// Returns inode number or 0 if not found.
///
/// \param block Block.
/// \param block_size Block size.
/// \param name Name to look up or assign.
/// \param name_len Name len.
/// \return inode number or 0 if not found.
static uint32_t dir_find_in_block(const uint8_t *block, uint32_t block_size,
                                  const char *name, uint8_t name_len)
{
    const uint8_t *p   = block;
    const uint8_t *end = block + block_size;
    while (p < end) {
        const ext2_dirent_t *de = (const ext2_dirent_t *)p;
        if (!dirent_valid(p, end)) break;
        if (de->inode != 0 && de->name_len == name_len &&
            memcmp(de->name, name, name_len) == 0) {
            return de->inode;
        }
        p += de->rec_len;
    }
    return 0;
}

/// \brief Search directory `dir` for `name` (length `len`), one level only, with the
/// directory's data served from its page cache.  Returns the inode number,
/// or 0 if absent.
///
/// \param dir Directory to operate on.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return the inode number, or 0 if absent.
static uint32_t dir_search(vfs_node_t *dir, const char *name, uint8_t len)
{
    ext2_fs_t *fs = fs_of(dir);
    ext2_inode_t ino;
    if (!read_inode(fs, dir->ino, &ino)) return 0;

    uint32_t nblocks = dir_block_count(fs, &ino);
    for (uint32_t b = 0; b < nblocks; ++b) {
        uint8_t *data = dir_block_data(dir, b);
        if (!data) return 0;
        uint32_t found = dir_find_in_block(data, fs->block_size, name, len);
        if (found) return found;
    }
    return 0;
}

static uint32_t list_dir_block(const uint8_t *block, uint32_t block_size,
                                char *buf, uint32_t bufsz, uint32_t written,
                                uint32_t flags)
{
    const uint8_t *p   = block;
    const uint8_t *end = block + block_size;
    while (p < end) {
        const ext2_dirent_t *de = (const ext2_dirent_t *)p;
        if (!dirent_valid(p, end)) break;
        if (de->inode != 0 && de->name_len > 0) {
            bool is_dot = (de->name_len == 1 && de->name[0] == '.');
            bool is_dotdot = (de->name_len == 2 &&
                              de->name[0] == '.' && de->name[1] == '.');
            if ((is_dot || is_dotdot) && !(flags & 1u)) {
                p += de->rec_len;
                continue;
            }
            uint8_t nlen = de->name_len;
            if (written + nlen + 1 < bufsz) {
                memcpy(buf + written, de->name, nlen);
                written += nlen;
                buf[written++] = '\n';
            }
        }
        p += de->rec_len;
    }
    return written;
}

static uint32_t ext2_list_dir(vfs_node_t *dir,
                       char *buf, uint32_t bufsz, uint32_t flags)
{
    ext2_fs_t *fs = fs_of(dir);
    if (!buf || bufsz == 0) return 0;
    ext2_inode_t inode;
    if (!read_inode(fs, dir->ino, &inode)) return 0;

    uint32_t written = 0;
    uint32_t nblocks = dir_block_count(fs, &inode);
    for (uint32_t b = 0; b < nblocks; ++b) {
        uint8_t *data = dir_block_data(dir, b);
        if (!data) break;
        written = list_dir_block(data, fs->block_size, buf, bufsz, written, flags);
    }
    if (written < bufsz) buf[written] = '\0';
    return written;
}

/// \brief Block mapping and the page cache

/// \brief Map `file_blk` of the inode to a device block.  With `create`, missing
/// blocks (and the pointer blocks naming them) are allocated and the caller's
/// inode copy is mutated; the caller persists it.  Without `create`, a hole
/// reports dev block 0.  Triply-indirect blocks are not supported: reads see
/// zeros, writes fail.  This is the single walk both the read and the write
/// path use, and all of it but the allocation is cache: bringing in a page of
/// a large file used to re-read its pointer block from the device for each
/// block of the page.
///
/// \param m M.
/// \param inode_v Inode v.
/// \param file_blk File blk.
/// \param out Output storage for the result.
/// \param create Create.
/// \return Result of type bool.
static bool ext2_get_block(vfs_mapping_t *m, void *inode_v,
                           uint32_t file_blk, uint32_t *out, bool create)
{
    ext2_fs_t *fs = (ext2_fs_t *)m->node->sb;
    ext2_inode_t *inode = (ext2_inode_t *)inode_v;
    uint32_t ptrs = fs->block_size / 4;

    if (file_blk < 12) {
        uint32_t bno = inode->i_block[file_blk];
        if (bno == 0 && create) {
            bno = alloc_block(fs);
            if (!bno) return false;
            inode->i_block[file_blk] = bno;
        }
        *out = bno;
        return true;
    }

    /// \brief Singly indirect: one pointer block names the next `ptrs` blocks.
    if (file_blk < 12 + ptrs) {
        if (inode->i_block[12] == 0) {
            if (!create) { *out = 0; return true; }
            uint32_t nb = new_pointer_block(fs);
            if (!nb) return false;
            inode->i_block[12] = nb;
        }
        uint32_t bno = pointer_get(fs, inode->i_block[12], file_blk - 12,
                                   create, false);
        if (bno == UINT32_MAX) return false;
        *out = bno;
        return true;
    }

    /// \brief Doubly indirect: each entry of i_block[13] names a pointer block that
    /// in turn names `ptrs` blocks.
    if (file_blk < 12 + ptrs + ptrs * ptrs) {
        uint32_t dbl_idx = file_blk - 12 - ptrs;
        if (inode->i_block[13] == 0) {
            if (!create) { *out = 0; return true; }
            uint32_t nb = new_pointer_block(fs);
            if (!nb) return false;
            inode->i_block[13] = nb;
        }
        uint32_t l1_bno = pointer_get(fs, inode->i_block[13], dbl_idx / ptrs,
                                      create, true);
        if (l1_bno == UINT32_MAX) return false;
        if (l1_bno == 0) { *out = 0; return true; }
        uint32_t bno = pointer_get(fs, l1_bno, dbl_idx % ptrs, create, false);
        if (bno == UINT32_MAX) return false;
        *out = bno;
        return true;
    }

    /// \brief Triply-indirect: reads see a hole, writes stop here (short write).
    if (create) return false;
    *out = 0;
    return true;
}

static uint32_t count_inode_blocks(ext2_fs_t *fs, const ext2_inode_t *inode);

static int ext2_readpage(vfs_mapping_t *m, vfs_page_t *page)
{
    ext2_fs_t *fs = (ext2_fs_t *)m->node->sb;
    ext2_inode_t inode;
    if (!read_inode(fs, m->node->ino, &inode)) return -VFS_EIO;
    return block_read_full_page(m, page, &inode, ext2_get_block);
}

/// \brief Write the page's dirty range back, allocating blocks as needed, and leave
/// the inode describing exactly what the write put on disk.  On failure the
/// page's dirty_to reports how much of the span was persisted, so the caller
/// can return an honest short count.
///
/// \param m M.
/// \param page Page descriptor.
/// \return an honest short count.
static int ext2_writepage(vfs_mapping_t *m, vfs_page_t *page)
{
    ext2_fs_t *fs = (ext2_fs_t *)m->node->sb;
    uint32_t ino = m->node->ino;
    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return -VFS_EIO;

    uint32_t bs = fs->block_size;
    uint32_t secs = bs / 512u;
    uint32_t ptrs = bs / 4u;
    uint32_t free_before = fs->sb->s_free_blocks_count;

    /// \brief End, relative to the page, of the last block written to the device.
    uint32_t written_end = 0;
    int err = 0;
    for (uint32_t off = 0; off < VFS_PAGE_SIZE && err == 0; off += bs) {
        /// \brief Only the dirtied spans allocate blocks or hit the device.
        if (off + bs <= page->dirty_from || off >= page->dirty_to) continue;

        /// \brief Past the doubly-indirect tree this driver maps nothing at all
        /// (ext2_get_block reads such a file as a hole): a file-size limit,
        /// not a full disk.
        uint32_t file_blk = (uint32_t)(page->index * (VFS_PAGE_SIZE / bs)) +
                            off / bs;
        if (file_blk >= 12u + ptrs + ptrs * ptrs) { err = -VFS_EFBIG; break; }

        uint32_t bno = 0;
        if (!ext2_get_block(m, &inode, file_blk, &bno, true)) {
            err = -VFS_ENOSPC;
            break;
        }
        if (bno == 0) { err = -VFS_ENOSPC; break; }
        if (!blkdev_write(fs->dev, fs->part_lba + (uint64_t)bno * secs,
                          secs, page->addr + off)) {
            err = -VFS_EIO;
            break;
        }
        written_end = off + bs;
    }

    /// \brief The file now holds this page up to the end of the last block really
    /// written, and never beyond the span it was asked to persist.  A write
    /// whose very first block failed grows it by nothing, however far into the
    /// file the page sits: a sparse write that failed must not leave a hole
    /// behind.
    uint64_t page_start = (uint64_t)page->index << VFS_PAGE_SHIFT;
    uint64_t size = inode_size_get(&inode);
    uint32_t span = page->dirty_to;
    if (err != 0 && written_end < span) span = written_end;
    uint64_t new_size = page_start + span;
    if (err != 0 && written_end == 0) new_size = size;

    /// \brief Persist whenever the write changed the inode.  i_blocks is recomputed
    /// rather than incremented: allocation may have added indirect blocks, and
    /// blocks claimed inside a hole change it without moving the size at all.
    /// Persisting on failure too is what keeps the blocks a part-full write did
    /// allocate referenced instead of leaked.
    if (new_size > size || fs->sb->s_free_blocks_count != free_before) {
        if (new_size > size) inode.i_size = (uint32_t)new_size;
        inode.i_blocks = count_inode_blocks(fs, &inode) * secs;
        if (!write_inode(fs, ino, &inode)) {
            if (err == 0) err = -VFS_EIO;
            /// \brief The blocks reached the device, but nothing on disk counts them
            /// as part of the file beyond its previous size.
            if (size > page_start && size - page_start < span) {
                span = (uint32_t)(size - page_start);
            } else if (size <= page_start) {
                span = 0;
            }
        }
    }
    page->dirty_to = span;
    return err;
}

static const vfs_as_ops_t ext2_a_ops = {
    .readpage  = ext2_readpage,
    .writepage = ext2_writepage,
};

/// \brief Count every filesystem block this inode owns: data blocks plus the pointer
/// blocks that name them.  i_blocks is in 512-byte units and must include
/// metadata, which is what e2fsck checks it against.
/// The old calculation counted *pointer slots in the inode* -- twelve direct
/// plus one indirect, one doubly-indirect, so at most 14 -- which is right
/// only for a file that fits in the direct blocks.  Anything larger was wrong
/// by orders of magnitude (a 1 MiB file with 1 KiB blocks reported 14 blocks
/// instead of ~1028), and e2fsck flags every such inode.
///
/// \param fs Fs.
/// \param inode Inode to operate on.
/// \return Result of type uint32_t.
static uint32_t count_inode_blocks(ext2_fs_t *fs, const ext2_inode_t *inode)
{
    uint32_t ptrs = fs->block_size / 4;
    uint32_t n = 0;

    for (int b = 0; b < 12; b++) {
        if (inode->i_block[b]) n++;
    }

    if (inode->i_block[12]) {
        n++;                                  ///< \brief the pointer block itself
        uint32_t *ind = (uint32_t *)meta_block(fs, inode->i_block[12]);
        if (ind) {
            for (uint32_t i = 0; i < ptrs; i++) {
                if (ind[i]) n++;
            }
        }
    }

    if (inode->i_block[13]) {
        n++;                                  ///< \brief the first-level block
        for (uint32_t i = 0; i < ptrs; i++) {
            /// \brief Taken afresh each round.  A large file has more pointer blocks
            /// than the cache holds pages, so the outer one can be evicted
            /// while an inner one is being read.
            uint32_t *dbl = (uint32_t *)meta_block(fs, inode->i_block[13]);
            if (!dbl) break;
            uint32_t ibno = dbl[i];
            if (!ibno) continue;
            n++;                              ///< \brief a second-level block
            uint32_t *ind = (uint32_t *)meta_block(fs, ibno);
            if (ind) {
                for (uint32_t j = 0; j < ptrs; j++) {
                    if (ind[j]) n++;
                }
            }
        }
    }

    return n;
}

/// \brief Free every block a pointer block points at, then the block itself.
///
/// \param fs Fs.
/// \param indir_bno Indir bno.
/// \return No value.
static void free_indirect(ext2_fs_t *fs, uint32_t indir_bno)
{
    if (!indir_bno) return;
    uint32_t ptrs = fs->block_size / 4;
    for (uint32_t i = 0; i < ptrs; i++) {
        /// \brief Taken afresh each round: a large file has more pointer blocks
        /// than the cache holds pages, so this one can be evicted while a
        /// block it names is being freed.
        uint32_t *indir = (uint32_t *)meta_block(fs, indir_bno);
        if (!indir) break;
        uint32_t bno = indir[i];
        if (bno) free_block(fs, bno);
    }
    free_block(fs, indir_bno);
}

/// \brief Release every data block owned by `inode` and zero its block pointers.
/// Outer pointers are taken afresh each round here too, for the same reason
/// as in count_inode_blocks.
/// Covers the 12 direct blocks, the singly-indirect block, and the
/// doubly-indirect tree.  The doubly-indirect case used to be skipped by both
/// truncate and unlink even though the write path allocates it, so every file
/// over ~268 KiB leaked its blocks permanently.  Triple-indirect is not
/// supported by the write path either, so there is nothing to free at
/// i_block[14].  The bitmap is touched once per block and written once, at
/// the flush.
///
/// \param fs Fs.
/// \param inode Inode to operate on.
/// \return No value.
static void free_inode_blocks(ext2_fs_t *fs, ext2_inode_t *inode)
{
    for (int b = 0; b < 12; b++) {
        if (inode->i_block[b]) {
            free_block(fs, inode->i_block[b]);
            inode->i_block[b] = 0;
        }
    }

    free_indirect(fs, inode->i_block[12]);
    inode->i_block[12] = 0;

    if (inode->i_block[13]) {
        uint32_t ptrs = fs->block_size / 4;
        for (uint32_t i = 0; i < ptrs; i++) {
            uint32_t *dbl = (uint32_t *)meta_block(fs, inode->i_block[13]);
            if (!dbl) break;
            free_indirect(fs, dbl[i]);
        }
        free_block(fs, inode->i_block[13]);
        inode->i_block[13] = 0;
    }
}

static bool ext2_truncate(ext2_fs_t *fs, uint32_t ino)
{
    if (!fs || ino < 2) return false;
    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return false;

    free_inode_blocks(fs, &inode);
    inode.i_size   = 0;
    /// \brief A regular file's size-high word goes with the rest of its size
    /// (inode_size_get); anything that small has none.
    if ((inode.i_mode & 0xf000U) == EXT2_IMODE_REG) inode.i_dir_acl = 0;
    inode.i_blocks = 0;
    return write_inode(fs, ino, &inode);
}

/// \brief VFS adapter
/// The bridge between the generic core and the on-disk code above.  Nodes are
/// served through the superblock's inode cache (vfs_node_iget), so one inode
/// has one node with coherent cached attributes, size, and page-cache state.
/// Data blocks flow through the page cache (ext2_a_ops), and directory
/// entries are edited in the directory's own cached pages and written back
/// in place.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param out Output storage for the result.
/// \return Result of type bool.

static bool ext2_stat_full(ext2_fs_t *fs, uint32_t ino, vfs_stat_t *out)
{
    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return false;
    out->mode  = inode.i_mode;
    out->nlink = inode.i_links_count;
    out->uid   = inode_uid(&inode);
    out->gid   = inode_gid(&inode);
    /// \brief The stat ABI carries 32 bits of size; a larger file is reported by its
    /// low word here and at full width through the node (inode_size_get).
    out->size  = inode.i_size;
    out->mtime = inode.i_mtime;
    return true;
}

static const vfs_node_ops_t ext2_node_ops;
static const vfs_sb_ops_t   ext2_sb_ops;

/// \brief super_operations: alloc_node.  One node per inode, mapping attached.
///
/// \param sb Sb.
/// \param ino Inode number.
/// \return Result of type vfs_node_t *.
static vfs_node_t *ext2_alloc_node(vfs_sb_t *sb, uint32_t ino)
{
    ext2_fs_t *fs = (ext2_fs_t *)sb;
    ext2_inode_t raw;
    if (!read_inode(fs, ino, &raw)) return NULL;

    vfs_node_t *n = kmalloc(sizeof(*n));
    if (!n) return NULL;
    vfs_mapping_t *m = kmalloc(sizeof(*m));
    if (!m) { kfree(n); return NULL; }
    memset(m, 0, sizeof(*m));
    m->node          = n;
    m->a_ops         = &ext2_a_ops;
    m->fs_block_size = fs->block_size;

    n->ops        = &ext2_node_ops;
    n->sb         = sb;
    n->ino        = ino;
    n->ref        = 1;             ///< \brief the caller's reference
    n->mode       = raw.i_mode;
    n->uid        = inode_uid(&raw);
    n->gid        = inode_gid(&raw);
    n->size       = inode_size_get(&raw);
    n->dead       = false;
    n->mapping    = m;
    n->mmap_vmas  = NULL;
    n->hnext_cache = NULL;
    return n;
}

/// \brief super_operations: destroy_node.  Pages were already released by the core.
///
/// \param n N.
/// \return No value.
static void ext2_destroy_node(vfs_node_t *n)
{
    kfree(n->mapping);
    kfree(n);
}

/// \brief super_operations: statfs.
///
/// \param sb Sb.
/// \param total_bytes Total bytes.
/// \param free_bytes Free bytes.
/// \return No value.
static void ext2_sb_statfs(vfs_sb_t *sb, uint64_t *total_bytes,
                           uint64_t *free_bytes)
{
    ext2_fs_t *fs = (ext2_fs_t *)sb;
    *total_bytes = (uint64_t)fs->sb->s_blocks_count * fs->block_size;
    *free_bytes  = (uint64_t)fs->sb->s_free_blocks_count * fs->block_size;
}

/// \brief Copy a length-bounded walk name into a NUL-terminated buffer for the
/// dirent helpers, which still speak C strings.  A uint8_t length can never
/// exceed the 256-byte buffers every caller uses.
///
/// \param dst Destination buffer.
/// \param src Source buffer.
/// \param len Length in bytes.
/// \return No value.
static void name_copy(char *dst, const char *src, uint8_t len)
{
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/// \brief Release an inode whose last link is gone: retire its cached node (dropping
/// its pages) before the blocks are freed so no stale copy outlives the inode,
/// free its blocks, and return both to their pools.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param inode Inode to operate on.
/// \return No value.
static void release_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode)
{
    vfs_node_forget(&fs->vfs_sb, ino);
    free_inode_blocks(fs, inode);
    clear_inode(fs, ino);
    free_inode(fs, ino);
}

/// \brief Drop one link to `inode`, releasing it outright when that was the last.
///
/// \param fs Fs.
/// \param ino Inode number.
/// \param inode Inode to operate on.
/// \return No value.
static void drop_link(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode)
{
    if (inode->i_links_count > 0) inode->i_links_count--;
    if (inode->i_links_count > 0) { write_inode(fs, ino, inode); return; }
    release_inode(fs, ino, inode);
}

/// \brief Is directory `dir` the directory `anc` itself, or somewhere below it?
/// Follows the ".." chain, so it needs no parent cache.  The depth bound ends
/// the walk on a filesystem that already has a cycle.  Anything the walk
/// cannot decide counts as "within": the caller refuses the move it could not
/// prove safe.
///
/// \param dir Directory to operate on.
/// \param anc Anc.
/// \return Result of type bool.
static bool dir_is_within(vfs_node_t *dir, uint32_t anc)
{
    vfs_node_t *cur = vfs_node_get(dir);
    bool within = true;
    for (int depth = 0; depth < 256; depth++) {
        if (cur->ino == anc) break;
        uint32_t parent = dir_search(cur, "..", 2);
        if (parent == cur->ino) { within = false; break; }   ///< \brief the root
        vfs_node_t *next = parent ? vfs_node_iget(cur->sb, parent) : NULL;
        vfs_node_put(cur);
        if (!next) return true;
        cur = next;
    }
    vfs_node_put(cur);
    return within;
}

static int node_lookup(vfs_node_t *dir, const char *name, uint8_t len,
                       vfs_node_t **out)
{
    if ((dir->mode & VFS_S_IFMT) != VFS_S_IFDIR) return -VFS_ENOTDIR;
    uint32_t ino = dir_search(dir, name, len);
    if (!ino) return -VFS_ENOENT;
    vfs_node_t *n = vfs_node_iget(dir->sb, ino);
    if (!n) return -VFS_ENOMEM;
    *out = n;
    return 0;
}

static int node_create(vfs_node_t *dir, const char *name, uint8_t len,
                       uint32_t uid, uint32_t gid, vfs_node_t **out)
{
    ext2_fs_t *fs = fs_of(dir);
    char nm[256];
    name_copy(nm, name, len);
    if (dir_search(dir, nm, len)) return -VFS_EEXIST;

    /// \brief No free inode is a full filesystem, not a failed kernel allocation.
    uint32_t ino = alloc_inode(fs);
    if (!ino) return -VFS_ENOSPC;

    ext2_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode        = EXT2_IMODE_REG | 0644U;
    inode_set_owner(&inode, uid, gid);
    inode.i_links_count = 1;
    inode.i_size        = 0;
    /// \brief A fresh inode starts from an all-zero slot, so nothing of the inode
    /// number's previous occupant -- in-inode attributes, for one -- carries
    /// over to the new file.
    if (!clear_inode(fs, ino) || !write_inode(fs, ino, &inode)) {
        discard_inode(fs, ino);
        return -VFS_EIO;
    }

    /// \brief EXT2_FT_REG_FILE
    int r = dir_add_entry(dir, nm, ino, 1  );
    if (r) {
        discard_inode(fs, ino);
        return r;
    }

    vfs_node_t *n = vfs_node_iget(dir->sb, ino);
    if (!n) return -VFS_ENOMEM;
    *out = n;
    return 0;
}

static int node_mkdir(vfs_node_t *dir, const char *name, uint8_t len,
                      uint32_t uid, uint32_t gid)
{
    ext2_fs_t *fs = fs_of(dir);
    char nm[256];
    name_copy(nm, name, len);
    if (dir_search(dir, nm, len)) return -VFS_EEXIST;

    /// \brief No free inode is a full filesystem, not a failed kernel allocation.
    uint32_t ino = alloc_inode(fs);
    if (!ino) return -VFS_ENOSPC;

    ext2_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode        = EXT2_IMODE_DIR | 0755U;
    inode_set_owner(&inode, uid, gid);
    inode.i_links_count = 2; ///< \brief . and parent
    /// \brief Start from an all-zero slot, exactly as node_create does.
    if (!clear_inode(fs, ino) || !write_inode(fs, ino, &inode)) {
        discard_inode(fs, ino);
        return -VFS_EIO;
    }

    /// \brief "." and ".." live in the new directory's own blocks; iget it so the
    /// dirent helper can target it (and invalidate its cached pages after).
    vfs_node_t *child = vfs_node_iget(dir->sb, ino);
    if (!child) { discard_inode(fs, ino); return -VFS_EIO; }

    /// \brief The new directory's own two entries, then its name in the parent.
    /// \brief EXT2_FT_DIR
    int r = dir_add_entry(child, ".", ino, 2  );
    if (r == 0) r = dir_add_entry(child, "..", dir->ino, 2);
    if (r == 0) r = dir_add_entry(dir, nm, ino, 2);
    if (r) {
        /// \brief Nothing names the new inode yet, so releasing it takes back every
        /// block the dot entries have already claimed.
        ext2_inode_t half;
        vfs_node_put(child);
        if (read_inode(fs, ino, &half)) release_inode(fs, ino, &half);
        else discard_inode(fs, ino);
        return r;
    }

    /// \brief Increment parent link count for the new subdir.
    ext2_inode_t par;
    if (read_inode(fs, dir->ino, &par)) {
        par.i_links_count++;
        write_inode(fs, dir->ino, &par);
    }

    /// \brief Count this directory in its group, the way e2fsck recounts it.
    uint32_t group = (ino - 1) / fs->inodes_per_group;
    ext2_bgd_t *bgd = bgd_at(fs, group);
    if (bgd && bgd->bg_used_dirs_count != UINT16_MAX) {
        bgd->bg_used_dirs_count++;
        meta_dirty(fs, bgd_block_of(fs, group));
    }

    vfs_node_put(child);
    return 0;
}

/// \brief Remove the name for a regular file from `parent`: decrement the link
/// count, and free the inode once the last link is gone.
///
/// \param parent Parent object.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return Result of type int.
static int unlink_in(vfs_node_t *parent, const char *name, uint8_t len)
{
    ext2_fs_t *fs = fs_of(parent);
    uint32_t ino = dir_search(parent, name, len);
    if (!ino) return -VFS_ENOENT;

    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return -VFS_EIO;

    /// \brief Unlinking a directory this way corrupted the filesystem: the link count
    /// went 2 -> 1 rather than to zero, "." and ".." were left behind, the
    /// parent's link count was never decremented, and every block the directory
    /// owned was leaked.  Directories go through node_rmdir.
    if ((inode.i_mode & 0xf000U) == EXT2_IMODE_DIR) return -VFS_EISDIR;

    drop_link(fs, ino, &inode);

    if (!dir_remove_entry(parent, name)) return -VFS_EIO;
    return 0;
}

static int node_unlink(vfs_node_t *dir, const char *name, uint8_t len)
{
    char nm[256];
    name_copy(nm, name, len);
    return unlink_in(dir, nm, len);
}

/// \brief Remove an empty directory: drop its entry from the parent, release its
/// blocks and inode, and give the parent back the link that "." held.
///
/// \param dir Directory to operate on.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return Result of type int.
static int node_rmdir(vfs_node_t *dir, const char *name, uint8_t len)
{
    ext2_fs_t *fs = fs_of(dir);
    char nm[256];
    name_copy(nm, name, len);

    uint32_t ino = dir_search(dir, nm, len);
    if (!ino) return -VFS_ENOENT;
    if (ino == EXT2_ROOT_INO) return -VFS_EPERM;   ///< \brief never remove /

    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return -VFS_EIO;
    if ((inode.i_mode & 0xf000U) != EXT2_IMODE_DIR) return -VFS_ENOTDIR;

    vfs_node_t *target = vfs_node_iget(dir->sb, ino);
    if (!target) return -VFS_EIO;
    bool empty = dir_is_empty(target);
    if (!empty) {
        vfs_node_put(target);
        return -VFS_ENOTEMPTY;
    }

    if (!dir_remove_entry(dir, nm)) {
        vfs_node_put(target);
        return -VFS_EIO;
    }

    release_inode(fs, ino, &inode);

    /// \brief One directory fewer in its group (see node_mkdir).
    uint32_t group = (ino - 1) / fs->inodes_per_group;
    ext2_bgd_t *bgd = bgd_at(fs, group);
    if (bgd && bgd->bg_used_dirs_count > 0) {
        bgd->bg_used_dirs_count--;
        meta_dirty(fs, bgd_block_of(fs, group));
    }

    /// \brief The child's ".." no longer references the parent.
    ext2_inode_t pinode;
    if (read_inode(fs, dir->ino, &pinode)) {
        if (pinode.i_links_count > 0) pinode.i_links_count--;
        write_inode(fs, dir->ino, &pinode);
    }

    vfs_node_put(target);
    return 0;
}

static int node_rename(vfs_node_t *olddir, const char *oname, uint8_t olen,
                       vfs_node_t *newdir, const char *nname, uint8_t nlen)
{
    ext2_fs_t *fs = fs_of(olddir);
    char onm[256], nnm[256];
    name_copy(onm, oname, olen);
    name_copy(nnm, nname, nlen);

    uint32_t src_ino = dir_search(olddir, onm, olen);
    if (!src_ino) return -VFS_ENOENT;

    /// \brief Rename onto self is always a no-op.
    uint32_t dst_ino = dir_search(newdir, nnm, nlen);
    if (dst_ino && dst_ino == src_ino) return 0;

    ext2_inode_t src_inode;
    if (!read_inode(fs, src_ino, &src_inode)) return -VFS_EIO;
    uint8_t ftype = ((src_inode.i_mode & 0xF000u) == 0x4000u) ? 2 : 1;

    /// \brief A directory cannot move into its own subtree: the move would detach it
    /// from the root and close a loop of ".." links (mv /a /a/b/c).
    if (ftype == 2 && dir_is_within(newdir, src_ino)) return -VFS_EINVAL;

    /// \brief A destination that exists is replaced (files only; refuse to overwrite a
    /// dir).  Its entry goes first, so the new entry can be added unambiguously
    /// -- removing by name could not tell two same-named entries apart -- but
    /// its inode is only released once the move has succeeded: a rename that
    /// fails must leave the destination file as it was.
    ext2_inode_t victim;
    bool have_victim = false;
    if (dst_ino) {
        if (!read_inode(fs, dst_ino, &victim)) return -VFS_EIO;
        if ((victim.i_mode & 0xF000u) == 0x4000u) return -VFS_EISDIR;
        if (!dir_remove_entry(newdir, nnm)) return -VFS_EIO;
        have_victim = true;
    }

    int r = dir_add_entry(newdir, nnm, src_ino, ftype);
    if (r) {
        if (have_victim) dir_add_entry(newdir, nnm, dst_ino, 1);
        return r;
    }
    if (!dir_remove_entry(olddir, onm)) {
        dir_remove_entry(newdir, nnm);
        if (have_victim) dir_add_entry(newdir, nnm, dst_ino, 1);
        return -VFS_EIO;
    }

    /// \brief Update ".." inside a moved directory when parent changes — through the
    /// moved directory's own page cache, so no cached copy disagrees.
    int dotdot_r = 0;
    if (ftype == 2 && olddir->ino != newdir->ino) {
        vfs_node_t *src = vfs_node_iget(olddir->sb, src_ino);
        if (src) {
            uint32_t nblocks = dir_block_count(fs, &src_inode);
            for (uint32_t b = 0; b < nblocks; b++) {
                uint8_t *data = dir_block_data(src, b);
                if (!data) break;
                uint8_t *p = data, *end = data + fs->block_size;
                bool updated = false;
                while (p < end) {
                    ext2_dirent_t *de = (ext2_dirent_t *)p;
                    if (!dirent_valid(p, end)) break;
                    if (de->inode != 0 && de->name_len == 2 &&
                        de->name[0] == '.' && de->name[1] == '.') {
                        de->inode = newdir->ino;
                        dotdot_r = dir_block_dirty(src, b);
                        updated = true;
                        break;
                    }
                    p += de->rec_len;
                }
                if (updated) break;
            }
            vfs_mapping_invalidate(src);
            vfs_node_put(src);
        }

        /// \brief ".." is a link to the parent, so the move carries a link from the
        /// old parent to the new one.  Without this the old parent's count
        /// went stale on every cross-directory mv of a directory, which
        /// e2fsck (and the oracle's link recount) both flag.
        ext2_inode_t parent;
        if (read_inode(fs, olddir->ino, &parent) && parent.i_links_count > 0) {
            parent.i_links_count--;
            write_inode(fs, olddir->ino, &parent);
        }
        if (read_inode(fs, newdir->ino, &parent) &&
            parent.i_links_count != UINT16_MAX) {
            parent.i_links_count++;
            write_inode(fs, newdir->ino, &parent);
        }
    }

    /// \brief Now that the name has moved, the file it replaced can go.
    if (have_victim) drop_link(fs, dst_ino, &victim);

    /// \brief The ".." rewrite may have failed on the device after the move was done.
    /// The link counts above were fixed regardless, since they describe what
    /// was moved; the failure is what gets reported.
    return dotdot_r;
}

/// \brief inode_operations: read/write are the generic page-cache paths.
///
/// \param n N.
/// \param off Offset within the object.
/// \param buf Data buffer.
/// \param size Size in bytes.
/// \return Result of type int64_t.
static int64_t node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t size)
{
    return filecache_read(n, off, buf, size);
}

static int64_t node_write(vfs_node_t *n, uint64_t off, const void *buf,
                          uint32_t size)
{
    return filecache_write(n, off, buf, size);
}

static int node_truncate(vfs_node_t *n)
{
    ext2_fs_t *fs = fs_of(n);
    /// \brief Drop cached pages first: they describe data that is about to be freed.
    vfs_mapping_invalidate(n);
    bool ok = ext2_truncate(fs, n->ino);
    n->size = 0;
    return ok ? 0 : -VFS_EIO;
}

static int node_stat(vfs_node_t *n, vfs_stat_t *out)
{
    return ext2_stat_full(fs_of(n), n->ino, out) ? 0 : -VFS_EIO;
}

static int node_chown(vfs_node_t *n, uint32_t uid, uint32_t gid)
{
    ext2_fs_t *fs = fs_of(n);
    ext2_inode_t inode;
    if (!read_inode(fs, n->ino, &inode)) return -VFS_EIO;
    inode_set_owner(&inode, uid, gid);
    if (!write_inode(fs, n->ino, &inode)) return -VFS_EIO;
    n->uid = uid;
    n->gid = gid;
    return 0;
}

static int node_chmod(vfs_node_t *n, uint16_t mode)
{
    ext2_fs_t *fs = fs_of(n);
    ext2_inode_t inode;
    if (!read_inode(fs, n->ino, &inode)) return -VFS_EIO;
    inode.i_mode = (uint16_t)((inode.i_mode & 0xf000U) | (mode & 0xfffU));
    if (!write_inode(fs, n->ino, &inode)) return -VFS_EIO;
    n->mode = inode.i_mode;
    return 0;
}

static uint32_t node_listdir(vfs_node_t *dir, char *buf, uint32_t bufsz,
                             uint32_t flags)
{
    return ext2_list_dir(dir, buf, bufsz, flags);
}

/// \brief one flush per operation
/// Everything above edits metadata in the cache.  This is where it reaches the
/// device: every entry point into the driver does its work and then flushes
/// before it returns, so nothing the filesystem has changed outlives the
/// operation that changed it.  Write-through is kept -- a returned call is on
/// disk -- but per operation rather than per field, which is what turns a
/// file's worth of bitmap updates into one write.
/// These wrappers are the only route in: the table below holds them, not the
/// node_* functions, so no operation can forget.  A page written back by
/// ext2_writepage along the way does not flush on its own; it is always
/// inside one of these.
///
/// \param fs Fs.
/// \param r R.
/// \return Result of type int.
static int op_flush(ext2_fs_t *fs, int r)
{
    if (!meta_flush(fs) && r == 0) return -VFS_EIO;
    return r;
}

static int64_t op_flush_count(ext2_fs_t *fs, int64_t r)
{
    if (!meta_flush(fs) && r >= 0) return -VFS_EIO;
    return r;
}

static int op_lookup(vfs_node_t *dir, const char *name, uint8_t len,
                     vfs_node_t **out)
{
    return op_flush(fs_of(dir), node_lookup(dir, name, len, out));
}

static int op_create(vfs_node_t *dir, const char *name, uint8_t len,
                     uint32_t uid, uint32_t gid, vfs_node_t **out)
{
    return op_flush(fs_of(dir), node_create(dir, name, len, uid, gid, out));
}

static int op_mkdir(vfs_node_t *dir, const char *name, uint8_t len,
                    uint32_t uid, uint32_t gid)
{
    return op_flush(fs_of(dir), node_mkdir(dir, name, len, uid, gid));
}

static int op_unlink(vfs_node_t *dir, const char *name, uint8_t len)
{
    return op_flush(fs_of(dir), node_unlink(dir, name, len));
}

static int op_rmdir(vfs_node_t *dir, const char *name, uint8_t len)
{
    return op_flush(fs_of(dir), node_rmdir(dir, name, len));
}

static int op_rename(vfs_node_t *olddir, const char *oname, uint8_t olen,
                     vfs_node_t *newdir, const char *nname, uint8_t nlen)
{
    return op_flush(fs_of(olddir),
                    node_rename(olddir, oname, olen, newdir, nname, nlen));
}

static int64_t op_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t size)
{
    return op_flush_count(fs_of(n), node_read(n, off, buf, size));
}

static int64_t op_write(vfs_node_t *n, uint64_t off, const void *buf,
                        uint32_t size)
{
    return op_flush_count(fs_of(n), node_write(n, off, buf, size));
}

static int op_truncate(vfs_node_t *n)
{
    return op_flush(fs_of(n), node_truncate(n));
}

static int op_stat(vfs_node_t *n, vfs_stat_t *out)
{
    return op_flush(fs_of(n), node_stat(n, out));
}

static int op_chown(vfs_node_t *n, uint32_t uid, uint32_t gid)
{
    return op_flush(fs_of(n), node_chown(n, uid, gid));
}

static int op_chmod(vfs_node_t *n, uint16_t mode)
{
    return op_flush(fs_of(n), node_chmod(n, mode));
}

static uint32_t op_listdir(vfs_node_t *dir, char *buf, uint32_t bufsz,
                           uint32_t flags)
{
    uint32_t n = node_listdir(dir, buf, bufsz, flags);
    (void)meta_flush(fs_of(dir));
    return n;
}

static const vfs_node_ops_t ext2_node_ops = {
    .lookup   = op_lookup,
    .create   = op_create,
    .mkdir    = op_mkdir,
    .unlink   = op_unlink,
    .rmdir    = op_rmdir,
    .rename   = op_rename,
    .read     = op_read,
    .write    = op_write,
    .truncate = op_truncate,
    .stat     = op_stat,
    .chown    = op_chown,
    .chmod    = op_chmod,
    .listdir  = op_listdir,
};

static const vfs_sb_ops_t ext2_sb_ops = {
    .alloc_node    = ext2_alloc_node,
    .destroy_node  = ext2_destroy_node,
    .statfs        = ext2_sb_statfs,
};

/// \brief file_system_type
///
/// \param dev Device handle.
/// \param part_lba Part lba.
/// \return Result of type vfs_sb_t *.

static vfs_sb_t *ext2_mount_type(blkdev_t *dev, uint64_t part_lba);

static void ext2_kill_sb(vfs_sb_t *sb)
{
    ext2_unmount((ext2_fs_t *)sb);
}

vfs_fs_type_t ext2_fs_type = {
    .name    = "ext2",
    .mount   = ext2_mount_type,
    .kill_sb = ext2_kill_sb,
};

static vfs_sb_t *ext2_mount_type(blkdev_t *dev, uint64_t part_lba)
{
    ext2_fs_t *fs = ext2_mount(dev, part_lba);
    if (!fs) return NULL;
    fs->vfs_sb.type     = &ext2_fs_type;
    fs->vfs_sb.ops      = &ext2_sb_ops;
    fs->vfs_sb.dev      = dev;
    fs->vfs_sb.part_lba = part_lba;
    fs->vfs_sb.root     = vfs_node_iget(&fs->vfs_sb, EXT2_ROOT_INO);
    if (!fs->vfs_sb.root) {
        ext2_unmount(fs);
        return NULL;
    }
    return &fs->vfs_sb;
}

void ext2_init(void)
{
    vfs_register_fs(&ext2_fs_type);
}
