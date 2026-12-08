#ifndef _AETHER_FB_H
#define _AETHER_FB_H

#include <asm/bootinfo.h>

void fb_init(const struct os_framebuffer_info *info, uint64_t direct_map_base);
void fb_clear(uint32_t color);
void fb_remap(const struct os_framebuffer_info *info);

#endif

