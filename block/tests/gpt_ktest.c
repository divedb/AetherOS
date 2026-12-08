#include <aether/ktest/suites.h>

#include <stddef.h>
#include <stdint.h>

#include "block/gpt.h"
#include "drivers/block/ramblk.h"
#include "drivers/tty/serial/serial.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include <asm/vmm.h>
#include <aether/ktest/ktest.h>

/// \brief Phase 1 of the storage roadmap (docs/fs.md §11): the GPT parser verifies
/// both checksums before it believes a header or an entry.  The fixture is a
/// complete disk label written the way parted writes one -- geometry, entries,
/// then the header with the CRCs filled in -- using this file's own
/// table-driven CRC-32, a different derivation from the kernel's bitwise one.
/// That the two compute the standard is also checked end to end by the boot
/// test, whose disk image carries a label made by parted.

typedef struct {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved;
    uint64_t my_lba;
    uint64_t alternate_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t  disk_guid[16];
    uint64_t partition_entry_lba;
    uint32_t num_partition_entries;
    uint32_t size_of_partition_entry;
    uint32_t partition_entry_crc32;
} __attribute__((packed)) t_header_t;

typedef struct {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
    uint16_t name[36]; ///< \brief UTF-16
} __attribute__((packed)) t_entry_t;

/// \brief Geometry of the fixture: a 2 MiB disk, 128-byte entries at LBA 2..33.
#define T_SECTORS      4096u
#define T_ENTRY_LBA    2u
#define T_ENTRY_COUNT  128u
#define T_ENTRY_SIZE   128u
#define T_ARRAY_BYTES  (T_ENTRY_COUNT * T_ENTRY_SIZE)

static uint32_t crc_table[256];

/// \brief Table-driven reflected CRC-32.  The table is grown from the polynomial by
/// the shift-and-conditional-xor recursion.
///
/// \return No value.
static void crc_init(void)
{
    for (uint32_t n = 0; n < 256u; n++) {
        uint32_t c = n;
        for (int i = 0; i < 8; i++) c = (c & 1u) ? (c >> 1) ^ 0xedb88320u : (c >> 1);
        crc_table[n] = c;
    }
}

static uint32_t t_crc32(uint32_t crc, const uint8_t *data, uint32_t len)
{
    uint32_t c = ~crc;
    while (len-- != 0) c = crc_table[(c ^ *data++) & 0xffu] ^ (c >> 8);
    return ~c;
}

/// \brief The blkdev contract wants direct-map memory; the fixture is ordinary
/// memory, so it goes through a bounce page, a sector at a time.
static uint8_t *bounce;

static bool rd(ramblk_t *rk, uint64_t lba, uint32_t count, void *buf)
{
    uint8_t *p = (uint8_t *)buf;
    for (uint32_t s = 0; s < count; s++) {
        if (!blkdev_read(&rk->dev, lba + s, 1, bounce)) return false;
        memcpy(p + s * 512u, bounce, 512u);
    }
    return true;
}

static bool wr(ramblk_t *rk, uint64_t lba, uint32_t count, const void *buf)
{
    const uint8_t *p = (const uint8_t *)buf;
    for (uint32_t s = 0; s < count; s++) {
        memcpy(bounce, p + s * 512u, 512u);
        if (!blkdev_write(&rk->dev, lba + s, 1, bounce)) return false;
    }
    return true;
}

static t_header_t hdr;

static const uint8_t type_a[16] = {
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};
static const uint8_t type_b[16] = {
    0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
};

/// \brief Store `hdr` at LBA 1 with a correct CRC over the header_size bytes it
/// declares -- so a test can hand the parser a perfectly checksummed header
/// and be refused by the geometry rules alone.
///
/// \param rk Rk.
/// \return No value.
static void put_header(ramblk_t *rk)
{
    /// \brief Room beyond a sector: one test declares a header_size past it.
    static uint8_t sec[1024];
    memset(sec, 0, sizeof(sec));
    memcpy(sec, &hdr, sizeof(hdr));
    ((t_header_t *)sec)->header_crc32 = 0;
    ((t_header_t *)sec)->header_crc32 = t_crc32(0, sec, hdr.header_size);
    KTEST_ASSERT(wr(rk, 1, 1, sec));
}

/// \brief Write the entry array (two partitions, in slots 0 and 1) and a header
/// describing it, CRCs last, in the order a label tool writes them.
///
/// \param rk Rk.
/// \return No value.
static void build_label(ramblk_t *rk)
{
    static uint8_t array[T_ARRAY_BYTES];
    memset(array, 0, sizeof(array));

    t_entry_t *e = (t_entry_t *)(array + 0u * T_ENTRY_SIZE);
    memcpy(e->type_guid, type_a, 16);
    e->first_lba = 2048u;
    e->last_lba  = T_SECTORS - 3u;

    e = (t_entry_t *)(array + 1u * T_ENTRY_SIZE);
    memcpy(e->type_guid, type_b, 16);
    e->first_lba = T_ENTRY_LBA + T_ARRAY_BYTES / 512u;
    e->last_lba  = 1023u;

    KTEST_ASSERT(wr(rk, T_ENTRY_LBA, T_ARRAY_BYTES / 512u, array));

    memset(&hdr, 0, sizeof(hdr));
    hdr.signature = 0x5452415020494645ull;         ///< \brief "EFI PART"
    hdr.revision = 0x00010000u;
    hdr.header_size = (uint32_t)sizeof(t_header_t);
    hdr.my_lba = 1;
    hdr.alternate_lba = T_SECTORS - 1u;
    hdr.first_usable_lba = T_ENTRY_LBA + T_ARRAY_BYTES / 512u;
    hdr.last_usable_lba = T_SECTORS - 2u;
    for (int i = 0; i < 16; i++) hdr.disk_guid[i] = (uint8_t)(0x30u + i);
    hdr.partition_entry_lba = T_ENTRY_LBA;
    hdr.num_partition_entries = T_ENTRY_COUNT;
    hdr.size_of_partition_entry = T_ENTRY_SIZE;
    hdr.partition_entry_crc32 = t_crc32(0, array, sizeof(array));
    put_header(rk);
}

