#include "fs/ext2.h"

#include <stddef.h>
#include <stdint.h>

#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mem/heap.h"
#include "mem/pmm.h"
#include "mem/vmm.h"

/* ---- on-disk structures -------------------------------------------------- */

#define EXT2_SUPER_MAGIC  0xef53U
#define EXT2_ROOT_INO     2U
#define EXT2_FT_REG_FILE  1U
#define EXT2_FT_DIR       2U

/* Size of the parent/name buffers every path_split caller declares.  path_split
   bounds both of its outputs against this, so the two must stay in step. */
#define PATH_SPLIT_MAX    256U

typedef struct {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;    /* block_size = 1024 << s_log_block_size */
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
    /* EXT2_DYNAMIC_REV fields: */
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    /* (rest ignored) */
    uint8_t  _pad[1024 - 88];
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
    uint32_t i_blocks;   /* 512-byte blocks */
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15]; /* 12 direct + 1 indirect + 1 dbl + 1 triple */
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl; /* high 32 bits of size for regular files rev>=1 */
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} __attribute__((packed)) ext2_inode_t;

typedef struct {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed)) ext2_dirent_t;

/* ---- filesystem handle ---------------------------------------------------- */

/* vfs_sb is deliberately the FIRST member: the driver casts a vfs_sb_t*
   back to the enclosing ext2_fs_t (fs_of, and the sb ops). */
struct ext2_fs {
    vfs_sb_t    vfs_sb;
    vfs_node_t *vfs_root_node;   /* persistent root; never released */
    blkdev_t    *dev;
    uint64_t     part_lba;          /* partition start in device sectors */
    uint32_t     block_size;        /* bytes */
    uint32_t     inodes_per_group;
    uint32_t     blocks_per_group;
    uint32_t     inode_size;
    uint32_t     first_data_block;
    uint64_t     bgd_block;         /* first block of BGD table */
    uint8_t     *scratch;           /* one block of heap memory */
    ext2_super_t cached_sb;         /* superblock cached for write-back */
};

/* ---- I/O helpers ---------------------------------------------------------- */

static uint64_t dmap_base;

static void *pv(uint64_t phys) {
    return (void *)(uintptr_t)(dmap_base + phys);
}

/* Read `block_no` of the filesystem into `out_buf` (must be block_size bytes). */
static bool read_block(ext2_fs_t *fs, uint32_t block_no, void *out_buf)
{
    uint32_t secs_per_block = fs->block_size / 512;
    uint64_t lba = fs->part_lba + (uint64_t)block_no * secs_per_block;

    /* We need a PMM page for AHCI DMA. */
    uint64_t p = pmm_alloc_page();
    if (p == PMM_ALLOC_FAILED) return false;
    void *vp = pv(p);

    bool ok = false;
    for (uint32_t s = 0; s < secs_per_block; s += 8) {
        uint32_t batch = secs_per_block - s;
        if (batch > 8) batch = 8;
        if (!blkdev_read(fs->dev, lba + s, batch, (uint8_t *)vp + s * 512)) goto out;
    }
    memcpy(out_buf, vp, fs->block_size);
    ok = true;
out:
    pmm_free_page(p);
    return ok;
}

/* Read the inode for inode number `ino` into `out`. */
static bool read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out)
{
    if (ino == 0) return false;
    uint32_t group  = (ino - 1) / fs->inodes_per_group;
    uint32_t index  = (ino - 1) % fs->inodes_per_group;

    /* Read the block group descriptor for this group. */
    uint32_t bgd_block = (uint32_t)fs->bgd_block;
    uint32_t bgds_per_block = fs->block_size / sizeof(ext2_bgd_t);
    uint32_t bgd_blk_offset = group / bgds_per_block;
    uint32_t bgd_entry_slot = group % bgds_per_block;

    uint8_t *tmp = fs->scratch;
    if (!read_block(fs, bgd_block + bgd_blk_offset, tmp)) return false;
    ext2_bgd_t bgd;
    memcpy(&bgd, tmp + bgd_entry_slot * sizeof(ext2_bgd_t), sizeof(bgd));

    /* Compute which block of the inode table contains this inode. */
    uint32_t inodes_per_block = fs->block_size / fs->inode_size;
    uint32_t inode_block = bgd.bg_inode_table + index / inodes_per_block;
    uint32_t inode_slot  = index % inodes_per_block;

    if (!read_block(fs, inode_block, tmp)) return false;
    memcpy(out, tmp + inode_slot * fs->inode_size, sizeof(ext2_inode_t));
    return true;
}

/* Defined below, next to the block-freeing walkers it mirrors. */
static uint32_t count_inode_blocks(ext2_fs_t *fs, const ext2_inode_t *inode);

/* ---- Write helpers -------------------------------------------------------- */

#define EXT2_IMODE_REG  0x8000U
#define EXT2_IMODE_DIR  0x4000U

/* Write `block_no` from `in_buf` (block_size bytes) to disk. */
static bool write_block(ext2_fs_t *fs, uint32_t block_no, const void *in_buf)
{
    uint32_t secs_per_block = fs->block_size / 512;
    uint64_t lba = fs->part_lba + (uint64_t)block_no * secs_per_block;

    uint64_t phys = pmm_alloc_page();
    if (phys == PMM_ALLOC_FAILED) return false;
    void *vp = pv(phys);
    memcpy(vp, in_buf, fs->block_size);

    bool ok = true;
    for (uint32_t s = 0; s < secs_per_block; s += 8) {
        uint32_t batch = secs_per_block - s;
        if (batch > 8) batch = 8;
        if (!blkdev_write(fs->dev, lba + s, batch, (uint8_t *)vp + s * 512)) {
            ok = false;
            break;
        }
    }
    pmm_free_page(phys);
    return ok;
}

