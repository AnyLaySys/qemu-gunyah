/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <string.h>

#include "gh_abi.h"
#include "virtio.h"

#define VIRTIO_NEXT 1
#define VIRTIO_DRIVER_OK 4
#define VIRTIO_FEATURES_OK 8
#define VIRTIO_FAILED 128
#define VIRTIO_REQUIRED_FEATURES (3ULL << 32)

UINT32 GhVirtioRead(GH_VIRTIO *Device, UINT32 Offset, UINT32 Width)
{
    GH_VIRTIO_QUEUE *Queue = Device->QueueSelect < Device->QueueCount ?
                            &Device->Queues[Device->QueueSelect] : NULL;
    UINT32 Value = 0;

    if (Offset >= 0x100) {
        Offset -= 0x100;
        if (Width <= sizeof(Value) && Offset < Device->ConfigSize) {
            memcpy(&Value, (const UINT8 *)Device->Config + Offset,
                   min(Width, Device->ConfigSize - Offset));
        }
        return Value;
    }
    switch (Offset) {
    case 0x000: return 0x74726976;
    case 0x004: return 2;
    case 0x008: return Device->Id;
    case 0x00c: return 0x1af4;
    case 0x010:
        return Device->FeatureSelect < 2 ?
               (UINT32)((Device->Features | VIRTIO_REQUIRED_FEATURES) >>
                        (32 * Device->FeatureSelect)) : 0;
    case 0x034: return Queue ? VIRTIO_QUEUE_MAX : 0;
    case 0x044: return Queue && Queue->Ready;
    case 0x060: return Device->Interrupt;
    case 0x070: return Device->Status;
    case 0x0b0: return Device->ShmSelect == 1 && Device->HostVisible ? GH_GPU_SIZE : UINT32_MAX;
    case 0x0b4: return Device->ShmSelect == 1 && Device->HostVisible ? 0 : UINT32_MAX;
    case 0x0b8: return (UINT32)Device->HostVisible;
    case 0x0bc: return (UINT32)(Device->HostVisible >> 32);
    default: return 0;
    }
}

int GhVirtioNext(GH_VIRTIO *Device, GH_VIRTIO_QUEUE *Queue,
                 GH_VIRTIO_CHAIN *Chain)
{
    UINT16 Avail, Index;
    BOOLEAN Writable = FALSE;

    if (!Queue->Ready || !Queue->Kicked) {
        return 0;
    }
    if (!Device->Copy(Queue->Avail + 2, &Avail, sizeof(Avail), FALSE) ||
        (UINT16)(Avail - Queue->LastAvail) > Queue->Size) {
        return -1;
    }
    if (Avail == Queue->LastAvail) {
        Queue->Kicked = FALSE;
        return 0;
    }
    if (!Device->Copy(Queue->Avail + 4 + 2 * (Queue->LastAvail % Queue->Size),
                      &Index, sizeof(Index), FALSE)) {
        return -1;
    }

    Chain->Head = Index;
    Chain->Count = 0;
    for (;;) {
        GH_VIRTIO_DESC *Desc = &Chain->Desc[Chain->Count];

        if (Index >= Queue->Size ||
            !Device->Copy(Queue->Desc + Index * sizeof(*Desc),
                          Desc, sizeof(*Desc), FALSE) ||
            (Desc->Flags & ~(VIRTIO_NEXT | VIRTIO_WRITE)) ||
            (Writable && !(Desc->Flags & VIRTIO_WRITE))) {
            return -1;
        }
        Chain->Count++;
        if (!(Desc->Flags & VIRTIO_NEXT)) {
            break;
        }
        if (Chain->Count == Queue->Size) {
            return -1;
        }
        Writable = (Desc->Flags & VIRTIO_WRITE) != 0;
        Index = Desc->Next;
    }
    Queue->LastAvail++;
    return 1;
}

BOOLEAN GhVirtioComplete(GH_VIRTIO *Device, GH_VIRTIO_QUEUE *Queue,
                         UINT16 Head, UINT32 Length)
{
    UINT32 Used[] = {Head, Length};
    UINT16 Flags;

    if (!Device->Copy(Queue->Used + 4 + sizeof(Used) * (Queue->LastUsed % Queue->Size),
                      Used, sizeof(Used), TRUE)) {
        return FALSE;
    }
    Queue->LastUsed++;
    if (!Device->Copy(Queue->Used + 2, &Queue->LastUsed, sizeof(Queue->LastUsed), TRUE) ||
        !Device->Copy(Queue->Avail, &Flags, sizeof(Flags), FALSE)) {
        return FALSE;
    }
    if (!(Flags & 1)) {
        Device->Interrupt |= 1;
    }
    return TRUE;
}

