/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <d3d11.h>
#include <new>
#include <math.h>
#include <stdio.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "display-d3d11.h"
#include "virgl-d3d11.h"
#include "virgl-tgsi.h"

using Microsoft::WRL::ComPtr;

enum {
    CreateObject = 1, BindObject = 2, DestroyObject = 3, SetViewport = 4,
    SetFramebuffer = 5, SetVertexBuffers = 6, Clear = 7, Draw = 8, InlineWrite = 9,
    SetSamplerViews = 10, SetIndexBuffer = 11, SetConstants = 12, SetStencilRef = 13, SetBlendColor = 14, SetScissor = 15,
    Blit = 16, CopyRegion = 17, BindSamplerStates = 18, SetPolygonStipple = 22,
    SetClipState = 23, SetSampleMask = 24, SetStreamoutTargets = 25,
    SetSubcontext = 28, CreateSubcontext = 29, DestroySubcontext = 30, BindShader = 31,
    CreateVideoBuffer = 55, DestroyVideoBuffer = 56,
    BlendObject = 1, RasterizerObject = 2, DepthStencilObject = 3, ShaderObject = 4, VertexElementsObject = 5, SamplerViewObject = 6, SamplerObject = 7,
    SurfaceObject = 8, ClearColor0 = 1 << 2,
    ClearDepth = 1, ClearStencil = 2, MaxAttributes = 32, MaxSamplers = 16,
    Buffer = 0, Texture2D = 2, Bgra8 = 1, Bgrx8 = 2, Z16 = 16, Z32F = 18, Z24S8 = 19, Z24X8 = 21, Rgba8 = 67, Rgbx8 = 134,
};

struct GH_VIRGL_RESOURCE {
    ComPtr<ID3D11Resource> Image, Staging;
    ComPtr<ID3D11RenderTargetView> View;
    ComPtr<ID3D11DepthStencilView> DepthView;
    UINT32 Width = 0, Height = 0, Format = 0, LastLevel = 0;
};

struct ResourceEntry {
    UINT32 Id;
    GH_VIRGL_RESOURCE *Resource;
};

struct SurfaceEntry {
    UINT32 Id;
    GH_VIRGL_RESOURCE *Resource;
    ComPtr<ID3D11RenderTargetView> View;
    UINT32 Width, Height;
};

struct Shader {
    UINT32 Id = 0, Stage = 0, Inputs = 0, SignedInputs = 0;
    ComPtr<ID3DBlob> Text;
    ComPtr<ID3D11VertexShader> Vertex;
    ComPtr<ID3D11PixelShader> Fragment;
    ComPtr<ID3DBlob> Code;
};

struct VertexElements {
    UINT32 Id = 0, Count = 0;
    D3D11_INPUT_ELEMENT_DESC Attributes[MaxAttributes] = {};
    UINT32 Bytes[MaxAttributes] = {};
};

struct VertexBinding {
    UINT32 Stride, Offset, Resource;
};

template <typename T>
struct StateObject {
    UINT32 Id;
    ComPtr<T> State;
};

struct SamplerView {
    UINT32 Id;
    ComPtr<ID3D11ShaderResourceView> View;
    UINT32 Swizzle[4];
};

struct VirglSubcontext {
    UINT32 Id = 0;
    VirglSubcontext *Next = nullptr;
    SurfaceEntry Surfaces[1024] = {};
    UINT32 VideoBuffers[64] = {};
    Shader Shaders[256];
    VertexElements Layouts[32];
    VertexBinding Buffers[MaxAttributes] = {}, Index = {};
    D3D11_VIEWPORT Viewport = {};
    float ViewportAdjust[4] = {1, -1, 0, 0};
    ComPtr<ID3D11InputLayout> InputLayout;
    ComPtr<ID3D11Buffer> Constants[2];
    SamplerView Views[512] = {};
    StateObject<ID3D11SamplerState> Samplers[256] = {};
    UINT32 SamplerViews[MaxSamplers] = {}, SamplerStates[MaxSamplers] = {};
    StateObject<ID3D11BlendState> Blend[64] = {};
    StateObject<ID3D11RasterizerState> Rasterizer[64] = {};
    StateObject<ID3D11DepthStencilState> DepthStencil[64] = {};
    UINT32 Fixed[4] = {}, SampleMask = UINT_MAX, StencilRef = 0;
    float BlendColor[4] = {};
    D3D11_RECT Scissor = {};
    UINT32 Color = 0, Depth = 0, Stages[2] = {}, Layout = 0;
};

struct VirglContext {
    UINT32 Id;
    VirglContext *Next;
    ResourceEntry Resources[2048] = {};
    VirglSubcontext Default;
    VirglSubcontext *States = &Default, *State = &Default;

    ~VirglContext()
    {
        while (States != &Default) {
            auto *Head = States;
            States = Head->Next;
            delete Head;
        }
    }
};

struct GH_VIRGL {
    ComPtr<ID3D11Device> Device;
    ComPtr<ID3D11DeviceContext> Immediate;
    ComPtr<ID3D11Query> Finished;
    ComPtr<ID3D11RasterizerState> Rasterizer;
    ComPtr<ID3D11Buffer> Swizzles;
    ComPtr<ID3D11Buffer> ViewportAdjust;
    ComPtr<ID3D11VertexShader> BlitVertex;
    ComPtr<ID3D11PixelShader> BlitFragment;
    ComPtr<ID3D11Buffer> BlitConstants;
    ComPtr<ID3D11SamplerState> BlitSamplers[2];
    VirglContext *Contexts = nullptr;
};

template <typename Entry, size_t Count>
static Entry *Find(Entry (&Entries)[Count], UINT32 Id)
{
    for (auto &Item : Entries)
        if (Item.Id == Id) return &Item;
    return nullptr;
}