/* Write the cached superblock back to disk. */
static bool write_super(ext2_fs_t *fs)
{
    /* Superblock lives at byte offset 1024 in the partition = part_lba + 2 sectors. */
    uint64_t phys = pmm_alloc_page();
    if (phys == PMM_ALLOC_FAILED) return false;
    void *vp = pv(phys);
    memset(vp, 0, 4096);
    memcpy(vp, &fs->cached_sb, sizeof(ext2_super_t));
    bool ok = blkdev_write(fs->dev, fs->part_lba + 2, 2, vp);
    pmm_free_page(phys);
    return ok;
}

/* Write inode `ino` from `in` back to the inode table. */
static bool write_inode(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in)
{
    if (ino == 0) return false;
    uint32_t group = (ino - 1) / fs->inodes_per_group;
    uint32_t index = (ino - 1) % fs->inodes_per_group;

    uint32_t bgds_per_block  = fs->block_size / sizeof(ext2_bgd_t);
    uint32_t bgd_blk_offset  = group / bgds_per_block;
    uint32_t bgd_entry_slot  = group % bgds_per_block;

    uint8_t *tmp = kmalloc(fs->block_size);
    if (!tmp) return false;

    if (!read_block(fs, (uint32_t)fs->bgd_block + bgd_blk_offset, tmp)) {
        kfree(tmp); return false;
    }
    ext2_bgd_t bgd;
    memcpy(&bgd, tmp + bgd_entry_slot * sizeof(ext2_bgd_t), sizeof(bgd));

    uint32_t inodes_per_block = fs->block_size / fs->inode_size;
    uint32_t inode_block      = bgd.bg_inode_table + index / inodes_per_block;
    uint32_t inode_slot       = index % inodes_per_block;

    if (!read_block(fs, inode_block, tmp)) { kfree(tmp); return false; }
    memcpy(tmp + inode_slot * fs->inode_size, in, sizeof(ext2_inode_t));
    bool ok = write_block(fs, inode_block, tmp);
    kfree(tmp);
    return ok;
}

/* Read BGD for group `g` into `bgd_out`. */
static bool read_bgd(ext2_fs_t *fs, uint32_t g, ext2_bgd_t *bgd_out,
                     uint32_t *blk_out, uint32_t *slot_out)
{
    uint32_t bgds_per_block = fs->block_size / sizeof(ext2_bgd_t);
    uint32_t blk  = (uint32_t)fs->bgd_block + g / bgds_per_block;
    uint32_t slot = g % bgds_per_block;
    if (blk_out)  *blk_out  = blk;
    if (slot_out) *slot_out = slot;
    if (!read_block(fs, blk, fs->scratch)) return false;
    memcpy(bgd_out, fs->scratch + slot * sizeof(ext2_bgd_t), sizeof(ext2_bgd_t));
    return true;
}

/* Write BGD for group `g` from `bgd`. */
static bool write_bgd(ext2_fs_t *fs, uint32_t g, const ext2_bgd_t *bgd)
{
    uint32_t bgds_per_block = fs->block_size / sizeof(ext2_bgd_t);
    uint32_t blk  = (uint32_t)fs->bgd_block + g / bgds_per_block;
    uint32_t slot = g % bgds_per_block;

    uint8_t *tmp = kmalloc(fs->block_size);
    if (!tmp) return false;
    if (!read_block(fs, blk, tmp)) { kfree(tmp); return false; }
    memcpy(tmp + slot * sizeof(ext2_bgd_t), bgd, sizeof(ext2_bgd_t));
    bool ok = write_block(fs, blk, tmp);
    kfree(tmp);
    return ok;
}

/* Allocate a data block.  Returns block number or 0 on failure. */
static uint32_t alloc_block(ext2_fs_t *fs)
{
    uint32_t num_groups = (fs->cached_sb.s_blocks_count +
                           fs->blocks_per_group - 1) / fs->blocks_per_group;

    for (uint32_t g = 0; g < num_groups; g++) {
        ext2_bgd_t bgd;
        if (!read_bgd(fs, g, &bgd, NULL, NULL)) continue;
        if (bgd.bg_free_blocks_count == 0) continue;

        uint8_t *bmap = kmalloc(fs->block_size);
        if (!bmap) return 0;
        if (!read_block(fs, bgd.bg_block_bitmap, bmap)) { kfree(bmap); continue; }

        uint32_t blocks_in_group = fs->blocks_per_group;
        if ((g + 1) * fs->blocks_per_group > fs->cached_sb.s_blocks_count)
            blocks_in_group = fs->cached_sb.s_blocks_count - g * fs->blocks_per_group;

        uint32_t bit = UINT32_MAX;
        for (uint32_t i = 0; i < blocks_in_group; i++) {
            if (!(bmap[i / 8] & (1U << (i % 8)))) { bit = i; break; }
        }
        if (bit == UINT32_MAX) { kfree(bmap); continue; }

        bmap[bit / 8] |= (1U << (bit % 8));
        write_block(fs, bgd.bg_block_bitmap, bmap);
        kfree(bmap);

        bgd.bg_free_blocks_count--;
        write_bgd(fs, g, &bgd);

        fs->cached_sb.s_free_blocks_count--;
        write_super(fs);

        uint32_t block_no = g * fs->blocks_per_group + fs->first_data_block + bit;
        /* Zero the new block. */
        uint8_t *zbuf = kmalloc(fs->block_size);
        if (zbuf) { memset(zbuf, 0, fs->block_size); write_block(fs, block_no, zbuf); kfree(zbuf); }
        return block_no;
    }
    return 0;
}

