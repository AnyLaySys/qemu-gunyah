/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <stdlib.h>
#include <stdio.h>

#include "virtio.h"
#include "display.h"
#include "virgl-d3d11.h"
#include "edid.h"

enum {
    GET_DISPLAY_INFO = 0x100, CREATE_2D, UNREF, SET_SCANOUT, FLUSH,
    TRANSFER, ATTACH, DETACH, GET_CAPSET_INFO, GET_CAPSET,
    GET_EDID,
    CONTEXT_CREATE = 0x200, CONTEXT_DESTROY, CONTEXT_ATTACH, CONTEXT_DETACH,
    CREATE_3D, TRANSFER_3D_TO_HOST, TRANSFER_3D_FROM_HOST, SUBMIT_3D,
    OK = 0x1100, OK_DISPLAY_INFO, OK_CAPSET_INFO, OK_CAPSET, OK_EDID,
    OUT_OF_MEMORY = 0x1201, BAD_SCANOUT, BAD_RESOURCE,
    BAD_PARAMETER = 0x1205,
    DISPLAY_WIDTH = 1920, DISPLAY_HEIGHT = 1080,
    MAX_WIDTH = DISPLAY_WIDTH, MAX_HEIGHT = 1200, MAX_RESOURCES = 2048,
    MAX_ENTRIES = 8192
};

typedef struct {
    UINT32 Type, Flags;
    UINT64 Fence;
    UINT32 Context, Ring;
} GPU_HEADER;

typedef struct { UINT32 X, Y, Width, Height; } GPU_RECT;
typedef struct { UINT64 Address; UINT32 Length, Padding; } GPU_ENTRY;

typedef struct {
    UINT32 Id, Width, Height, Format, Count, LastLevel;
    GPU_ENTRY *Entries;
    UINT32 *Pixels;
    GH_VIRGL_RESOURCE *Resource;
} GPU_RESOURCE;

typedef struct {
    GH_DISPLAY *Display;
    GH_VIRGL *Virgl;
    GPU_RESOURCE Resources[MAX_RESOURCES], *Scanout;
    GPU_RECT View;
    UINT32 Config[4];
    UINT32 ScanoutBlob, BlobOffset, BlobPitch;
    UINT8 Edid[128];
} GPU;

typedef struct {
    UINT32 MaxVersion, Sampler[16], Render[16], DepthStencil[16], Vertex[16];
    UINT32 Flags, GlslLevel, TextureLayers, StreamoutBuffers, DualSourceTargets;
    UINT32 RenderTargets, Samples, Primitives, TextureBufferSize, UniformBlocks;
    UINT32 Viewports, TextureGatherComponents;
} VIRGL_CAPS_V1;

static const VIRGL_CAPS_V1 VirglCaps = {
    .MaxVersion = 1,
    .Sampler = {6 | (1u << 16) | (1u << 18) | (1u << 19) | (1u << 21), 0, 1 << 3, 0, 1 << 6},
    .Render = {6, 0, 1 << 3, 0, 1 << 6},
    .DepthStencil = {(1u << 16) | (1u << 18) | (1u << 19) | (1u << 21)},
    .Vertex = {0xf0000000u, 1u << (61 - 32), 1u << (67 - 64)},
    .GlslLevel = 130, .RenderTargets = 1,
    .Primitives = (1 << 4) | (1 << 5), .UniformBlocks = 1, .Viewports = 1
};

static BOOLEAN Contains(const GPU_RESOURCE *Res, const GPU_RECT *Rect)
{
    return Rect->Width && Rect->Height && Rect->X < Res->Width &&
           Rect->Y < Res->Height && Rect->Width <= Res->Width - Rect->X &&
           Rect->Height <= Res->Height - Rect->Y;
}

static void SetScanout(GPU *Gpu, GPU_RESOURCE *Res, GPU_RECT View)
{
    Gpu->Scanout = Res;
    Gpu->ScanoutBlob = 0;
    Gpu->View = View;
    ID3D11Resource *Image = Res ? GhVirglImage(Res->Resource) : NULL;
    if (Image) {
        GhDisplayImage(Gpu->Display, Image, View.X, View.Y, View.Width, View.Height);
        return;
    }
    GhDisplayFrame(Gpu->Display,
                   Res ? Res->Pixels + View.Y * Res->Width + View.X : NULL,
                   Res ? Res->Width * sizeof(UINT32) : 0,
                   Res ? View.Width : 0, Res ? View.Height : 0);
}

