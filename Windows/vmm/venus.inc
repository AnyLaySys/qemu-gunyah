/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdbool.h>
#include <stdio.h>
#include "gh_abi.h"

typedef struct {
    void (*Log)(int, const char *, void *);
    void (*Fence)(UINT32, UINT32, UINT64);
} VENUS_CALLBACKS;

static struct {
    HMODULE Dll;
    bool (*Init)(UINT32, const VENUS_CALLBACKS *);
    void (*Fini)(void);
    size_t (*Caps)(void *, UINT32);
    bool (*Create)(UINT32, UINT32, UINT32, const char *);
    void (*Destroy)(UINT32);
    void (*DestroyBlob)(UINT32, UINT32);
    bool (*Submit)(UINT32, void *, UINT32);
    bool (*SubmitFence)(UINT32, UINT32, UINT64, UINT64);
    bool (*MapShared)(UINT32, UINT32, UINT32, void *);

} Venus;

typedef struct VENUS_BLOB {
    struct VENUS_BLOB *Next;
    UINT32 Context, Resource, Size;
    UINT64 Offset;
    BOOLEAN Mapped;
} VENUS_BLOB;

typedef struct VENUS_ATTACHMENT {
    struct VENUS_ATTACHMENT *Next;
    UINT32 Context, Resource;
} VENUS_ATTACHMENT;

static VENUS_BLOB *Blobs;
static VENUS_ATTACHMENT *Attachments;
static UINT32 VenusContexts[128];

static BOOLEAN VenusContext(UINT32 Context)
{
    for (unsigned i = 0; Context && i < ARRAYSIZE(VenusContexts); i++)
        if (VenusContexts[i] == Context) return TRUE;
    return FALSE;
}
static SRWLOCK FenceLock = SRWLOCK_INIT;
static struct {
    GPU_HEADER Header;
    UINT32 Bytes;
    UINT16 Head;
    BOOLEAN Active, Done;
} Fences[VIRTIO_QUEUE_MAX];

extern UINT8 *GhGpuAperture;
static UINT32 *VenusSubmitBuf;
static UINT32 VenusSubmitCap;

static void VenusLog(int Level, const char *Message, void *Data)
{
    if (Message && strstr(Message, "importing aperture allocation")) {
        return;
    }
    fprintf(stderr, "Venus %d: %s\n", Level, Message);
}

static void VenusFence(UINT32 Context, UINT32 Ring, UINT64 Fence)
{
    BOOLEAN Woke = FALSE;
    AcquireSRWLockExclusive(&FenceLock);
    for (unsigned i = 0; i < ARRAYSIZE(Fences); i++) {
        const GPU_HEADER *Header = &Fences[i].Header;
        if (Fences[i].Active && Header->Context == Context &&
            Header->Ring == Ring && Header->Fence <= Fence) {
            Fences[i].Done = TRUE;
            Woke = TRUE;
        }
    }
    ReleaseSRWLockExclusive(&FenceLock);
    if (Woke) {
        GhIoWake();
    }
}

static BOOLEAN VenusFencePush(UINT16 Head, UINT32 Bytes, GPU_HEADER Header)
{
    if (Head >= ARRAYSIZE(Fences) || Fences[Head].Active) return FALSE;
    AcquireSRWLockExclusive(&FenceLock);
    Fences[Head].Header = Header;
    Fences[Head].Bytes = Bytes;
    Fences[Head].Head = Head;
    Fences[Head].Done = FALSE;
    Fences[Head].Active = TRUE;
    ReleaseSRWLockExclusive(&FenceLock);
    if (Venus.SubmitFence(Header.Context, 0, Header.Ring, Header.Fence)) return TRUE;
    AcquireSRWLockExclusive(&FenceLock);
    memset(&Fences[Head], 0, sizeof(Fences[Head]));
    ReleaseSRWLockExclusive(&FenceLock);
    return FALSE;
}