/* Free a data block. */
static void free_block(ext2_fs_t *fs, uint32_t block_no)
{
    if (block_no < fs->first_data_block) return;
    uint32_t idx = block_no - fs->first_data_block;
    uint32_t g   = idx / fs->blocks_per_group;
    uint32_t bit = idx % fs->blocks_per_group;

    ext2_bgd_t bgd;
    if (!read_bgd(fs, g, &bgd, NULL, NULL)) return;

    uint8_t *bmap = kmalloc(fs->block_size);
    if (!bmap) return;
    if (!read_block(fs, bgd.bg_block_bitmap, bmap)) { kfree(bmap); return; }

    bmap[bit / 8] &= ~(1U << (bit % 8));
    write_block(fs, bgd.bg_block_bitmap, bmap);
    kfree(bmap);

    bgd.bg_free_blocks_count++;
    write_bgd(fs, g, &bgd);

    fs->cached_sb.s_free_blocks_count++;
    write_super(fs);
}

/* Allocate an inode.  Returns inode number (1-based) or 0 on failure. */
static uint32_t alloc_inode(ext2_fs_t *fs)
{
    uint32_t num_groups = (fs->cached_sb.s_inodes_count +
                           fs->inodes_per_group - 1) / fs->inodes_per_group;

    for (uint32_t g = 0; g < num_groups; g++) {
        ext2_bgd_t bgd;
        if (!read_bgd(fs, g, &bgd, NULL, NULL)) continue;
        if (bgd.bg_free_inodes_count == 0) continue;

        uint8_t *bmap = kmalloc(fs->block_size);
        if (!bmap) return 0;
        if (!read_block(fs, bgd.bg_inode_bitmap, bmap)) { kfree(bmap); continue; }

        uint32_t bit = UINT32_MAX;
        for (uint32_t i = 0; i < fs->inodes_per_group; i++) {
            if (!(bmap[i / 8] & (1U << (i % 8)))) { bit = i; break; }
        }
        if (bit == UINT32_MAX) { kfree(bmap); continue; }

        bmap[bit / 8] |= (1U << (bit % 8));
        write_block(fs, bgd.bg_inode_bitmap, bmap);
        kfree(bmap);

        bgd.bg_free_inodes_count--;
        write_bgd(fs, g, &bgd);

        fs->cached_sb.s_free_inodes_count--;
        write_super(fs);

        return g * fs->inodes_per_group + bit + 1;
    }
    return 0;
}

/* Free inode `ino`. */
static void free_inode(ext2_fs_t *fs, uint32_t ino)
{
    if (ino < 2) return;
    uint32_t g   = (ino - 1) / fs->inodes_per_group;
    uint32_t bit = (ino - 1) % fs->inodes_per_group;

    ext2_bgd_t bgd;
    if (!read_bgd(fs, g, &bgd, NULL, NULL)) return;

    uint8_t *bmap = kmalloc(fs->block_size);
    if (!bmap) return;
    if (!read_block(fs, bgd.bg_inode_bitmap, bmap)) { kfree(bmap); return; }

    bmap[bit / 8] &= ~(1U << (bit % 8));
    write_block(fs, bgd.bg_inode_bitmap, bmap);
    kfree(bmap);

    bgd.bg_free_inodes_count++;
    write_bgd(fs, g, &bgd);

    fs->cached_sb.s_free_inodes_count++;
    write_super(fs);
}

/* ---- Filesystem handle helpers --------------------------------------------- */

/* vfs_sb is the first member of ext2_fs, so the containing filesystem is
   reachable from the superblock pointer alone. */
static ext2_fs_t *fs_of(vfs_node_t *n) { return (ext2_fs_t *)n->sb; }

/* ---- Directory block layout ----------------------------------------------
   Directories may span more than the twelve direct blocks.  These three
   helpers are the only code that knows how a directory's blocks are laid out;
   every walker below iterates by index through them instead of reaching into
   i_block[] directly.  Reaching in directly is what capped a directory at 12
   blocks -- about 12 KiB, or roughly 300-500 entries.  Past that limit
   dir_add_entry freed the block it had just allocated and returned false, and
   lookup and listing could not see anything beyond the twelfth block, so files
   appeared to be created and then were simply invisible. */

static uint32_t dir_block_count(ext2_fs_t *fs, const ext2_inode_t *dir)
{
    uint32_t n = 0;
    for (int b = 0; b < 12; b++) {
        if (!dir->i_block[b]) return n;
        n++;
    }
    if (!dir->i_block[12]) return n;

    uint8_t *ind = kmalloc(fs->block_size);
    if (!ind) return n;
    if (read_block(fs, dir->i_block[12], ind)) {
        uint32_t ptrs = fs->block_size / 4;
        for (uint32_t i = 0; i < ptrs; i++) {
            if (!((uint32_t *)ind)[i]) break;
            n++;
        }
    }
    kfree(ind);
    return n;
}

/* Physical block behind the idx'th block of a directory, or 0 if absent. */
static uint32_t dir_block_at(ext2_fs_t *fs, const ext2_inode_t *dir, uint32_t idx)
{
    if (idx < 12) return dir->i_block[idx];

    uint32_t ptrs = fs->block_size / 4;
    uint32_t i = idx - 12U;
    if (i >= ptrs || !dir->i_block[12]) return 0;

    uint8_t *ind = kmalloc(fs->block_size);
    if (!ind) return 0;
    uint32_t bno = 0;
    if (read_block(fs, dir->i_block[12], ind)) bno = ((uint32_t *)ind)[i];
    kfree(ind);
    return bno;
}

/* Attach `bno` as the directory's next block, allocating the indirect block on
   the transition past the twelfth.  Does not write the inode; the caller does. */