static BOOLEAN CopyBacking(GH_VIRTIO *Device, const GPU_RESOURCE *Res, UINT64 Offset,
                           void *Buffer, UINT32 Bytes, BOOLEAN ToGuest)
{
    BYTE *Out = Buffer;
    for (UINT32 i = 0; i < Res->Count && Bytes; i++) {
        const GPU_ENTRY *Entry = &Res->Entries[i];
        if (Offset >= Entry->Length) {
            Offset -= Entry->Length;
            continue;
        }
        UINT32 Part = min(Bytes, Entry->Length - (UINT32)Offset);
        if (!Device->Copy(Entry->Address + Offset, Out, Part, ToGuest)) return FALSE;
        Offset = 0;
        Bytes -= Part;
        Out += Part;
    }
    return Bytes == 0;
}

static BOOLEAN Transfer(GH_VIRTIO *Device, GPU_RESOURCE *Res,
                        const GPU_RECT *Rect, UINT64 Offset)
{
    UINT32 Rows = Rect->Width == Res->Width ? Rect->Height : 1;
    for (UINT32 y = 0; y < Rect->Height; y += Rows) {
        UINT64 Source = Offset + (UINT64)y * Res->Width * 4;
        UINT32 Pixels = Rect->Width * Rows;
        UINT32 *Pixel = Res->Pixels + (Rect->Y + y) * Res->Width + Rect->X;
        if (!CopyBacking(Device, Res, Source, Pixel, Pixels * 4, FALSE)) return FALSE;
        if (Res->Format <= 2) {
            continue;
        }
        for (UINT32 x = 0; x < Pixels; x++) {
            UINT32 Value = Pixel[x];
            switch (Res->Format) {
            case 3: case 4: Pixel[x] = _byteswap_ulong(Value); break;
            case 67: case 134:
                Pixel[x] = (Value & 0xff00) | ((Value & 0xff) << 16) |
                           ((Value >> 16) & 0xff);
                break;
            case 68: case 121: Pixel[x] = Value >> 8; break;
            }
        }
    }
    return TRUE;
}

static UINT32 Attach(GH_VIRTIO *Device, GH_VIRTIO_CHAIN *Chain,
                     GPU_RESOURCE *Res, UINT32 Count)
{
    if (Res->Entries || !Count || Count > MAX_ENTRIES) {
        return BAD_PARAMETER;
    }
    UINT32 Size = Count * sizeof(GPU_ENTRY);
    GPU_ENTRY *Entries = malloc(Size);
    if (!Entries) {
        return OUT_OF_MEMORY;
    }
    UINT32 Status = BAD_PARAMETER;
    if (GhVirtioCopy(Device, Chain, FALSE, sizeof(GPU_HEADER) + 8, Entries, Size)) {
        UINT64 Total = 0;
        Status = OK;
        for (UINT32 i = 0; i < Count; i++) {
            const GPU_ENTRY *Entry = &Entries[i];
            Total += Entry->Length;
            if (!Entry->Length || Entry->Address > UINT64_MAX - Entry->Length ||
                Total > (UINT64)MAX_ENTRIES * 65536) {
                Status = BAD_PARAMETER;
                break;
            }
            GPU_ENTRY *Previous = Res->Count ? &Entries[Res->Count - 1] : NULL;
            if (Previous && Previous->Address + Previous->Length == Entry->Address) {
                Previous->Length += Entry->Length;
            } else {
                Entries[Res->Count++] = *Entry;
            }
        }
    }
    if (Status == OK) {
        Res->Entries = Entries;
    } else {
        Res->Count = 0;
        free(Entries);
    }
    return Status;
}

typedef struct {
    UINT32 X, Y, Z, Width, Height, Depth;
    UINT64 Offset;
    UINT32 Id, Level, Pitch, LayerPitch;
} TRANSFER_3D;

