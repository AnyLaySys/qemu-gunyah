/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <stdio.h>

#include "virtio.h"

#define TAP_SET_MEDIA_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 6, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define VIRTIO_NET_HEADER_SIZE 12

typedef struct {
    OVERLAPPED Io;
    BOOLEAN Pending;
    DWORD Length;
    UINT8 Frame[1518];
} TAP_IO;

typedef struct {
    HANDLE File;
    TAP_IO Rx, Tx;
} TAP;

static int TapComplete(TAP *Tap, TAP_IO *Io)
{
    if (!Io->Pending) {
        return 1;
    }
    if (!GetOverlappedResult(Tap->File, &Io->Io, &Io->Length, FALSE)) {
        if (GetLastError() == ERROR_IO_INCOMPLETE) {
            return 0;
        }
        return -1;
    }
    Io->Pending = FALSE;
    return 1;
}

static BOOLEAN TapSubmit(TAP *Tap, TAP_IO *Io, BOOLEAN Write)
{
    BOOL Started = Write ?
        WriteFile(Tap->File, Io->Frame, Io->Length, &Io->Length, &Io->Io) :
        ReadFile(Tap->File, Io->Frame, sizeof(Io->Frame), &Io->Length, &Io->Io);

    if (!Started && GetLastError() != ERROR_IO_PENDING) {
        return FALSE;
    }
    Io->Pending = !Started;
    return TRUE;
}

static BOOLEAN PollNet(GH_VIRTIO *Device)
{
    TAP *Tap = Device->Backend;
    GH_VIRTIO_CHAIN Chain;
    GH_VIRTIO_QUEUE *Rx = &Device->Queues[0], *Tx = &Device->Queues[1];
    int Ready = TapComplete(Tap, &Tap->Tx);

    if (Ready < 0) {
        return FALSE;
    }
    for (unsigned i = 0; Ready && i < VIRTIO_QUEUE_MAX; i++) {
        int Next = GhVirtioNext(Device, Tx, &Chain);
        if (Next <= 0) {
            if (Next < 0) {
                return FALSE;
            }
            break;
        }

        UINT64 Length = GhVirtioLength(&Chain, FALSE);
        if (Length >= VIRTIO_NET_HEADER_SIZE + 14 &&
            Length <= VIRTIO_NET_HEADER_SIZE + sizeof(Tap->Tx.Frame)) {
            Tap->Tx.Length = (DWORD)(Length - VIRTIO_NET_HEADER_SIZE);
            if (!GhVirtioCopy(Device, &Chain, FALSE, VIRTIO_NET_HEADER_SIZE,
                              Tap->Tx.Frame, Tap->Tx.Length) ||
                !TapSubmit(Tap, &Tap->Tx, TRUE)) {
                return FALSE;
            }
            Ready = !Tap->Tx.Pending;
        }
        if (!GhVirtioComplete(Device, Tx, Chain.Head, 0)) {
            return FALSE;
        }
    }

    if (!Rx->Ready) {
        return TRUE;
    }
    Ready = TapComplete(Tap, &Tap->Rx);
    if (Ready <= 0) {
        return Ready == 0;
    }
    if (Tap->Rx.Length >= 14) {
        int Next = GhVirtioNext(Device, Rx, &Chain);
        UINT8 Header[VIRTIO_NET_HEADER_SIZE] = {0};
        UINT32 Length = sizeof(Header) + Tap->Rx.Length;
        if (Next <= 0) {
            return Next == 0;
        }
        if (GhVirtioLength(&Chain, TRUE) >= Length) {
            if (!GhVirtioCopy(Device, &Chain, TRUE, 0, Header, sizeof(Header)) ||
                !GhVirtioCopy(Device, &Chain, TRUE, sizeof(Header),
                              Tap->Rx.Frame, Tap->Rx.Length)) {
                return FALSE;
            }
        } else {
            Length = 0;
        }
        if (!GhVirtioComplete(Device, Rx, Chain.Head, Length)) {
            return FALSE;
        }
    }
    return TapSubmit(Tap, &Tap->Rx, FALSE);
}

static void ResetNet(GH_VIRTIO *Device)
{
    TAP *Tap = Device->Backend;
    TAP_IO *Io[] = {&Tap->Rx, &Tap->Tx};

    for (unsigned i = 0; i < ARRAYSIZE(Io); i++) {
        if (Io[i]->Pending) {
            CancelIoEx(Tap->File, &Io[i]->Io);
            GetOverlappedResult(Tap->File, &Io[i]->Io, &Io[i]->Length, TRUE);
            Io[i]->Pending = FALSE;
        }
        Io[i]->Length = 0;
    }
}

