/* SPDX-License-Identifier: GPL-2.0-only */
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "virtio.h"

#define HOST_CID 2
#define GUEST_CID 3
#define STREAM_TYPE 1
#define STREAM_BUFFER 65536
#define FLOW_LIMIT 16

enum { REQUEST = 1, RESPONSE, RESET, SHUTDOWN, DATA, CREDIT_UPDATE, CREDIT_REQUEST };

typedef struct __attribute__((packed)) {
    UINT64 SourceCid, TargetCid;
    UINT32 SourcePort, TargetPort, Size;
    UINT16 Type, Operation;
    UINT32 Flags, BufferSize, Forwarded;
} VSOCK_HEADER;

static_assert(sizeof(VSOCK_HEADER) == 44, "virtio vsock header");

typedef struct {
    SOCKET Socket;
    UINT32 Port, HostPort, PeerBuffer, PeerForwarded, Sent, Forwarded;
    UINT32 TxOffset, TxSize;
    UINT16 Reply;
    BOOLEAN Connecting, AwaitingResponse, SendClosed, RecvClosed;
    UINT8 Buffer[STREAM_BUFFER];
} VSOCK_FLOW;

typedef struct {
    UINT64 Cid;
    UINT16 Port;
    SOCKADDR_UN GuestAddress, HostAddress;
    SOCKET Listener, Pending;
    UINT32 PendingPort, PendingBytes, HostPort;
    BOOLEAN Bound;
    VSOCK_HEADER Rejected;
    VSOCK_FLOW Flows[FLOW_LIMIT];
} VSOCK;

static void CloseFlow(VSOCK_FLOW *Flow)
{
    if (Flow->Port) {
        closesocket(Flow->Socket);
        memset(Flow, 0, sizeof(*Flow));
    }
}

static void ResetVsock(GH_VIRTIO *Device)
{
    VSOCK *Vsock = Device->Backend;
    for (unsigned i = 0; i < FLOW_LIMIT; i++) {
        CloseFlow(&Vsock->Flows[i]);
    }
    memset(&Vsock->Rejected, 0, sizeof(Vsock->Rejected));
}

static int SendPacket(GH_VIRTIO *Device, VSOCK_HEADER *Header, void *Bytes)
{
    GH_VIRTIO_QUEUE *Rx = &Device->Queues[0];
    GH_VIRTIO_CHAIN Chain;
    int Next = GhVirtioNext(Device, Rx, &Chain);
    if (Next <= 0) {
        return Next;
    }

    UINT32 Length = sizeof(*Header) + Header->Size;
    if (GhVirtioLength(&Chain, TRUE) < Length ||
        !GhVirtioCopy(Device, &Chain, TRUE, 0, Header, sizeof(*Header)) ||
        !GhVirtioCopy(Device, &Chain, TRUE, sizeof(*Header), Bytes, Header->Size) ||
        !GhVirtioComplete(Device, Rx, Chain.Head, Length)) {
        return -1;
    }
    return 1;
}

static BOOLEAN StartFlow(VSOCK *Vsock, VSOCK_FLOW *Flow, const VSOCK_HEADER *Header)
{
    BOOLEAN Local = Vsock->Listener != INVALID_SOCKET;
    SOCKET Socket = socket(Local ? AF_UNIX : AF_INET, SOCK_STREAM, Local ? 0 : IPPROTO_TCP);
    if (Socket == INVALID_SOCKET) {
        return FALSE;
    }

    struct sockaddr_in Address = {
        .sin_family = AF_INET, .sin_port = htons(Vsock->Port),
        .sin_addr = { .s_addr = htonl(INADDR_LOOPBACK) },
    };
    u_long NonBlocking = 1;
    if (ioctlsocket(Socket, FIONBIO, &NonBlocking)) {
        closesocket(Socket);
        return FALSE;
    }
    int Status = Local ?
        connect(Socket, (const struct sockaddr *)&Vsock->GuestAddress, sizeof(Vsock->GuestAddress)) :
        connect(Socket, (const struct sockaddr *)&Address, sizeof(Address));
    if (Status && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(Socket);
        return FALSE;
    }

    Flow->Port = Header->SourcePort;
    Flow->HostPort = Header->TargetPort;
    Flow->Socket = Socket;
    Flow->PeerBuffer = Header->BufferSize;
    Flow->PeerForwarded = Header->Forwarded;
    Flow->Connecting = Status != 0;
    Flow->Reply = Status ? 0 : RESPONSE;
    return TRUE;
}