UINT64 GhVirtioLength(const GH_VIRTIO_CHAIN *Chain, BOOLEAN Write)
{
    UINT64 Length = 0;

    for (UINT16 i = 0; i < Chain->Count; i++) {
        if (!!(Chain->Desc[i].Flags & VIRTIO_WRITE) == Write) {
            Length += Chain->Desc[i].Length;
        }
    }
    return Length;
}

BOOLEAN GhVirtioCopy(GH_VIRTIO *Device, const GH_VIRTIO_CHAIN *Chain,
                     BOOLEAN Write, UINT32 Offset, void *Buffer, UINT32 Size)
{
    UINT8 *Bytes = Buffer;

    for (UINT16 i = 0; i < Chain->Count && Size; i++) {
        const GH_VIRTIO_DESC *Desc = &Chain->Desc[i];
        if (!!(Desc->Flags & VIRTIO_WRITE) != Write) {
            continue;
        }
        if (Offset >= Desc->Length) {
            Offset -= Desc->Length;
            continue;
        }

        UINT32 Part = min(Size, Desc->Length - Offset);
        if (Desc->Address > UINT64_MAX - Offset ||
            !Device->Copy(Desc->Address + Offset, Bytes, Part, Write)) {
            return FALSE;
        }
        Bytes += Part;
        Size -= Part;
        Offset = 0;
    }
    return Size == 0;
}

BOOLEAN GhVirtioPoll(GH_VIRTIO *Device)
{
    return (Device->Status & (VIRTIO_DRIVER_OK | VIRTIO_FAILED)) !=
           VIRTIO_DRIVER_OK || Device->Poll(Device);
}

static void SetWord(UINT64 *Field, UINT32 Word, UINT32 Value)
{
    UINT32 Shift = 32 * Word;
    *Field = (*Field & ~(0xffffffffULL << Shift)) | ((UINT64)Value << Shift);
}

void GhVirtioWrite(GH_VIRTIO *Device, UINT32 Offset, UINT32 Value)
{
    if (Offset >= 0x100) {
        if (Device->ConfigWrite) {
            Device->ConfigWrite(Device, Offset - 0x100, Value);
        }
        return;
    }
    GH_VIRTIO_QUEUE *Queue = Device->QueueSelect < Device->QueueCount ?
                            &Device->Queues[Device->QueueSelect] : NULL;

    switch (Offset) {
    case 0x0ac: Device->ShmSelect = Value; break;
    case 0x014:
        Device->FeatureSelect = Value;
        break;
    case 0x024:
        Device->DriverSelect = Value;
        break;
    case 0x020:
        if (Device->DriverSelect < 2 && !(Device->Status & VIRTIO_FEATURES_OK)) {
            SetWord(&Device->Negotiated, Device->DriverSelect, Value);
        }
        break;
    case 0x030:
        Device->QueueSelect = Value;
        break;
    case 0x038:
        if (Queue && !Queue->Ready && Value && Value <= VIRTIO_QUEUE_MAX &&
            !(Value & (Value - 1))) {
            Queue->Size = Value;
        }
        break;
    case 0x044:
        if (Queue && Value == 0) {
            Queue->Ready = FALSE;
            Queue->Kicked = FALSE;
        } else if (Queue && Value == 1 && Queue->Size && !(Queue->Desc & 15) &&
                   !(Queue->Avail & 1) && !(Queue->Used & 3)) {
            Queue->Ready = TRUE;
        }
        break;
    case 0x050:
        if (Value < Device->QueueCount && Device->Queues[Value].Ready) {
            Device->Queues[Value].Kicked = TRUE;
        }
        break;
    case 0x064:
        Device->Interrupt &= ~Value;
        break;
    case 0x070:
        Device->Status = Value & 0xff;
        if (!Device->Status) {
            if (Device->Reset) {
                Device->Reset(Device);
            }
            memset(Device->Queues, 0, sizeof(Device->Queues));
            Device->Interrupt = Device->FeatureSelect = Device->DriverSelect =
                Device->QueueSelect = 0;
            Device->Negotiated = 0;
        } else if ((Device->Status & VIRTIO_FEATURES_OK) &&
                   ((Device->Negotiated & ~(Device->Features | VIRTIO_REQUIRED_FEATURES)) ||
                    (Device->Negotiated & VIRTIO_REQUIRED_FEATURES) != VIRTIO_REQUIRED_FEATURES)) {
            Device->Status &= ~VIRTIO_FEATURES_OK;
        }
        break;
    case 0x080: case 0x084:
    case 0x090: case 0x094:
    case 0x0a0: case 0x0a4:
        if (Queue && !Queue->Ready) {
            UINT64 *Address = Offset < 0x090 ? &Queue->Desc :
                              Offset < 0x0a0 ? &Queue->Avail : &Queue->Used;
            SetWord(Address, (Offset >> 2) & 1, Value);
        }
        break;
    }
}
