#ifndef KERNEL_EXEC_ELF_H
#define KERNEL_EXEC_ELF_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t entry;    ///< \brief user-mode entry point (RIP)
    uint64_t user_sp;  ///< \brief initial user stack pointer (RSP)
    uint64_t cr3;      ///< \brief PML4 physical address for the new address space
    /// \brief Data pages resident in the new space (segments + stack, no page-table
    /// pages): the seed of the loader's page accounting.
    uint64_t pages;
} elf_load_result_t;

/// \brief Load an ELF64 executable image into a fresh address space.
/// Returns true on success and fills *out; false on any validation or OOM error.
///
/// \param image Image.
/// \param size Size in bytes.
/// \param out Output storage for the result.
/// \return true on success and fills *out; false on any validation or OOM error.
bool elf_load(const void *image, uint64_t size, elf_load_result_t *out);

#endif