static BOOLEAN Transfer3d(GH_VIRTIO *Device, GPU_RESOURCE *Res, const TRANSFER_3D *Request,
                          BOOLEAN ToHost)
{
    GPU *Gpu = Device->Backend;
    const UINT32 Unit = Res->Height ? 4 : 1;
    if (!Res->Resource || Request->Z || Request->Depth != 1 || Request->Level > Res->LastLevel)
        return FALSE;
    const UINT32 Columns = max(1u, Res->Width >> Request->Level);
    const UINT32 Rows = max(1u, Res->Height >> Request->Level);
    if (!Request->Width || !Request->Height || Request->X >= Columns || Request->Y >= Rows ||
        Request->Width > Columns - Request->X || Request->Height > Rows - Request->Y)
        return FALSE;
    const UINT32 RowBytes = Request->Width * Unit;
    const UINT32 Pitch = Request->Pitch ? Request->Pitch : Columns * Unit;
    if (Pitch < RowBytes || Request->Offset > (UINT64)MAX_ENTRIES * 65536 ||
        Pitch > (UINT64)MAX_ENTRIES * 65536) return FALSE;
    BYTE *Data = malloc((size_t)RowBytes * Request->Height);
    if (!Data) return FALSE;
    BOOLEAN Success = ToHost || GhVirglTransfer(Gpu->Virgl, Res->Resource, Request->Level, Request->X, Request->Y,
                            Request->Width, Request->Height, Data, RowBytes, FALSE);
    for (UINT32 y = 0; y < Request->Height && Success; y++) {
        Success = CopyBacking(Device, Res, Request->Offset + (UINT64)y * Pitch,
                              Data + (size_t)y * RowBytes, RowBytes, !ToHost);
    }
    if (Success && ToHost) {
        Success = GhVirglTransfer(Gpu->Virgl, Res->Resource, Request->Level, Request->X, Request->Y,
                                  Request->Width, Request->Height, Data, RowBytes, TRUE);
    }
    free(Data);
    return Success;
}

