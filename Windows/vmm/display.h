/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_DISPLAY_H
#define GH_DISPLAY_H

typedef struct GH_DISPLAY GH_DISPLAY;
typedef struct GH_D3D11 GH_D3D11;
typedef struct ID3D11Resource ID3D11Resource;

GH_DISPLAY *GhDisplayOpen(GH_VIRTIO *Keyboard, GH_VIRTIO *Tablet);
UINT32 GhDisplayRefreshRate(GH_DISPLAY *Display);
void GhDisplaySetAperture(GH_DISPLAY *Display, void *Base, UINT64 Size);
HRESULT GhDisplayPoll(GH_DISPLAY *Display);
void GhDisplayWait(GH_DISPLAY *Display, DWORD TimeoutMs);
void GhDisplayWake(GH_DISPLAY *Display);
void GhDisplayClose(GH_DISPLAY *Display);
void GhDisplayFrame(GH_DISPLAY *Display, const UINT32 *Pixels, UINT32 Pitch,
                    UINT32 Width, UINT32 Height);
void GhDisplayApertureFrame(GH_DISPLAY *Display, UINT64 Offset, UINT32 Pitch,
                            UINT32 Width, UINT32 Height);
void GhDisplayImage(GH_DISPLAY *Display, ID3D11Resource *Image, UINT32 X, UINT32 Y,
                    UINT32 Width, UINT32 Height);
GH_D3D11 *GhDisplayD3d(GH_DISPLAY *Display);
BOOLEAN GhGpuOpen(GH_VIRTIO *Device, GH_DISPLAY *Display, BOOLEAN Virgl);
void GhGpuClose(GH_VIRTIO *Device);

extern void GhIoWake(void);

#endif