static bool dir_block_append(ext2_fs_t *fs, ext2_inode_t *dir, uint32_t bno)
{
    for (int b = 0; b < 12; b++) {
        if (dir->i_block[b] == 0) {
            dir->i_block[b] = bno;
            return true;
        }
    }

    bool fresh = false;
    if (dir->i_block[12] == 0) {
        uint32_t ind_bno = alloc_block(fs);
        if (!ind_bno) return false;
        dir->i_block[12] = ind_bno;
        fresh = true;
    }

    uint8_t *ind = kmalloc(fs->block_size);
    if (!ind) return false;

    if (fresh) {
        memset(ind, 0, fs->block_size);
    } else if (!read_block(fs, dir->i_block[12], ind)) {
        kfree(ind);
        return false;
    }

    bool ok = false;
    uint32_t ptrs = fs->block_size / 4;
    for (uint32_t i = 0; i < ptrs; i++) {
        if (((uint32_t *)ind)[i] == 0) {
            ((uint32_t *)ind)[i] = bno;
            ok = write_block(fs, dir->i_block[12], ind);
            break;
        }
    }
    kfree(ind);
    return ok;
}

/* Validate an on-disk directory entry at p within a block ending at end.
   Guards against a corrupt or hostile filesystem: the 8-byte header must fit,
   rec_len must be large enough to hold the (4-byte aligned) name, and must not
   advance p past the end of the block.  Returns false for an invalid or
   terminating entry, which callers treat as end-of-block. */
static bool dirent_valid(const uint8_t *p, const uint8_t *end)
{
    if (p > end || (uint64_t)(end - p) < 8U) return false;
    const ext2_dirent_t *de = (const ext2_dirent_t *)p;
    uint32_t min_len = (uint32_t)(8U + (((uint32_t)de->name_len + 3U) & ~3U));
    if (de->rec_len < min_len) return false;
    if ((uint64_t)de->rec_len > (uint64_t)(end - p)) return false;
    return true;
}

/* Add a directory entry to dir_ino.  Returns true on success. */
/* Adds through the raw block path; the directory's cached pages are dropped
   afterwards (vfs_mapping_invalidate) so no stale copy outlives the write. */
static bool dir_add_entry(vfs_node_t *dir_node,
                          const char *name, uint32_t child_ino, uint8_t ftype)
{
    ext2_fs_t *fs = fs_of(dir_node);
    uint32_t dir_ino = dir_node->ino;
    uint8_t  name_len = (uint8_t)strlen(name);
    uint32_t needed   = (uint32_t)(8 + ((name_len + 3) & ~3U));

    ext2_inode_t dir_inode;
    if (!read_inode(fs, dir_ino, &dir_inode)) return false;

    uint8_t *blk = kmalloc(fs->block_size);
    if (!blk) return false;

    /* Search existing blocks for slack space. */
    uint32_t nblocks = dir_block_count(fs, &dir_inode);
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t bno = dir_block_at(fs, &dir_inode, b);
        if (bno == 0) break;
        if (!read_block(fs, bno, blk)) continue;

        uint8_t *p = blk;
        uint8_t *end = blk + fs->block_size;
        while (p < end) {
            ext2_dirent_t *de = (ext2_dirent_t *)p;
            if (!dirent_valid(p, end)) break;
            uint32_t actual = (uint32_t)(8 + ((de->name_len + 3) & ~3U));
            if (de->inode == 0 && de->rec_len >= needed) {
                /* Reuse a deleted slot. */
                de->inode     = child_ino;
                de->name_len  = name_len;
                de->file_type = ftype;
                memcpy(de->name, name, name_len);
                write_block(fs, bno, blk);
                kfree(blk);
                vfs_mapping_invalidate(dir_node);
                return true;
            }
            /* Check if last entry has enough slack. */
            uint8_t *next = p + de->rec_len;
            if (next >= end && de->inode != 0) {
                uint32_t slack = de->rec_len - actual;
                if (slack >= needed) {
                    /* Shrink current, append new entry. */
                    de->rec_len = (uint16_t)actual;
                    ext2_dirent_t *ne = (ext2_dirent_t *)(p + actual);
                    ne->inode     = child_ino;
                    ne->rec_len   = (uint16_t)slack;
                    ne->name_len  = name_len;
                    ne->file_type = ftype;
                    memcpy(ne->name, name, name_len);
                    write_block(fs, bno, blk);
                    kfree(blk);
                    vfs_mapping_invalidate(dir_node);
                    return true;
                }
            }
            p += de->rec_len;
        }
    }

    /* Need a new block for the directory. */
    uint32_t new_bno = alloc_block(fs);
    if (!new_bno) { kfree(blk); return false; }

    memset(blk, 0, fs->block_size);
    ext2_dirent_t *ne = (ext2_dirent_t *)blk;
    ne->inode     = child_ino;
    ne->rec_len   = (uint16_t)fs->block_size;
    ne->name_len  = name_len;
    ne->file_type = ftype;
    memcpy(ne->name, name, name_len);
    write_block(fs, new_bno, blk);
    kfree(blk);

    /* Attach new block to the directory inode.  dir_block_append grows into the
       indirect block once the twelve direct slots are used. */
    if (!dir_block_append(fs, &dir_inode, new_bno)) {
        free_block(fs, new_bno);
        return false;
    }
    dir_inode.i_size += fs->block_size;
    /* Recomputed rather than incremented: appending may also have allocated the
       indirect block, which counts toward i_blocks too. */
    dir_inode.i_blocks = count_inode_blocks(fs, &dir_inode) *
                         (fs->block_size / 512);
    write_inode(fs, dir_ino, &dir_inode);
    vfs_mapping_invalidate(dir_node);
    return true;
}