static BOOLEAN VenusFencesPoll(GH_VIRTIO *Device)
{
    BOOLEAN Ok = TRUE;
    AcquireSRWLockExclusive(&FenceLock);
    for (unsigned i = 0; i < ARRAYSIZE(Fences) && Ok; i++) {
        if (Fences[i].Done) {
            Ok = GhVirtioComplete(Device, &Device->Queues[0], Fences[i].Head, Fences[i].Bytes);
            memset(&Fences[i], 0, sizeof(Fences[i]));
        }
    }
    ReleaseSRWLockExclusive(&FenceLock);
    return Ok;
}

static BOOLEAN VenusOpen(void)
{
    static const VENUS_CALLBACKS Callbacks = {VenusLog, VenusFence};
    Venus.Dll = LoadLibraryExW(L"libgh-venus.dll", NULL,
                              LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!Venus.Dll) return FALSE;
#define FN(field, name) if (!(Venus.field = (void *)GetProcAddress(Venus.Dll, name))) goto fail
    FN(Init, "vkr_renderer_init");
    FN(Fini, "vkr_renderer_fini");
    FN(Caps, "vkr_get_capset");
    FN(Create, "vkr_renderer_create_context");
    FN(Destroy, "vkr_renderer_destroy_context");
    FN(DestroyBlob, "vkr_renderer_destroy_resource");
    FN(Submit, "vkr_renderer_submit_cmd");
    FN(SubmitFence, "vkr_renderer_submit_fence");
    FN(MapShared, "gh_venus_map_shared_blob");
#undef FN
    if (Venus.Init(3, &Callbacks) && Venus.Caps(NULL, 1 << 14) <= 1000) return TRUE;
fail:
    FreeLibrary(Venus.Dll);
    Venus.Dll = NULL;
    return FALSE;
}

static void VenusDropBlob(VENUS_BLOB **Slot)
{
    VENUS_BLOB *Blob = *Slot;
    *Slot = Blob->Next;
    for (VENUS_ATTACHMENT **Entry = &Attachments; *Entry;) {
        VENUS_ATTACHMENT *Attachment = *Entry;
        if (Attachment->Resource != Blob->Resource) {
            Entry = &Attachment->Next;
            continue;
        }
        *Entry = Attachment->Next;
        Venus.DestroyBlob(Attachment->Context, Attachment->Resource);
        free(Attachment);
    }
    if (Blob->Mapped && Blob->Context) Venus.DestroyBlob(Blob->Context, Blob->Resource);
    free(Blob);
}

static void VenusReset(void)
{
    if (Venus.Dll) {
        static const VENUS_CALLBACKS Callbacks = {VenusLog, VenusFence};
        Venus.Fini();
        Venus.Init(3, &Callbacks);
        while (Blobs) {
            VENUS_BLOB *Blob = Blobs;
            Blobs = Blob->Next;
            free(Blob);
        }
        while (Attachments) {
            VENUS_ATTACHMENT *Attachment = Attachments;
            Attachments = Attachment->Next;
            free(Attachment);
        }
        memset(Fences, 0, sizeof(Fences));
        memset(VenusContexts, 0, sizeof(VenusContexts));
    }
}

static void VenusClose(void)
{
    free(VenusSubmitBuf);
    VenusSubmitBuf = NULL;
    VenusSubmitCap = 0;
    if (Venus.Dll) {
        Venus.Fini();
        FreeLibrary(Venus.Dll);
        Venus.Dll = NULL;
    }
}

