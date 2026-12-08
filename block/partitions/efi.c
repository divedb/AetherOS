#include <aether/gpt.h>

#include <stddef.h>
#include <stdint.h>

#include <aether/string.h>
#include <aether/pmm.h>
#include <asm/vmm.h>

/// \brief GPT header magic: "EFI PART"
#define GPT_SIGNATURE  0x5452415020494645ULL

/// \brief The scratch page gpt_read reads through: eight 512-byte sectors per call.
#define GPT_IO_BYTES    4096u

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
} __attribute__((packed)) gpt_header_t;

typedef struct {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
    uint16_t name[36]; ///< \brief UTF-16
} __attribute__((packed)) gpt_entry_t;

static const uint8_t zero_guid[16] = {0};

/// \brief CRC-32 as the UEFI spec defines it for the GPT: the reflected IEEE 802.3
/// polynomial 0xedb88320, seeded and finalized with 0xffffffff -- the value
/// zlib's crc32(), parted and sgdisk all compute.  Bitwise rather than
/// table-driven: it runs once per boot, over a header and a few KiB of entries.
/// `crc` seeds the run, so an array can be checksummed a chunk at a time.
///
/// \param crc Crc.
/// \param data Data to process.
/// \param len Length in bytes.
/// \return Result of type uint32_t.
static uint32_t crc32_update(uint32_t crc, const uint8_t *data, uint32_t len)
{
    uint32_t c = ~crc;
    while (len-- != 0) {
        c ^= *data++;
        for (int bit = 0; bit < 8; bit++) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

int gpt_read(blkdev_t *dev, gpt_partition_t *parts, int max)
{
    uint64_t buf_phys = pmm_alloc_page();
    if (buf_phys == PMM_ALLOC_FAILED) return 0;
    uint8_t *buf = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + buf_phys);

    int found = 0;
    gpt_header_t hdr;

    /// \brief Read LBA 1: the primary GPT header.
    if (!blkdev_read(dev, 1, 1, buf)) goto out;
    memcpy(&hdr, buf, sizeof(hdr));

    /// \brief The header vouches for itself before it can vouch for anything else:
    /// it is the primary one (MyLBA is the sector it was read from), it states
    /// a sane size, and it carries the CRC of its first HeaderSize bytes with
    /// the CRC field itself zeroed (UEFI 2.x, "GPT Header").  A header used to
    /// be believed as far as its signature: one flipped bit in the entry
    /// array's location or size was enough to send this walk anywhere.
    if (hdr.signature != GPT_SIGNATURE || hdr.my_lba != 1 ||
        hdr.header_size < sizeof(gpt_header_t) || hdr.header_size > 512u) {
        goto out;
    }
    uint8_t *crc_field = buf + offsetof(gpt_header_t, header_crc32);
    uint32_t crc_stored;
    memcpy(&crc_stored, crc_field, sizeof(crc_stored));
    memset(crc_field, 0, sizeof(crc_stored));
    uint32_t crc = crc32_update(0, buf, hdr.header_size);
    if (crc != crc_stored) goto out;

    uint64_t entry_lba   = hdr.partition_entry_lba;
    uint32_t entry_size  = hdr.size_of_partition_entry;
    uint32_t entry_count = hdr.num_partition_entries;

    /// \brief Validate untrusted on-disk fields before using them as divisors / bounds.
    /// A zero or oversized entry size would divide-by-zero (#DE) or index past
    /// the 512-byte sector buffer. GPT entries are 128 bytes and must fit in a
    /// sector. Also cap the entry count to a sane maximum.
    if (entry_size < sizeof(gpt_entry_t) || entry_size > 512U ||
        (512U % entry_size) != 0U || entry_count > 4096U) {
        goto out;
    }

    /// \brief Walk the partition entry array.  Every byte of it is read however few
    /// partitions are wanted, because its CRC -- over exactly NumberOfPartition-
    /// Entries * SizeOfPartitionEntry bytes -- has to match before any entry in
    /// it can be believed.  Entries are collected on the way and only count if
    /// the checksum does in the end.
    uint32_t array_bytes = entry_count * entry_size;
    uint32_t crc_entries = 0;
    for (uint32_t off = 0; off < array_bytes; off += GPT_IO_BYTES) {
        uint32_t want = array_bytes - off;
        if (want > GPT_IO_BYTES) want = GPT_IO_BYTES;
        uint32_t sectors = (want + 511u) / 512u;
        if (!blkdev_read(dev, entry_lba + off / 512u, sectors, buf)) goto out;

        crc_entries = crc32_update(crc_entries, buf, want);
        for (uint32_t pos = 0; pos < want && found < max; pos += entry_size) {
            const gpt_entry_t *e = (const gpt_entry_t *)(buf + pos);
            /// \brief Skip empty entries (all-zero type GUID).
            if (memcmp(e->type_guid, zero_guid, 16) == 0) continue;

            parts[found].first_lba = e->first_lba;
            parts[found].last_lba  = e->last_lba;
            memcpy(parts[found].type_guid, e->type_guid, 16);
            ++found;
        }
    }
    if (crc_entries != hdr.partition_entry_crc32) found = 0;

out:
    pmm_free_page(buf_phys);
    return found;
}
