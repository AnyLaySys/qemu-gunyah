/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_VIRGL_D3D11_H
#define GH_VIRGL_D3D11_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GH_D3D11 GH_D3D11;
typedef struct GH_VIRGL GH_VIRGL;
typedef struct GH_VIRGL_RESOURCE GH_VIRGL_RESOURCE;
typedef struct ID3D11Resource ID3D11Resource;

GH_VIRGL *GhVirglOpen(GH_D3D11 *Display);
void GhVirglReset(GH_VIRGL *Virgl);
void GhVirglClose(GH_VIRGL *Virgl);
BOOLEAN GhVirglContext(GH_VIRGL *Virgl, UINT32 Id, BOOLEAN Create);
GH_VIRGL_RESOURCE *GhVirglResource(GH_VIRGL *Virgl, UINT32 Target, UINT32 Format,
                                  UINT32 Width, UINT32 Height, UINT32 LastLevel);
void GhVirglRelease(GH_VIRGL *Virgl, GH_VIRGL_RESOURCE *Resource);
BOOLEAN GhVirglAttach(GH_VIRGL *Virgl, UINT32 Context, UINT32 Id, GH_VIRGL_RESOURCE *Resource);
BOOLEAN GhVirglSubmit(GH_VIRGL *Virgl, UINT32 Context, const UINT32 *Words, UINT32 Count);
BOOLEAN GhVirglTransfer(GH_VIRGL *Virgl, GH_VIRGL_RESOURCE *Resource, UINT32 Level, UINT32 X, UINT32 Y,
                        UINT32 Width, UINT32 Height, void *Data, UINT32 Pitch, BOOLEAN ToHost);
ID3D11Resource *GhVirglImage(GH_VIRGL_RESOURCE *Resource);
BOOLEAN GhVirglFence(GH_VIRGL *Virgl);

#ifdef __cplusplus
}
#endif
#endif