/// \brief Complement one byte of a header sector on disk; the same call undoes it.
/// `off` is within that one sector (0..511).
///
/// \param rk Rk.
/// \param lba Starting logical block address.
/// \param off Offset within the object.
/// \return No value.
static void flip_byte(ramblk_t *rk, uint64_t lba, uint32_t off)
{
    uint8_t sec[512];
    KTEST_ASSERT(rd(rk, lba, 1, sec));
    sec[off] ^= 0xffu;
    KTEST_ASSERT(wr(rk, lba, 1, sec));
}

/// \brief Complement one byte of the entry array on disk; the same call undoes it.
/// `off` is an offset into the array, which spans several sectors.
///
/// \param rk Rk.
/// \param off Offset within the object.
/// \return No value.
static void flip_entry_byte(ramblk_t *rk, uint32_t off)
{
    flip_byte(rk, T_ENTRY_LBA + off / 512u, off % 512u);
}

void test_gpt_run(void)
{
    ktest_suite("gpt");
    crc_init();
    /// \brief Known-answer check for the fixture's own checksum.
    KTEST_ASSERT(t_crc32(0, (const uint8_t *)"123456789", 9) == 0xcbf43926u);

    uint64_t page = pmm_alloc_page();
    KTEST_ASSERT(page != PMM_ALLOC_FAILED);
    bounce = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + page);

    ramblk_t *rk = ramblk_create(T_SECTORS);
    KTEST_ASSERT(rk != NULL);
    build_label(rk);

    /// \brief an intact label
    gpt_partition_t parts[4];
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 2);
    KTEST_ASSERT(parts[0].first_lba == 2048u && parts[0].last_lba == T_SECTORS - 3u);
    KTEST_ASSERT(memcmp(parts[0].type_guid, type_a, 16) == 0);
    KTEST_ASSERT(parts[1].first_lba == 34u && parts[1].last_lba == 1023u);
    KTEST_ASSERT(memcmp(parts[1].type_guid, type_b, 16) == 0);
    /// \brief One read for the header, four 8-sector reads through the entry array.
    KTEST_ASSERT(ramblk_read_count(rk) == 5);

    /// \brief `max` limits what comes back, not what gets verified: the array is
    /// read and checksummed in full even for a caller that wants nothing.
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 1) == 1);
    KTEST_ASSERT(parts[0].first_lba == 2048u);
    KTEST_ASSERT(ramblk_read_count(rk) == 10);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 0) == 0);
    KTEST_ASSERT(ramblk_read_count(rk) == 15);

    /// \brief corruption is refused
    /// \brief A flipped header byte: in the disk GUID, which nothing else looks at.
    flip_byte(rk, 1, 56);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    flip_byte(rk, 1, 56);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 2);

    /// \brief A flipped byte in an entry the walk never visits: slot 5 is empty, but
    /// its bytes are still covered by the array checksum.
    flip_entry_byte(rk, 5u * T_ENTRY_SIZE + 100u);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    flip_entry_byte(rk, 5u * T_ENTRY_SIZE + 100u);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 2);

    /// \brief Not a GPT header at all.
    flip_byte(rk, 1, 0);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    flip_byte(rk, 1, 0);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 2);

    /// \brief well-checksummed nonsense -------------------------------------- *
    /// Each header below carries a correct CRC, so it is the header's own
    /// rules that refuse it, not the checksum.
    uint32_t size = hdr.header_size;
    hdr.header_size = 91;                    ///< \brief shorter than a header
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.header_size = 600;                   ///< \brief longer than a sector
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.header_size = size;

    hdr.my_lba = 7;                          ///< \brief a copy, not the primary
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.my_lba = 1;

    hdr.size_of_partition_entry = 0;         ///< \brief would divide by zero
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.size_of_partition_entry = 100;       ///< \brief does not tile a sector
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.size_of_partition_entry = T_ENTRY_SIZE;

    hdr.num_partition_entries = 5000;        ///< \brief past the cap
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 0);
    hdr.num_partition_entries = T_ENTRY_COUNT;

    /// \brief Restored, it reads again.
    put_header(rk);
    KTEST_ASSERT(gpt_read(&rk->dev, parts, 4) == 2);

    ramblk_destroy(rk);
    pmm_free_page(page);
    bounce = NULL;
}
