/* SPDX-License-Identifier: GPL-2.0-only */

#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "virtio-blk.h"
#include "display.h"

#include "gh_abi.h"

#define GH_MAX_VCPUS 8

#define GH_RM_RPC_MEM_SHARE         0x51000013

#define GH_RM_RPC_MEM_LEND          0x51000012
#define GH_RM_RPC_MEM_RECLAIM       0x51000015
#define GH_RM_RPC_VM_ALLOC_VMID     0x56000001
#define GH_RM_RPC_VM_DEALLOC_VMID   0x56000002
#define GH_RM_RPC_VM_START          0x56000004
#define GH_RM_RPC_VM_STOP           0x56000005

#define GH_RM_RPC_VM_RESET          0x56000006
#define GH_RM_RPC_VM_CONFIG_IMAGE   0x56000009
#define GH_RM_RPC_VM_INIT           0x5600000B
#define GH_RM_RPC_VM_GET_STATE      0x56000017
#define GH_RM_RPC_VM_GET_HYP_RESOURCES 0x56000020

#define GH_RM_RPC_VM_SET_ADDRESS_LAYOUT 0x56000034

#define GH_RM_RPC_VM_SET_CONTEXT    0x56000031

#define GH_RM_RPC_VM_SET_FIRMWARE_MEM 0x56000032

#define GH_CONTEXT_REG_SET_PC       1

#define GH_RM_STATUS_OK 0
#define GH_RM_VM_RUNNING 3
#define GH_RM_VM_PAUSED 4
#define GH_RM_VM_LOAD 5
#define GH_RM_VM_RESET 11
#define GH_PL011_BASE    0x09000000ULL
#define GH_PL011_DR      0x000
#define GH_PL011_FR      0x018

typedef struct _RM_VM_CONFIG_REQ {
    UINT16 Vmid;
    UINT16 AuthMech;
    UINT32 MemHandle;
    UINT64 ImageOffset;
    UINT64 ImageSize;
    UINT64 DtbOffset;
    UINT64 DtbSize;
} RM_VM_CONFIG_REQ;

typedef struct __attribute__((packed)) _RM_HYP_RESOURCE {
    UINT8 Type;
    UINT8 Reserved;
    UINT16 PartnerVmid;
    UINT32 ResourceHandle;
    UINT32 ResourceLabel;
    UINT64 CapId;
    UINT32 VirqHandle;
    UINT32 Virq;
    UINT64 Base;
    UINT64 Size;
} RM_HYP_RESOURCE;

typedef struct _RM_HYP_RESOURCES {
    UINT32 Count;
    RM_HYP_RESOURCE Entries[64];
} RM_HYP_RESOURCES;

#define GH_RESOURCE_VCPU 4

static void Log(const char *Format, ...)
{
    va_list Args;

    va_start(Args, Format);
    vfprintf(stderr, Format, Args);
    va_end(Args);
    fputc('\n', stderr);
}

static const char *RmStatusName(UINT32 Status)
{
    switch (Status) {
    case 0: return "OK";
    case 0xffffffffu: return "UNIMPLEMENTED";
    case 1: return "NOMEM";
    case 2: return "NORESOURCE";
    case 3: return "DENIED";
    case 4: return "INVALID";
    case 5: return "BUSY";
    case 6: return "ARGUMENT_INVALID";
    case 7: return "HANDLE_INVALID";
    case 8: return "VALIDATE_FAILED";
    case 9: return "MAP_FAILED";
    case 10: return "MEM_INVALID";
    case 11: return "MEM_INUSE";
    case 12: return "MEM_RELEASED";
    case 13: return "VMID_INVALID";
    case 14: return "LOOKUP_FAILED";
    case 15: return "IRQ_INVALID";
    case 16: return "IRQ_INUSE";
    case 17: return "IRQ_RELEASED";
    case 20: return "VM_STATE";
    default: return "UNKNOWN";
    }
}

static const char *GhErrorName(UINT64 Error)
{
    switch ((INT64)Error) {
    case 0: return "OK";
    case -1: return "UNIMPLEMENTED";
    case -2: return "RETRY";
    case 1: return "ARG_INVAL";
    case 2: return "ARG_SIZE";
    case 10: return "NOMEM";
    case 20: return "ADDR_OVFL";
    case 21: return "ADDR_UNFL";
    case 22: return "ADDR_INVAL";
    case 30: return "DENIED";
    case 31: return "BUSY";
    case 40: return "IRQ_BOUND";
    case 41: return "IRQ_UNBOUND";
    case 50: return "CSPACE_CAP_NULL";
    case 51: return "CSPACE_CAP_REVOKED";
    case 52: return "CSPACE_WRONG_OBJ_TYPE";
    case 53: return "CSPACE_INSUF_RIGHTS";
    case 54: return "CSPACE_FULL";
    case 60: return "MSGQUEUE_EMPTY";
    case 61: return "MSGQUEUE_FULL";
    default: return "UNKNOWN";
    }
}

static HANDLE g_Device = INVALID_HANDLE_VALUE;

