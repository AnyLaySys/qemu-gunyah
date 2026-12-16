/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_VIRTIO_BLK_H
#define GH_VIRTIO_BLK_H

#include "virtio.h"

typedef struct {
    HANDLE File;
    HANDLE Vhd;
    UINT64 Capacity;
    BOOLEAN ReadOnly;
} GH_BLOCK;

BOOLEAN GhBlockOpen(GH_BLOCK *Block, GH_VIRTIO *Device, const char *Drive);
BOOLEAN GhBlockOpenFile(GH_BLOCK *Block, GH_VIRTIO *Device, const char *Path, BOOLEAN ReadOnly, BOOLEAN Vhdx);
void GhBlockClose(GH_BLOCK *Block);

#endif
