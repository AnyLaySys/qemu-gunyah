/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <virtdisk.h>
#include <stdio.h>
#include <string.h>

#include "virtio-blk.h"

#define SECTOR_SIZE 512
#define F_RO (1ULL << 5)
#define F_FLUSH (1ULL << 9)

typedef struct {
    UINT32 Type, Reserved;
    UINT64 Sector;
} REQUEST;

static BOOLEAN PollBlock(GH_VIRTIO *Device);

static DWORD OpenVhdx(GH_BLOCK *Block, const char *Path, LARGE_INTEGER *Size)
{
    VIRTUAL_STORAGE_TYPE Type = {VIRTUAL_STORAGE_TYPE_DEVICE_VHDX,
                                 VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT};
    OPEN_VIRTUAL_DISK_PARAMETERS Open = {
        .Version = OPEN_VIRTUAL_DISK_VERSION_1,
        .Version1.RWDepth = OPEN_VIRTUAL_DISK_RW_DEPTH_DEFAULT,
    };
    ATTACH_VIRTUAL_DISK_PARAMETERS Attach = {.Version = ATTACH_VIRTUAL_DISK_VERSION_1};
    WCHAR Image[4096], FullPath[4096], Device[256];
    ULONG DeviceBytes = sizeof(Device);
    GET_LENGTH_INFORMATION Length;
    DWORD Bytes;

    if (!MultiByteToWideChar(CP_ACP, 0, Path, -1, Image, ARRAYSIZE(Image))) {
        return GetLastError();
    }
    DWORD PathLength = GetFullPathNameW(Image, ARRAYSIZE(FullPath), FullPath, NULL);
    if (!PathLength || PathLength >= ARRAYSIZE(FullPath)) {
        return PathLength ? ERROR_FILENAME_EXCED_RANGE : GetLastError();
    }
    DWORD Status = OpenVirtualDisk(&Type, FullPath,
        (Block->ReadOnly ? VIRTUAL_DISK_ACCESS_ATTACH_RO : VIRTUAL_DISK_ACCESS_ATTACH_RW) |
        VIRTUAL_DISK_ACCESS_GET_INFO, OPEN_VIRTUAL_DISK_FLAG_NONE, &Open, &Block->Vhd);
    if (Status != ERROR_SUCCESS) {
        fprintf(stderr, "OpenVirtualDisk failed: %lu\n", Status);
        return Status;
    }
    Status = AttachVirtualDisk(Block->Vhd, NULL, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER |
        (Block->ReadOnly ? ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY : 0), 0, &Attach, NULL);
    if (Status == ERROR_SUCCESS) {
        Status = GetVirtualDiskPhysicalPath(Block->Vhd, &DeviceBytes, Device);
    } else {
        fprintf(stderr, "AttachVirtualDisk failed: %lu\n", Status);
    }
    if (Status != ERROR_SUCCESS) {
        return Status;
    }
    Block->File = CreateFileW(Device, GENERIC_READ | (Block->ReadOnly ? 0 : GENERIC_WRITE),
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (Block->File == INVALID_HANDLE_VALUE ||
        !DeviceIoControl(Block->File, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
                         &Length, sizeof(Length), &Bytes, NULL)) {
        return GetLastError();
    }
    *Size = Length.Length;
    return ERROR_SUCCESS;
}

void GhBlockClose(GH_BLOCK *Block)
{
    if (Block->File != INVALID_HANDLE_VALUE) {
        CloseHandle(Block->File);
        Block->File = INVALID_HANDLE_VALUE;
    }
    if (Block->Vhd) {
        CloseHandle(Block->Vhd);
        Block->Vhd = NULL;
    }
}

BOOLEAN GhBlockOpen(GH_BLOCK *Block, GH_VIRTIO *Device, const char *Drive)
{
    char Path[4096];
    const char *End;
    size_t Length;
    BOOLEAN Vhdx = FALSE;

    if (strncmp(Drive, "file=", 5) != 0) {
        return FALSE;
    }
    Drive += 5;
    End = strchr(Drive, ',');
    Length = End ? (size_t)(End - Drive) : strlen(Drive);
    if (Length == 0 || Length >= sizeof(Path)) {
        return FALSE;
    }
    memcpy(Path, Drive, Length);
    Path[Length] = 0;
    while (End != NULL) {
        const char *Option = End + 1;
        End = strchr(Option, ',');
        Length = End ? (size_t)(End - Option) : strlen(Option);
        if (Length == 11 && memcmp(Option, "readonly=on", Length) == 0) {
            Block->ReadOnly = TRUE;
        } else if (Length == 11 && memcmp(Option, "format=vhdx", Length) == 0) {
            Vhdx = TRUE;
        } else if (!((Length == 10 && memcmp(Option, "format=raw", Length) == 0) ||
                     (Length == 7 && memcmp(Option, "if=none", Length) == 0) ||
                     (Length == 6 && memcmp(Option, "id=dr0", Length) == 0))) {
            return FALSE;
        }
    }
    return GhBlockOpenFile(Block, Device, Path, Block->ReadOnly, Vhdx);
}

BOOLEAN GhBlockOpenFile(GH_BLOCK *Block, GH_VIRTIO *Device, const char *Path,
                        BOOLEAN ReadOnly, BOOLEAN Vhdx)
{
    LARGE_INTEGER Size;
    Block->ReadOnly = ReadOnly;
    DWORD Error = ERROR_SUCCESS;
    if (Vhdx) {
        Error = OpenVhdx(Block, Path, &Size);
    } else {
        Block->File = CreateFileA(Path, GENERIC_READ |
            (Block->ReadOnly ? 0 : GENERIC_WRITE), FILE_SHARE_READ, NULL,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (Block->File == INVALID_HANDLE_VALUE || !GetFileSizeEx(Block->File, &Size)) {
            Error = GetLastError();
        }
    }
    if (Error != ERROR_SUCCESS) {
        fprintf(stderr, "Cannot open %s (Windows error %lu)\n", Path, Error);
        GhBlockClose(Block);
        return FALSE;
    }
    if (Size.QuadPart < SECTOR_SIZE || Size.QuadPart % SECTOR_SIZE != 0) {
        GhBlockClose(Block);
        return FALSE;
    }
    Block->Capacity = (UINT64)Size.QuadPart / SECTOR_SIZE;
    Device->Backend = Block;
    Device->Id = 2;
    Device->QueueCount = 1;
    Device->Features = F_FLUSH | (Block->ReadOnly ? F_RO : 0);
    Device->Config = &Block->Capacity;
    Device->ConfigSize = sizeof(Block->Capacity);
    Device->Poll = PollBlock;
    return TRUE;
}

static BOOLEAN Transfer(GH_VIRTIO *Device, GH_BLOCK *Block,
                        const GH_VIRTIO_DESC *Desc, BOOLEAN Write)
{
    UINT8 Buffer[65536];

    for (UINT32 Offset = 0; Offset < Desc->Length;) {
        DWORD Done;
        UINT32 Size = min(Desc->Length - Offset, (UINT32)sizeof(Buffer));
        UINT64 Address = Desc->Address + Offset;

        if (Address < Desc->Address) {
            return FALSE;
        }
        if (Write) {
            if (!Device->Copy(Address, Buffer, Size, FALSE) ||
                !WriteFile(Block->File, Buffer, Size, &Done, NULL) || Done != Size) {
                return FALSE;
            }
        } else {
            if (!ReadFile(Block->File, Buffer, Size, &Done, NULL) || Done != Size ||
                !Device->Copy(Address, Buffer, Size, TRUE)) {
                return FALSE;
            }
        }
        Offset += Size;
    }
    return TRUE;
}

static BOOLEAN Process(GH_VIRTIO *Device, const GH_VIRTIO_CHAIN *Io, UINT32 *Used)
{
    GH_BLOCK *Block = Device->Backend;
    const GH_VIRTIO_DESC *Chain = Io->Desc;
    const GH_VIRTIO_DESC *Tail = &Chain[Io->Count - 1];
    UINT32 Count = Io->Count;
    REQUEST Request;
    UINT64 Bytes = 0;
    UINT8 Status = 1;
    LARGE_INTEGER FileOffset;

    if (Count < 2 || !(Tail->Flags & VIRTIO_WRITE) || Tail->Length < 1) {
        return FALSE;
    }
    if ((Chain[0].Flags & VIRTIO_WRITE) || Chain[0].Length < sizeof(Request) ||
        !Device->Copy(Chain[0].Address, &Request, sizeof(Request), FALSE)) {
        goto complete;
    }

    if (Request.Type == 4) {
        if (Count == 2 && (Block->ReadOnly || FlushFileBuffers(Block->File))) {
            Status = 0;
        }
        goto complete;
    }
    if (Request.Type > 1) {
        Status = 2;
        goto complete;
    }
    if (Count < 3 || (Request.Type == 1 && Block->ReadOnly)) {
        goto complete;
    }

    for (UINT32 i = 1; i < Count - 1; i++) {
        if (!!(Chain[i].Flags & VIRTIO_WRITE) != (Request.Type == 0)) {
            goto complete;
        }
        Bytes += Chain[i].Length;
    }
    if (Bytes == 0 || Bytes % SECTOR_SIZE != 0 || Bytes >= UINT32_MAX ||
        Request.Sector >= Block->Capacity ||
        Bytes / SECTOR_SIZE > Block->Capacity - Request.Sector) {
        goto complete;
    }
    FileOffset.QuadPart = Request.Sector * SECTOR_SIZE;
    if (!SetFilePointerEx(Block->File, FileOffset, NULL, FILE_BEGIN)) {
        goto complete;
    }

    for (UINT32 i = 1; i < Count - 1; i++) {
        if (!Transfer(Device, Block, &Chain[i], Request.Type == 1)) {
            goto complete;
        }
        if (Request.Type == 0) {
            (*Used) += Chain[i].Length;
        }
    }
    Status = 0;

complete:
    (*Used)++;
    return Device->Copy(Tail->Address, &Status, sizeof(Status), TRUE);
}

static BOOLEAN PollBlock(GH_VIRTIO *Device)
{
    GH_VIRTIO_QUEUE *Queue = &Device->Queues[0];
    GH_VIRTIO_CHAIN Chain;
    int Next;

    while ((Next = GhVirtioNext(Device, Queue, &Chain)) > 0) {
        UINT32 Used = 0;
        if (!Process(Device, &Chain, &Used) ||
            !GhVirtioComplete(Device, Queue, Chain.Head, Used)) {
            return FALSE;
        }
    }
    return Next == 0;
}