static HANDLE OpenDeviceHandle(void)
{
    return CreateFileW(GH_WIN32_NAME, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

static BOOLEAN GhOpenDevice(void)
{
    g_Device = OpenDeviceHandle();
    if (g_Device == INVALID_HANDLE_VALUE) {
        DWORD Error = GetLastError();
        fprintf(stderr, "Cannot open %ls (Windows error %lu). "
                "Install the Gunyah driver package and run as administrator.\n",
                GH_WIN32_NAME, Error);
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN IoctlOn(HANDLE Device, DWORD Code, void *Buffer, DWORD Length, DWORD *Returned)
{
    DWORD Bytes = 0;

    if (!DeviceIoControl(Device, Code, Buffer, Length, Buffer, Length, &Bytes,
                         NULL)) {
        Log("DeviceIoControl 0x%08lx failed: error %lu", Code, GetLastError());
        return FALSE;
    }
    if (Returned != NULL) {
        *Returned = Bytes;
    }
    return TRUE;
}

static BOOLEAN Ioctl(DWORD Code, void *Buffer, DWORD Length, DWORD *Returned)
{
    return IoctlOn(g_Device, Code, Buffer, Length, Returned);
}

static BOOLEAN RmCall(UINT32 MessageId, const void *Request, UINT32 RequestSize,
                      void *Reply, UINT32 ReplyCapacity, UINT32 *ReplySize,
                      UINT32 *RmStatus)
{
    GH_RM_CALL Call;

    memset(&Call, 0, sizeof(Call));
    Call.MessageId = MessageId;
    Call.RequestSize = RequestSize;
    Call.Request = (UINT64)(UINT_PTR)Request;
    Call.ReplyCapacity = ReplyCapacity;
    Call.Reply = (UINT64)(UINT_PTR)Reply;
    Call.TimeoutMs = 3000;

    if (!Ioctl(GH_IOCTL_RM_CALL, &Call, sizeof(Call), NULL)) {
        return FALSE;
    }

    if (ReplySize != NULL) {
        *ReplySize = Call.ReplySize;
    }
    if (RmStatus != NULL) {
        *RmStatus = Call.RmStatus;
    }

    return TRUE;
}

static UINT8 *ReadFileBytes(const char *Path, UINT32 *Size)
{
    FILE *File = fopen(Path, "rb");
    UINT8 *Data;
    long Length;

    if (File == NULL) {
        Log("cannot open %s", Path);
        return NULL;
    }
    if (fseek(File, 0, SEEK_END) != 0) {
        fclose(File);
        return NULL;
    }
    Length = ftell(File);
    if (Length <= 0 || Length > 128 * 1024 * 1024) {
        fclose(File);
        Log("%s is empty or too large", Path);
        return NULL;
    }
    rewind(File);
    Data = malloc((size_t)Length);
    if (Data == NULL || fread(Data, 1, (size_t)Length, File) != (size_t)Length) {
        free(Data);
        fclose(File);
        return NULL;
    }
    fclose(File);
    *Size = (UINT32)Length;
    return Data;
}

static UINT32 FdtBe32(const UINT8 *Data)
{
    return ((UINT32)Data[0] << 24) | ((UINT32)Data[1] << 16) |
           ((UINT32)Data[2] << 8) | Data[3];
}

static BOOLEAN DtbHasDmaPool(const UINT8 *Dtb, UINT32 Size, UINT64 Base)
{
    UINT32 Offset, Length, Strings, StringSize, End;
    UINT32 Depth = 0;
    BOOLEAN Reserved = FALSE;
    BOOLEAN Compatible = FALSE, Range = FALSE, Label = FALSE, NoMap = FALSE;

    if (Size < 40 || FdtBe32(Dtb) != 0xd00dfeed || FdtBe32(Dtb + 4) > Size) {
        return FALSE;
    }
    Size = FdtBe32(Dtb + 4);
    Offset = FdtBe32(Dtb + 8);
    Strings = FdtBe32(Dtb + 12);
    StringSize = FdtBe32(Dtb + 32);
    Length = FdtBe32(Dtb + 36);
    if (Offset > Size || Length > Size - Offset ||
        Strings > Size || StringSize > Size - Strings) {
        return FALSE;
    }
    End = Offset + Length;

    while (Offset <= End && End - Offset >= 4) {
        UINT32 Token = FdtBe32(Dtb + Offset);
        Offset += 4;

        if (Token == 1) {
            const char *Name = (const char *)(Dtb + Offset);
            const char *Nul = memchr(Name, 0, End - Offset);
            if (Nul == NULL) {
                return FALSE;
            }
            if (++Depth == 2) {
                Reserved = strcmp(Name, "reserved-memory") == 0;
            } else if (Depth == 3 && Reserved) {
                Compatible = Range = Label = NoMap = FALSE;
            }
            Offset = (UINT32)(Nul - (const char *)Dtb + 4) & ~3u;
        } else if (Token == 2) {
            if (Depth == 3 && Reserved && Compatible && Range && Label && !NoMap) {
                return TRUE;
            }
            if (Depth == 0) {
                return FALSE;
            }
            Depth--;
        } else if (Token == 3) {
            UINT32 PropertySize, NameOffset;
            const char *Name;
            const UINT8 *Value;

            if (End - Offset < 8) {
                return FALSE;
            }
            PropertySize = FdtBe32(Dtb + Offset);
            NameOffset = FdtBe32(Dtb + Offset + 4);
            Offset += 8;
            if (PropertySize > End - Offset || NameOffset >= StringSize) {
                return FALSE;
            }
            Name = (const char *)(Dtb + Strings + NameOffset);
            if (memchr(Name, 0, StringSize - NameOffset) == NULL) {
                return FALSE;
            }
            Value = Dtb + Offset;
            if (Depth == 3 && Reserved) {
                if (strcmp(Name, "compatible") == 0) {
                    const char Expected[] = "restricted-dma-pool";
                    Compatible = PropertySize >= sizeof(Expected) &&
                                 memcmp(Value, Expected, sizeof(Expected)) == 0;
                } else if (strcmp(Name, "reg") == 0) {
                    Range = PropertySize == 16 &&
                            FdtBe32(Value) == (UINT32)(Base >> 32) &&
                            FdtBe32(Value + 4) == (UINT32)Base &&
                            FdtBe32(Value + 8) == 0 && FdtBe32(Value + 12) == GH_DMA_SIZE;
                } else if (strcmp(Name, "qcom,label") == 0) {
                    Label = PropertySize == 4 && FdtBe32(Value) == GH_DMA_LABEL;
                } else if (strcmp(Name, "no-map") == 0) {
                    NoMap = TRUE;
                }
            }
            Offset += (PropertySize + 3) & ~3u;
        } else if (Token != 4) {
            return FALSE;
        }
    }
    return FALSE;
}

static UINT32 CountDtbCpus(const UINT8 *Dtb, UINT32 Size)
{
    UINT32 Offset, Length, End, Depth = 0, Count = 0;
    BOOLEAN InCpus = FALSE;

    if (Size < 40 || FdtBe32(Dtb) != 0xd00dfeed || FdtBe32(Dtb + 4) > Size) {
        return 1;
    }
    Size = FdtBe32(Dtb + 4);
    Offset = FdtBe32(Dtb + 8);
    Length = FdtBe32(Dtb + 36);
    if (Offset > Size || Length > Size - Offset) {
        return 1;
    }
    End = Offset + Length;
    while (Offset <= End && End - Offset >= 4) {
        UINT32 Token = FdtBe32(Dtb + Offset);
        Offset += 4;
        if (Token == 1) {
            const char *Name = (const char *)(Dtb + Offset);
            const char *Nul = memchr(Name, 0, End - Offset);
            if (!Nul) break;
            if (++Depth == 2) {
                InCpus = strcmp(Name, "cpus") == 0;
            } else if (Depth == 3 && InCpus && strncmp(Name, "cpu@", 4) == 0) {
                Count++;
            }
            Offset = (UINT32)(Nul - (const char *)Dtb + 4) & ~3u;
        } else if (Token == 2) {
            if (Depth == 2) InCpus = FALSE;
            if (Depth == 0) break;
            Depth--;
        } else if (Token == 3) {
            if (End - Offset < 8) break;
            UINT32 PropertySize = FdtBe32(Dtb + Offset);
            Offset += 8;
            if (PropertySize > End - Offset) break;
            Offset += (PropertySize + 3) & ~3u;
        } else if (Token != 4) {
            break;
        }
    }
    return Count ? min(Count, (UINT32)GH_MAX_VCPUS) : 1;
}

enum { BLOCK, NETWORK, SOUND, GPU, KEYBOARD, TABLET, VSOCK, SYSTEM_DISK, VIRTIO_COUNT };
#define VIRTIO_BASE 0x0a000000ULL
#define VIRTIO_STRIDE 0x1000
#define VIRTIO_IRQ_BASE 16
#define LINUX_DTB_OFFSET 0x08000000ULL
#define LINUX_INITRD_OFFSET (LINUX_DTB_OFFSET + GH_DTB_SIZE)
#define PARCEL_IO_MAX (16u << 20)

typedef struct { UINT64 Physical, Size; } RM_MEM_RUN;

typedef struct _VMM_STATE {
    GH_INFO Info;
    UINT32 Vmid;
    UINT32 ParcelLabel;
    UINT64 ParcelSize;
    UINT64 ParcelGuestPhysical;
    UINT32 MemHandle;
    UINT32 FwLabel;
    UINT32 FwSize;
    UINT32 FwBytes;
    UINT64 FwGuestPhysical;
    UINT64 FwPhysical;
    UINT32 FwMemHandle;
    GH_BLOCK Block, SystemBlock;
    GH_VIRTIO Devices[VIRTIO_COUNT];
    GH_DISPLAY *Display;
    UINT64 UartBell;
    UINT64 DmaPhysical;
    UINT32 DmaMemHandle, GpuMemHandle;
    BOOLEAN Protected;
    BOOLEAN BootBios;
    BOOLEAN SerialStdio;
    UINT32 VcpuCount;
    UINT64 VcpuCaps[GH_MAX_VCPUS];
} VMM_STATE;

static UINT64 g_DmaBase;
static UINT8 *g_DmaMapping;
static UINT64 g_RamSize;
static UINT32 g_RamRunSize;
UINT8 *GhGpuAperture;

static BOOLEAN WriteRam(UINT64 Offset, const void *Data, UINT32 Size)
{
    if (Offset > g_RamSize || Size > g_RamSize - Offset) {
        return FALSE;
    }

    const UINT8 *Buffer = Data;
    while (Size) {
        GH_PARCEL_WRITE Request = {0};
        Request.Label = (UINT32)(Offset / g_RamRunSize);
        Request.GuestOffset = Offset % g_RamRunSize;
        Request.Size = min(Size, min(PARCEL_IO_MAX,
            g_RamRunSize - (UINT32)Request.GuestOffset));
        Request.UserAddress = (UINT64)(UINT_PTR)Buffer;
        if (!Ioctl(GH_IOCTL_WRITE_PARCEL, &Request, sizeof(Request), NULL)) {
            return FALSE;
        }
        Offset += Request.Size;
        Buffer += Request.Size;
        Size -= Request.Size;
    }
    return TRUE;
}

static BOOLEAN CopyDma(UINT64 Address, void *Data, UINT32 Size, BOOLEAN ToGuest)
{
    GH_PARCEL_WRITE Request = {0};

    if (Address < g_DmaBase || Address - g_DmaBase > GH_DMA_SIZE ||
        Size > GH_DMA_SIZE - (Address - g_DmaBase)) {
        Log("virtio DMA outside pool at 0x%llx (%u bytes)",
            (unsigned long long)Address, Size);
        return FALSE;
    }
    if (g_DmaMapping) {
        UINT8 *Mapped = g_DmaMapping + (Address - g_DmaBase);
        if (ToGuest) {
            memcpy(Mapped, Data, Size);
            MemoryBarrier();
        } else {
            MemoryBarrier();
            memcpy(Data, Mapped, Size);
        }
        return TRUE;
    }
    Request.Label = GH_DMA_LABEL;
    Request.GuestOffset = Address - g_DmaBase;
    Request.Size = Size;
    Request.UserAddress = (UINT64)(UINT_PTR)Data;
    static_assert(sizeof(GH_PARCEL_WRITE) == sizeof(GH_PARCEL_READ),
                  "parcel transfer ABI");
    if (!Ioctl(ToGuest ? GH_IOCTL_WRITE_PARCEL : GH_IOCTL_READ_PARCEL,
               &Request, sizeof(Request), NULL)) {
        Log("virtio DMA %s at 0x%llx (%u bytes)", ToGuest ? "write" : "read",
            (unsigned long long)Address, Size);
        return FALSE;
    }
    return TRUE;
}

static HANDLE g_IoEvent;
static HANDLE g_VcpuEvents[GH_MAX_VCPUS];
static UINT32 g_VcpuWakeCount;

void GhIoWake(void)
{
    if (g_IoEvent) {
        SetEvent(g_IoEvent);
    }
}

static void WakeVcpus(void)
{
    for (UINT32 i = 0; i < g_VcpuWakeCount; i++) {
        if (g_VcpuEvents[i]) {
            SetEvent(g_VcpuEvents[i]);
        }
    }
}

static BOOLEAN SetInterruptOn(HANDLE Device, UINT64 CapId, BOOLEAN Asserted, BOOLEAN *Active)
{
    GH_DOORBELL Bell = {CapId, Asserted, 0};

    if (CapId == 0 || Asserted == *Active) {
        return TRUE;
    }
    if (!IoctlOn(Device, GH_IOCTL_DOORBELL, &Bell, sizeof(Bell), NULL) || Bell.Result) {
        Log("doorbell %s failed: 0x%llx", Asserted ? "assert" : "clear",
            (unsigned long long)Bell.Result);
        return FALSE;
    }
    *Active = Asserted;
    if (Asserted) {
        WakeVcpus();
    }
    return TRUE;
}

static BOOLEAN Query(VMM_STATE *State)
{
    DWORD Returned = 0;

    if (!Ioctl(GH_IOCTL_QUERY, &State->Info, sizeof(State->Info),
               &Returned)) {
        return FALSE;
    }

    if (!(State->Info.Flags & GH_INFO_FLAG_GUNYAH_PRESENT)) {
        Log("Gunyah is not present; this only works at EL1 in a Gunyah guest");
        return FALSE;
    }
    if (!(State->Info.Flags & GH_INFO_FLAG_RM_QUEUES_FOUND)) {
        Log("the resource manager queues were not found in the boot info");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN AllocateVmid(VMM_STATE *State)
{

    UINT32 Request = 0;
    UINT32 Reply = 0;
    UINT32 ReplySize = 0;
    UINT32 RmStatus = 0;

    if (!RmCall(GH_RM_RPC_VM_ALLOC_VMID, &Request, sizeof(Request), &Reply,
                sizeof(Reply), &ReplySize, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_ALLOC_VMID rejected: %u (%s)", RmStatus, RmStatusName(RmStatus));
        return FALSE;
    }
    if (ReplySize < 4) {
        Log("VM_ALLOC_VMID returned %u bytes, expected at least 4", ReplySize);
        return FALSE;
    }

    State->Vmid = Reply & 0xffffu;
    return TRUE;
}

static BOOLEAN LoadParcel(VMM_STATE *State, const UINT8 *Guest,
                          UINT32 GuestSize, const UINT8 *Dtb, UINT32 DtbSize,
                          const UINT8 *FwImage, UINT32 Epoch,
                          UINT64 ImageOffset, UINT64 DtbOffset,
                          const UINT8 *Initrd, UINT32 InitrdSize)
{
    GH_PARCEL_WRITE Write;
    GH_SHARED Shared;
    if (ImageOffset >= DtbOffset || GuestSize > DtbOffset - ImageOffset) {
        Log("guest image (%lu bytes) overlaps the DTB slot at 0x%llx",
            (unsigned long)GuestSize,
            (unsigned long long)(State->ParcelGuestPhysical + DtbOffset));
        return FALSE;
    }
    if (DtbSize > State->ParcelSize - DtbOffset) {
        Log("DTB (%lu bytes) does not fit in the parcel at offset 0x%llx",
            (unsigned long)DtbSize, (unsigned long long)DtbOffset);
        return FALSE;
    }

    if (!WriteRam(ImageOffset, Guest, GuestSize) ||
        !WriteRam(DtbOffset, Dtb, DtbSize) ||
        (Initrd && !WriteRam(LINUX_INITRD_OFFSET, Initrd, InitrdSize))) {
        return FALSE;
    }

    if (State->Protected && State->FwSize != 0 && FwImage != NULL) {
        memset(&Write, 0, sizeof(Write));
        Write.Label = State->FwLabel;
        Write.Size = State->FwBytes;
        Write.GuestOffset = 0;
        Write.UserAddress = (UINT64)(UINT_PTR)FwImage;
        if (!Ioctl(GH_IOCTL_WRITE_PARCEL, &Write, sizeof(Write), NULL)) {
            return FALSE;
        }
    }

    if (State->BootBios || State->Protected || Initrd) {
        return TRUE;
    }

    memset(&Shared, 0, sizeof(Shared));
    Shared.Magic = GH_SHARED_MAGIC;
    Shared.Epoch = Epoch;
    Shared.Vmid = State->Vmid;
    Shared.DtbGpa = GH_DTB_GPA;
    Shared.DtbSize = DtbSize;
    Shared.VcpuCount = State->VcpuCount;

    memset(&Write, 0, sizeof(Write));
    Write.Label = State->ParcelLabel;
    Write.Size = sizeof(Shared);
    Write.GuestOffset = GH_SHARED_GPA - State->ParcelGuestPhysical;
    Write.UserAddress = (UINT64)(UINT_PTR)&Shared;
    if (!Ioctl(GH_IOCTL_WRITE_PARCEL, &Write, sizeof(Write), NULL)) {
        return FALSE;
    }

    return TRUE;
}

static BOOLEAN LendOrShareParcel(VMM_STATE *State, const RM_MEM_RUN *Runs,
                                 UINT32 Count, UINT32 Label, BOOLEAN Lend,
                                 UINT8 GuestRights, UINT32 *HandleOut,
                                 const char *What)
{
    UINT32 Request[7 + 4 * GH_MAX_RAM_RUNS] = {0};
    UINT32 AclCount = Lend ? 1 : 2;
    UINT32 SglIndex = 3 + AclCount;
    UINT32 End = SglIndex + 1 + 4 * Count;
    UINT32 Reply = 0;
    UINT32 ReplySize = 0;
    UINT32 RmStatus = 0;
    const char *Name = Lend ? "MEM_LEND" : "MEM_SHARE";

    Request[1] = Label;
    Request[2] = AclCount;
    Request[3] = State->Vmid | ((UINT32)GuestRights << 16);
    if (!Lend) {
        Request[4] = State->Info.SelfVmid | (0x7u << 16);
    }
    Request[SglIndex] = Count;
    static_assert(sizeof(RM_MEM_RUN) == 16, "RM memory entry ABI");
    memcpy(Request + SglIndex + 1, Runs, Count * sizeof(*Runs));

    if (!RmCall(Lend ? GH_RM_RPC_MEM_LEND : GH_RM_RPC_MEM_SHARE, Request,
                (End + 1) * sizeof(UINT32), &Reply, sizeof(Reply), &ReplySize,
                &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("%s rejected for %s: %u (%s)", Name, What, RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }
    if (ReplySize < 4) {
        Log("%s returned %u bytes for %s, expected a memory handle", Name,
            ReplySize, What);
        return FALSE;
    }

    *HandleOut = Reply;
    return TRUE;
}

static BOOLEAN ShareFirmware(VMM_STATE *State)
{
    if (!State->Protected) {
        return TRUE;
    }

    RM_MEM_RUN Run = {State->FwPhysical, State->FwSize};
    return LendOrShareParcel(State, &Run, 1,
                             State->FwLabel, TRUE, 0x7, &State->FwMemHandle,
                             "firmware parcel");
}

static BOOLEAN SetFirmwareMem(VMM_STATE *State, UINT64 Offset, UINT64 Size)
{
    struct {
        UINT16 Target;
        UINT16 Reserved;
        UINT32 FwHandle;
        UINT64 FwOffset;
        UINT64 FwSize;
    } __attribute__((packed)) Request;
    UINT32 RmStatus = 0;

    memset(&Request, 0, sizeof(Request));
    Request.Target = (UINT16)State->Vmid;
    Request.FwHandle = State->FwMemHandle;
    Request.FwOffset = Offset;
    Request.FwSize = Size;

    if (!RmCall(GH_RM_RPC_VM_SET_FIRMWARE_MEM, &Request, sizeof(Request), NULL,
                0, NULL, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_SET_FIRMWARE_MEM rejected: %u (%s)", RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN ConfigureVm(VMM_STATE *State, UINT64 DtbOffset, UINT32 DtbSize,
                           UINT64 ImageOffset, UINT64 ImageSize)
{
    RM_VM_CONFIG_REQ Request;
    UINT32 RmStatus = 0;

    memset(&Request, 0, sizeof(Request));
    Request.Vmid = (UINT16)State->Vmid;

    Request.AuthMech = State->Protected ? 2 : 0;
    Request.MemHandle = State->MemHandle;
    Request.ImageOffset = ImageOffset;
    Request.ImageSize = ImageSize;
    Request.DtbOffset = DtbOffset;
    Request.DtbSize = DtbSize;

    if (!RmCall(GH_RM_RPC_VM_CONFIG_IMAGE, &Request, sizeof(Request), NULL, 0,
                NULL, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_CONFIG_IMAGE rejected: %u (%s)", RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }

    return TRUE;
}

static BOOLEAN SetBootContext(VMM_STATE *State, UINT64 Entry)
{
    struct {
        UINT16 Target;
        UINT8 ArchRegSet;
        UINT8 RegIndex;
        UINT32 Reserved;
        UINT64 Value;
    } __attribute__((packed)) Request;
    UINT32 RmStatus = 0;

    memset(&Request, 0, sizeof(Request));
    Request.Target = (UINT16)State->Vmid;
    Request.ArchRegSet = GH_CONTEXT_REG_SET_PC;
    Request.RegIndex = 0;
    Request.Value = Entry;

    if (!RmCall(GH_RM_RPC_VM_SET_CONTEXT, &Request, sizeof(Request), NULL, 0,
                NULL, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_SET_CONTEXT rejected: %u (%s)", RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }

    return TRUE;
}

static BOOLEAN SetAddressLayout(VMM_STATE *State, UINT64 Base, UINT64 Size)
{
    struct {
        UINT16 Target;
        UINT16 Reserved;
        UINT32 RangeId;
        UINT64 RangeBase;
        UINT64 RangeSize;
    } __attribute__((packed)) Request;
    UINT32 RmStatus = 0;

    memset(&Request, 0, sizeof(Request));
    Request.Target = (UINT16)State->Vmid;
    Request.RangeId = 0;
    Request.RangeBase = Base;
    Request.RangeSize = Size;

    if (!RmCall(GH_RM_RPC_VM_SET_ADDRESS_LAYOUT, &Request, sizeof(Request),
                NULL, 0, NULL, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_SET_ADDRESS_LAYOUT rejected: %u (%s)", RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }

    return TRUE;
}

static BOOLEAN CommonVmidCall(UINT32 MessageId, UINT32 Vmid, const char *Name)
{

    UINT32 Request = Vmid & 0xffffu;
    UINT32 RmStatus = 0;

    if (!RmCall(MessageId, &Request, sizeof(Request), NULL, 0, NULL,
                &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("%s rejected: %u (%s)", Name, RmStatus, RmStatusName(RmStatus));
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN CollectVcpuCaps(VMM_STATE *State)
{
    static RM_HYP_RESOURCES Resources;
    UINT32 Request = State->Vmid & 0xffffu;
    UINT32 ReplySize = 0;
    UINT32 RmStatus = 0;
    UINT32 Count;
    UINT32 i;

    memset(&Resources, 0, sizeof(Resources));

    if (!RmCall(GH_RM_RPC_VM_GET_HYP_RESOURCES, &Request, sizeof(Request),
                &Resources, sizeof(Resources), &ReplySize, &RmStatus)) {
        return FALSE;
    }
    if (RmStatus != GH_RM_STATUS_OK) {
        Log("VM_GET_HYP_RESOURCES rejected: %u (%s)", RmStatus,
            RmStatusName(RmStatus));
        return FALSE;
    }
    if (ReplySize < 4) {
        Log("VM_GET_HYP_RESOURCES returned %u bytes", ReplySize);
        return FALSE;
    }

    Count = Resources.Count;
    if (Count > (ReplySize - 4) / sizeof(RM_HYP_RESOURCE)) {
        Log("VM_GET_HYP_RESOURCES claims %lu entries but only %lu bytes",
            (unsigned long)Count, (unsigned long)ReplySize);
        return FALSE;
    }

    for (i = 0; i < Count; i++) {
        const RM_HYP_RESOURCE *Entry = &Resources.Entries[i];
        UINT32 Label = Entry->ResourceLabel;

        if (Entry->Type == 0) {
            if (Label == 1) {
                State->UartBell = Entry->CapId;
            } else if (Label >= VIRTIO_IRQ_BASE &&
                       Label < VIRTIO_IRQ_BASE + VIRTIO_COUNT) {
                State->Devices[Label - VIRTIO_IRQ_BASE].Bell = Entry->CapId;
            }
        } else if (Entry->Type == GH_RESOURCE_VCPU && Label < State->VcpuCount) {
            State->VcpuCaps[Label] = Entry->CapId;
        }
    }
    for (i = 0; i < State->VcpuCount; i++) {
        if (State->VcpuCaps[i] == 0) {
            Log("VM_GET_HYP_RESOURCES missing vCPU %u capability", i);
            return FALSE;
        }
    }
    return TRUE;
}

static volatile LONG g_StopRequested;
static volatile LONG g_GuestFailed;
static GH_DISPLAY *g_Display;

static BOOL WINAPI StopGuest(DWORD Event)
{
    if (Event != CTRL_C_EVENT && Event != CTRL_BREAK_EVENT) {
        return FALSE;
    }
    InterlockedExchange(&g_StopRequested, 1);
    GhIoWake();
    WakeVcpus();
    GhDisplayWake(g_Display);
    return TRUE;
}

typedef struct {
    HANDLE Input;
    HANDLE Output;
    DWORD OutputMode;
    BOOLEAN IsConsole;
    BOOLEAN RestoreOutputMode;
    BOOLEAN OutputIsConsole;
    UINT8 Utf8[4];
    UINT32 Utf8Size, Utf8Length;
    UINT8 Rx[64];
    DWORD RxSize;
    DWORD RxNext;
    WORD KeyRepeat;
    KEY_EVENT_RECORD Key;
    UINT32 Registers[0x48 / sizeof(UINT32)];
} PL011;

static void PollSerial(PL011 *Uart)
{
    DWORD Available;

    if (Uart->RxNext < Uart->RxSize || Uart->Input == NULL ||
        Uart->Input == INVALID_HANDLE_VALUE) {
        return;
    }
    Uart->RxSize = 0;
    Uart->RxNext = 0;

    if (Uart->IsConsole) {
        if (Uart->KeyRepeat == 0) {
            INPUT_RECORD Event;

            while (PeekConsoleInputW(Uart->Input, &Event, 1, &Available) &&
                   Available != 0 &&
                   ReadConsoleInputW(Uart->Input, &Event, 1, &Available)) {
                if (Event.EventType == KEY_EVENT && Event.Event.KeyEvent.bKeyDown) {
                    Uart->Key = Event.Event.KeyEvent;
                    Uart->KeyRepeat = Uart->Key.wRepeatCount;
                    break;
                }
            }
        }
        if (Uart->KeyRepeat != 0) {
            const char *Sequence = NULL;
            WCHAR Char = Uart->Key.uChar.UnicodeChar;

            Uart->KeyRepeat--;
            if (!Char && Uart->Key.wVirtualKeyCode == VK_SPACE &&
                !(Uart->Key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))) {
                Char = L' ';
            }
            switch (Uart->Key.wVirtualKeyCode) {
            case VK_UP: Sequence = "\x1b[A"; break;
            case VK_DOWN: Sequence = "\x1b[B"; break;
            case VK_RIGHT: Sequence = "\x1b[C"; break;
            case VK_LEFT: Sequence = "\x1b[D"; break;
            case VK_HOME: Sequence = "\x1b[H"; break;
            case VK_END: Sequence = "\x1b[F"; break;
            case VK_DELETE: Sequence = "\x1b[3~"; break;
            }
            if (Sequence != NULL) {
                Uart->RxSize = (DWORD)strlen(Sequence);
                memcpy(Uart->Rx, Sequence, Uart->RxSize);
            } else if (Char != 0) {
                Uart->RxSize = (DWORD)WideCharToMultiByte(CP_UTF8, 0, &Char, 1,
                    (char *)Uart->Rx, sizeof(Uart->Rx), NULL, NULL);
            }
        }
    } else if (GetFileType(Uart->Input) == FILE_TYPE_DISK ||
               (PeekNamedPipe(Uart->Input, NULL, 0, NULL, &Available, NULL) &&
                Available != 0)) {
        if (!ReadFile(Uart->Input, Uart->Rx, sizeof(Uart->Rx), &Uart->RxSize,
                      NULL) || Uart->RxSize == 0) {
            Uart->Input = INVALID_HANDLE_VALUE;
        }
    }
}

static UINT64 SerialRead(PL011 *Uart, UINT32 Offset)
{
    static const UINT8 Id[] = {0x11, 0x10, 0x14, 0, 0x0d, 0xf0, 0x05, 0xb1};

    switch (Offset) {
    case 0x03c:
    case 0x040:
        PollSerial(Uart);
        {
            UINT32 Pending = Uart->RxNext != Uart->RxSize ? (1u << 4) | (1u << 6) : 0;
            return Offset == 0x040 ? Pending & Uart->Registers[0x38 / 4] : Pending;
        }
    case GH_PL011_DR:
        PollSerial(Uart);
        return Uart->RxNext < Uart->RxSize ? Uart->Rx[Uart->RxNext++] : 0;
    case GH_PL011_FR:
        PollSerial(Uart);
        return 0x80 | (Uart->RxNext == Uart->RxSize ? 0x10 : 0);
    }
    if (Offset >= 0xfe0 && Offset < 0x1000 && Offset % 4 == 0) {
        return Id[(Offset - 0xfe0) / 4];
    }
    return Offset % 4 == 0 && Offset / 4 < ARRAYSIZE(Uart->Registers) ?
           Uart->Registers[Offset / 4] : 0;
}

static void SerialOutput(PL011 *Uart, UINT8 Byte)
{
    DWORD Written;

    if (Uart->Output == NULL || Uart->Output == INVALID_HANDLE_VALUE) {
        return;
    }
    if (!Uart->OutputIsConsole || (Byte < 0x80 && Uart->Utf8Size == 0)) {
        WriteFile(Uart->Output, &Byte, 1, &Written, NULL);
        return;
    }

    WCHAR Wide[2];
    if (Uart->Utf8Size != 0 && (Byte & 0xc0) != 0x80) {
        WriteConsoleW(Uart->Output, L"\xfffd", 1, &Written, NULL);
        Uart->Utf8Size = 0;
        if (Byte < 0x80) {
            WriteFile(Uart->Output, &Byte, 1, &Written, NULL);
            return;
        }
    }
    if (Uart->Utf8Size == 0) {
        Uart->Utf8Length = Byte >= 0xf0 && Byte <= 0xf4 ? 4 :
                           Byte >= 0xe0 && Byte <= 0xef ? 3 :
                           Byte >= 0xc2 && Byte <= 0xdf ? 2 : 1;
    }
    Uart->Utf8[Uart->Utf8Size++] = Byte;
    if (Uart->Utf8Size == Uart->Utf8Length) {
        int Count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                       (char *)Uart->Utf8, Uart->Utf8Size,
                                       Wide, ARRAYSIZE(Wide));
        if (Count == 0) {
            Wide[0] = 0xfffd;
            Count = 1;
        }
        WriteConsoleW(Uart->Output, Wide, Count, &Written, NULL);
        Uart->Utf8Size = 0;
    }
}

static void SerialWrite(PL011 *Uart, UINT32 Offset, UINT32 Value)
{
    if (Offset == GH_PL011_DR) {
        SerialOutput(Uart, (UINT8)Value);
    } else if (Offset % 4 == 0 && Offset / 4 < ARRAYSIZE(Uart->Registers)) {
        Uart->Registers[Offset / 4] = Value;
    }
}

typedef struct {
    VMM_STATE *State;
    PL011 *Uart;
    SRWLOCK *UartLock;
    BOOLEAN *UartIrq;
    HANDLE Device;
    UINT32 VcpuIndex;
    DWORD_PTR AffinityMask;
} WORKER_CTX;

static DWORD WINAPI IoThreadProc(LPVOID Param)
{
    WORKER_CTX *Ctx = Param;
    VMM_STATE *State = Ctx->State;
    HANDLE Device = Ctx->Device;

    if (Ctx->AffinityMask) {
        SetThreadAffinityMask(GetCurrentThread(), Ctx->AffinityMask);
    }

    while (!InterlockedCompareExchange(&g_StopRequested, 0, 0)) {
        if (State->UartBell != 0) {
            AcquireSRWLockExclusive(Ctx->UartLock);
            PollSerial(Ctx->Uart);
            BOOLEAN Irq = Ctx->Uart->RxNext != Ctx->Uart->RxSize &&
                          (Ctx->Uart->Registers[0x38 / 4] & 0x50) != 0;
            BOOLEAN Ok = SetInterruptOn(Device, State->UartBell, Irq, Ctx->UartIrq);
            ReleaseSRWLockExclusive(Ctx->UartLock);
            if (!Ok) {
                InterlockedExchange(&g_GuestFailed, 1);
                InterlockedExchange(&g_StopRequested, 1);
                break;
            }
        }
        for (unsigned i = 0; i < VIRTIO_COUNT; i++) {
            GH_VIRTIO *Virtio = &State->Devices[i];
            if (!Virtio->Id) {
                continue;
            }
            AcquireSRWLockExclusive(&Virtio->Lock);
            BOOLEAN Ok = GhVirtioPoll(Virtio) &&
                         SetInterruptOn(Device, Virtio->Bell,
                                        Virtio->Interrupt != 0, &Virtio->Irq);
            ReleaseSRWLockExclusive(&Virtio->Lock);
            if (!Ok) {
                Log("virtio device %u failed", Virtio->Id);
                InterlockedExchange(&g_GuestFailed, 1);
                InterlockedExchange(&g_StopRequested, 1);
                goto out;
            }
        }
        WaitForSingleObject(g_IoEvent, 1);
    }
out:
    WakeVcpus();
    GhDisplayWake(State->Display);
    return 0;
}

static DWORD WINAPI VcpuThreadProc(LPVOID Param)
{
    WORKER_CTX *Ctx = Param;
    VMM_STATE *State = Ctx->State;
    HANDLE Device = Ctx->Device;
    UINT32 Index = Ctx->VcpuIndex;
    GH_VCPU_RUN Run = {0};

    if (Ctx->AffinityMask) {
        SetThreadAffinityMask(GetCurrentThread(), Ctx->AffinityMask);
    }

    Run.VcpuIndex = Index;
    while (!InterlockedCompareExchange(&g_StopRequested, 0, 0)) {
        if (!IoctlOn(Device, GH_IOCTL_VCPU_RUN, &Run, sizeof(Run), NULL)) {
            InterlockedExchange(&g_GuestFailed, 1);
            InterlockedExchange(&g_StopRequested, 1);
            break;
        }
        if (Run.GhError != 0) {
            if ((INT64)Run.GhError == -2) {
                WaitForSingleObject(g_VcpuEvents[Index], 1);
                continue;
            }
            Log("vcpu %u error     : 0x%llx (%s)", Index,
                (unsigned long long)Run.GhError, GhErrorName(Run.GhError));
            InterlockedExchange(&g_GuestFailed, 1);
            InterlockedExchange(&g_StopRequested, 1);
            break;
        }

        memset(Run.ResumeData, 0, sizeof(Run.ResumeData));
        switch (Run.State) {
        case 0:
            break;
        case 1:
        case 3:
        case 8:
            WaitForSingleObject(g_VcpuEvents[Index], 1);
            break;
        case 2:
            if (Index == 0) {
                InterlockedExchange(&g_StopRequested, 1);
                goto out;
            }

            WaitForSingleObject(g_VcpuEvents[Index], 5);
            break;
        case 4:
        case 5:
            if (Run.StateData[0] >= GH_PL011_BASE &&
                Run.StateData[0] < GH_PL011_BASE + 0x1000) {
                UINT32 Offset = (UINT32)(Run.StateData[0] - GH_PL011_BASE);
                AcquireSRWLockExclusive(Ctx->UartLock);
                if (Run.State == 4) {
                    Run.ResumeData[0] = SerialRead(Ctx->Uart, Offset);
                } else {
                    SerialWrite(Ctx->Uart, Offset, (UINT32)Run.StateData[2]);
                }
                if (State->UartBell != 0) {
                    BOOLEAN Irq = Ctx->Uart->RxNext != Ctx->Uart->RxSize &&
                                  (Ctx->Uart->Registers[0x38 / 4] & 0x50) != 0;
                    SetInterruptOn(Device, State->UartBell, Irq, Ctx->UartIrq);
                }
                ReleaseSRWLockExclusive(Ctx->UartLock);
                break;
            }
            if (Run.StateData[0] >= VIRTIO_BASE &&
                Run.StateData[0] < VIRTIO_BASE + VIRTIO_COUNT * VIRTIO_STRIDE) {
                UINT32 Address = (UINT32)(Run.StateData[0] - VIRTIO_BASE);
                UINT32 Offset = Address % VIRTIO_STRIDE;
                GH_VIRTIO *Virtio = &State->Devices[Address / VIRTIO_STRIDE];
                BOOLEAN Kick = FALSE;

                AcquireSRWLockExclusive(&Virtio->Lock);
                if (Run.State == 4) {
                    Run.ResumeData[0] = GhVirtioRead(Virtio, Offset,
                                                     (UINT32)Run.StateData[1]);
                } else if (Virtio->Id) {
                    GhVirtioWrite(Virtio, Offset, (UINT32)Run.StateData[2]);
                    if (Offset == 0x064 || Offset == 0x070) {
                        SetInterruptOn(Device, Virtio->Bell,
                                       Virtio->Interrupt != 0, &Virtio->Irq);
                    } else if (Offset == 0x050) {
                        Kick = TRUE;
                    }
                }
                ReleaseSRWLockExclusive(&Virtio->Lock);
                if (Kick) {
                    GhIoWake();
                }
                break;
            }
            Log("Unhandled %s on vcpu %u at guest IPA 0x%llx (length %llu)",
                Run.State == 4 ? "MMIO read" : "MMIO write", Index,
                (unsigned long long)Run.StateData[0],
                (unsigned long long)Run.StateData[1]);
            InterlockedExchange(&g_GuestFailed, 1);
            InterlockedExchange(&g_StopRequested, 1);
            goto out;
        case 7:
            Log("vcpu %u page fault: IPA 0x%llx access %llu permission %llu", Index,
                (unsigned long long)Run.StateData[0],
                (unsigned long long)Run.StateData[1],
                (unsigned long long)Run.StateData[2]);
            InterlockedExchange(&g_GuestFailed, 1);
            InterlockedExchange(&g_StopRequested, 1);
            goto out;
        default:
            Log("vcpu %u           : unexpected state %llu", Index,
                (unsigned long long)Run.State);
            InterlockedExchange(&g_GuestFailed, 1);
            InterlockedExchange(&g_StopRequested, 1);
            goto out;
        }
    }
out:
    GhIoWake();
    WakeVcpus();
    GhDisplayWake(State->Display);
    return 0;
}

static BOOLEAN RunGuest(VMM_STATE *State)
{
    PL011 Uart = {0};
    SRWLOCK UartLock = SRWLOCK_INIT;
    DWORD InputMode;
    BOOLEAN Ok = FALSE;
    BOOLEAN UartIrq = FALSE;
    WORKER_CTX IoCtx = {0};
    WORKER_CTX VcpuCtx[GH_MAX_VCPUS] = {0};
    HANDLE IoThread = NULL;
    HANDLE VcpuThreads[GH_MAX_VCPUS] = {0};
    UINT32 StartedVcpus = 0;

    for (UINT32 i = 0; i < State->VcpuCount; i++) {
        GH_VCPU_ARG Arg = {0};
        Arg.VcpuIndex = i;
        Arg.CapId = State->VcpuCaps[i];
        if (!Ioctl(GH_IOCTL_SET_VCPU, &Arg, sizeof(Arg), NULL)) {
            return FALSE;
        }
    }

    if (State->SerialStdio) {
        Uart.Input = GetStdHandle(STD_INPUT_HANDLE);
        Uart.Output = GetStdHandle(STD_OUTPUT_HANDLE);
        Uart.IsConsole = GetConsoleMode(Uart.Input, &InputMode);
        Uart.OutputIsConsole = GetConsoleMode(Uart.Output, &Uart.OutputMode);
        if (Uart.OutputIsConsole) {
            Uart.RestoreOutputMode = SetConsoleMode(Uart.Output, Uart.OutputMode |
                ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
    Uart.Registers[0x30 / 4] = 0x300;
    g_Display = State->Display;
    InterlockedExchange(&g_GuestFailed, 0);

    g_IoEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_IoEvent) {
        goto out;
    }
    g_VcpuWakeCount = State->VcpuCount;
    for (UINT32 i = 0; i < State->VcpuCount; i++) {
        g_VcpuEvents[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!g_VcpuEvents[i]) {
            goto out;
        }
    }

    SYSTEM_INFO SysInfo;
    GetSystemInfo(&SysInfo);
    DWORD NumCpus = SysInfo.dwNumberOfProcessors ? SysInfo.dwNumberOfProcessors : 1;
    if (NumCpus > 64) {
        NumCpus = 64;
    }

    IoCtx.State = State;
    IoCtx.Uart = &Uart;
    IoCtx.UartLock = &UartLock;
    IoCtx.UartIrq = &UartIrq;
    IoCtx.AffinityMask = (DWORD_PTR)1 << (NumCpus > 1 ? 1 : 0);
    IoCtx.Device = OpenDeviceHandle();
    if (IoCtx.Device == INVALID_HANDLE_VALUE) {
        goto out;
    }
    IoThread = CreateThread(NULL, 0, IoThreadProc, &IoCtx, 0, NULL);
    if (!IoThread) {
        goto out;
    }

    for (UINT32 i = 0; i < State->VcpuCount; i++) {
        VcpuCtx[i].State = State;
        VcpuCtx[i].Uart = &Uart;
        VcpuCtx[i].UartLock = &UartLock;
        VcpuCtx[i].UartIrq = &UartIrq;
        VcpuCtx[i].VcpuIndex = i;
        DWORD Cpu = NumCpus - 1 - (i % NumCpus);
        VcpuCtx[i].AffinityMask = (DWORD_PTR)1 << Cpu;
        VcpuCtx[i].Device = OpenDeviceHandle();
        if (VcpuCtx[i].Device == INVALID_HANDLE_VALUE) {
            InterlockedExchange(&g_StopRequested, 1);
            goto out;
        }
        VcpuThreads[i] = CreateThread(NULL, 0, VcpuThreadProc, &VcpuCtx[i], 0, NULL);
        if (!VcpuThreads[i]) {
            InterlockedExchange(&g_StopRequested, 1);
            goto out;
        }
        StartedVcpus++;
    }

    if (State->Display) {
        while (!InterlockedCompareExchange(&g_StopRequested, 0, 0)) {
            HRESULT Status = GhDisplayPoll(State->Display);
            if (Status == S_FALSE) {
                InterlockedExchange(&g_StopRequested, 1);
                break;
            }
            if (FAILED(Status)) {
                Log("Display presentation failed (0x%08lx)", (unsigned long)Status);
                InterlockedExchange(&g_GuestFailed, 1);
                InterlockedExchange(&g_StopRequested, 1);
                break;
            }
            GhDisplayWait(State->Display, INFINITE);
        }
    } else if (StartedVcpus > 0) {
        WaitForSingleObject(VcpuThreads[0], INFINITE);
    }

    Ok = InterlockedCompareExchange(&g_GuestFailed, 0, 0) == 0;
out:
    InterlockedExchange(&g_StopRequested, 1);
    GhIoWake();
    WakeVcpus();
    GhDisplayWake(State->Display);

    if (StartedVcpus > 0) {
        WaitForMultipleObjects(StartedVcpus, VcpuThreads, TRUE, INFINITE);
        for (UINT32 i = 0; i < StartedVcpus; i++) {
            CloseHandle(VcpuThreads[i]);
        }
    }
    for (UINT32 i = 0; i < State->VcpuCount; i++) {
        if (VcpuCtx[i].Device && VcpuCtx[i].Device != INVALID_HANDLE_VALUE) {
            CloseHandle(VcpuCtx[i].Device);
        }
        if (g_VcpuEvents[i]) {
            CloseHandle(g_VcpuEvents[i]);
            g_VcpuEvents[i] = NULL;
        }
    }
    g_VcpuWakeCount = 0;
    if (IoThread) {
        WaitForSingleObject(IoThread, INFINITE);
        CloseHandle(IoThread);
    }
    if (IoCtx.Device && IoCtx.Device != INVALID_HANDLE_VALUE) {
        CloseHandle(IoCtx.Device);
    }
    if (g_IoEvent) {
        CloseHandle(g_IoEvent);
        g_IoEvent = NULL;
    }
    g_Display = NULL;
    if (Uart.RestoreOutputMode) {
        SetConsoleMode(Uart.Output, Uart.OutputMode);
    }
    return Ok;
}

static VOID ReportSharedPage(VMM_STATE *State)
{
    GH_PARCEL_READ Read;
    GH_SHARED Shared;

    memset(&Shared, 0, sizeof(Shared));
    memset(&Read, 0, sizeof(Read));
    Read.Label = State->ParcelLabel;
    Read.Size = sizeof(Shared);
    Read.GuestOffset = GH_SHARED_GPA - State->ParcelGuestPhysical;
    Read.UserAddress = (UINT64)(UINT_PTR)&Shared;

    if (!Ioctl(GH_IOCTL_READ_PARCEL, &Read, sizeof(Read), NULL)) {
        return;
    }

    if (Shared.GuestMagic != GH_GUEST_MAGIC) {
        Log("shared page      : the guest did not publish a result "
            "(magic 0x%llx)", (unsigned long long)Shared.GuestMagic);
        return;
    }

    Log("shared page      : guest ran");
    Log("  current el     : EL%lu", (unsigned long)Shared.CurrentEl);
    Log("  mpidr          : 0x%08lx", (unsigned long)Shared.MpidrLow);
    Log("  cntfrq         : %llu", (unsigned long long)Shared.CntFrq);
    Log("  cntvct at entry: %llu", (unsigned long long)Shared.CntVct);
    Log("  uart bytes     : %lu", (unsigned long)Shared.Pl011Writes);
    Log("  echo           : 0x%llx", (unsigned long long)Shared.Echo);
}

static BOOLEAN ReclaimParcel(UINT32 Handle)
{
    struct {
        UINT32 Handle;
        UINT8 Flags;
        UINT8 Reserved[3];
    } __attribute__((packed)) Request;
    UINT32 RmStatus = 0xffffffffu;

    memset(&Request, 0, sizeof(Request));
    Request.Handle = Handle;

    if (RmCall(GH_RM_RPC_MEM_RECLAIM, &Request, sizeof(Request), NULL, 0, NULL,
               &RmStatus) &&
        RmStatus == 0) {
        return TRUE;
    }
    Log("reclaim 0x%08lx   : status %u (%s)", (unsigned long)Handle,
        RmStatus, RmStatusName(RmStatus));
    return FALSE;
}

static BOOLEAN DeleteVmid(UINT32 Vmid)
{
    UINT32 RmStatus = 0xffffffffu;

    if (RmCall(GH_RM_RPC_VM_DEALLOC_VMID, &Vmid, sizeof(Vmid), NULL, 0, NULL,
               &RmStatus) &&
        RmStatus == 0) {
        return TRUE;
    }

    if (RmStatus == 0x14u  ) {
        UINT32 ResetStatus = 0xffffffffu;
        UINT32 Attempt;

        RmCall(GH_RM_RPC_VM_RESET, &Vmid, sizeof(Vmid), NULL, 0, NULL,
               &ResetStatus);
        if (ResetStatus != 0) {
            Log("reset vmid %lu    : status %u (%s)", (unsigned long)Vmid,
                ResetStatus, RmStatusName(ResetStatus));
            return FALSE;
        }
        for (Attempt = 0; Attempt < 20; Attempt++) {
            RmStatus = 0xffffffffu;
            if (RmCall(GH_RM_RPC_VM_DEALLOC_VMID, &Vmid, sizeof(Vmid), NULL, 0,
                       NULL, &RmStatus) &&
                RmStatus == 0) {
                return TRUE;
            }
            Sleep(10);
        }
    }

    Log("dealloc vmid %lu : status %u (%s)", (unsigned long)Vmid, RmStatus,
        RmStatusName(RmStatus));
    return FALSE;
}

static BOOLEAN Teardown(VMM_STATE *State, BOOLEAN Shared, BOOLEAN Allocated)
{
    BOOLEAN Reclaimed = TRUE;

    if (Allocated) {
        UINT32 Vmid = State->Vmid;
        UINT32 VmStatus = 0;
        UINT32 Size = 0;
        UINT32 Status = 0;
        UINT32 i;

        if (!RmCall(GH_RM_RPC_VM_GET_STATE, &Vmid, sizeof(Vmid), &VmStatus,
                    sizeof(VmStatus), &Size, &Status) || Status != 0 ||
            Size != sizeof(VmStatus)) {
            Log("cannot get VM state for cleanup, vmid %u", Vmid);
            return FALSE;
        }
        VmStatus &= 0xff;
        if (VmStatus == GH_RM_VM_RUNNING || VmStatus == GH_RM_VM_PAUSED) {
            UINT32 Stop[2] = {Vmid | (1u << 16), 0};

            if (!RmCall(GH_RM_RPC_VM_STOP, Stop, sizeof(Stop), NULL, 0, NULL,
                        &Status) || Status != 0) {
                Log("VM_STOP failed during cleanup: %u (%s)", Status, RmStatusName(Status));
                return FALSE;
            }
        }
        if (VmStatus != GH_RM_VM_LOAD && VmStatus != GH_RM_VM_RESET) {
            if (!CommonVmidCall(GH_RM_RPC_VM_RESET, Vmid, "VM_RESET")) {
                return FALSE;
            }
            for (i = 0; i < 100; i++) {
                if (RmCall(GH_RM_RPC_VM_GET_STATE, &Vmid, sizeof(Vmid),
                           &VmStatus, sizeof(VmStatus), &Size, &Status) &&
                    Status == 0 && Size == sizeof(VmStatus) &&
                    (VmStatus & 0xff) == GH_RM_VM_RESET) {
                    break;
                }
                Sleep(10);
            }
            if (i == 100) {
                Log("VM_RESET did not complete for VMID %u", Vmid);
                return FALSE;
            }
        }
    }
    if (State->GpuMemHandle) {
        Reclaimed = ReclaimParcel(State->GpuMemHandle);
    }
    if (State->DmaMemHandle != 0) {
        Reclaimed = ReclaimParcel(State->DmaMemHandle) && Reclaimed;
    }
    if (State->FwMemHandle != 0) {
        Reclaimed = ReclaimParcel(State->FwMemHandle) && Reclaimed;
    }
    if (Shared && State->MemHandle != 0) {
        Reclaimed = ReclaimParcel(State->MemHandle) && Reclaimed;
    }

    if (Allocated && State->Vmid != 0 && Reclaimed) {
        return DeleteVmid(State->Vmid);
    }
    return Reclaimed;
}

static void PrintUsage(void)
{
    puts("Usage: qemu-system-aarch64.exe -accel gunyah -machine virt "
         "-bios FILE [-dtb FILE]\n"
         "       [-display win32 -device virtio-gpu-device|virtio-gpu-gl-device] [-serial stdio|none]\n"
         "       [-display none] [-nographic] [-smp 1]\n"
         "       [-m SIZE] [-cpu host]\n"
         "       [-drive file=PATH,format=raw|vhdx,if=none,id=dr0[,readonly=on]\n"
         "        -device virtio-blk-device,drive=dr0]\n"
         "       [-netdev tap,id=net0[,ifname={GUID}] -device virtio-net-device,netdev=net0]\n"
         "       [-audiodev winmm,id=audio0 -device virtio-sound-device,audiodev=audio0]\n"
         "       [-vsock-port PORT]\n"
         "       [-vsock-unix PATH]\n"
         "       Use -kernel FILE for a direct guest image, with -initrd FILE and a matching -dtb for Linux.\n"
         "       Use -machine virt,pvmfw=FILE with -dtb for Android pVM firmware.");
}

int main(int argc, char **argv)
{
    VMM_STATE State = {0};
    GH_CREATE_VM Create;
    GH_VM_READY Ready;
    const char *DtbPath = NULL;
    const char *GuestPath = NULL;
    const char *FwPath = NULL;
    const char *InitrdPath = NULL;
    const char *VsockPath = NULL;
    const char *Drive = NULL;
    static const char TapPrefix[] = "tap,id=net0,ifname=";
    const char *TapGuid = NULL;
    BOOLEAN DiskDevice = FALSE, NetDevice = FALSE, SoundDevice = FALSE, Winmm = FALSE;
    BOOLEAN Virgl = FALSE, GpuDevice = FALSE, Win32Display = FALSE, Headless = FALSE;
    const char *SystemDisk = NULL;
    UINT8 *DtbData = NULL;
    UINT8 *GuestData = NULL;
    UINT8 *FwData = NULL;
    UINT8 *InitrdData = NULL;
    UINT32 DtbSize = 0;
    UINT32 GuestSize = 0;
    UINT32 FwSize = 0;
    UINT32 InitrdSize = 0;
    UINT16 VsockPort = 0;
    GH_BLOB Blobs[GH_MAX_PARCELS] = {0};
    RM_MEM_RUN Ram[GH_MAX_RAM_RUNS];
    UINT32 RamCount = 0;
    BOOLEAN Ok = FALSE;
    BOOLEAN Allocated = FALSE;
    BOOLEAN Shared = FALSE;
    BOOLEAN TimerBoost = FALSE;
    UINT64 DtbOffset;
    UINT64 ImageOffset;
    UINT64 DmaBase;
    UINT64 DefaultRam;
    int i;

    State.SerialStdio = TRUE;
    State.Block.File = State.SystemBlock.File = INVALID_HANDLE_VALUE;
    for (i = 1; i < argc; i++) {
        const char *Option = argv[i];
        const char *Value = i + 1 < argc ? argv[i + 1] : NULL;

        if (strcmp(Option, "-help") == 0 || strcmp(Option, "-h") == 0 ||
            strcmp(Option, "--help") == 0) {
            PrintUsage();
            return 0;
        }
        if (strcmp(Option, "-nographic") == 0) {
            Headless = TRUE;
            State.SerialStdio = TRUE;
            continue;
        }
        if (Value == NULL) {
            fprintf(stderr, "Missing value or unsupported option: %s\n", Option);
            return 2;
        }
        i++;

        if (strcmp(Option, "-bios") == 0 || strcmp(Option, "-kernel") == 0) {
            if (GuestPath != NULL) {
                fprintf(stderr, "Specify one boot image with -bios or -kernel.\n");
                return 2;
            }
            GuestPath = Value;
            State.BootBios = strcmp(Option, "-bios") == 0;
        } else if (strcmp(Option, "-drive") == 0 && Drive == NULL) {
            Drive = Value;
        } else if (strcmp(Option, "-device") == 0 && !DiskDevice &&
                   strcmp(Value, "virtio-blk-device,drive=dr0") == 0) {
            DiskDevice = TRUE;
        } else if (strcmp(Option, "-netdev") == 0 && TapGuid == NULL &&
                   (strcmp(Value, "tap,id=net0") == 0 ||
                    strncmp(Value, TapPrefix, sizeof(TapPrefix) - 1) == 0)) {
            TapGuid = strcmp(Value, "tap,id=net0") == 0 ? "" :
                      Value + sizeof(TapPrefix) - 1;
        } else if (strcmp(Option, "-device") == 0 && !NetDevice &&
                   strcmp(Value, "virtio-net-device,netdev=net0") == 0) {
            NetDevice = TRUE;
        } else if (strcmp(Option, "-audiodev") == 0 && !Winmm &&
                   strcmp(Value, "winmm,id=audio0") == 0) {
            Winmm = TRUE;
        } else if (strcmp(Option, "-device") == 0 && !SoundDevice &&
                   strcmp(Value, "virtio-sound-device,audiodev=audio0") == 0) {
            SoundDevice = TRUE;
        } else if (strcmp(Option, "-dtb") == 0) {
            DtbPath = Value;
        } else if (strcmp(Option, "-system-disk") == 0 && !SystemDisk) {
            SystemDisk = Value;
        } else if (strcmp(Option, "-initrd") == 0 && !InitrdPath) {
            InitrdPath = Value;
        } else if (strcmp(Option, "-vsock-unix") == 0 && !VsockPath) {
            VsockPath = Value;
        } else if (strcmp(Option, "-vsock-port") == 0 && !VsockPort) {
            char *End;
            unsigned long Port = strtoul(Value, &End, 10);
            if (*End || !Port || Port > UINT16_MAX) {
                Log("Invalid vsock port: %s", Value);
                return 2;
            }
            VsockPort = (UINT16)Port;
        } else if (strcmp(Option, "-device") == 0 && !GpuDevice &&
                   (strcmp(Value, "virtio-gpu-device") == 0 ||
                    strcmp(Value, "virtio-gpu-gl-device") == 0)) {
            GpuDevice = TRUE;
            Virgl = strcmp(Value, "virtio-gpu-gl-device") == 0;
        } else if (strcmp(Option, "-display") == 0 && strcmp(Value, "win32") == 0) {
            Win32Display = TRUE;
        } else if ((strcmp(Option, "-machine") == 0 || strcmp(Option, "-M") == 0) &&
                   strncmp(Value, "virt,pvmfw=", 11) == 0 && Value[11] != '\0') {
            FwPath = Value + 11;
        } else if (strcmp(Option, "-serial") == 0 &&
                   (strcmp(Value, "stdio") == 0 || strcmp(Value, "none") == 0)) {
            State.SerialStdio = strcmp(Value, "stdio") == 0;
        } else if (((strcmp(Option, "-machine") == 0 || strcmp(Option, "-M") == 0) &&
                    strcmp(Value, "virt") == 0) ||
                   (strcmp(Option, "-accel") == 0 && strcmp(Value, "gunyah") == 0) ||
                   (strcmp(Option, "-cpu") == 0 && strcmp(Value, "host") == 0) ||
                   (strcmp(Option, "-display") == 0 && strcmp(Value, "none") == 0)) {
            continue;
        } else if (strcmp(Option, "-smp") == 0) {
            char *End = NULL;
            unsigned long Cpus = strtoul(Value, &End, 10);
            if (!Value[0] || (End && *End) || Cpus < 1 || Cpus > GH_MAX_VCPUS) {
                fputs("Invalid -smp value; expected 1..8.\n", stderr);
                return 2;
            }
            State.VcpuCount = (UINT32)Cpus;
        } else if (strcmp(Option, "-m") == 0) {
            char *Unit;
            UINT64 Size = strtoull(Value, &Unit, 10);
            UINT64 Scale = (*Unit == 'G' && !Unit[1]) ? (1ULL << 30) : (1ULL << 20);
            if (Value[0] < '0' || Value[0] > '9' || !Size ||
                Size > GH_LINUX_RAM / Scale ||
                (*Unit && !((*Unit == 'G' || *Unit == 'M') && !Unit[1]))) {
                fputs("Invalid guest memory size. Use MiB or a G suffix, up to 4 GiB.\n", stderr);
                return 2;
            }
            State.ParcelSize = Size * Scale;
        } else {
            fprintf(stderr, "Unsupported option or value: %s %s\n", Option, Value);
            return 2;
        }
    }

    if (GuestPath == NULL) {
        PrintUsage();
        return 2;
    }
    State.Protected = FwPath != NULL;
    if (InitrdPath && (State.BootBios || State.Protected || !DtbPath)) {
        Log("Use -initrd with -kernel and a matching -dtb");
        return 2;
    }
    if (VsockPath && !VsockPort) {
        VsockPort = 50000;
    }
    if (VsockPort && !InitrdPath) {
        Log("Use -vsock-port with direct Linux boot");
        return 2;
    }
    BOOLEAN DmaPool = State.BootBios || VsockPort || DiskDevice;
    DefaultRam = DiskDevice || InitrdPath ? GH_LINUX_RAM :
                 State.BootBios ? GH_UEFI_RAM : GH_GUEST_RAM;
    if (!State.ParcelSize) {
        State.ParcelSize = DefaultRam;
    }
    DmaBase = GH_RAM_BASE + State.ParcelSize +
              (State.Protected ? GH_FW_SIZE_MAX : 0);
    g_DmaBase = DmaBase;
    const UINT64 GpuBase = 0x9a0000000ULL;
    const UINT32 GpuLabel = GH_GPU_LABEL;
    const UINT32 GpuSize = GH_GPU_SIZE;
    if ((Drive != NULL) != DiskDevice ||
        (DiskDevice && ((!State.BootBios && !InitrdPath) || State.Protected))) {
        Log("Use -drive file=PATH,format=raw,if=none,id=dr0 and "
            "-device virtio-blk-device,drive=dr0 together");
        return 2;
    }
    if ((TapGuid != NULL) != NetDevice || Winmm != SoundDevice ||
        (NetDevice && !DiskDevice) || (SoundDevice && (!DiskDevice || !State.BootBios))) {
        Log("Network and sound require a disk and matching -device arguments; sound requires firmware");
        return 2;
    }
    if (Win32Display != GpuDevice || (GpuDevice && (!DiskDevice || !State.BootBios || Headless))) {
        Log("Use -display win32 with a virtio GPU device and disk boot");
        return 2;
    }
    for (unsigned i = 0; i < VIRTIO_COUNT; i++) {
        InitializeSRWLock(&State.Devices[i].Lock);
        State.Devices[i].Copy = CopyDma;
    }
    if (DiskDevice && !GhBlockOpen(&State.Block, &State.Devices[BLOCK], Drive)) {
        Log("Invalid or inaccessible disk: %s", Drive);
        goto out;
    }
    if (SystemDisk && (!DiskDevice || !InitrdPath ||
        !GhBlockOpenFile(&State.SystemBlock, &State.Devices[SYSTEM_DISK], SystemDisk, TRUE, FALSE))) {
        Log("Invalid or inaccessible system disk: %s", SystemDisk);
        goto out;
    }
    if ((VsockPort && !GhVsockOpen(&State.Devices[VSOCK], VsockPort, VsockPath)) ||
        (NetDevice && !GhNetOpen(&State.Devices[NETWORK], TapGuid)) ||
        (SoundDevice && !GhSoundOpen(&State.Devices[SOUND]))) {
        goto out;
    }
    if (GpuDevice) {
        State.Display = GhDisplayOpen(&State.Devices[KEYBOARD], &State.Devices[TABLET]);
        if (!State.Display || !GhGpuOpen(&State.Devices[GPU], State.Display, Virgl)) {
            Log("Cannot initialize the Windows display");
            goto out;
        }
    }
    State.Devices[GPU].HostVisible = (State.Devices[GPU].Features & (1u << 3)) ? GpuBase : 0;
    if (!DtbPath) {
        if (State.ParcelSize != DefaultRam) {
            Log("Specify a matching -dtb when overriding guest memory");
            goto out;
        }
        DtbPath = DiskDevice ? "guest-linux.dtb" : State.BootBios ? "guest-uefi.dtb" :
                  State.Protected ? "guest-protected.dtb" : "guest.dtb";
    }

    DtbData = ReadFileBytes(DtbPath, &DtbSize);
    GuestData = ReadFileBytes(GuestPath, &GuestSize);
    if (!DtbData || !GuestData) {
        goto out;
    }

    if (DmaPool && !DtbHasDmaPool(DtbData, DtbSize, DmaBase)) {
        Log("%s has an incompatible restricted DMA pool", DtbPath);
        goto out;
    }

    if (SetThreadAffinityMask(GetCurrentThread(), 1) == 0) {
        fprintf(stderr, "Cannot pin main thread to logical CPU 0 (Windows error %lu)\n",
                GetLastError());
        goto out;
    }
    TimerBoost = timeBeginPeriod(1) == TIMERR_NOERROR;
    if (!SetConsoleCtrlHandler(StopGuest, TRUE) || !GhOpenDevice() || !Query(&State)) {
        goto out;
    }

    State.ParcelGuestPhysical = GH_SHARED_GPA;
    ImageOffset = State.BootBios ? 0 : GH_IMAGE_GPA - State.ParcelGuestPhysical;
    DtbOffset = GH_DTB_GPA - State.ParcelGuestPhysical;
    if (InitrdPath) {
        UINT64 TextOffset, ImageSize;
        InitrdData = ReadFileBytes(InitrdPath, &InitrdSize);
        if (!InitrdData || !InitrdSize || GuestSize < 64 ||
            memcmp(GuestData + 56, "ARM\x64", 4) != 0) {
            Log("Expected an uncompressed ARM64 Linux Image and a nonempty initrd");
            goto out;
        }
        memcpy(&TextOffset, GuestData + 8, sizeof(TextOffset));
        memcpy(&ImageSize, GuestData + 16, sizeof(ImageSize));
        if (TextOffset >= LINUX_DTB_OFFSET - 0x200000 ||
            max(ImageSize, GuestSize) > LINUX_DTB_OFFSET - 0x200000 - TextOffset ||
            State.ParcelSize < LINUX_INITRD_OFFSET ||
            InitrdSize > State.ParcelSize - LINUX_INITRD_OFFSET) {
            Log("Linux Image or initrd does not fit in guest RAM");
            goto out;
        }
        ImageOffset = 0x200000 + TextOffset;
        DtbOffset = LINUX_DTB_OFFSET;
    }
    State.FwLabel = 0x50465700;
    State.FwGuestPhysical = State.ParcelGuestPhysical + State.ParcelSize;
    {
        UINT32 DtbCpus = CountDtbCpus(DtbData, DtbSize);
        if (!State.VcpuCount) {
            State.VcpuCount = DtbCpus;
        } else if (State.VcpuCount > DtbCpus) {
            Log("Requested %u vCPUs but %s only defines %u",
                State.VcpuCount, DtbPath, DtbCpus);
            goto out;
        }
    }

    if (State.Protected) {
        FwData = ReadFileBytes(FwPath, &FwSize);
        if (FwData == NULL) {
            goto out;
        }

        if (FwSize > GH_FW_MAX_BYTES) {
            Log("firmware is %lu bytes and exceeds the %lu-byte limit",
                (unsigned long)FwSize, (unsigned long)GH_FW_MAX_BYTES);
            goto out;
        }
    }

    if (DtbOffset > State.ParcelSize || GH_DTB_SIZE > State.ParcelSize - DtbOffset ||
        DtbSize > GH_DTB_SIZE) {
        Log("The DTB does not fit in its guest RAM slot");
        goto out;
    }

    memset(&Create, 0, sizeof(Create));
    Create.VcpuCount = State.VcpuCount;
    Create.Flags = State.Protected ? GH_CREATE_FLAG_PROTECTED : 0;
    Create.BlobDescriptors = (UINT64)(UINT_PTR)Blobs;

    for (UINT32 RunSize = 2 * GH_RAM_RUN_SIZE; ; RunSize /= 2) {
        Create.BlobCount = RamCount = 0;
        if (DmaPool) {
            Blobs[Create.BlobCount++] = (GH_BLOB){
                .Kind = GH_BLOB_DMA, .Label = GH_DMA_LABEL,
                .Flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE,
                .Size = GH_DMA_SIZE, .GuestPhysical = DmaBase,
            };
        }
        if (State.Devices[GPU].HostVisible) {
            Blobs[Create.BlobCount++] = (GH_BLOB){
                .Kind = GH_BLOB_DMA, .Label = GpuLabel, .Size = GpuSize,
                .Flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE, .GuestPhysical = GpuBase
            };
        }
        if (State.Protected) {
            Blobs[Create.BlobCount++] = (GH_BLOB){
                .Kind = GH_BLOB_FIRMWARE, .Label = State.FwLabel,
                .Flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE | GH_MEM_ALLOW_EXEC,
                .Size = (UINT32)GH_FW_SIZE_MAX, .GuestPhysical = State.FwGuestPhysical,
            };
        }
        for (UINT64 Offset = 0; Offset < State.ParcelSize; ) {
            UINT32 Size = (UINT32)min(State.ParcelSize - Offset, RunSize);
            Blobs[Create.BlobCount++] = (GH_BLOB){
                .Kind = GH_BLOB_GUEST_IMAGE, .Label = RamCount++,
                .Flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE | GH_MEM_ALLOW_EXEC,
                .Size = Size, .GuestPhysical = State.ParcelGuestPhysical + Offset,
            };
            Offset += Size;
        }

        DWORD Bytes;
        if (DeviceIoControl(g_Device, GH_IOCTL_CREATE_VM, &Create, sizeof(Create),
                            &Create, sizeof(Create), &Bytes, NULL)) {
            g_RamSize = State.ParcelSize;
            g_RamRunSize = RunSize;
            break;
        }
        DWORD Error = GetLastError();
        if (RunSize == GH_RAM_RUN_SIZE || Error != ERROR_NO_SYSTEM_RESOURCES) {
            Log("Cannot allocate guest memory (Windows error %lu)", Error);
            goto out;
        }
    }

    if (State.Protected) {
        GH_PARCEL_QUERY FwQuery;

        memset(&FwQuery, 0, sizeof(FwQuery));
        FwQuery.Label = State.FwLabel;
        if (!Ioctl(GH_IOCTL_GET_PARCEL, &FwQuery, sizeof(FwQuery), NULL)) {
            goto out;
        }
        State.FwSize = FwQuery.Size;
        State.FwBytes = FwSize;
        State.FwPhysical = FwQuery.PhysicalAddress;
    }

    for (UINT32 Run = 0; Run < RamCount; Run++) {
        GH_PARCEL_QUERY QueryBuffer = {.Label = Run};
        if (!Ioctl(GH_IOCTL_GET_PARCEL, &QueryBuffer, sizeof(QueryBuffer), NULL)) {
            goto out;
        }
        Ram[Run] = (RM_MEM_RUN){QueryBuffer.PhysicalAddress, QueryBuffer.Size};
    }

    if (DmaPool) {
        GH_PARCEL_QUERY DmaQuery = {0};
        DmaQuery.Label = GH_DMA_LABEL;

        if (!Ioctl(GH_IOCTL_GET_PARCEL, &DmaQuery, sizeof(DmaQuery), NULL)) {
            goto out;
        }
        State.DmaPhysical = DmaQuery.PhysicalAddress;
        UINT64 Mapping;
        DWORD Mapped;
        if (DeviceIoControl(g_Device, GH_IOCTL_MAP_DMA, NULL, 0, &Mapping,
                            sizeof(Mapping), &Mapped, NULL) && Mapped == sizeof(Mapping)) {
            g_DmaMapping = (UINT8 *)(UINT_PTR)Mapping;
        }
    }

    if (!LoadParcel(&State, GuestData, GuestSize, DtbData, DtbSize, FwData, 1,
                    ImageOffset, DtbOffset, InitrdData, InitrdSize)) {
        goto out;
    }
    if (!AllocateVmid(&State)) {
        goto out;
    }
    Allocated = TRUE;

    DtbSize = GH_DTB_SIZE;

    if (!LendOrShareParcel(&State, Ram, RamCount, State.ParcelLabel,
                          State.Protected || State.BootBios || InitrdPath, 0x7,
                          &State.MemHandle, "guest RAM")) {
        goto out;
    }
    Shared = TRUE;
    RM_MEM_RUN DmaRun = {State.DmaPhysical, GH_DMA_SIZE};
    if (DmaPool &&
        !LendOrShareParcel(&State, &DmaRun, 1, GH_DMA_LABEL,
                          FALSE, 0x6, &State.DmaMemHandle, "DMA pool parcel")) {
        goto out;
    }
    if (State.Devices[GPU].HostVisible) {
        GH_PARCEL_QUERY GpuQuery = {.Label = GpuLabel};
        UINT64 GpuMapping = 0;
        DWORD GpuMapped;
        if (!Ioctl(GH_IOCTL_GET_PARCEL, &GpuQuery, sizeof(GpuQuery), NULL) ||
            !DeviceIoControl(g_Device, GH_IOCTL_MAP_GPU, NULL, 0, &GpuMapping,
                             sizeof(GpuMapping), &GpuMapped, NULL) || GpuMapped != sizeof(GpuMapping)) {
            Log("Cannot map the GPU shared aperture (Windows error %lu)", GetLastError());
            goto out;
        }
        GhGpuAperture = (UINT8 *)(UINT_PTR)GpuMapping;
        GhDisplaySetAperture(State.Display, GhGpuAperture, GpuSize);
        RM_MEM_RUN GpuRun = {GpuQuery.PhysicalAddress, GpuQuery.Size};
        if (!LendOrShareParcel(&State, &GpuRun, 1, GpuLabel, FALSE, 0x6,
                              &State.GpuMemHandle, "GPU host-visible aperture")) goto out;
    }
    if (!ShareFirmware(&State)) {
        goto out;
    }
    if (!ConfigureVm(&State, DtbOffset, DtbSize, ImageOffset, GuestSize)) {
        goto out;
    }
    if (State.Protected) {
        if (!SetFirmwareMem(&State, 0, State.FwSize)) {
            goto out;
        }
    }
    if (!SetAddressLayout(&State, State.ParcelGuestPhysical, State.ParcelSize)) {
        goto out;
    }
    if (!CommonVmidCall(GH_RM_RPC_VM_INIT, State.Vmid, "VM_INIT")) {
        goto out;
    }
    if (!State.Protected &&
        !SetBootContext(&State, State.ParcelGuestPhysical + ImageOffset)) {
        goto out;
    }
    if (!CollectVcpuCaps(&State)) {
        goto out;
    }

    if (DiskDevice && !State.UartBell) {
        Log("The disk device tree must supply a PL011 doorbell");
        goto out;
    }
    for (unsigned i = 0; i < VIRTIO_COUNT; i++) {
        if (State.Devices[i].Id && !State.Devices[i].Bell) {
            Log("The device tree must supply a doorbell for virtio device %u",
                State.Devices[i].Id);
            goto out;
        }
    }

    if (!CommonVmidCall(GH_RM_RPC_VM_START, State.Vmid, "VM_START")) {
        goto out;
    }

    memset(&Ready, 0, sizeof(Ready));
    Ready.Vmid = State.Vmid;
    Ready.VcpuCount = State.VcpuCount;
    Ready.SharedPageGpa = GH_SHARED_GPA - State.ParcelGuestPhysical;
    if (!Ioctl(GH_IOCTL_VM_START, &Ready, sizeof(Ready), NULL)) {
        goto out;
    }

    Ok = RunGuest(&State);
    if (!State.BootBios && !State.Protected && !InitrdPath) {
        ReportSharedPage(&State);
    }

out:
    if (TimerBoost) {
        timeEndPeriod(1);
    }
    GhGpuClose(&State.Devices[GPU]);
    if (Allocated) {
        Ok = Teardown(&State, Shared, Allocated) && Ok;
    }
    if (g_Device != INVALID_HANDLE_VALUE) {
        CloseHandle(g_Device);
    }
    SetConsoleCtrlHandler(StopGuest, FALSE);
    GhBlockClose(&State.SystemBlock);
    GhBlockClose(&State.Block);
    GhSoundClose(&State.Devices[SOUND]);
    GhNetClose(&State.Devices[NETWORK]);
    GhVsockClose(&State.Devices[VSOCK]);
    GhDisplayClose(State.Display);
    free(DtbData);
    free(GuestData);
    free(FwData);
    free(InitrdData);
    return Ok ? 0 : 1;
}