GH_VIRGL *GhVirglOpen(GH_D3D11 *Display)
{
    auto Virgl = new (std::nothrow) GH_VIRGL;
    if (!Virgl) return nullptr;
    GhD3dGetDevice(Display, &Virgl->Device, &Virgl->Immediate);
    ComPtr<IDXGIDevice> Device;
    ComPtr<IDXGIAdapter> Adapter;
    DXGI_ADAPTER_DESC Desc;
    if (FAILED(Virgl->Device.As(&Device)) || FAILED(Device->GetAdapter(&Adapter)) ||
        FAILED(Adapter->GetDesc(&Desc))) {
        delete Virgl;
        return nullptr;
    }
    fprintf(stderr, "D3D11 adapter %ls vendor %#x\n", Desc.Description, Desc.VendorId);
    D3D11_QUERY_DESC Query = {D3D11_QUERY_EVENT, 0};
    D3D11_RASTERIZER_DESC Rasterizer = {};
    Rasterizer.FillMode = D3D11_FILL_SOLID;
    Rasterizer.CullMode = D3D11_CULL_NONE;
    Rasterizer.DepthClipEnable = TRUE;
    D3D11_BUFFER_DESC Swizzles = {MaxSamplers * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC ViewportAdjust = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (FAILED(Virgl->Device->CreateBuffer(&Swizzles, nullptr, &Virgl->Swizzles)) ||
        FAILED(Virgl->Device->CreateBuffer(&ViewportAdjust, nullptr, &Virgl->ViewportAdjust)) ||
        FAILED(Virgl->Device->CreateQuery(&Query, &Virgl->Finished)) ||
        FAILED(Virgl->Device->CreateRasterizerState(&Rasterizer, &Virgl->Rasterizer))) {
        delete Virgl;
        return nullptr;
    }
    return Virgl;
}

void GhVirglReset(GH_VIRGL *Virgl)
{
    if (Virgl) {
        Virgl->Immediate->ClearState();
        while (Virgl->Contexts) GhVirglContext(Virgl, Virgl->Contexts->Id, FALSE);
    }
}

void GhVirglClose(GH_VIRGL *Virgl)
{
    delete Virgl;
}

static VirglContext **FindContext(GH_VIRGL *Virgl, UINT32 Id)
{
    VirglContext **Slot = &Virgl->Contexts;
    while (*Slot && (*Slot)->Id != Id) Slot = &(*Slot)->Next;
    return Slot;
}

BOOLEAN GhVirglContext(GH_VIRGL *Virgl, UINT32 Id, BOOLEAN Create)
{
    if (!Id) return FALSE;
    VirglContext **Slot = FindContext(Virgl, Id);
    if (Create) {
        if (*Slot) return FALSE;
        auto Context = new (std::nothrow) VirglContext{Id, Virgl->Contexts};
        if (!Context) return FALSE;
        Virgl->Contexts = Context;
    } else {
        if (!*Slot) return FALSE;
        auto Context = *Slot;
        *Slot = Context->Next;
        delete Context;
    }
    return TRUE;
}

GH_VIRGL_RESOURCE *GhVirglResource(GH_VIRGL *Virgl, UINT32 Target, UINT32 Format,
                                  UINT32 Width, UINT32 Height, UINT32 LastLevel)
{
    DXGI_FORMAT PixelFormat = DXGI_FORMAT_UNKNOWN;
    bool Depth = false;
    switch (Format) {
    case Z16: PixelFormat = DXGI_FORMAT_D16_UNORM; Depth = true; break;
    case Z32F: PixelFormat = DXGI_FORMAT_D32_FLOAT; Depth = true; break;
    case Z24S8: case Z24X8: PixelFormat = DXGI_FORMAT_D24_UNORM_S8_UINT; Depth = true; break;
    case Bgra8: case Bgrx8: PixelFormat = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case Rgba8: case Rgbx8: PixelFormat = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    }
    if (Target != Buffer && (Target != Texture2D || PixelFormat == DXGI_FORMAT_UNKNOWN)) return nullptr;
    auto Resource = new (std::nothrow) GH_VIRGL_RESOURCE;
    if (!Resource) return nullptr;
    Resource->Width = Width;
    Resource->Height = Target == Buffer ? 0 : Height;
    Resource->Format = Format;
    Resource->LastLevel = LastLevel;
    HRESULT Status;
    if (Target == Buffer) {
        D3D11_BUFFER_DESC Desc = {Width, D3D11_USAGE_DEFAULT,
            D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        ComPtr<ID3D11Buffer> Buffer;
        Status = Virgl->Device->CreateBuffer(&Desc, nullptr, &Buffer);
        if (SUCCEEDED(Status)) Resource->Image = Buffer;
    } else {
        D3D11_TEXTURE2D_DESC Desc = {Width, Height, LastLevel + 1, 1, PixelFormat, {1, 0},
            D3D11_USAGE_DEFAULT,
            UINT(Depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE), 0, 0};
        ComPtr<ID3D11Texture2D> Texture;
        Status = Virgl->Device->CreateTexture2D(&Desc, nullptr, &Texture);
        if (SUCCEEDED(Status)) {
            Resource->Image = Texture;
            Status = Depth ? Virgl->Device->CreateDepthStencilView(Texture.Get(), nullptr, &Resource->DepthView) :
                             Virgl->Device->CreateRenderTargetView(Texture.Get(), nullptr, &Resource->View);
        }
    }
    if (FAILED(Status)) {
        delete Resource;
        return nullptr;
    }
    return Resource;
}

void GhVirglRelease(GH_VIRGL *Virgl, GH_VIRGL_RESOURCE *Resource)
{
    if (!Resource) return;
    for (auto Context = Virgl->Contexts; Context; Context = Context->Next) {
        for (auto &Entry : Context->Resources)
            if (Entry.Resource == Resource) Entry = {};
        for (auto State = Context->States; State; State = State->Next) {
            for (auto &Entry : State->Surfaces) {
                if (Entry.Resource != Resource) continue;
                if (State->Color == Entry.Id) State->Color = 0;
                if (State->Depth == Entry.Id) State->Depth = 0;
                Entry = {};
            }
        }
    }
    delete Resource;
}

BOOLEAN GhVirglAttach(GH_VIRGL *Virgl, UINT32 Id, UINT32 Resource, GH_VIRGL_RESOURCE *Backing)
{
    auto Context = *FindContext(Virgl, Id);
    if (!Context || !Resource) return FALSE;
    auto Entry = Find(Context->Resources, Resource);
    if (!Backing) {
        if (Entry) *Entry = {};
        return TRUE;
    }
    if (!Entry) Entry = Find(Context->Resources, 0);
    if (!Entry) return FALSE;
    *Entry = {Resource, Backing};
    return TRUE;
}

static BOOLEAN CreateShader(GH_VIRGL *Virgl, VirglContext *Context, const UINT32 *Data, UINT32 Size)
{
    if (Size <= 5 || !Data[0] || Data[1] > 1 || Data[2] > (Size - 5) * 4 ||
        ((Data[2] + 3) & ~3u) != (Size - 5) * 4 || Data[4] || Find(Context->State->Shaders, Data[0]))
        return FALSE;
    Shader *Slot = Find(Context->State->Shaders, 0);
    if (!Slot) return FALSE;
    Shader ShaderData;
    HRESULT Status = GhCompileTgsi(reinterpret_cast<const char *>(Data + 5), (Size - 5) * 4,
                                   Data[1], &ShaderData.Code, &ShaderData.Inputs);
    if (FAILED(Status) && GetEnvironmentVariableW(L"GH_GRAPHICS_DEBUG", nullptr, 0))
        fprintf(stderr, "VirGL shader %#lx %.*s\n", Status, (int)((Size - 5) * 4),
                reinterpret_cast<const char *>(Data + 5));
    if (FAILED(Status)) return FALSE;
    if (Data[1] == 0)
        Status = Virgl->Device->CreateVertexShader(ShaderData.Code->GetBufferPointer(),
                   ShaderData.Code->GetBufferSize(), nullptr, &ShaderData.Vertex);
    else
        Status = Virgl->Device->CreatePixelShader(ShaderData.Code->GetBufferPointer(),
                   ShaderData.Code->GetBufferSize(), nullptr, &ShaderData.Fragment);
    if (FAILED(Status)) return FALSE;
    if (FAILED(D3DCreateBlob((Size - 5) * 4, &ShaderData.Text))) return FALSE;
    memcpy(ShaderData.Text->GetBufferPointer(), Data + 5, ShaderData.Text->GetBufferSize());
    ShaderData.Id = Data[0];
    ShaderData.Stage = Data[1];
    *Slot = ShaderData;
    return TRUE;
}

static BOOLEAN CreateLayout(VirglContext *Context, const UINT32 *Data, UINT32 Size)
{
    if (Size < 5 || Size > 1 + 4 * MaxAttributes || Size % 4 != 1 ||
        !Data[0] || Find(Context->State->Layouts, Data[0])) return FALSE;
    VertexElements *Slot = Find(Context->State->Layouts, 0);
    if (!Slot) return FALSE;
    VertexElements Layout;
    Layout.Id = Data[0];
    Layout.Count = (Size - 1) / 4;
    static const DXGI_FORMAT Formats[] = {
        DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
        DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
    };
    for (UINT32 i = 0; i < Layout.Count; i++) {
        const UINT32 *Element = Data + 1 + i * 4;
        if (Element[1] || Element[2] >= MaxAttributes || Element[0] >= 2048) return FALSE;
        DXGI_FORMAT Format;
        UINT32 Bytes = 4;
        if (Element[3] >= 28 && Element[3] <= 31) {
            Format = Formats[Element[3] - 28];
            Bytes = (Element[3] - 27) * 4;
        } else if (Element[3] == 61) {
            Format = DXGI_FORMAT_R16G16_SINT;
        } else if (Element[3] == Rgba8) {
            Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else {
            return FALSE;
        }
        Layout.Attributes[i] = {"ATTR", i, Format, Element[2], Element[0],
                                D3D11_INPUT_PER_VERTEX_DATA, 0};
        Layout.Bytes[i] = Bytes;
    }
    *Slot = Layout;
    return TRUE;
}

template <typename Entry, size_t Count, typename Desc, typename Create>
static BOOLEAN CreateState(Entry (&States)[Count], UINT32 Id, const Desc &Description, Create Compile)
{
    if (!Id || Find(States, Id)) return FALSE;
    Entry *Free = Find(States, 0);
    if (!Free || FAILED(Compile(&Description, &Free->State))) return FALSE;
    Free->Id = Id;
    return TRUE;
}

static D3D11_BLEND BlendFactor(UINT32 Factor)
{
    static const D3D11_BLEND Factors[32] = {
        {}, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_SRC_ALPHA,
        D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_SRC_ALPHA_SAT,
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_BLEND_FACTOR,
        D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_SRC1_ALPHA,
        {}, {}, {}, {}, {}, {},
        D3D11_BLEND_ZERO, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_INV_SRC_ALPHA,
        D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_INV_DEST_COLOR, {},
        D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
        D3D11_BLEND_INV_SRC1_COLOR, D3D11_BLEND_INV_SRC1_ALPHA,
    };
    return Factors[Factor & 31];
}

static D3D11_BLEND AlphaBlendFactor(UINT32 Factor)
{
    switch (Factor & 31) {
    case 2: return D3D11_BLEND_SRC_ALPHA;
    case 4: case 5: return D3D11_BLEND_DEST_ALPHA;
    case 6: return D3D11_BLEND_ONE;
    case 9: return D3D11_BLEND_SRC1_ALPHA;
    case 18: return D3D11_BLEND_INV_SRC_ALPHA;
    case 21: return D3D11_BLEND_INV_DEST_ALPHA;
    case 25: return D3D11_BLEND_INV_SRC1_ALPHA;
    default: return BlendFactor(Factor);
    }
}

static BOOLEAN CreateFixedState(GH_VIRGL *Virgl, VirglSubcontext *State, UINT32 Object,
                                 const UINT32 *Data, UINT32 Size)
{
    if (Size < 2) return FALSE;
    UINT32 Flags = Data[1];
    switch (Object) {
    case BlendObject: {
        if (Size != 11 || (Flags & 0x13)) return FALSE;
        D3D11_BLEND_DESC Desc = {};
        Desc.AlphaToCoverageEnable = (Flags >> 3) & 1;
        auto &Target = Desc.RenderTarget[0];
        UINT32 Mode = Data[3];
        Target.BlendEnable = Mode & 1;
        Target.RenderTargetWriteMask = (Mode >> 27) & 15;
        if (Target.BlendEnable) {
            UINT32 RgbOp = (Mode >> 1) & 7, AlphaOp = (Mode >> 14) & 7;
            if (RgbOp > 4 || AlphaOp > 4) return FALSE;
            Target.BlendOp = (D3D11_BLEND_OP)(RgbOp + 1);
            Target.BlendOpAlpha = (D3D11_BLEND_OP)(AlphaOp + 1);
            Target.SrcBlend = BlendFactor(Mode >> 4);
            Target.DestBlend = BlendFactor(Mode >> 9);
            Target.SrcBlendAlpha = AlphaBlendFactor(Mode >> 17);
            Target.DestBlendAlpha = AlphaBlendFactor(Mode >> 22);
            if (!Target.SrcBlend || !Target.DestBlend || !Target.SrcBlendAlpha ||
                !Target.DestBlendAlpha) return FALSE;
        } else {
            Target.SrcBlend = Target.SrcBlendAlpha = D3D11_BLEND_ONE;
            Target.DestBlend = Target.DestBlendAlpha = D3D11_BLEND_ZERO;
            Target.BlendOp = Target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        }
        return CreateState(State->Blend, Data[0], Desc, [Virgl](auto Desc, auto Out) {
            return Virgl->Device->CreateBlendState(Desc, Out);
        });
    }
    case RasterizerObject: {
        if (Size != 9 || (Flags & ((1 << 3) | (15 << 10) | (1 << 22))) || (Data[4] >> 24))
            return FALSE;
        UINT32 Cull = (Flags >> 8) & 3;
        if (Cull == 3) return FALSE;
        D3D11_RASTERIZER_DESC Desc = {};
        Desc.FillMode = D3D11_FILL_SOLID;
        Desc.CullMode = (D3D11_CULL_MODE)(Cull + 1);
        Desc.DepthClipEnable = (Flags >> 1) & 1;
        Desc.ScissorEnable = (Flags >> 14) & 1;
        Desc.FrontCounterClockwise = (Flags >> 15) & 1;
        Desc.MultisampleEnable = (Flags >> 25) & 1;
        return CreateState(State->Rasterizer, Data[0], Desc, [Virgl](auto Desc, auto Out) {
            return Virgl->Device->CreateRasterizerState(Desc, Out);
        });
    }
    case DepthStencilObject: {
        if (Size != 5 || (Flags & 0x100)) return FALSE;
        static const D3D11_STENCIL_OP Ops[] = {
            D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO, D3D11_STENCIL_OP_REPLACE,
            D3D11_STENCIL_OP_INCR_SAT, D3D11_STENCIL_OP_DECR_SAT,
            D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR, D3D11_STENCIL_OP_INVERT,
        };
        auto Face = [](UINT32 Bits) {
            return D3D11_DEPTH_STENCILOP_DESC{
                Ops[(Bits >> 4) & 7], Ops[(Bits >> 10) & 7], Ops[(Bits >> 7) & 7],
                (D3D11_COMPARISON_FUNC)(1 + ((Bits >> 1) & 7))};
        };
        const UINT32 Front = Data[2], Back = Data[3];
        D3D11_DEPTH_STENCIL_DESC Desc = {};
        Desc.DepthEnable = Flags & 1;
        Desc.DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)((Flags >> 1) & 1);
        Desc.DepthFunc = (D3D11_COMPARISON_FUNC)(1 + ((Flags >> 2) & 7));
        Desc.StencilEnable = Front & 1;
        Desc.StencilReadMask = (UINT8)(Front >> 13);
        Desc.StencilWriteMask = (UINT8)(Front >> 21);
        Desc.FrontFace = Face(Front);
        Desc.BackFace = (Back & 1) ? Face(Back) : Desc.FrontFace;
        if ((Back & 1) && (!(Front & 1) || ((Front ^ Back) & (0xffffu << 13)))) return FALSE;
        return CreateState(State->DepthStencil, Data[0], Desc, [Virgl](auto Desc, auto Out) {
            return Virgl->Device->CreateDepthStencilState(Desc, Out);
        });
    }
    }
    return FALSE;
}

template <typename Entry, size_t Count>
static BOOLEAN BindFixed(Entry (&States)[Count], UINT32 &Binding, UINT32 Id, bool Destroy)
{
    auto Slot = Id ? Find(States, Id) : nullptr;
    if (Id && !Slot) return FALSE;
    if (Destroy) {
        if (!Slot) return FALSE;
        *Slot = {};
        if (Binding == Id) Binding = 0;
    } else {
        Binding = Id;
    }
    return TRUE;
}

static BOOLEAN CreateSampler(GH_VIRGL *Virgl, VirglSubcontext *State, const UINT32 *Data, UINT32 Size)
{
    if (Size != 9) return FALSE;
    const UINT32 Flags = Data[1], Mip = (Flags >> 11) & 3;
    if (Mip == 3 || (Flags & (1 << 15))) return FALSE;
    static const D3D11_TEXTURE_ADDRESS_MODE Address[] = {
        D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP,
        D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_MIRROR_ONCE,
        D3D11_TEXTURE_ADDRESS_MIRROR_ONCE, D3D11_TEXTURE_ADDRESS_BORDER,
    };
    D3D11_SAMPLER_DESC Desc = {};
    Desc.AddressU = Address[Flags & 7];
    Desc.AddressV = Address[(Flags >> 3) & 7];
    Desc.AddressW = Address[(Flags >> 6) & 7];
    Desc.MaxAnisotropy = min(16u, max(1u, (Flags >> 20) & 31));
    Desc.Filter = Desc.MaxAnisotropy > 1 ? D3D11_FILTER_ANISOTROPIC :
        (D3D11_FILTER)((((Flags >> 9) & 1) << 4) | (((Flags >> 13) & 1) << 2) | (Mip == 1));
    Desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    memcpy(&Desc.MipLODBias, Data + 2, sizeof(float));
    memcpy(&Desc.MinLOD, Data + 3, sizeof(float));
    memcpy(&Desc.MaxLOD, Data + 4, sizeof(float));
    memcpy(Desc.BorderColor, Data + 5, sizeof(Desc.BorderColor));
    return CreateState(State->Samplers, Data[0], Desc, [Virgl](auto Desc, auto Out) {
        return Virgl->Device->CreateSamplerState(Desc, Out);
    });
}

static BOOLEAN CreateSamplerView(GH_VIRGL *Virgl, VirglContext *Context, const UINT32 *Data, UINT32 Size)
{
    if (Size != 6 || !Data[0] || !Data[1] || Data[3] || Data[4] > 0xffff) return FALSE;
    auto State = Context->State;
    auto Resource = Find(Context->Resources, Data[1]);
    auto View = Find(State->Views, 0);
    if (!Resource || !View || Find(State->Views, Data[0]) || !Resource->Resource->View)
        return FALSE;
    const UINT32 Format = Data[2] & 0x00ffffff;
    const UINT32 FirstLevel = Data[4] & 255, LastLevel = Data[4] >> 8;
    if (FirstLevel > LastLevel || LastLevel > Resource->Resource->LastLevel) return FALSE;
    if (Format != Resource->Resource->Format &&
        !((Format == Bgra8 || Format == Bgrx8) &&
          (Resource->Resource->Format == Bgra8 || Resource->Resource->Format == Bgrx8)) &&
        !((Format == Rgba8 || Format == Rgbx8) &&
          (Resource->Resource->Format == Rgba8 || Resource->Resource->Format == Rgbx8)))
        return FALSE;
    for (UINT32 i = 0; i < 4; i++) {
        View->Swizzle[i] = (Data[5] >> (i * 3)) & 7;
        if (View->Swizzle[i] > 5) return FALSE;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC Desc = {};
    Desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    Desc.Texture2D = {FirstLevel, LastLevel - FirstLevel + 1};
    if (FAILED(Virgl->Device->CreateShaderResourceView(Resource->Resource->Image.Get(), &Desc, &View->View)))
        return FALSE;
    View->Id = Data[0];
    return TRUE;
}

static BOOLEAN BindSamplers(VirglSubcontext *State, UINT32 Opcode, const UINT32 *Data, UINT32 Size)
{
    if (Size < 2 || Size > MaxSamplers + 2 || Data[0] > 5 || Data[1] > MaxSamplers - (Size - 2))
        return FALSE;
    bool Views = Opcode == SetSamplerViews;
    for (UINT32 i = 2; i < Size; i++) {
        if (Data[i] && (Data[0] != 1 ||
            (Views ? !Find(State->Views, Data[i]) : !Find(State->Samplers, Data[i])))) return FALSE;
    }
    if (Data[0] == 1) {
        auto Slots = Views ? State->SamplerViews : State->SamplerStates;
        memcpy(Slots + Data[1], Data + 2, (Size - 2) * sizeof(UINT32));
    }
    return TRUE;
}

static void SetTextures(GH_VIRGL *Virgl, VirglSubcontext *State)
{
    ID3D11ShaderResourceView *Views[MaxSamplers] = {};
    ID3D11SamplerState *Samplers[MaxSamplers] = {};
    UINT32 Swizzles[MaxSamplers][4] = {};
    bool HasViews = false;
    for (UINT32 i = 0; i < MaxSamplers; i++) {
        if (State->SamplerViews[i]) {
            if (auto View = Find(State->Views, State->SamplerViews[i])) {
                HasViews = true;
                Views[i] = View->View.Get();
                memcpy(Swizzles[i], View->Swizzle, sizeof(Swizzles[i]));
            }
        }
        if (State->SamplerStates[i]) {
            if (auto Sampler = Find(State->Samplers, State->SamplerStates[i]))
                Samplers[i] = Sampler->State.Get();
        }
    }
    Virgl->Immediate->PSSetShaderResources(0, MaxSamplers, Views);
    Virgl->Immediate->PSSetSamplers(0, MaxSamplers, Samplers);
    if (HasViews) {
        Virgl->Immediate->UpdateSubresource(Virgl->Swizzles.Get(), 0, nullptr, Swizzles, 0, 0);
        ID3D11Buffer *Buffer = Virgl->Swizzles.Get();
        Virgl->Immediate->PSSetConstantBuffers(1, 1, &Buffer);
    }
}

static BOOLEAN DrawVertices(GH_VIRGL *Virgl, VirglContext *Context, const UINT32 *Data, UINT32 Size)
{
    if (Size != 12 || !Context->State->Stages[0] || !Context->State->Stages[1] || !Context->State->Layout ||
        !Context->State->Color || !Data[1] || Data[3] > 1 || Data[4] != 1 || Data[6] || Data[7] || Data[11] ||
        (Data[2] != 4 && Data[2] != 5) || !Context->State->Viewport.Width) return FALSE;
    Shader *Vertex = Find(Context->State->Shaders, Context->State->Stages[0]);
    const Shader *Fragment = Find(Context->State->Shaders, Context->State->Stages[1]);
    const VertexElements *Layout = Find(Context->State->Layouts, Context->State->Layout);
    const SurfaceEntry *Surface = Find(Context->State->Surfaces, Context->State->Color);
    if (!Vertex || !Fragment || !Layout || !Surface) return FALSE;
    UINT32 SignedInputs = 0;
    for (UINT32 i = 0; i < Layout->Count; i++) {
        if (Layout->Attributes[i].Format == DXGI_FORMAT_R16G16_SINT) SignedInputs |= 1u << i;
    }
    SignedInputs &= Vertex->Inputs;
    if (SignedInputs != Vertex->SignedInputs) {
        ComPtr<ID3DBlob> Code;
        ComPtr<ID3D11VertexShader> Shader;
        UINT32 Inputs;
        if (FAILED(GhCompileTgsi((const char *)Vertex->Text->GetBufferPointer(), (UINT32)Vertex->Text->GetBufferSize(),
                                 0, &Code, &Inputs, SignedInputs)) ||
            FAILED(Virgl->Device->CreateVertexShader(Code->GetBufferPointer(), Code->GetBufferSize(), nullptr, &Shader)))
            return FALSE;
        Vertex->Code = Code;
        Vertex->Vertex = Shader;
        Vertex->SignedInputs = SignedInputs;
        Context->State->InputLayout.Reset();
    }

    ComPtr<ID3D11Buffer> IndexBuffer;
    const VertexBinding &Index = Context->State->Index;
    if (Data[3]) {
        auto Resource = Index.Resource ? Find(Context->Resources, Index.Resource) : nullptr;
        if (!Resource || Resource->Resource->Height ||
            Index.Offset + (UINT64)Data[1] * Index.Stride > Resource->Resource->Width ||
            FAILED(Resource->Resource->Image.As(&IndexBuffer))) return FALSE;
    }
    const UINT64 LastVertex = Data[3] ? 0 : (UINT64)Data[0] + Data[1] - 1;
    ComPtr<ID3D11Buffer> VertexBuffers[MaxAttributes];
    ID3D11Buffer *Buffers[MaxAttributes] = {};
    UINT Strides[MaxAttributes] = {}, Offsets[MaxAttributes] = {};
    D3D11_INPUT_ELEMENT_DESC Attributes[MaxAttributes];
    UINT32 AttributeCount = 0, BufferCount = 0, InputMask = Vertex->Inputs;
    for (UINT32 i = 0; i < Layout->Count; i++) {
        if (!(InputMask & (1u << i))) continue;
        InputMask &= ~(1u << i);
        auto Attribute = Layout->Attributes[i];
        UINT32 Slot = Attribute.InputSlot;
        const VertexBinding &Binding = Context->State->Buffers[Slot];
        if (!Binding.Resource) return FALSE;
        const ResourceEntry *Resource = Find(Context->Resources, Binding.Resource);
        if (!Resource || Resource->Resource->Height || Binding.Stride > 2048 ||
            Binding.Offset + LastVertex * Binding.Stride +
                Attribute.AlignedByteOffset + Layout->Bytes[i] > Resource->Resource->Width)
            return FALSE;

        if (!Buffers[Slot]) {
            if (FAILED(Resource->Resource->Image.As(&VertexBuffers[Slot]))) return FALSE;
            Buffers[Slot] = VertexBuffers[Slot].Get();
            Strides[Slot] = Binding.Stride;
            Offsets[Slot] = Binding.Offset;
            BufferCount = max(BufferCount, Slot + 1);
        }
        Attributes[AttributeCount++] = Attribute;
    }
    if (InputMask) return FALSE;
    if (AttributeCount && !Context->State->InputLayout &&
        FAILED(Virgl->Device->CreateInputLayout(Attributes, AttributeCount,
                   Vertex->Code->GetBufferPointer(), Vertex->Code->GetBufferSize(), &Context->State->InputLayout)))
        return FALSE;
    const auto &Immediate = Virgl->Immediate;
    ID3D11RenderTargetView *View = Surface->View.Get();
    auto DepthSurface = Context->State->Depth ? Find(Context->State->Surfaces, Context->State->Depth) : nullptr;
    Immediate->OMSetRenderTargets(1, &View, DepthSurface ? DepthSurface->Resource->DepthView.Get() : nullptr);
    Immediate->RSSetViewports(1, &Context->State->Viewport);
    auto State = Context->State;
    auto Rasterizer = State->Fixed[RasterizerObject] ? Find(State->Rasterizer, State->Fixed[RasterizerObject]) : nullptr;
    auto Blend = State->Fixed[BlendObject] ? Find(State->Blend, State->Fixed[BlendObject]) : nullptr;
    auto Depth = State->Fixed[DepthStencilObject] ? Find(State->DepthStencil, State->Fixed[DepthStencilObject]) : nullptr;
    Immediate->RSSetState(Rasterizer ? Rasterizer->State.Get() : Virgl->Rasterizer.Get());
    Immediate->RSSetScissorRects(1, &State->Scissor);
    Immediate->OMSetBlendState(Blend ? Blend->State.Get() : nullptr, State->BlendColor, State->SampleMask);
    Immediate->OMSetDepthStencilState(Depth ? Depth->State.Get() : nullptr, State->StencilRef);
    Immediate->IASetPrimitiveTopology(Data[2] == 4 ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST :
                                                    D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    Immediate->IASetInputLayout(Context->State->InputLayout.Get());
    if (BufferCount) Immediate->IASetVertexBuffers(0, BufferCount, Buffers, Strides, Offsets);
    Immediate->VSSetShader(Vertex->Vertex.Get(), nullptr, 0);
    Immediate->PSSetShader(Fragment->Fragment.Get(), nullptr, 0);
    ID3D11Buffer *VertexConstants = Context->State->Constants[0].Get();
    ID3D11Buffer *FragmentConstants = Context->State->Constants[1].Get();
    Immediate->VSSetConstantBuffers(0, 1, &VertexConstants);
    Immediate->PSSetConstantBuffers(0, 1, &FragmentConstants);
    Immediate->UpdateSubresource(Virgl->ViewportAdjust.Get(), 0, nullptr, State->ViewportAdjust, 0, 0);
    ID3D11Buffer *ViewportAdjust = Virgl->ViewportAdjust.Get();
    Immediate->VSSetConstantBuffers(2, 1, &ViewportAdjust);
    SetTextures(Virgl, State);
    if (IndexBuffer) {
        Immediate->IASetIndexBuffer(IndexBuffer.Get(), Index.Stride == 2 ? DXGI_FORMAT_R16_UINT :
                                                                   DXGI_FORMAT_R32_UINT, Index.Offset);
        Immediate->DrawIndexed(Data[1], 0, (INT32)Data[5]);
    } else {
        Immediate->Draw(Data[1], Data[0]);
    }
    return TRUE;
}

static bool InitBlit(GH_VIRGL *Virgl)
{
    if (Virgl->BlitConstants) return true;
    static const char Source[] = R"(
        cbuffer Blit : register(b0) { float4 sourceRect; uint opaque; };
        struct Varying { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
        Varying vertex(uint id : SV_VertexID) {
            float2 corner = float2((id << 1) & 2, id & 2);
            Varying result;
            result.pos = float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
            result.uv = sourceRect.xy + corner * sourceRect.zw;
            return result;
        }
        Texture2D sourceTexture : register(t0);
        SamplerState sourceSampler : register(s0);
        float4 fragment(Varying input) : SV_Target {
            float4 color = sourceTexture.SampleLevel(sourceSampler, input.uv, 0);
            if (opaque) color.a = 1;
            return color;
        }
    )";
    const UINT Flags = D3DCOMPILE_ENABLE_STRICTNESS;
    ComPtr<ID3DBlob> Vertex, Fragment;
    if (FAILED(D3DCompile(Source, sizeof(Source) - 1, nullptr, nullptr, nullptr,
                          "vertex", "vs_5_0", Flags, 0, &Vertex, nullptr)) ||
        FAILED(D3DCompile(Source, sizeof(Source) - 1, nullptr, nullptr, nullptr,
                          "fragment", "ps_5_0", Flags, 0, &Fragment, nullptr)) ||
        FAILED(Virgl->Device->CreateVertexShader(Vertex->GetBufferPointer(), Vertex->GetBufferSize(),
                                                nullptr, Virgl->BlitVertex.ReleaseAndGetAddressOf())) ||
        FAILED(Virgl->Device->CreatePixelShader(Fragment->GetBufferPointer(), Fragment->GetBufferSize(),
                                               nullptr, Virgl->BlitFragment.ReleaseAndGetAddressOf())))
        return false;
    D3D11_SAMPLER_DESC Sampler = {};
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    Sampler.MaxAnisotropy = 1;
    Sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    for (UINT i = 0; i < 2; i++) {
        Sampler.Filter = i ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (FAILED(Virgl->Device->CreateSamplerState(&Sampler, Virgl->BlitSamplers[i].ReleaseAndGetAddressOf())))
            return false;
    }
    D3D11_BUFFER_DESC Constants = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    return SUCCEEDED(Virgl->Device->CreateBuffer(&Constants, nullptr, &Virgl->BlitConstants));
}

struct TextureBox {
    UINT32 Id, Level, X, Y, Width, Height, Format;

    bool Fits(UINT32 MipWidth, UINT32 MipHeight) const
    {
        return Width && Height && X < MipWidth && Y < MipHeight &&
               Width <= MipWidth - X && Height <= MipHeight - Y;
    }
};

enum class TextureFilter { Copy, Nearest, Linear };

static BOOLEAN CopyTexture(GH_VIRGL *Virgl, VirglContext *Context, const TextureBox &Dest,
                           const TextureBox &Src, TextureFilter Filter = TextureFilter::Copy)
{
    if (!Dest.Id || !Src.Id) return FALSE;
    auto Destination = Find(Context->Resources, Dest.Id);
    auto Source = Find(Context->Resources, Src.Id);
    if (!Destination || !Source || (Destination == Source && Dest.Level == Src.Level)) return FALSE;
    auto Out = Destination->Resource;
    auto In = Source->Resource;
    if (!Out->View || !In->View || Dest.Level > Out->LastLevel || Src.Level > In->LastLevel) return FALSE;
    if (Filter != TextureFilter::Copy && (Out->Format != Dest.Format || In->Format != Src.Format ||
                                         (In == Out && Src.Level == Dest.Level))) return FALSE;
    const UINT32 InWidth = max(1u, In->Width >> Src.Level), InHeight = max(1u, In->Height >> Src.Level);
    if (!Src.Fits(InWidth, InHeight) ||
        !Dest.Fits(max(1u, Out->Width >> Dest.Level), max(1u, Out->Height >> Dest.Level))) return FALSE;

    const auto &Immediate = Virgl->Immediate;
    if (Out->Format == In->Format && Dest.Width == Src.Width && Dest.Height == Src.Height) {
        D3D11_BOX Box = {Src.X, Src.Y, 0, Src.X + Src.Width, Src.Y + Src.Height, 1};
        Immediate->CopySubresourceRegion(Out->Image.Get(), Dest.Level, Dest.X, Dest.Y, 0,
                                         In->Image.Get(), Src.Level, &Box);
        return TRUE;
    }
    if (Filter == TextureFilter::Copy || !InitBlit(Virgl)) return FALSE;

    D3D11_SHADER_RESOURCE_VIEW_DESC SrcDesc = {};
    SrcDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    SrcDesc.Texture2D = {Src.Level, 1};
    D3D11_RENDER_TARGET_VIEW_DESC DestDesc = {};
    DestDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    DestDesc.Texture2D.MipSlice = Dest.Level;
    ComPtr<ID3D11ShaderResourceView> SrcView;
    ComPtr<ID3D11RenderTargetView> DestView;
    if (FAILED(Virgl->Device->CreateShaderResourceView(In->Image.Get(), &SrcDesc, &SrcView)) ||
        FAILED(Virgl->Device->CreateRenderTargetView(Out->Image.Get(), &DestDesc, &DestView))) return FALSE;

    const struct {
        float SourceRect[4];
        UINT Opaque, Padding[3];
    } Constants = {{float(Src.X) / InWidth, float(Src.Y) / InHeight,
                   float(Src.Width) / InWidth, float(Src.Height) / InHeight},
                  In->Format == Bgrx8 || In->Format == Rgbx8 || Out->Format == Bgrx8 || Out->Format == Rgbx8, {}};
    const D3D11_VIEWPORT Viewport = {float(Dest.X), float(Dest.Y), float(Dest.Width), float(Dest.Height), 0, 1};
    ID3D11Buffer *Buffer = Virgl->BlitConstants.Get();
    ID3D11SamplerState *Sampler = Virgl->BlitSamplers[Filter == TextureFilter::Linear].Get();
    Immediate->UpdateSubresource(Buffer, 0, nullptr, &Constants, 0, 0);
    Immediate->OMSetRenderTargets(1, DestView.GetAddressOf(), nullptr);
    Immediate->OMSetBlendState(nullptr, nullptr, UINT_MAX);
    Immediate->RSSetState(Virgl->Rasterizer.Get());
    Immediate->RSSetViewports(1, &Viewport);
    Immediate->IASetInputLayout(nullptr);
    Immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Immediate->VSSetShader(Virgl->BlitVertex.Get(), nullptr, 0);
    Immediate->PSSetShader(Virgl->BlitFragment.Get(), nullptr, 0);
    Immediate->VSSetConstantBuffers(0, 1, &Buffer);
    Immediate->PSSetConstantBuffers(0, 1, &Buffer);
    Immediate->PSSetSamplers(0, 1, &Sampler);
    Immediate->PSSetShaderResources(0, 1, SrcView.GetAddressOf());
    Immediate->Draw(3, 0);
    ID3D11ShaderResourceView *Unbound = nullptr;
    Immediate->PSSetShaderResources(0, 1, &Unbound);
    Immediate->OMSetRenderTargets(0, nullptr, nullptr);
    return TRUE;
}

static BOOLEAN Submit(GH_VIRGL *Virgl, VirglContext *Context, UINT32 Opcode,
                      UINT32 Object, const UINT32 *Data, UINT32 Size)
{
    auto State = Context->State;
    if (Object >= BlendObject && Object <= DepthStencilObject) {
        if (Opcode == CreateObject) return CreateFixedState(Virgl, State, Object, Data, Size);
        if ((Opcode == BindObject || Opcode == DestroyObject) && Size == 1) {
            bool Destroy = Opcode == DestroyObject;
            UINT32 &Bound = State->Fixed[Object];
            switch (Object) {
            case BlendObject: return BindFixed(State->Blend, Bound, Data[0], Destroy);
            case RasterizerObject: return BindFixed(State->Rasterizer, Bound, Data[0], Destroy);
            case DepthStencilObject: return BindFixed(State->DepthStencil, Bound, Data[0], Destroy);
            }
        }
    }
    switch (Opcode) {
    case CreateVideoBuffer: {
        if (Object || Size < 5 || Size > 7 || !Data[0] || !Data[2] || !Data[3]) return FALSE;
        UINT32 *Free = nullptr;
        for (auto &Handle : State->VideoBuffers) {
            if (Handle == Data[0]) return FALSE;
            if (!Free && !Handle) Free = &Handle;
        }
        if (!Free) return FALSE;
        for (UINT32 i = 4; i < Size; i++) {
            auto Plane = Data[i] ? Find(Context->Resources, Data[i]) : nullptr;
            if (!Plane || !Plane->Resource->Height) return FALSE;
        }
        *Free = Data[0];
        return TRUE;
    }
    case DestroyVideoBuffer:
        if (Object || Size != 1 || !Data[0]) return FALSE;
        for (auto &Handle : State->VideoBuffers) {
            if (Handle == Data[0]) {
                Handle = 0;
                return TRUE;
            }
        }
        return FALSE;
    case SetSubcontext:
    case CreateSubcontext:
    case DestroySubcontext: {
        if (Size != 1) return FALSE;
        VirglSubcontext **Slot = &Context->States;
        while (*Slot && (*Slot)->Id != Data[0]) Slot = &(*Slot)->Next;
        if (Opcode == SetSubcontext) {
            if (!*Slot) return FALSE;
            Context->State = *Slot;
        } else if (Opcode == CreateSubcontext) {
            if (*Slot || !Data[0]) return FALSE;
            auto State = new (std::nothrow) VirglSubcontext;
            if (!State) return FALSE;
            State->Id = Data[0];
            State->Next = Context->States;
            Context->States = State;
        } else {
            if (!*Slot || !Data[0]) return FALSE;
            auto State = *Slot;
            if (State == Context->State) Context->State = &Context->Default;
            *Slot = State->Next;
            delete State;
        }
        return TRUE;
    }
    case CreateObject: {
        if (Object == ShaderObject) return CreateShader(Virgl, Context, Data, Size);
        if (Object == SamplerViewObject) return CreateSamplerView(Virgl, Context, Data, Size);
        if (Object == SamplerObject) return CreateSampler(Virgl, State, Data, Size);
        if (Object == VertexElementsObject) return CreateLayout(Context, Data, Size);
        if (Object != SurfaceObject || Size != 5 || !Data[0] || Data[4] ||
            Find(Context->State->Surfaces, Data[0])) return FALSE;
        auto Resource = Find(Context->Resources, Data[1]);
        auto Surface = Find(Context->State->Surfaces, 0);
        if (!Data[1] || !Resource || !Surface ||
            (!Resource->Resource->View && !Resource->Resource->DepthView) ||
            Resource->Resource->Format != Data[2] || Data[3] > Resource->Resource->LastLevel) return FALSE;
        auto Backing = Resource->Resource;
        const UINT32 Level = Data[3];
        ComPtr<ID3D11RenderTargetView> View = Backing->View;
        if (Level) {
            if (!View) return FALSE;
            D3D11_RENDER_TARGET_VIEW_DESC Desc = {};
            Desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            Desc.Texture2D.MipSlice = Level;
            if (FAILED(Virgl->Device->CreateRenderTargetView(Backing->Image.Get(), &Desc,
                                                           View.ReleaseAndGetAddressOf()))) return FALSE;
        }
        *Surface = {Data[0], Backing, View, max(1u, Backing->Width >> Level), max(1u, Backing->Height >> Level)};
        return TRUE;
    }
    case BindShader: {
        if (Size != 2) return FALSE;
        if (Data[1] > 1) return Data[1] <= 5 && !Data[0];
        Shader *Shader = Data[0] ? Find(Context->State->Shaders, Data[0]) : nullptr;
        if (Data[0] && (!Shader || Shader->Stage != Data[1])) return FALSE;
        if (Data[1] == 0 && Data[0] != Context->State->Stages[0]) Context->State->InputLayout.Reset();
        Context->State->Stages[Data[1]] = Data[0];
        return TRUE;
    }
    case BindObject:
        if (Object != VertexElementsObject || Size != 1 ||
            (Data[0] && !Find(Context->State->Layouts, Data[0]))) return FALSE;
        if (Context->State->Layout != Data[0]) Context->State->InputLayout.Reset();
        Context->State->Layout = Data[0];
        return TRUE;
    case DestroyObject: {
        if (Size != 1 || !Data[0]) return FALSE;
        if (Object == ShaderObject) {
            auto Shader = Find(Context->State->Shaders, Data[0]);
            if (!Shader) return FALSE;
            if (Context->State->Stages[Shader->Stage] == Data[0]) {
                Context->State->Stages[Shader->Stage] = 0;
                if (Shader->Stage == 0) Context->State->InputLayout.Reset();
            }
            *Shader = {};
            return TRUE;
        }
        if (Object == VertexElementsObject) {
            auto Layout = Find(Context->State->Layouts, Data[0]);
            if (!Layout) return FALSE;
            if (Context->State->Layout == Data[0]) {
                Context->State->Layout = 0;
                Context->State->InputLayout.Reset();
            }
            *Layout = {};
            return TRUE;
        }
        if (Object == SamplerViewObject || Object == SamplerObject) {
            if (Object == SamplerViewObject) {
                if (auto View = Find(State->Views, Data[0])) *View = {};
            } else {
                if (auto Sampler = Find(State->Samplers, Data[0])) *Sampler = {};
            }
            UINT32 *Slots = Object == SamplerViewObject ? State->SamplerViews : State->SamplerStates;
            for (UINT32 i = 0; i < MaxSamplers; i++) if (Slots[i] == Data[0]) Slots[i] = 0;
            return TRUE;
        }
        if (Object != SurfaceObject) return FALSE;
        auto Surface = Find(Context->State->Surfaces, Data[0]);
        if (!Surface) return TRUE;
        if (State->Color == Data[0]) State->Color = 0;
        if (State->Depth == Data[0]) State->Depth = 0;
        *Surface = {};
        return TRUE;
    }
    case SetViewport: {
        if (Size != 7 || Data[0]) return FALSE;
        float Value[6];
        memcpy(Value, Data + 1, sizeof(Value));
        for (float v : Value) if (!isfinite(v)) return FALSE;
        float W = fabsf(Value[0]), H = fabsf(Value[1]);
        if (!W || !H || W > 8192 || H > 8192 ||
            fabsf(Value[3]) > 8192 || fabsf(Value[4]) > 8192 ||
            Value[5] - Value[2] < 0 || Value[5] + Value[2] > 1 || Value[2] < 0)
            return FALSE;
        Context->State->Viewport = {Value[3] - W, Value[4] - H, 2 * W, 2 * H,
                             Value[5] - Value[2], Value[5] + Value[2]};
        State->ViewportAdjust[0] = Value[0] < 0 ? -1.0f : 1.0f;
        State->ViewportAdjust[1] = Value[1] < 0 ? 1.0f : -1.0f;
        return TRUE;
    }
    case SetStencilRef:
        if (Size != 1) return FALSE;
        State->StencilRef = Data[0] & 255;
        return TRUE;
    case SetBlendColor:
        if (Size != 4) return FALSE;
        memcpy(State->BlendColor, Data, sizeof(State->BlendColor));
        return TRUE;
    case SetScissor:
        if (Size != 3 || Data[0]) return FALSE;
        State->Scissor = {(LONG)(Data[1] & 65535), (LONG)(Data[1] >> 16),
                          (LONG)(Data[2] & 65535), (LONG)(Data[2] >> 16)};
        return TRUE;
    case SetSamplerViews:
    case BindSamplerStates:
        return BindSamplers(State, Opcode, Data, Size);
    case SetPolygonStipple:
    case SetClipState:
        return Size == 32;
    case SetStreamoutTargets:
        return Size == 1 && !Data[0];
    case SetSampleMask:
        if (Size != 1) return FALSE;
        State->SampleMask = Data[0];
        return TRUE;
    case SetConstants: {
        if (Size < 2 || Size > 2 + GH_VIRGL_CONSTANTS * 4 || Size % 4 != 2 || Data[1]) return FALSE;
        if (Data[0] > 1) return Data[0] <= 5 && Size == 2;
        auto &Buffer = Context->State->Constants[Data[0]];
        if (!Buffer) {
            D3D11_BUFFER_DESC Desc = {GH_VIRGL_CONSTANTS * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(Virgl->Device->CreateBuffer(&Desc, nullptr, &Buffer))) return FALSE;
        }
        UINT32 Words[GH_VIRGL_CONSTANTS * 4] = {};
        memcpy(Words, Data + 2, (Size - 2) * 4);
        Virgl->Immediate->UpdateSubresource(Buffer.Get(), 0, nullptr, Words, 0, 0);
        return TRUE;
    }
    case SetIndexBuffer:
        if (Size == 1 && !Data[0]) {
            State->Index = {};
            return TRUE;
        }
        if (Size != 3 || !Data[0] || (Data[1] != 2 && Data[1] != 4) || Data[2] % Data[1])
            return FALSE;
        State->Index = {Data[1], Data[2], Data[0]};
        return TRUE;
    case SetVertexBuffers:
        if (Size % 3 || Size > 3 * MaxAttributes) return FALSE;
        for (UINT32 i = 0; i < MaxAttributes; i++) {
            Context->State->Buffers[i] = i * 3 < Size ?
                VertexBinding{Data[i * 3], Data[i * 3 + 1], Data[i * 3 + 2]} : VertexBinding{};
        }
        return TRUE;
    case InlineWrite: {
        if (Size < 12 || !Data[0] || Data[1] || Data[6] || Data[7] || Data[9] != 1 ||
            Data[10] != 1 || Data[8] > (Size - 11) * 4) return FALSE;
        auto Resource = Find(Context->Resources, Data[0]);
        return Resource && !Resource->Resource->Height &&
               GhVirglTransfer(Virgl, Resource->Resource, 0, Data[5], 0, Data[8], 1,
                               const_cast<UINT32 *>(Data + 11), Data[8], TRUE);
    }
    case CopyRegion:
        return Size == 13 && !Data[4] && !Data[9] && Data[12] == 1 &&
               CopyTexture(Virgl, Context, {Data[0], Data[1], Data[2], Data[3], Data[10], Data[11], 0},
                           {Data[5], Data[6], Data[7], Data[8], Data[10], Data[11], 0});
    case Blit:
        return Size == 21 && (Data[0] & ~0x1ffu) == 0 && (Data[0] & 255) == 15 &&
               !Data[8] && Data[11] == 1 && !Data[17] && Data[20] == 1 &&
               CopyTexture(Virgl, Context, {Data[3], Data[4], Data[6], Data[7], Data[9], Data[10], Data[5]},
                           {Data[12], Data[13], Data[15], Data[16], Data[18], Data[19], Data[14]},
                           Data[0] >> 8 ? TextureFilter::Linear : TextureFilter::Nearest);
    case Draw:
        return DrawVertices(Virgl, Context, Data, Size);
    case SetFramebuffer: {
        if (Size < 2 || Data[0] > 1 || Size != Data[0] + 2) return FALSE;
        const UINT32 Color = Data[0] ? Data[2] : 0;
        auto ColorSurface = Color ? Find(State->Surfaces, Color) : nullptr;
        auto DepthSurface = Data[1] ? Find(State->Surfaces, Data[1]) : nullptr;
        if ((Color && (!ColorSurface || !ColorSurface->View)) ||
            (Data[1] && (!DepthSurface || !DepthSurface->Resource->DepthView))) return FALSE;
        if (ColorSurface && DepthSurface &&
            (ColorSurface->Width != DepthSurface->Width || ColorSurface->Height != DepthSurface->Height)) return FALSE;
        State->Color = Color;
        State->Depth = Data[1];
        return TRUE;
    }
    case Clear: {
        if (Size != 8 || (Data[0] & ~(ClearColor0 | ClearDepth | ClearStencil))) return FALSE;
        if (Data[0] & ClearColor0) {
            auto Surface = State->Color ? Find(State->Surfaces, State->Color) : nullptr;
            if (Surface) {
                float Color[4];
                memcpy(Color, Data + 1, sizeof(Color));
                Virgl->Immediate->ClearRenderTargetView(Surface->View.Get(), Color);
            }
        }
        if (Data[0] & (ClearDepth | ClearStencil)) {
            auto Surface = State->Depth ? Find(State->Surfaces, State->Depth) : nullptr;
            if (Surface) {
                double Z;
                memcpy(&Z, Data + 5, sizeof(Z));
                UINT Flags = (Data[0] & ClearDepth ? D3D11_CLEAR_DEPTH : 0) |
                             (Data[0] & ClearStencil && Surface->Resource->Format == Z24S8 ? D3D11_CLEAR_STENCIL : 0);
                if (Flags) Virgl->Immediate->ClearDepthStencilView(Surface->Resource->DepthView.Get(),
                                                                   Flags, (float)Z, (UINT8)Data[7]);
            }
        }
        return TRUE;
    }
    default:
        return FALSE;
    }
}

BOOLEAN GhVirglSubmit(GH_VIRGL *Virgl, UINT32 Id, const UINT32 *Words, UINT32 Count)
{
    auto Context = *FindContext(Virgl, Id);
    if (!Context) {
        fprintf(stderr, "VirGL submit for unknown context %u\n", Id);
        return FALSE;
    }
    while (Count) {
        UINT32 Header = *Words++;
        UINT32 Size = Header >> 16;
        if (Size >= Count || !Submit(Virgl, Context, Header & 255, (Header >> 8) & 255, Words, Size)) {
            static unsigned Logged;
            if (Logged++ < 128) {
                fprintf(stderr, "VirGL rejected ctx=%u opcode=%u object=%u size=%u\n",
                        Id, Header & 255, (Header >> 8) & 255, Size);
                if (Size < Count && Size <= 13 && GetEnvironmentVariableW(L"GH_GRAPHICS_DEBUG", nullptr, 0)) {
                    for (UINT32 i = 0; i < Size; i++) fprintf(stderr, " %08x", Words[i]);
                    fprintf(stderr, "\n");
                }
            }
            return FALSE;
        }
        Count -= Size + 1;
        Words += Size;
    }
    return TRUE;
}

BOOLEAN GhVirglTransfer(GH_VIRGL *Virgl, GH_VIRGL_RESOURCE *Resource, UINT32 Level, UINT32 X, UINT32 Y,
                        UINT32 Width, UINT32 Height, void *Data, UINT32 Pitch, BOOLEAN ToHost)
{
    if (Level > Resource->LastLevel) return FALSE;
    const UINT32 Columns = max(1u, Resource->Width >> Level), Rows = max(1u, Resource->Height >> Level);
    if (Resource->DepthView || !Width || !Height || X >= Columns || Y >= Rows ||
        Width > Columns - X || Height > Rows - Y) return FALSE;
    const UINT32 RowBytes = Resource->Height ? Width * 4 : Width;
    if (Pitch < RowBytes) return FALSE;
    D3D11_BOX Box = {X, Y, 0, X + Width, Y + Height, 1};
    if (ToHost) {
        Virgl->Immediate->UpdateSubresource(Resource->Image.Get(), Level, &Box, Data, Pitch, 0);
        return TRUE;
    }

    if (!Resource->Staging) {
        if (!Resource->Height) return FALSE;
        ComPtr<ID3D11Texture2D> Texture, Staging;
        if (FAILED(Resource->Image.As(&Texture))) return FALSE;
        D3D11_TEXTURE2D_DESC Desc;
        Texture->GetDesc(&Desc);
        Desc.Usage = D3D11_USAGE_STAGING;
        Desc.BindFlags = 0;
        Desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(Virgl->Device->CreateTexture2D(&Desc, nullptr, &Staging))) return FALSE;
        Resource->Staging = Staging;
    }
    Virgl->Immediate->CopySubresourceRegion(Resource->Staging.Get(), Level, X, Y, 0,
                                           Resource->Image.Get(), Level, &Box);
    D3D11_MAPPED_SUBRESOURCE Map;
    if (FAILED(Virgl->Immediate->Map(Resource->Staging.Get(), Level, D3D11_MAP_READ, 0, &Map))) return FALSE;
    const BYTE *Row = static_cast<const BYTE *>(Map.pData) + (size_t)Y * Map.RowPitch + X * 4;
    for (UINT32 i = 0; i < Height; i++) {
        memcpy(static_cast<BYTE *>(Data) + (size_t)i * Pitch, Row + (size_t)i * Map.RowPitch, RowBytes);
    }
    Virgl->Immediate->Unmap(Resource->Staging.Get(), Level);
    return TRUE;
}

ID3D11Resource *GhVirglImage(GH_VIRGL_RESOURCE *Resource)
{
    return Resource && (Resource->Format == Bgra8 || Resource->Format == Bgrx8) && Resource->Height ?
           Resource->Image.Get() : nullptr;
}

BOOLEAN GhVirglFence(GH_VIRGL *Virgl)
{
    Virgl->Immediate->End(Virgl->Finished.Get());
    Virgl->Immediate->Flush();
    ULONGLONG Start = GetTickCount64();
    HRESULT Status;
    while ((Status = Virgl->Immediate->GetData(Virgl->Finished.Get(), nullptr, 0, 0)) == S_FALSE) {
        if (GetTickCount64() - Start >= 5000) return FALSE;
        Sleep(0);
    }
    return Status == S_OK;
}