/* Remove a directory entry by name.  Sets inode=0 (soft delete). */
/* True if `dir_node` holds nothing but "." and "..".  Used by node_rmdir,
   which must refuse a populated directory rather than orphan its contents. */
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

static bool dir_remove_entry(vfs_node_t *dir_node, const char *name)
{
    ext2_fs_t *fs = fs_of(dir_node);
    uint32_t dir_ino = dir_node->ino;
    uint8_t   name_len = (uint8_t)strlen(name);
    ext2_inode_t dir_inode;
    if (!read_inode(fs, dir_ino, &dir_inode)) return false;

    uint8_t *blk = kmalloc(fs->block_size);
    if (!blk) return false;

    uint32_t nblocks = dir_block_count(fs, &dir_inode);
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t bno = dir_block_at(fs, &dir_inode, b);
        if (bno == 0) break;
        if (!read_block(fs, bno, blk)) continue;

        uint8_t *p = blk, *end = blk + fs->block_size;
        while (p < end) {
            ext2_dirent_t *de = (ext2_dirent_t *)p;
            if (!dirent_valid(p, end)) break;
            if (de->inode != 0 && de->name_len == name_len &&
                memcmp(de->name, name, name_len) == 0) {
                de->inode = 0;
                write_block(fs, bno, blk);
                kfree(blk);
                vfs_mapping_invalidate(dir_node);
                return true;
            }
            p += de->rec_len;
        }
    }
    kfree(blk);
    return false;
}

/* ---- Public API ----------------------------------------------------------- */

static ext2_fs_t *ext2_mount(blkdev_t *dev, uint64_t part_offset_lba)
{
    dmap_base = vmm_direct_map_base();

    /* Read superblock: always at byte offset 1024, i.e. LBA 2 in the partition
       (assuming 512-byte sectors and the partition starts at part_offset_lba). */
    uint64_t sb_phys = pmm_alloc_page();
    if (sb_phys == PMM_ALLOC_FAILED) return NULL;
    void *sb_virt = pv(sb_phys);
    bool ok = blkdev_read(dev, part_offset_lba + 2, 2, sb_virt);
    if (!ok) { pmm_free_page(sb_phys); return NULL; }

    ext2_super_t sb;
    memcpy(&sb, sb_virt, sizeof(sb));
    pmm_free_page(sb_phys);

    if (sb.s_magic != EXT2_SUPER_MAGIC) return NULL;

    /* read_block/write_block bounce through a single 4 KiB PMM page, so a block
       size larger than a page would DMA/memcpy past it into adjacent physical
       memory.  Reject anything outside the supported 1024..4096 range (the rest
       of the driver also assumes 1024-byte blocks). s_log_block_size is clamped
       so the shift cannot overflow. */
    if (sb.s_log_block_size > 2U) return NULL;   /* >4096-byte blocks */
    uint32_t block_size = 1024U << sb.s_log_block_size;

    ext2_fs_t *fs = kmalloc(sizeof(ext2_fs_t));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(*fs));          /* zeroes vfs_sb incl. node cache  */
    fs->scratch = kmalloc(block_size);
    if (!fs->scratch) { kfree(fs); return NULL; }

    fs->dev              = dev;
    fs->part_lba         = part_offset_lba;
    fs->block_size       = block_size;
    fs->inodes_per_group = sb.s_inodes_per_group;
    fs->blocks_per_group = sb.s_blocks_per_group;
    fs->inode_size       = (sb.s_rev_level >= 1) ? sb.s_inode_size : 128U;
    fs->first_data_block = sb.s_first_data_block;
    fs->bgd_block        = (block_size == 1024) ? 2U : 1U;
    memcpy(&fs->cached_sb, &sb, sizeof(ext2_super_t));

    return fs;
}

static void ext2_unmount(ext2_fs_t *fs)
{
    if (!fs) return;
    kfree(fs->scratch);
    kfree(fs);
}

/* Walk a directory block to find `name` (length `name_len`).
   Returns inode number or 0 if not found. */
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

/* Search directory `dir` for `name` (length `len`), one level only, with the
   directory's data served from its page cache.  Returns the inode number,
   or 0 if absent. */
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

/* ---- Block mapping and the page cache ---------------------------------------- */