static BOOLEAN HandlePacket(GH_VIRTIO *Device, const GH_VIRTIO_CHAIN *Chain)
{
    VSOCK *Vsock = Device->Backend;
    VSOCK_HEADER Header;
    VSOCK_FLOW *Flow = NULL, *Free = NULL;

    if (!GhVirtioCopy(Device, Chain, FALSE, 0, &Header, sizeof(Header))) {
        return FALSE;
    }
    if (Header.SourceCid != GUEST_CID || Header.TargetCid != HOST_CID ||
        Header.Type != STREAM_TYPE || !Header.SourcePort ||
        (Header.Operation != DATA && Header.Size != 0) ||
        GhVirtioLength(Chain, FALSE) != sizeof(Header) + (UINT64)Header.Size) {
        return TRUE;
    }

    for (unsigned i = 0; i < FLOW_LIMIT; i++) {
        VSOCK_FLOW *Current = &Vsock->Flows[i];
        if (Current->Port == Header.SourcePort && Current->HostPort == Header.TargetPort) {
            Flow = Current;
            break;
        }
        if (!Current->Port) {
            Free = Current;
        }
    }
    if (!Flow) {
        if (Header.TargetPort == Vsock->Port && Header.Operation == REQUEST &&
            Free && StartFlow(Vsock, Free, &Header)) {
            return TRUE;
        }
        if (Header.Operation != RESET) {
            Vsock->Rejected = (VSOCK_HEADER){
                .SourceCid = HOST_CID, .TargetCid = GUEST_CID,
                .SourcePort = Header.TargetPort, .TargetPort = Header.SourcePort,
                .Type = STREAM_TYPE, .Operation = RESET,
            };
        }
        return TRUE;
    }

    Flow->PeerBuffer = Header.BufferSize;
    Flow->PeerForwarded = Header.Forwarded;
    switch (Header.Operation) {
    case RESPONSE:
        if (Flow->AwaitingResponse) {
            Flow->AwaitingResponse = FALSE;
        } else {
            Flow->Reply = RESET;
        }
        break;
    case DATA:
        if (Flow->Connecting || Flow->AwaitingResponse || Flow->SendClosed ||
            Header.Size > sizeof(Flow->Buffer) ||
            Header.Size == 0) {
            Flow->Reply = RESET;
            break;
        }
        if (!GhVirtioCopy(Device, Chain, FALSE, sizeof(Header),
                          Flow->Buffer, Header.Size)) {
            return FALSE;
        }
        Flow->TxSize = Header.Size;
        break;
    case CREDIT_REQUEST:
        Flow->Reply = CREDIT_UPDATE;
        break;
    case CREDIT_UPDATE:
        break;
    case SHUTDOWN:
        if ((Header.Flags & 2) && !Flow->SendClosed) {
            shutdown(Flow->Socket, SD_SEND);
            Flow->SendClosed = TRUE;
        }
        if (Header.Flags & 1) {
            Flow->RecvClosed = TRUE;
        }
        if (Flow->SendClosed && Flow->RecvClosed) {
            Flow->Reply = RESET;
        }
        break;
    case RESET:
        CloseFlow(Flow);
        break;
    default:
        Flow->Reply = RESET;
        break;
    }
    return TRUE;
}