static UINT32 VenusCommand(GH_VIRTIO *Device, GH_VIRTIO_CHAIN *Chain, UINT32 Type,
                           UINT32 Context, void *Reply, UINT32 *Bytes)
{
    union {
        UINT32 W[20];
        UINT64 Q[10];
        char C[80];
        struct {
            GPU_RECT Rect;
            UINT32 Scanout, Resource, Width, Height, Format, Padding;
            UINT32 Pitch[4], Offset[4];
        } Frame;
    } Args = {0};
    UINT32 Size;
    GPU *Gpu = Device->Backend;
    const UINT32 Ok = 0x1100, Bad = 0x1205;
    if (!Venus.Dll) return 0;
    switch (Type) {
    case 0x108: case 0x109: case 0x207: case 0x102: Size = 8; break;
    case 0x200: Size = 72; break;
    case 0x10c: Size = 32; break;
    case 0x10d: Size = sizeof(Args.Frame); break;
    case FLUSH: Size = 24; break;
    case 0x208: Size = 16; break;
    case 0x209: case 0x202: case 0x203: Size = 8; break;
    case 0x201: Size = 0; break;
    default: return 0;
    }
    if (!GhVirtioCopy(Device, Chain, FALSE, 24, &Args, Size)) return Bad;

    switch (Type) {
    case 0x108: {
        if (Args.W[0] != 1) return 0;
        UINT32 Info[4] = {4, 0, (UINT32)Venus.Caps(NULL, 1 << 14), 0};
        memcpy(Reply, Info, sizeof(Info));
        *Bytes += sizeof(Info);
        return 0x1102;
    }
    case 0x109:
        if (Args.W[0] != 4) return 0;
        if (Args.W[1]) return Bad;
        *Bytes += (UINT32)Venus.Caps(Reply, 1 << 14);
        return 0x1103;
    case 0x200:
        if (Args.W[1] != 4) return 0;
        if (!Context || Args.W[0] > 64 || VenusContext(Context)) return Bad;
        for (unsigned i = 0; i < ARRAYSIZE(VenusContexts); i++) {
            if (VenusContexts[i]) continue;
            if (!Venus.Create(Context, 4, Args.W[0], Args.C + 8)) return Bad;
            VenusContexts[i] = Context;
            return Ok;
        }
        return OUT_OF_MEMORY;
    case 0x201:
        if (!VenusContext(Context)) return 0;
        Venus.Destroy(Context);
        for (VENUS_ATTACHMENT **Slot = &Attachments; *Slot;) {
            VENUS_ATTACHMENT *Attachment = *Slot;
            if (Attachment->Context != Context) {
                Slot = &Attachment->Next;
                continue;
            }
            *Slot = Attachment->Next;
            free(Attachment);
        }
        for (unsigned i = 0; i < ARRAYSIZE(VenusContexts); i++)
            if (VenusContexts[i] == Context) VenusContexts[i] = 0;
        for (VENUS_BLOB *Blob = Blobs; Blob; Blob = Blob->Next) {
            if (Blob->Context == Context) Blob->Context = 0;
        }
        return Ok;
    case 0x10c: {
        if (!VenusContext(Context)) {
            fprintf(stderr, "Venus 0x10c non-venus ctx=%u res=%u mem=%u flags=%#x size=%llu\n",
                    Context, Args.W[0], Args.W[1], Args.W[2], (unsigned long long)Args.Q[3]);
            return Bad;
        }
        if (!Context || !Args.W[0] || Args.W[1] != 2 ||
            !(Args.W[2] & 1) || (Args.W[2] & ~7) || Args.W[3] ||
            !Args.Q[3] || Args.Q[3] > GH_GPU_SIZE || Args.Q[3] % 4096) {
            fprintf(stderr, "Venus 0x10c rejected ctx=%u res=%u mem=%u flags=%#x nr=%u size=%llu\n",
                    Context, Args.W[0], Args.W[1], Args.W[2], Args.W[3], (unsigned long long)Args.Q[3]);
            return Bad;
        }
        for (VENUS_BLOB *Blob = Blobs; Blob; Blob = Blob->Next) {
            if (Blob->Resource == Args.W[0]) {
                fprintf(stderr, "Venus 0x10c duplicate res=%u\n", Args.W[0]);
                return Bad;
            }
        }
        VENUS_BLOB *Blob = malloc(sizeof(*Blob));
        if (!Blob) return 0x1201;
        *Blob = (VENUS_BLOB){.Next = Blobs, .Context = Context,
            .Resource = Args.W[0], .Size = (UINT32)Args.Q[3]};
        Blobs = Blob;
        return Ok;
    }
    case 0x10d:
        if (Args.Frame.Scanout) return BAD_SCANOUT;
        if (!Args.Frame.Resource) {
            SetScanout(Gpu, NULL, (GPU_RECT){0});
            return Ok;
        }
        for (const VENUS_BLOB *Blob = Blobs; Blob; Blob = Blob->Next) {
            if (Blob->Resource != Args.Frame.Resource) continue;
            const GPU_RECT View = Args.Frame.Rect;
            const UINT32 Width = Args.Frame.Width, Height = Args.Frame.Height;
            const UINT32 Pitch = Args.Frame.Pitch[0], Offset = Args.Frame.Offset[0];
            if (!Blob->Mapped || !Width || Width > MAX_WIDTH || !Height || Height > MAX_HEIGHT ||
                !View.Width || !View.Height || View.X >= Width || View.Y >= Height ||
                View.Width > Width - View.X || View.Height > Height - View.Y ||
                Pitch < Width * 4 || (Pitch | Offset) % 4 ||
                (Args.Frame.Format != 1 && Args.Frame.Format != 2) ||
                Offset + (UINT64)Pitch * (Height - 1) + Width * 4 > Blob->Size) {
                fprintf(stderr, "Venus 0x10d rejected res=%u mapped=%u %ux%u view=%u,%u+%ux%u fmt=%u pitch=%u off=%u size=%u\n",
                        Blob->Resource, Blob->Mapped, Width, Height, View.X, View.Y, View.Width, View.Height,
                        Args.Frame.Format, Pitch, Offset, Blob->Size);
                return Bad;
            }
            Gpu->Scanout = NULL;
            Gpu->ScanoutBlob = Blob->Resource;
            Gpu->BlobOffset = Offset + Pitch * View.Y + View.X * 4;
            Gpu->BlobPitch = Pitch;
            Gpu->View = View;
            GhDisplayApertureFrame(Gpu->Display, Blob->Offset + Gpu->BlobOffset,
                                   Pitch, View.Width, View.Height);
            return Ok;
        }
        return BAD_RESOURCE;
    case FLUSH: case 0x208: case 0x209: case 0x202: case 0x203: case 0x102:
        for (VENUS_BLOB **Slot = &Blobs; *Slot; Slot = &(*Slot)->Next) {
            VENUS_BLOB *Blob = *Slot;
            if (Blob->Resource != Args.W[Type == FLUSH ? 4 : 0]) continue;
            if ((Type == 0x102 || Type == 0x209) && Gpu->ScanoutBlob == Blob->Resource) {
                SetScanout(Gpu, NULL, (GPU_RECT){0});
            }
            if (Type == FLUSH) {
                if (Gpu->ScanoutBlob == Blob->Resource) {
                    GhDisplayApertureFrame(Gpu->Display, Blob->Offset + Gpu->BlobOffset,
                                           Gpu->BlobPitch, Gpu->View.Width, Gpu->View.Height);
                }
            } else if (Type == 0x102) {
                VenusDropBlob(Slot);
            } else if (Type == 0x208) {
                const UINT64 Offset = Args.Q[1];
                if (Blob->Mapped || !Blob->Context ||
                    Offset > GH_GPU_SIZE - Blob->Size || Offset % 4096) {
                    fprintf(stderr, "Venus 0x208 rejected res=%u mapped=%u ctx=%u off=%#llx size=%u\n",
                            Blob->Resource, Blob->Mapped, Blob->Context, (unsigned long long)Offset, Blob->Size);
                    return Bad;
                }
                for (VENUS_BLOB *Other = Blobs; Other; Other = Other->Next) {
                    if (Other->Mapped && Offset < Other->Offset + Other->Size &&
                        Other->Offset < Offset + Blob->Size) {
                        fprintf(stderr, "Venus 0x208 overlap res=%u off=%#llx size=%u with res=%u\n",
                                Blob->Resource, (unsigned long long)Offset, Blob->Size, Other->Resource);
                        return Bad;
                    }
                }
                void *Data = GhGpuAperture + Offset;
                if (Blob->Size <= 262144) {
                    memset(Data, 0, Blob->Size);
                }
                if (!Venus.MapShared(Blob->Context, Blob->Resource, Blob->Size, Data)) {
                    fprintf(stderr, "Venus 0x208 MapShared failed ctx=%u res=%u size=%u\n",
                            Blob->Context, Blob->Resource, Blob->Size);
                    return Bad;
                }
                Blob->Offset = Offset;
                Blob->Mapped = TRUE;
                ((UINT32 *)Reply)[0] = 1;
                *Bytes += 8;
                return 0x1106;
            } else if (Type == 0x209) {
                if (!Blob->Mapped) return Bad;
                for (VENUS_ATTACHMENT **Entry = &Attachments; *Entry;) {
                    VENUS_ATTACHMENT *Attachment = *Entry;
                    if (Attachment->Resource != Blob->Resource) {
                        Entry = &Attachment->Next;
                        continue;
                    }
                    *Entry = Attachment->Next;
                    Venus.DestroyBlob(Attachment->Context, Attachment->Resource);
                    free(Attachment);
                }
                if (Blob->Context) Venus.DestroyBlob(Blob->Context, Blob->Resource);
                Blob->Mapped = FALSE;
            } else if (Type == 0x202 || Type == 0x203) {
                if (!VenusContext(Context)) return 0;
                if (Blob->Context == Context) return Ok;
                VENUS_ATTACHMENT **Slot = &Attachments;
                while (*Slot && ((*Slot)->Context != Context || (*Slot)->Resource != Blob->Resource))
                    Slot = &(*Slot)->Next;
                if (Type == 0x202) {
                    if (*Slot) return Ok;
                    if (!Blob->Mapped || !Venus.MapShared(Context, Blob->Resource, Blob->Size,
                                                          GhGpuAperture + Blob->Offset)) {
                        fprintf(stderr, "Venus 0x202 attach failed ctx=%u res=%u mapped=%u\n",
                                Context, Blob->Resource, Blob->Mapped);
                        return Bad;
                    }
                    VENUS_ATTACHMENT *Attachment = malloc(sizeof(*Attachment));
                    if (!Attachment) {
                        Venus.DestroyBlob(Context, Blob->Resource);
                        return OUT_OF_MEMORY;
                    }
                    *Attachment = (VENUS_ATTACHMENT){Attachments, Context, Blob->Resource};
                    Attachments = Attachment;
                } else if (*Slot) {
                    VENUS_ATTACHMENT *Attachment = *Slot;
                    *Slot = Attachment->Next;
                    Venus.DestroyBlob(Context, Blob->Resource);
                    free(Attachment);
                }
            }
            return Ok;
        }
        if (Type == 0x203 && VenusContext(Context)) return Ok;
        return Type == 0x102 || Type == FLUSH || Type == 0x202 || Type == 0x203 ? 0 : Bad;
    case 0x207: {
        if (!VenusContext(Context)) return 0;
        UINT32 Length = Args.W[0];
        if (!Context || Length > 0x400000 || Length % 4) {
            fprintf(stderr, "Venus 0x207 bad args ctx=%u len=%u\n", Context, Length);
            return Bad;
        }
        if (!Length) {
            BOOLEAN Success = Venus.Submit(Context, NULL, 0);
            if (!Success) fprintf(stderr, "Venus 0x207 empty submit failed ctx=%u\n", Context);
            return Success ? Ok : Bad;
        }
        if (Length > VenusSubmitCap) {
            UINT32 *Grown = realloc(VenusSubmitBuf, Length);
            if (!Grown) return 0x1201;
            VenusSubmitBuf = Grown;
            VenusSubmitCap = Length;
        }
        BOOLEAN Success = GhVirtioCopy(Device, Chain, FALSE, 32, VenusSubmitBuf, Length) &&
                          Venus.Submit(Context, VenusSubmitBuf, Length);
        if (!Success) fprintf(stderr, "Venus 0x207 submit failed ctx=%u len=%u\n", Context, Length);
        return Success ? Ok : Bad;
    }
    }
    return Bad;
}