/* Map `file_blk` of the inode to a device block.  With `create`, missing
   blocks (and the indirect blocks pointing at them) are allocated and the
   indirect chains written back; the caller's inode copy is mutated and must
   be persisted by the caller.  Without `create`, a hole reports dev block 0.
   Triply-indirect blocks are not supported: reads see zeros, writes fail.
   This is the single walk both the read and write paths previously
   duplicated. */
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

    if (file_blk < 12 + ptrs) {
        uint32_t idx = file_blk - 12;
        if (inode->i_block[12] == 0) {
            if (!create) { *out = 0; return true; }
            uint32_t nb = alloc_block(fs);
            if (!nb) return false;
            uint8_t *z = kmalloc(fs->block_size);
            if (!z) { free_block(fs, nb); return false; }
            memset(z, 0, fs->block_size);
            bool ok = write_block(fs, nb, z);
            kfree(z);
            if (!ok) { free_block(fs, nb); return false; }
            inode->i_block[12] = nb;
        }
        uint32_t *buf = (uint32_t *)kmalloc(fs->block_size);
        if (!buf) return false;
        if (!read_block(fs, inode->i_block[12], (uint8_t *)buf)) {
            kfree(buf);
            return false;
        }
        uint32_t bno = buf[idx];
        if (bno == 0 && create) {
            bno = alloc_block(fs);
            if (!bno) { kfree(buf); return false; }
            buf[idx] = bno;
            if (!write_block(fs, inode->i_block[12], (uint8_t *)buf)) {
                kfree(buf);
                return false;
            }
        }
        kfree(buf);
        *out = bno;
        return true;
    }

    if (file_blk < 12 + ptrs + ptrs * ptrs) {
        uint32_t dbl_idx = file_blk - 12 - ptrs;
        uint32_t l1_idx  = dbl_idx / ptrs;
        uint32_t l2_idx  = dbl_idx % ptrs;

        if (inode->i_block[13] == 0) {
            if (!create) { *out = 0; return true; }
            uint32_t nb = alloc_block(fs);
            if (!nb) return false;
            uint8_t *z = kmalloc(fs->block_size);
            if (!z) { free_block(fs, nb); return false; }
            memset(z, 0, fs->block_size);
            bool ok = write_block(fs, nb, z);
            kfree(z);
            if (!ok) { free_block(fs, nb); return false; }
            inode->i_block[13] = nb;
        }
        uint32_t *l1 = (uint32_t *)kmalloc(fs->block_size);
        if (!l1) return false;
        if (!read_block(fs, inode->i_block[13], (uint8_t *)l1)) {
            kfree(l1);
            return false;
        }
        uint32_t l1_bno = l1[l1_idx];
        if (l1_bno == 0) {
            if (!create) { kfree(l1); *out = 0; return true; }
            uint32_t nb = alloc_block(fs);
            if (!nb) { kfree(l1); return false; }
            uint8_t *z = kmalloc(fs->block_size);
            if (!z) { free_block(fs, nb); kfree(l1); return false; }
            memset(z, 0, fs->block_size);
            bool ok = write_block(fs, nb, z);
            kfree(z);
            if (!ok) { free_block(fs, nb); kfree(l1); return false; }
            l1[l1_idx] = nb;
            l1_bno = nb;
            if (!write_block(fs, inode->i_block[13], (uint8_t *)l1)) {
                kfree(l1);
                return false;
            }
        }
        kfree(l1);

        uint32_t *l2 = (uint32_t *)kmalloc(fs->block_size);
        if (!l2) return false;
        if (!read_block(fs, l1_bno, (uint8_t *)l2)) {
            kfree(l2);
            return false;
        }
        uint32_t bno = l2[l2_idx];
        if (bno == 0 && create) {
            bno = alloc_block(fs);
            if (!bno) { kfree(l2); return false; }
            l2[l2_idx] = bno;
            if (!write_block(fs, l1_bno, (uint8_t *)l2)) {
                kfree(l2);
                return false;
            }
        }
        kfree(l2);
        *out = bno;
        return true;
    }

    /* Triply-indirect: reads see a hole, writes stop here (short write). */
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

/* Write the page's dirty range back, allocating blocks as needed, and
 * persist a grown size exactly as the old synchronous write did. */
static int ext2_writepage(vfs_mapping_t *m, vfs_page_t *page)
{
    ext2_fs_t *fs = (ext2_fs_t *)m->node->sb;
    uint32_t ino = m->node->ino;
    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return -VFS_EIO;

    uint32_t bs = fs->block_size;
    uint32_t secs = bs / 512u;

    for (uint32_t off = 0; off < VFS_PAGE_SIZE; off += bs) {
        /* Only the dirtied spans allocate blocks or hit the device. */
        if (off + bs <= page->dirty_from || off >= page->dirty_to) continue;

        uint32_t file_blk = (uint32_t)(page->index * (VFS_PAGE_SIZE / bs)) +
                            off / bs;
        uint32_t bno = 0;
        if (!ext2_get_block(m, &inode, file_blk, &bno, true))
            return -VFS_ENOSPC;
        if (bno == 0) return -VFS_ENOSPC;
        if (!blkdev_write(fs->dev, fs->part_lba + (uint64_t)bno * secs,
                          secs, page->addr + off))
            return -VFS_EIO;
    }

    /* Mirrors the old write tail: grow i_size, recompute i_blocks (the
       allocation may have added indirect blocks), persist the inode. */
    if (m->node->size > inode.i_size) {
        inode.i_size = (uint32_t)m->node->size;
        inode.i_blocks = count_inode_blocks(fs, &inode) * (bs / 512);
        if (!write_inode(fs, ino, &inode)) return -VFS_EIO;
    }
    return 0;
}

static const vfs_as_ops_t ext2_a_ops = {
    .readpage  = ext2_readpage,
    .writepage = ext2_writepage,
};

/* Count every filesystem block this inode owns: data blocks plus the indirect
   blocks that point at them.  i_blocks is in 512-byte units and must include
   metadata, which is what e2fsck checks it against.

   The old calculation counted *pointer slots in the inode* -- twelve direct
   plus one indirect plus one doubly-indirect, so at most 14 -- which is right
   only for a file that fits in the direct blocks.  Anything larger was wrong by
   orders of magnitude (a 1 MiB file with 1 KiB blocks reported 14 blocks
   instead of ~1028), and e2fsck flags every such inode. */
static uint32_t count_inode_blocks(ext2_fs_t *fs, const ext2_inode_t *inode)
{
    uint32_t ptrs = fs->block_size / 4;
    uint32_t n = 0;

    for (int b = 0; b < 12; b++) {
        if (inode->i_block[b]) n++;
    }

    if (inode->i_block[12]) {
        n++;                                  /* the indirect block itself */
        uint8_t *ind = kmalloc(fs->block_size);
        if (ind) {
            if (read_block(fs, inode->i_block[12], ind)) {
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (((uint32_t *)ind)[i]) n++;
                }
            }
            kfree(ind);
        }
    }

    if (inode->i_block[13]) {
        n++;                                  /* the doubly-indirect block */
        uint8_t *dbl = kmalloc(fs->block_size);
        if (dbl) {
            if (read_block(fs, inode->i_block[13], dbl)) {
                uint8_t *ind = kmalloc(fs->block_size);
                for (uint32_t i = 0; i < ptrs; i++) {
                    uint32_t ibno = ((uint32_t *)dbl)[i];
                    if (!ibno) continue;
                    n++;                      /* each second-level block */
                    if (ind && read_block(fs, ibno, ind)) {
                        for (uint32_t j = 0; j < ptrs; j++) {
                            if (((uint32_t *)ind)[j]) n++;
                        }
                    }
                }
                if (ind) kfree(ind);
            }
            kfree(dbl);
        }
    }

    return n;
}