static UINT32 Command(GH_VIRTIO *Device, GH_VIRTIO_CHAIN *Chain, const GPU_HEADER *Header)
{
    const UINT32 Type = Header->Type;
    GPU *Gpu = Device->Backend;
    union {
        UINT32 Words[18];
        TRANSFER_3D Transfer3d;
        struct { GPU_RECT Rect; UINT64 Offset; UINT32 Id, Padding; } Transfer;
    } Data = {0};
    UINT32 Size, IdIndex;
    if (Type >= CONTEXT_CREATE && Type <= SUBMIT_3D && !Gpu->Virgl) return BAD_PARAMETER;
    switch (Type) {
    case CONTEXT_CREATE: Size = 72; IdIndex = 0; break;
    case CONTEXT_DESTROY: Size = 0; IdIndex = 0; break;
    case CONTEXT_ATTACH: case CONTEXT_DETACH: Size = 8; IdIndex = 0; break;
    case CREATE_3D: Size = 48; IdIndex = 0; break;
    case TRANSFER_3D_TO_HOST: case TRANSFER_3D_FROM_HOST: Size = sizeof(TRANSFER_3D); IdIndex = 8; break;
    case SUBMIT_3D: Size = 8; IdIndex = 0; break;
    case CREATE_2D: Size = 16; IdIndex = 0; break;
    case UNREF: case ATTACH: case DETACH: Size = 8; IdIndex = 0; break;
    case SET_SCANOUT: Size = 24; IdIndex = 5; break;
    case FLUSH: Size = 24; IdIndex = 4; break;
    case TRANSFER: Size = 32; IdIndex = 6; break;
    default: return BAD_PARAMETER;
    }

    if (!GhVirtioCopy(Device, Chain, FALSE, sizeof(GPU_HEADER), &Data, Size)) {
        return BAD_PARAMETER;
    }
    if (Type == CONTEXT_CREATE || Type == CONTEXT_DESTROY) {
        return Data.Words[0] <= 64 && Data.Words[1] <= 1 &&
               GhVirglContext(Gpu->Virgl, Header->Context, Type == CONTEXT_CREATE) ? OK : BAD_PARAMETER;
    }
    if (Type == SUBMIT_3D) {
        UINT32 Bytes = Data.Words[0];
        if (!Bytes || Bytes % 4 || Bytes > 1048576) return BAD_PARAMETER;
        UINT32 *Words = malloc(Bytes);
        if (!Words) return OUT_OF_MEMORY;
        BOOLEAN Success = GhVirtioCopy(Device, Chain, FALSE, sizeof(*Header) + Size, Words, Bytes) &&
                          GhVirglSubmit(Gpu->Virgl, Header->Context, Words, Bytes / 4);
        free(Words);
        return Success ? OK : BAD_PARAMETER;
    }
    UINT32 Id = Data.Words[IdIndex];
    GPU_RESOURCE *Res = NULL, *Free = NULL;
    for (unsigned i = 0; i < MAX_RESOURCES; i++) {
        GPU_RESOURCE *Item = &Gpu->Resources[i];
        if (!Item->Id) {
            Free = Item;
        } else if (Item->Id == Id) {
            Res = Item;
            break;
        }
    }
    if (Type == CREATE_3D) {
        UINT32 Target = Data.Words[1], Format = Data.Words[2];
        UINT32 Width = Data.Words[4], Height = Data.Words[5];
        if (getenv("GH_GRAPHICS_DEBUG"))
            fprintf(stderr, "VirGL resource %u target=%u format=%u size=%ux%u depth=%u array=%u level=%u samples=%u flags=%#x\n",
                    Id, Target, Format, Width, Height, Data.Words[6], Data.Words[7], Data.Words[8], Data.Words[9], Data.Words[10]);
        UINT32 LastLevel = Data.Words[8];
        if (!Id || Res || !Width || !Height || Data.Words[6] != 1 ||
            Data.Words[7] != 1 || Data.Words[9] > 1 || LastLevel >= 14 ||
            (LastLevel && (!Target || !(max(Width, Height) >> LastLevel))) ||
            (Target ? Width > 8192 || Height > 8192 : Width > 16777216 || Height != 1))
            return BAD_PARAMETER;
        if (!Free) return OUT_OF_MEMORY;
        Free->Resource = GhVirglResource(Gpu->Virgl, Target, Format, Width, Height, LastLevel);
        if (!Free->Resource) return BAD_PARAMETER;
        Free->Width = Width;
        Free->Height = Target ? Height : 0;
        Free->Format = Format;
        Free->LastLevel = LastLevel;
        Free->Id = Id;
        return OK;
    }
    if (Type == CREATE_2D) {
        UINT32 Format = Data.Words[1], Width = Data.Words[2], Height = Data.Words[3];
        if (!Id || Res || !Width || !Height || Width > MAX_WIDTH ||
            Height > MAX_HEIGHT ||
            !((Format >= 1 && Format <= 4) || Format == 67 || Format == 68 ||
              Format == 121 || Format == 134)) {
            return BAD_PARAMETER;
        }
        if (!Free || !(Free->Pixels = calloc(Width * Height, 4))) {
            return OUT_OF_MEMORY;
        }
        Free->Id = Id;
        Free->Width = Width;
        Free->Height = Height;
        Free->Format = Format;
        return OK;
    }
    if (Type == SET_SCANOUT) {
        if (Data.Words[4]) {
            return BAD_SCANOUT;
        }
        if (!Id || (Res && (Res->Pixels || GhVirglImage(Res->Resource)) && Contains(Res, &Data.Transfer.Rect))) {
            SetScanout(Gpu, Res, Data.Transfer.Rect);
            return OK;
        }
    }
    if (!Res) {
        return Type == CONTEXT_DETACH ? OK : BAD_RESOURCE;
    }

    switch (Type) {
    case CONTEXT_ATTACH: case CONTEXT_DETACH:
        return !Res->Resource || GhVirglAttach(Gpu->Virgl, Header->Context, Id,
                Type == CONTEXT_ATTACH ? Res->Resource : NULL) ? OK : BAD_PARAMETER;
    case TRANSFER_3D_TO_HOST: case TRANSFER_3D_FROM_HOST:
        return Transfer3d(Device, Res, &Data.Transfer3d, Type == TRANSFER_3D_TO_HOST) ? OK : BAD_PARAMETER;
    case UNREF:
        if (Gpu->Scanout == Res) {
            SetScanout(Gpu, NULL, (GPU_RECT){0});
        }
        GhVirglRelease(Gpu->Virgl, Res->Resource);
        free(Res->Entries);
        free(Res->Pixels);
        *Res = (GPU_RESOURCE){0};
        return OK;
    case ATTACH:
        return Attach(Device, Chain, Res, Data.Words[1]);
    case DETACH:
        free(Res->Entries);
        Res->Entries = NULL;
        Res->Count = 0;
        return OK;
    case TRANSFER:
        if (Res->Pixels && Contains(Res, &Data.Transfer.Rect) &&
            Data.Transfer.Offset < (UINT64)MAX_ENTRIES * 65536 &&
            Transfer(Device, Res, &Data.Transfer.Rect, Data.Transfer.Offset)) {
            return OK;
        }
        break;
    case FLUSH:
        if (Contains(Res, &Data.Transfer.Rect)) {
            if (Gpu->Scanout == Res) {
                SetScanout(Gpu, Res, Gpu->View);
            }
            return OK;
        }
        break;
    }
    return BAD_PARAMETER;
}

