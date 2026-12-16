/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_VIRGL_TGSI_H
#define GH_VIRGL_TGSI_H

#include <d3dcompiler.h>

enum { GH_VIRGL_CONSTANTS = 256 };

HRESULT GhCompileTgsi(const char *Text, UINT32 Bytes, UINT32 Stage, ID3DBlob **Code, UINT32 *Inputs,
                     UINT32 SignedInputs = 0);

#endif