/* Free every block a singly-indirect block points at, then the block itself. */
static void free_indirect(ext2_fs_t *fs, uint32_t indir_bno)
{
    if (!indir_bno) return;
    uint8_t *indir = kmalloc(fs->block_size);
    if (indir) {
        if (read_block(fs, indir_bno, indir)) {
            uint32_t ptrs = fs->block_size / 4;
            for (uint32_t i = 0; i < ptrs; i++) {
                uint32_t bno = ((uint32_t *)indir)[i];
                if (bno) free_block(fs, bno);
            }
        }
        kfree(indir);
    }
    free_block(fs, indir_bno);
}

/* Release every data block owned by `inode` and zero its block pointers.
   Covers the 12 direct blocks, the singly-indirect block, and the
   doubly-indirect tree.  The doubly-indirect case used to be skipped by both
   truncate and unlink even though ext2_write allocates it, so every file over
   ~268 KiB leaked its blocks permanently.  Triple-indirect is not supported by
   ext2_write either, so there is nothing to free at i_block[14]. */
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
        uint8_t *dbl = kmalloc(fs->block_size);
        if (dbl) {
            if (read_block(fs, inode->i_block[13], dbl)) {
                uint32_t ptrs = fs->block_size / 4;
                for (uint32_t i = 0; i < ptrs; i++)
                    free_indirect(fs, ((uint32_t *)dbl)[i]);
            }
            kfree(dbl);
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
    inode.i_blocks = 0;
    return write_inode(fs, ino, &inode);
}

/* ---- VFS adapter -------------------------------------------------------------
   The bridge between the generic core and the on-disk code above.  Nodes are
   served through the superblock's inode cache (vfs_node_iget), so one inode
   has one node with coherent cached attributes, size, and page-cache state.
   Data blocks flow through the page cache (ext2_a_ops); directory mutations
   keep the raw block path and invalidate their cached pages afterwards. */

static bool ext2_stat_full(ext2_fs_t *fs, uint32_t ino, vfs_stat_t *out)
{
    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return false;
    out->mode  = inode.i_mode;
    out->nlink = inode.i_links_count;
    out->uid   = inode.i_uid;
    out->gid   = inode.i_gid;
    out->size  = inode.i_size;
    out->mtime = inode.i_mtime;
    return true;
}

static const vfs_node_ops_t ext2_node_ops;
static const vfs_sb_ops_t   ext2_sb_ops;

/* super_operations: alloc_node.  One node per inode, mapping attached. */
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
    n->ref        = 1;             /* the caller's reference */
    n->mode       = raw.i_mode;
    n->uid        = raw.i_uid;
    n->gid        = raw.i_gid;
    n->size       = raw.i_size;
    n->dead       = false;
    n->mapping    = m;
    n->hnext_cache = NULL;
    return n;
}

/* super_operations: destroy_node.  Pages were already released by the core. */
static void ext2_destroy_node(vfs_node_t *n)
{
    kfree(n->mapping);
    kfree(n);
}

/* super_operations: statfs. */
static void ext2_sb_statfs(vfs_sb_t *sb, uint64_t *total_bytes,
                           uint64_t *free_bytes)
{
    ext2_fs_t *fs = (ext2_fs_t *)sb;
    *total_bytes = (uint64_t)fs->cached_sb.s_blocks_count * fs->block_size;
    *free_bytes  = (uint64_t)fs->cached_sb.s_free_blocks_count * fs->block_size;
}

/* Copy a length-bounded walk name into a NUL-terminated buffer for the
   dirent helpers, which still speak C strings.  A uint8_t length can never
   exceed the 256-byte buffers every caller uses. */