#include "venus.inc"

static BOOLEAN PollGpu(GH_VIRTIO *Device)
{
    if (!VenusFencesPoll(Device)) return FALSE;
    for (unsigned i = 0; i < Device->QueueCount; i++) {
        GH_VIRTIO_QUEUE *Queue = &Device->Queues[i];
        GH_VIRTIO_CHAIN Chain;
        int Next;
        while ((Next = GhVirtioNext(Device, Queue, &Chain)) > 0) {
            UINT32 Bytes = 0;
            GPU_HEADER Header;
            if (i == 0 && GhVirtioCopy(Device, &Chain, FALSE, 0, &Header, sizeof(Header))) {
                struct {
                    GPU_HEADER Header;
                    union {
                        UINT8 Data[1000];
                        struct { GPU_RECT Rect; UINT32 Enabled, Flags; } Mode[16];
                        struct { UINT32 Id, Version, Size, Padding; } CapsInfo;
                        VIRGL_CAPS_V1 Caps;
                        struct { UINT32 Size, Padding; UINT8 Data[1024]; } Edid;
                    };
                } Reply = {0};

                Bytes = sizeof(Header);
                GPU *Gpu = Device->Backend;
                Reply.Header.Type = VenusCommand(Device, &Chain, Header.Type, Header.Context, Reply.Data, &Bytes);
                if (!Reply.Header.Type) {
                    if (Header.Type == GET_EDID) {
                        UINT32 Scanout;
                        Reply.Header.Type = BAD_SCANOUT;
                        if (GhVirtioCopy(Device, &Chain, FALSE, sizeof(Header), &Scanout, sizeof(Scanout)) && !Scanout) {
                            Reply.Header.Type = OK_EDID;
                            Reply.Edid.Size = sizeof(Gpu->Edid);
                            memcpy(Reply.Edid.Data, Gpu->Edid, sizeof(Gpu->Edid));
                            Bytes += sizeof(Reply.Edid);
                        }
                    } else if (Gpu->Virgl && (Header.Type == GET_CAPSET_INFO || Header.Type == GET_CAPSET)) {
                        UINT32 Args[2];
                        Reply.Header.Type = BAD_PARAMETER;
                        if (GhVirtioCopy(Device, &Chain, FALSE, sizeof(Header), Args, sizeof(Args))) {
                            if (Header.Type == GET_CAPSET_INFO && !Args[0]) {
                                Reply.Header.Type = OK_CAPSET_INFO;
                                Reply.CapsInfo.Id = 1;
                                Reply.CapsInfo.Version = 1;
                                Reply.CapsInfo.Size = sizeof(VirglCaps);
                                Bytes += sizeof(Reply.CapsInfo);
                            } else if (Header.Type == GET_CAPSET && Args[0] == 1 && Args[1] <= 1) {
                                Reply.Header.Type = OK_CAPSET;
                                Reply.Caps = VirglCaps;
                                Bytes += sizeof(Reply.Caps);
                            }
                        }
                    } else {
                        Reply.Header.Type = Header.Type == GET_DISPLAY_INFO ? OK_DISPLAY_INFO :
                                            Command(Device, &Chain, &Header);
                    }
                }
                if (Header.Type == SUBMIT_3D && !VenusContext(Header.Context) && Reply.Header.Type == OK && (Header.Flags & 1) &&
                    !GhVirglFence(Gpu->Virgl)) Reply.Header.Type = BAD_PARAMETER;
                Reply.Header.Flags = Header.Flags & 3;
                Reply.Header.Context = Header.Context;
                Reply.Header.Ring = Header.Ring;
                Reply.Header.Fence = Header.Fence;
                if (Header.Type == GET_DISPLAY_INFO) {
                    Reply.Mode[0].Rect = (GPU_RECT){0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT};
                    Reply.Mode[0].Enabled = 1;
                    Bytes += sizeof(Reply.Mode);
                }
                if (GhVirtioLength(&Chain, TRUE) < Bytes) {
                    Bytes = 0;
                } else if (!GhVirtioCopy(Device, &Chain, TRUE, 0, &Reply, Bytes)) {
                    return FALSE;
                } else if (Header.Type == SUBMIT_3D && VenusContext(Header.Context) &&
                           Reply.Header.Type == OK && (Header.Flags & 3) == 3 && Header.Ring) {
                    if (!VenusFencePush(Chain.Head, Bytes, Header)) return FALSE;
                    continue;
                }
            }
            if (!GhVirtioComplete(Device, Queue, Chain.Head, Bytes)) {
                return FALSE;
            }
        }
        if (Next < 0) {
            return FALSE;
        }
    }
    return VenusFencesPoll(Device);
}