static BOOLEAN PollFlow(GH_VIRTIO *Device, VSOCK_FLOW *Flow)
{
    if (Flow->Connecting) {
        struct timeval Now = {0};
        fd_set Write, Failed;
        FD_ZERO(&Write);
        FD_ZERO(&Failed);
        FD_SET(Flow->Socket, &Write);
        FD_SET(Flow->Socket, &Failed);
        int Ready = select(0, NULL, &Write, &Failed, &Now);
        if (Ready == 0) {
            return TRUE;
        }
        Flow->Connecting = FALSE;
        Flow->Reply = Ready > 0 && FD_ISSET(Flow->Socket, &Write) ? RESPONSE : RESET;
    }

    if (Flow->TxSize) {
        int Count = send(Flow->Socket, (char *)Flow->Buffer + Flow->TxOffset,
                         (int)(Flow->TxSize - Flow->TxOffset), 0);
        if (Count < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            return TRUE;
        }
        if (Count <= 0) {
            Flow->Reply = RESET;
        } else {
            Flow->TxOffset += Count;
            Flow->Forwarded += Count;
            if (Flow->TxOffset < Flow->TxSize) {
                return TRUE;
            }
            if (!Flow->Reply) {
                Flow->Reply = CREDIT_UPDATE;
            }
        }
        Flow->TxSize = Flow->TxOffset = 0;
    }

    VSOCK_HEADER Header = {
        .SourceCid = HOST_CID, .TargetCid = GUEST_CID,
        .SourcePort = Flow->HostPort, .TargetPort = Flow->Port,
        .Type = STREAM_TYPE, .Operation = Flow->Reply,
        .Flags = Flow->Reply == SHUTDOWN ? 2 : 0,
        .BufferSize = sizeof(Flow->Buffer), .Forwarded = Flow->Forwarded,
    };
    if (Flow->Reply) {
        int Sent = SendPacket(Device, &Header, NULL);
        if (Sent > 0) {
            if (Flow->Reply == RESET) {
                CloseFlow(Flow);
            } else {
                Flow->AwaitingResponse = Flow->Reply == REQUEST;
                Flow->Reply = 0;
            }
        }
        return Sent >= 0;
    }

    UINT32 InFlight = Flow->Sent - Flow->PeerForwarded;
    GH_VIRTIO_QUEUE *Rx = &Device->Queues[0];
    if (Flow->AwaitingResponse || Flow->RecvClosed || !Rx->Ready || !Rx->Kicked) {
        return TRUE;
    }

    char Byte;
    int Count = recv(Flow->Socket, &Byte, 1, MSG_PEEK);
    if (Count <= 0) {
        if (Count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
            Flow->RecvClosed = TRUE;
            Flow->Reply = Count == 0 ? SHUTDOWN : RESET;
        }
        return TRUE;
    }
    if (InFlight >= Flow->PeerBuffer) {
        return TRUE;
    }

    GH_VIRTIO_CHAIN Chain;
    int Next = GhVirtioNext(Device, Rx, &Chain);
    if (Next <= 0) {
        return Next == 0;
    }
    UINT64 Capacity = GhVirtioLength(&Chain, TRUE);
    if (Capacity < sizeof(Header)) {
        return FALSE;
    }
    if (Capacity == sizeof(Header)) {
        return GhVirtioComplete(Device, Rx, Chain.Head, 0);
    }
    UINT32 Size = min(4096u, Flow->PeerBuffer - InFlight);
    Count = recv(Flow->Socket, (char *)Flow->Buffer,
                 (int)min((UINT64)Size, Capacity - sizeof(Header)), 0);
    if (Count <= 0) {
        Header.Operation = RESET;
        CloseFlow(Flow);
    } else {
        Header.Size = (UINT32)Count;
        Header.Operation = DATA;
        Flow->Sent += (UINT32)Count;
    }
    return GhVirtioCopy(Device, &Chain, TRUE, 0, &Header, sizeof(Header)) &&
           GhVirtioCopy(Device, &Chain, TRUE, sizeof(Header), Flow->Buffer, Header.Size) &&
           GhVirtioComplete(Device, Rx, Chain.Head, sizeof(Header) + Header.Size);
}

static void AcceptFlow(VSOCK *Vsock)
{
    if (Vsock->Pending == INVALID_SOCKET) {
        Vsock->Pending = accept(Vsock->Listener, NULL, NULL);
        if (Vsock->Pending == INVALID_SOCKET) {
            return;
        }
        u_long NonBlocking = 1;
        if (ioctlsocket(Vsock->Pending, FIONBIO, &NonBlocking)) {
            closesocket(Vsock->Pending);
            Vsock->Pending = INVALID_SOCKET;
            return;
        }
        Vsock->PendingBytes = 0;
    }
    int Count = recv(Vsock->Pending, (char *)&Vsock->PendingPort + Vsock->PendingBytes,
                     sizeof(Vsock->PendingPort) - Vsock->PendingBytes, 0);
    if (Count < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
        return;
    }
    if (Count > 0) {
        Vsock->PendingBytes += Count;
        if (Vsock->PendingBytes < sizeof(Vsock->PendingPort)) {
            return;
        }
        for (unsigned i = 0; Vsock->PendingPort && i < FLOW_LIMIT; i++) {
            VSOCK_FLOW *Flow = &Vsock->Flows[i];
            if (!Flow->Port) {
                Flow->Socket = Vsock->Pending;
                Flow->Port = Vsock->PendingPort;
                Flow->HostPort = ++Vsock->HostPort;
                Flow->Reply = REQUEST;
                Vsock->Pending = INVALID_SOCKET;
                return;
            }
        }
    }
    closesocket(Vsock->Pending);
    Vsock->Pending = INVALID_SOCKET;
}