static void name_copy(char *dst, const char *src, uint8_t len)
{
    memcpy(dst, src, len);
    dst[len] = '\0';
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

    uint32_t ino = alloc_inode(fs);
    if (!ino) return -VFS_ENOMEM;

    ext2_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode        = EXT2_IMODE_REG | 0644U;
    inode.i_uid         = (uint16_t)uid;
    inode.i_gid         = (uint16_t)gid;
    inode.i_links_count = 1;
    inode.i_size        = 0;
    if (!write_inode(fs, ino, &inode)) { free_inode(fs, ino); return -VFS_EIO; }

    if (!dir_add_entry(dir, nm, ino, 1 /* EXT2_FT_REG_FILE */)) {
        free_inode(fs, ino);
        return -VFS_EIO;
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

    uint32_t ino = alloc_inode(fs);
    if (!ino) return -VFS_ENOMEM;

    ext2_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode        = EXT2_IMODE_DIR | 0755U;
    inode.i_uid         = (uint16_t)uid;
    inode.i_gid         = (uint16_t)gid;
    inode.i_links_count = 2; /* . and parent */
    if (!write_inode(fs, ino, &inode)) { free_inode(fs, ino); return -VFS_EIO; }

    /* "." and ".." live in the new directory's own blocks; iget it so the
       dirent helper can target it (and invalidate its cached pages after). */
    vfs_node_t *child = vfs_node_iget(dir->sb, ino);
    if (!child) { free_inode(fs, ino); return -VFS_EIO; }

    if (!dir_add_entry(child, ".", ino, 2 /* EXT2_FT_DIR */) ||
        !dir_add_entry(child, "..", dir->ino, 2)) {
        vfs_node_put(child);
        free_inode(fs, ino);
        return -VFS_EIO;
    }

    /* Add entry in parent. */
    if (!dir_add_entry(dir, nm, ino, 2)) {
        vfs_node_put(child);
        free_inode(fs, ino);
        return -VFS_EIO;
    }

    /* Increment parent link count for the new subdir. */
    ext2_inode_t par;
    if (read_inode(fs, dir->ino, &par)) {
        par.i_links_count++;
        write_inode(fs, dir->ino, &par);
    }

    vfs_node_put(child);
    return 0;
}

/* Remove the name for a regular file from `parent`: decrement the link
   count, and free the inode once the last link is gone. */
static int unlink_in(vfs_node_t *parent, const char *name, uint8_t len)
{
    ext2_fs_t *fs = fs_of(parent);
    uint32_t ino = dir_search(parent, name, len);
    if (!ino) return -VFS_ENOENT;

    ext2_inode_t inode;
    if (!read_inode(fs, ino, &inode)) return -VFS_EIO;

    /* Unlinking a directory this way corrupted the filesystem: the link count
       went 2 -> 1 rather than to zero, "." and ".." were left behind, the
       parent's link count was never decremented, and every block the directory
       owned was leaked.  Directories go through node_rmdir. */
    if ((inode.i_mode & 0xf000U) == EXT2_IMODE_DIR) return -VFS_EISDIR;

    if (inode.i_links_count > 0) inode.i_links_count--;

    if (inode.i_links_count == 0) {
        /* Retire the cached node (dropping its pages) before the blocks are
           freed, so no stale copy outlives the inode. */
        vfs_node_forget(parent->sb, ino);
        free_inode_blocks(fs, &inode);
        inode.i_size   = 0;
        inode.i_blocks = 0;
        write_inode(fs, ino, &inode);
        free_inode(fs, ino);
    } else {
        write_inode(fs, ino, &inode);
    }

    if (!dir_remove_entry(parent, name)) return -VFS_EIO;
    return 0;
}

static int node_unlink(vfs_node_t *dir, const char *name, uint8_t len)
{
    char nm[256];
    name_copy(nm, name, len);
    return unlink_in(dir, nm, len);
}

/* Remove an empty directory: drop its entry from the parent, release its
   blocks and inode, and give the parent back the link that "." held. */
static int node_rmdir(vfs_node_t *dir, const char *name, uint8_t len)
{
    ext2_fs_t *fs = fs_of(dir);
    char nm[256];
    name_copy(nm, name, len);

    uint32_t ino = dir_search(dir, nm, len);
    if (!ino) return -VFS_ENOENT;
    if (ino == EXT2_ROOT_INO) return -VFS_EPERM;   /* never remove / */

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

    vfs_node_forget(dir->sb, ino);
    free_inode_blocks(fs, &inode);
    inode.i_size        = 0;
    inode.i_blocks      = 0;
    inode.i_links_count = 0;
    write_inode(fs, ino, &inode);
    free_inode(fs, ino);

    /* The child's ".." no longer references the parent. */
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

    /* Rename onto self is always a no-op. */
    uint32_t dst_ino = dir_search(newdir, nnm, nlen);
    if (dst_ino && dst_ino == src_ino) return 0;

    ext2_inode_t src_inode;
    if (!read_inode(fs, src_ino, &src_inode)) return -VFS_EIO;
    uint8_t ftype = ((src_inode.i_mode & 0xF000u) == 0x4000u) ? 2 : 1;

    /* If dest exists, remove it (files only; refuse to overwrite a dir).
       unlink_in also retires the destination's cached node. */
    if (dst_ino) {
        ext2_inode_t dst_inode;
        if (!read_inode(fs, dst_ino, &dst_inode)) return -VFS_EIO;
        if ((dst_inode.i_mode & 0xF000u) == 0x4000u) return -VFS_EISDIR;
        int r = unlink_in(newdir, nnm, nlen);
        if (r) return r;
    }

    if (!dir_add_entry(newdir, nnm, src_ino, ftype)) return -VFS_EIO;
    if (!dir_remove_entry(olddir, onm)) {
        dir_remove_entry(newdir, nnm);
        return -VFS_EIO;
    }

    /* Update ".." inside a moved directory when parent changes — through the
       moved directory's own page cache, so no cached copy disagrees. */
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
                        dir_block_dirty(src, b);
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
    }

    return 0;
}

/* inode_operations: read/write are the generic page-cache paths. */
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
    /* Drop cached pages first: they describe data that is about to be freed. */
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
    inode.i_uid = (uint16_t)uid;
    inode.i_gid = (uint16_t)gid;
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

static const vfs_node_ops_t ext2_node_ops = {
    .lookup   = node_lookup,
    .create   = node_create,
    .mkdir    = node_mkdir,
    .unlink   = node_unlink,
    .rmdir    = node_rmdir,
    .rename   = node_rename,
    .read     = node_read,
    .write    = node_write,
    .truncate = node_truncate,
    .stat     = node_stat,
    .chown    = node_chown,
    .chmod    = node_chmod,
    .listdir  = node_listdir,
};

static const vfs_sb_ops_t ext2_sb_ops = {
    .alloc_node    = ext2_alloc_node,
    .destroy_node  = ext2_destroy_node,
    .statfs        = ext2_sb_statfs,
};

/* ---- file_system_type ------------------------------------------------------ */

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