static void ResetGpu(GH_VIRTIO *Device)
{
    GPU *Gpu = Device->Backend;
    SetScanout(Gpu, NULL, (GPU_RECT){0});
    VenusReset();
    GhVirglReset(Gpu->Virgl);
    for (unsigned i = 0; i < MAX_RESOURCES; i++) {
        GhVirglRelease(Gpu->Virgl, Gpu->Resources[i].Resource);
        free(Gpu->Resources[i].Entries);
        free(Gpu->Resources[i].Pixels);
        Gpu->Resources[i] = (GPU_RESOURCE){0};
    }
}

BOOLEAN GhGpuOpen(GH_VIRTIO *Device, GH_DISPLAY *Display, BOOLEAN Virgl)
{
    GPU *Gpu = calloc(1, sizeof(*Gpu));
    if (!Gpu) {
        return FALSE;
    }
    Gpu->Display = Display;
    UINT32 Refresh = GhDisplayRefreshRate(Display);
    GhEdid1080p(Gpu->Edid, Refresh);
    Device->Features = 1u << 1;
    fprintf(stderr, "Guest display preferred mode: %ux%u at %u Hz\n",
            DISPLAY_WIDTH, DISPLAY_HEIGHT, Refresh);
    if (Virgl) {
        Gpu->Virgl = GhVirglOpen(GhDisplayD3d(Display));
        if (!Gpu->Virgl) {
            free(Gpu);
            return FALSE;
        }
        Device->Features |= 1;
        Gpu->Config[3] = 1;
        if (VenusOpen()) {
            Device->Features |= (1u << 3) | (1u << 4);
            Gpu->Config[3]++;
        }
    }
    Gpu->Config[2] = 1;
    Device->Backend = Gpu;
    Device->Id = 16;
    Device->QueueCount = 2;
    Device->Config = Gpu->Config;
    Device->ConfigSize = sizeof(Gpu->Config);
    Device->Poll = PollGpu;
    Device->Reset = ResetGpu;
    return TRUE;
}

void GhGpuClose(GH_VIRTIO *Device)
{
    if (Device->Backend) {
        ResetGpu(Device);
        GhVirglClose(((GPU *)Device->Backend)->Virgl);
        VenusClose();
        free(Device->Backend);
        Device->Backend = NULL;
    }
}