static BOOLEAN FindTap(char Guid[39])
{
    HKEY Class;
    unsigned Found = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e972-e325-11ce-bfc1-08002be10318}",
        0, KEY_READ, &Class) != ERROR_SUCCESS) {
        return FALSE;
    }
    for (DWORD i = 0;; i++) {
        char Key[256], Component[64], Candidate[39];
        DWORD Length = sizeof(Key), ComponentSize = sizeof(Component), Size = sizeof(Candidate);
        LONG Result = RegEnumKeyExA(Class, i, Key, &Length, NULL, NULL, NULL, NULL);
        if (Result == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (Result != ERROR_SUCCESS ||
            RegGetValueA(Class, Key, "ComponentId", RRF_RT_REG_SZ,
                         NULL, Component, &ComponentSize) != ERROR_SUCCESS ||
            (_stricmp(Component, "tap0901") != 0 &&
             _stricmp(Component, "root\\tap0901") != 0) ||
            RegGetValueA(Class, Key, "NetCfgInstanceId", RRF_RT_REG_SZ,
                         NULL, Candidate, &Size) != ERROR_SUCCESS) {
            continue;
        }
        if (++Found > 1) {
            break;
        }
        memcpy(Guid, Candidate, Size);
    }
    RegCloseKey(Class);
    return Found == 1;
}

void GhNetClose(GH_VIRTIO *Device)
{
    TAP *Tap = Device->Backend;
    if (Tap) {
        if (Tap->File != INVALID_HANDLE_VALUE) {
            ResetNet(Device);
            CloseHandle(Tap->File);
        }
        if (Tap->Rx.Io.hEvent) { CloseHandle(Tap->Rx.Io.hEvent); }
        if (Tap->Tx.Io.hEvent) { CloseHandle(Tap->Tx.Io.hEvent); }
        free(Tap);
        Device->Backend = NULL;
    }
}

BOOLEAN GhNetOpen(GH_VIRTIO *Device, const char *Guid)
{
    static const UINT8 Mac[] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    char Path[64], Detected[39];
    DWORD Media = 1, Bytes;
    if (!*Guid) {
        if (!FindTap(Detected)) {
            fputs("TAP-Windows adapter selection requires exactly one adapter or ifname={GUID}\n",
                  stderr);
            return FALSE;
        }
        Guid = Detected;
    }
    TAP *Tap = calloc(1, sizeof(*Tap));

    if (!Tap) {
        return FALSE;
    }
    Device->Backend = Tap;
    Tap->File = INVALID_HANDLE_VALUE;
    if (strlen(Guid) != 38 || Guid[0] != '{' || Guid[37] != '}' ||
        strspn(Guid + 1, "0123456789abcdefABCDEF-") != 36) {
        SetLastError(ERROR_INVALID_PARAMETER);
        goto fail;
    }
    snprintf(Path, sizeof(Path), "\\\\.\\Global\\%s.tap", Guid);
    Tap->File = CreateFileA(Path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_SYSTEM | FILE_FLAG_OVERLAPPED,
                            NULL);
    if (Tap->File == INVALID_HANDLE_VALUE) {
        goto fail;
    }

    Tap->Tx.Io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    Tap->Rx.Io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Tap->Tx.Io.hEvent || !Tap->Rx.Io.hEvent) {
        goto fail;
    }

    BOOL Ok = DeviceIoControl(Tap->File, TAP_SET_MEDIA_STATUS, &Media, sizeof(Media),
                              &Media, sizeof(Media), &Bytes, &Tap->Rx.Io);
    if (!Ok && GetLastError() == ERROR_IO_PENDING) {
        Ok = GetOverlappedResult(Tap->File, &Tap->Rx.Io, &Bytes, TRUE);
    }
    if (!Ok) {
        goto fail;
    }
    Device->Id = 1;
    Device->QueueCount = 2;
    Device->Features = 1ULL << 5;
    Device->Config = Mac;
    Device->ConfigSize = sizeof(Mac);
    Device->Poll = PollNet;
    Device->Reset = ResetNet;
    return TRUE;

fail:
    fprintf(stderr, "Cannot open TAP-Windows adapter %s (Windows error %lu)\n",
            Guid, GetLastError());
    GhNetClose(Device);
    return FALSE;
}
