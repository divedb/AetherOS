#ifndef KERNEL_BLOCK_RAMBLK_H
#define KERNEL_BLOCK_RAMBLK_H

#include <stdbool.h>
#include <stdint.h>

#include "block/blkdev.h"

/// \file kernel/drivers/block/ramblk.h
///
/// \brief Memory-backed block device for hermetic filesystem tests.
///
/// Phase 0 of the storage roadmap (docs/fs.md §11): a `blkdev_t` whose
/// sectors live in PMM pages, so filesystem code can be exercised without
/// touching (or depending on) real hardware.  On top of the plain
/// read/write contract it adds the two observability hooks the later
/// phases build their tests on:
///
/// - a **write journal** recording the first RAMBLK_JOURNAL_ENTRIES write
///   calls (lba, count), plus total counters, so tests can assert what the
///   filesystem actually sent to the device and in what order;
/// - **fault injection**: the Nth read or write call can be made to fail,
///   with the image untouched, to exercise error paths hermetically.
///
/// The image is zeroed on creation.  Buffers passed to read/write follow
/// the usual blkdev contract (direct-map memory); ramblk itself only
/// memcpys, so any kernel pointer would work in practice, but tests keep
/// to the contract so they cannot pass by accident.
///
/// \note Single-threaded by design: ktest runs on the BSP at boot, and the
/// global VFS mutex serializes everything that touches a mounted ramblk.
/// The counters need no locking under that assumption.

/// \brief Journal ring capacity; writes beyond it are counted but not recorded.
#define RAMBLK_JOURNAL_ENTRIES 64u

/// \brief One recorded device write.
typedef struct {
    uint64_t lba;     ///< First sector written.
    uint32_t count;   ///< Sectors written.
} ramblk_write_rec_t;

/// \brief A memory-backed block device.  Embeds the blkdev_t, so
/// `(blkdev_t *)&rk` is the device to hand to filesystems.
typedef struct {
    blkdev_t           dev;
    uint64_t          *pages;     ///< PMM pages backing the image.
    uint32_t           page_count;
    uint64_t           sectors;   ///< Image size in 512-byte sectors.
    uint64_t           reads;     ///< Completed read calls.
    uint64_t           writes;    ///< Completed write calls.
    ramblk_write_rec_t journal[RAMBLK_JOURNAL_ENTRIES];
    uint32_t           journal_len;
    /// \brief 1-based index of the write call to fail; 0 disables.
    uint64_t           fail_write_at;
    /// \brief 1-based index of the read call to fail; 0 disables.
    uint64_t           fail_read_at;
} ramblk_t;

/// \brief Create a zeroed ramblk of `sectors` 512-byte sectors.
/// \param sectors  image size; must be > 0.
/// \return the device, or NULL if the image could not be allocated.
ramblk_t *ramblk_create(uint64_t sectors);

/// \brief Free the device and its image.
/// \param rk  device from ramblk_create(); NULL tolerated.
void ramblk_destroy(ramblk_t *rk);

/// \brief Number of completed read calls.
uint64_t ramblk_read_count(const ramblk_t *rk);

/// \brief Number of completed write calls (failed attempts not counted).
uint64_t ramblk_write_count(const ramblk_t *rk);

/// \brief Journal entries recorded so far (capped at the ring size).
uint32_t ramblk_journal_len(const ramblk_t *rk);

/// \brief Journal entry `i` (0 = oldest recorded).  Valid while i < len.
const ramblk_write_rec_t *ramblk_journal_at(const ramblk_t *rk, uint32_t i);

/// \brief Make the `write_index`-th write call (1-based) fail once.
/// \param rk           device.
/// \param write_index  1-based call number; 0 disables injection.
void ramblk_fail_write_at(ramblk_t *rk, uint64_t write_index);

/// \brief Make the `read_index`-th read call (1-based) fail once.
/// \param rk          device.
/// \param read_index  1-based call number; 0 disables injection.
void ramblk_fail_read_at(ramblk_t *rk, uint64_t read_index);

/// \brief Disable both fault-injection hooks.
void ramblk_clear_faults(ramblk_t *rk);

#endif
