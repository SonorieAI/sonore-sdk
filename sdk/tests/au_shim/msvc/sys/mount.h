// SPDX-License-Identifier: Apache-2.0
// sys/mount.h for MSVC ONLY, which has none: see posix_compat.h. The part of
// macOS's that file_types.h lists the disks with.
#pragma once
#include <stdint.h>
#define MNT_NOWAIT 2
#define MNT_DONTBROWSE 0x00100000
struct statfs {
  uint32_t f_flags;
  char f_mntonname[1024];
};
extern "C" int getfsstat(struct statfs*, int, int);