static BOOLEAN PollVsock(GH_VIRTIO *Device)
{
    VSOCK *Vsock = Device->Backend;
    GH_VIRTIO_QUEUE *Tx = &Device->Queues[1];
    GH_VIRTIO_CHAIN Chain;
    BOOLEAN Blocked = FALSE;

    if (Vsock->Listener != INVALID_SOCKET) {
        AcceptFlow(Vsock);
    }
    for (unsigned i = 0; i < FLOW_LIMIT; i++) {
        VSOCK_FLOW *Flow = &Vsock->Flows[i];
        if (Flow->Port && !PollFlow(Device, Flow)) {
            return FALSE;
        }
        Blocked |= Flow->TxSize != 0 || Flow->Reply != 0;
    }
    if (Vsock->Rejected.Operation) {
        int Sent = SendPacket(Device, &Vsock->Rejected, NULL);
        if (Sent <= 0) {
            return Sent == 0;
        }
        Vsock->Rejected.Operation = 0;
    }
    if (Blocked) {
        return TRUE;
    }

    int Next = GhVirtioNext(Device, Tx, &Chain);
    return Next == 0 ||
           (Next > 0 && HandlePacket(Device, &Chain) &&
            GhVirtioComplete(Device, Tx, Chain.Head, 0));
}

BOOLEAN GhVsockOpen(GH_VIRTIO *Device, UINT16 Port, const char *Path)
{
    WSADATA Data;
    VSOCK *Vsock = calloc(1, sizeof(*Vsock));
    if (!Vsock || WSAStartup(MAKEWORD(2, 2), &Data)) {
        free(Vsock);
        return FALSE;
    }
    Vsock->Cid = GUEST_CID;
    Vsock->Port = Port;
    Vsock->Listener = Vsock->Pending = INVALID_SOCKET;
    Vsock->HostPort = 65535;
    Device->Backend = Vsock;
    if (Path) {
        Vsock->GuestAddress.sun_family = Vsock->HostAddress.sun_family = AF_UNIX;
        if (strlen(Path) + sizeof(".in") > sizeof(Vsock->GuestAddress.sun_path) ||
            strlen(Path) + sizeof(".out") > sizeof(Vsock->HostAddress.sun_path)) {
            return FALSE;
        }
        sprintf_s(Vsock->GuestAddress.sun_path, sizeof(Vsock->GuestAddress.sun_path), "%s.in", Path);
        sprintf_s(Vsock->HostAddress.sun_path, sizeof(Vsock->HostAddress.sun_path), "%s.out", Path);
        Vsock->Listener = socket(AF_UNIX, SOCK_STREAM, 0);
        u_long NonBlocking = 1;
        if (Vsock->Listener == INVALID_SOCKET ||
            ioctlsocket(Vsock->Listener, FIONBIO, &NonBlocking) ||
            bind(Vsock->Listener, (const struct sockaddr *)&Vsock->HostAddress,
                 sizeof(Vsock->HostAddress))) {
            return FALSE;
        }
        Vsock->Bound = TRUE;
        if (listen(Vsock->Listener, FLOW_LIMIT)) {
            return FALSE;
        }
    }
    Device->Id = 19;
    Device->QueueCount = 3;
    Device->Poll = PollVsock;
    Device->Reset = ResetVsock;
    Device->Config = &Vsock->Cid;
    Device->ConfigSize = sizeof(Vsock->Cid);
    return TRUE;
}

void GhVsockClose(GH_VIRTIO *Device)
{
    if (Device->Backend) {
        VSOCK *Vsock = Device->Backend;
        ResetVsock(Device);
        if (Vsock->Pending != INVALID_SOCKET) {
            closesocket(Vsock->Pending);
        }
        if (Vsock->Listener != INVALID_SOCKET) {
            closesocket(Vsock->Listener);
        }
        if (Vsock->Bound) {
            DeleteFileA(Vsock->HostAddress.sun_path);
        }
        free(Vsock);
        WSACleanup();
    }
}
