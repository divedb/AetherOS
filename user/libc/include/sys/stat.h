#ifndef _SYS_STAT_H
#define _SYS_STAT_H

#include <sys/types.h>
#include <aether/stat.h>

int stat(const char *path, struct stat *buf);

#endif
