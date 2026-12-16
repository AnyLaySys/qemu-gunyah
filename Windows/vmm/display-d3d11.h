/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_DISPLAY_D3D11_H
#define GH_DISPLAY_D3D11_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GH_D3D11 GH_D3D11;
typedef struct ID3D11Resource ID3D11Resource;

HRESULT GhD3dOpen(HWND Window, GH_D3D11 **Out);
void GhD3dSetAperture(GH_D3D11 *D3d, void *Base, UINT64 Size);
HANDLE GhD3dFrameReady(GH_D3D11 *D3d);
void GhD3dFrameAvailable(GH_D3D11 *D3d);
HRESULT GhD3dPresent(GH_D3D11 *D3d, const UINT32 *Pixels, UINT32 Pitch,
                     UINT32 Width, UINT32 Height, RECT Viewport, BOOL Changed,
                     ID3D11Resource *Image, UINT32 X, UINT32 Y);
HRESULT GhD3dPresentAperture(GH_D3D11 *D3d, UINT64 Offset, UINT32 Pitch,
                             UINT32 Width, UINT32 Height, RECT Viewport,
                             BOOL Changed);
#ifdef __cplusplus
struct ID3D11Device;
struct ID3D11DeviceContext;
void GhD3dGetDevice(GH_D3D11 *D3d, ID3D11Device **Device, ID3D11DeviceContext **Context);
#endif
void GhD3dClose(GH_D3D11 *D3d);

#ifdef __cplusplus
}
#endif
#endif
