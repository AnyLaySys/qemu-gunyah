/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_VIRTIO_H
#define GH_VIRTIO_H

#define VIRTIO_QUEUE_MAX 128
#define VIRTIO_WRITE 2

typedef BOOLEAN (*GH_DMA_COPY)(UINT64 Address, void *Data, UINT32 Size,
                               BOOLEAN ToGuest);

typedef struct {
    UINT64 Address;
    UINT32 Length;
    UINT16 Flags, Next;
} GH_VIRTIO_DESC;

typedef struct {
    UINT16 Head, Count;
    GH_VIRTIO_DESC Desc[VIRTIO_QUEUE_MAX];
} GH_VIRTIO_CHAIN;

typedef struct {
    UINT64 Desc, Avail, Used;
    UINT32 Size;
    UINT16 LastAvail, LastUsed;
    BOOLEAN Ready, Kicked;
} GH_VIRTIO_QUEUE;

typedef struct GH_VIRTIO {
    SRWLOCK Lock;
    GH_DMA_COPY Copy;
    void *Backend;
    BOOLEAN (*Poll)(struct GH_VIRTIO *Device);
    void (*Reset)(struct GH_VIRTIO *Device);
    const void *Config;
    void (*ConfigWrite)(struct GH_VIRTIO *Device, UINT32 Offset, UINT32 Value);
    UINT32 ConfigSize, Id, QueueCount;
    UINT64 Features, Negotiated, HostVisible;
    UINT32 ShmSelect;
    GH_VIRTIO_QUEUE Queues[4];
    UINT32 FeatureSelect, DriverSelect, QueueSelect, Status, Interrupt;
    UINT64 Bell;
    BOOLEAN Irq;
} GH_VIRTIO;

BOOLEAN GhVirtioPoll(GH_VIRTIO *Device);
UINT32 GhVirtioRead(GH_VIRTIO *Device, UINT32 Offset, UINT32 Width);
void GhVirtioWrite(GH_VIRTIO *Device, UINT32 Offset, UINT32 Value);
int GhVirtioNext(GH_VIRTIO *Device, GH_VIRTIO_QUEUE *Queue,
                 GH_VIRTIO_CHAIN *Chain);
BOOLEAN GhVirtioComplete(GH_VIRTIO *Device, GH_VIRTIO_QUEUE *Queue,
                         UINT16 Head, UINT32 Length);
UINT64 GhVirtioLength(const GH_VIRTIO_CHAIN *Chain, BOOLEAN Write);
BOOLEAN GhVirtioCopy(GH_VIRTIO *Device, const GH_VIRTIO_CHAIN *Chain,
                     BOOLEAN Write, UINT32 Offset, void *Buffer, UINT32 Size);

BOOLEAN GhNetOpen(GH_VIRTIO *Device, const char *Guid);
void GhNetClose(GH_VIRTIO *Device);
BOOLEAN GhSoundOpen(GH_VIRTIO *Device);
void GhSoundClose(GH_VIRTIO *Device);
BOOLEAN GhVsockOpen(GH_VIRTIO *Device, UINT16 Port, const char *Path);
void GhVsockClose(GH_VIRTIO *Device);

#endif
