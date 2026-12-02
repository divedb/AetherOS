#include "util.h"

void *mem_set(void *dest, int value, uint64_t count)
{
    uint8_t *out = dest;
    for (uint64_t i = 0; i < count; ++i) {
        out[i] = (uint8_t)value;
    }
    return dest;
}

void *mem_copy(void *dest, const void *src, uint64_t count)
{
    uint8_t       *out = dest;
    const uint8_t *in  = src;
    for (uint64_t i = 0; i < count; ++i) {
        out[i] = in[i];
    }
    return dest;
}

uint64_t align_down(uint64_t value, uint64_t alignment)
{
    return value & ~(alignment - 1ULL);
}

uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1ULL) & ~(alignment - 1ULL);
}
