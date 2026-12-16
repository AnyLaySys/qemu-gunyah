/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <stdio.h>
#include <string.h>
#include <new>
#include <wrl/client.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "display-d3d11.h"

using Microsoft::WRL::ComPtr;

#define A830_COMPOSITION_VERSION 1
struct A830_COMPOSITION_IMAGE {
    VkImage image;
    VkDeviceMemory memory;
    void *data;
};
struct A830_COMPOSITION_API {
    unsigned version, size;
    HRESULT (WINAPI *create)(VkDevice, const void *, void **);
    VkResult (WINAPI *open_image)(VkDevice, void *, unsigned, A830_COMPOSITION_IMAGE *);
    void (WINAPI *close_image)(VkDevice, A830_COMPOSITION_IMAGE *);
    VkResult (WINAPI *prepare)(VkDevice, void *, void *, unsigned *);
    VkResult (WINAPI *ready)(VkDevice);
    void (WINAPI *finish)(VkDevice);
};
typedef const A830_COMPOSITION_API *(VKAPI_PTR *A830_GET_COMPOSITION_API)(void);

struct VK_CONTEXT {
    HMODULE Dll = nullptr;
    VkInstance Instance = VK_NULL_HANDLE;
    VkPhysicalDevice Physical = VK_NULL_HANDLE;
    VkDevice Device = VK_NULL_HANDLE;
    VkQueue Queue = VK_NULL_HANDLE;
    UINT32 QueueFamily = 0;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
    PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
    PFN_vkCreateBuffer CreateBuffer = nullptr;
    PFN_vkDestroyBuffer DestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT = nullptr;
    PFN_vkAllocateMemory AllocateMemory = nullptr;
    PFN_vkFreeMemory FreeMemory = nullptr;
    PFN_vkBindBufferMemory BindBufferMemory = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkResetCommandPool ResetCommandPool = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
    PFN_vkCreateFence CreateFence = nullptr;
    PFN_vkDestroyFence DestroyFence = nullptr;
    PFN_vkWaitForFences WaitForFences = nullptr;
    PFN_vkResetFences ResetFences = nullptr;
};

struct VK_COMPOSITION {
    VK_CONTEXT Vk;
    const A830_COMPOSITION_API *Api = nullptr;
    A830_COMPOSITION_IMAGE Targets[2] = {};
    VkCommandPool Pool = VK_NULL_HANDLE;
    VkCommandBuffer Command = VK_NULL_HANDLE;
    VkBuffer Marker = VK_NULL_HANDLE;
    VkDeviceMemory Memory = VK_NULL_HANDLE;
    VkFence Fence = VK_NULL_HANDLE;
};

struct VK_PRESENTER : VK_CONTEXT {
    VK_COMPOSITION Composition;
    VkBuffer ApertureBuf = VK_NULL_HANDLE;
    VkDeviceMemory ApertureMem = VK_NULL_HANDLE;
    const UINT8 *ApertureBase = nullptr;
    UINT64 ApertureSize = 0;
    A830_COMPOSITION_IMAGE Targets[2] = {};
    VkCommandPool Pool = VK_NULL_HANDLE;
    VkCommandBuffer Cmd = VK_NULL_HANDLE;
    VkFence Fence = VK_NULL_HANDLE;
    BOOL Ready = FALSE;
};

struct A830_SHARED_IMAGE {
    void *Token;
    UINT64 Address;
    UINT32 Size, Pitch;
};

struct GH_D3D11 {
    ComPtr<ID3D11Device> Device;
    ComPtr<ID3D11DeviceContext> Context;
    ComPtr<IDXGIFactory2> Factory;
    ComPtr<IDCompositionDevice> Composition;
    ComPtr<IDCompositionTarget> Target;
    ComPtr<IDCompositionVisual> Visual;
    ComPtr<IDXGISwapChain1> Chain;
    ComPtr<ID3D11Texture2D> Buffer;
    HANDLE FrameReady = nullptr;
    BOOL FrameAvailable = FALSE;
    UINT32 Width = 0, Height = 0;
    RECT Viewport = {};
    BOOL UsingVk = FALSE;
    BOOL PresentedVk = FALSE;
    VK_PRESENTER Vk;
};

static void VkCloseTargets(VK_PRESENTER *Vk)
{
    auto &Native = Vk->Composition;
    if (Vk->Targets[0].image || Vk->Targets[1].image) Vk->QueueWaitIdle(Vk->Queue);
    if (Native.Targets[0].image || Native.Targets[1].image) Native.Vk.QueueWaitIdle(Native.Vk.Queue);
    auto DestroyImage = Vk->Device && Vk->GetDeviceProcAddr ?
        (PFN_vkDestroyImage)Vk->GetDeviceProcAddr(Vk->Device, "vkDestroyImage") : nullptr;
    for (unsigned i = 0; i < 2; i++) {
        auto &Target = Vk->Targets[i];
        if (Target.image) DestroyImage(Vk->Device, Target.image, nullptr);
        if (Target.memory) Vk->FreeMemory(Vk->Device, Target.memory, nullptr);
        Target = {};
        if (Native.Targets[i].image || Native.Targets[i].data) {
            Native.Api->close_image(Native.Vk.Device, &Native.Targets[i]);
            Native.Targets[i] = {};
        }
    }
}

static void VkDestroyDevice(VK_CONTEXT *Context)
{
    if (Context->Device && Context->DestroyDevice) Context->DestroyDevice(Context->Device, nullptr);
    if (Context->Instance && Context->DestroyInstance) Context->DestroyInstance(Context->Instance, nullptr);
    if (Context->Dll) FreeLibrary(Context->Dll);
    *Context = {};
}

static void VkDestroy(VK_PRESENTER *Vk)
{
    VkCloseTargets(Vk);
    if (Vk->Fence) Vk->DestroyFence(Vk->Device, Vk->Fence, nullptr);
    if (Vk->Pool) Vk->DestroyCommandPool(Vk->Device, Vk->Pool, nullptr);
    if (Vk->ApertureBuf) Vk->DestroyBuffer(Vk->Device, Vk->ApertureBuf, nullptr);
    if (Vk->ApertureMem) Vk->FreeMemory(Vk->Device, Vk->ApertureMem, nullptr);
    auto &Native = Vk->Composition;
    if (Native.Fence) Native.Vk.DestroyFence(Native.Vk.Device, Native.Fence, nullptr);
    if (Native.Pool) Native.Vk.DestroyCommandPool(Native.Vk.Device, Native.Pool, nullptr);
    if (Native.Marker) Native.Vk.DestroyBuffer(Native.Vk.Device, Native.Marker, nullptr);
    if (Native.Memory) Native.Vk.FreeMemory(Native.Vk.Device, Native.Memory, nullptr);
    VkDestroyDevice(&Native.Vk);
    VkDestroyDevice(Vk);
    *Vk = {};
}

static BOOL VkInitDevice(VK_CONTEXT *Vk, bool ImportHost)
{
    if (ImportHost) {
        Vk->Dll = LoadLibraryExW(L"gh-turnip.dll", nullptr,
                                 LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!Vk->Dll) return FALSE;
    } else {
        if (!GetModuleHandleExW(0, L"vulkan_freedreno.dll", &Vk->Dll)) return FALSE;
    }
    Vk->GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(Vk->Dll, "vk_icdGetInstanceProcAddr");
    if (!Vk->GetInstanceProcAddr) {
        return FALSE;
    }

    {
        auto createInstance = (PFN_vkCreateInstance)Vk->GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
        if (!createInstance) {
            return FALSE;
        }
        VkApplicationInfo app = {};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instInfo = {};
        instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo = &app;
        if (createInstance(&instInfo, nullptr, &Vk->Instance) != VK_SUCCESS) {
            return FALSE;
        }
    }

    Vk->DestroyInstance = (PFN_vkDestroyInstance)Vk->GetInstanceProcAddr(Vk->Instance, "vkDestroyInstance");
    {
        auto enumPhys = (PFN_vkEnumeratePhysicalDevices)Vk->GetInstanceProcAddr(Vk->Instance, "vkEnumeratePhysicalDevices");
        auto getQProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)Vk->GetInstanceProcAddr(Vk->Instance, "vkGetPhysicalDeviceQueueFamilyProperties");
        auto createDevice = (PFN_vkCreateDevice)Vk->GetInstanceProcAddr(Vk->Instance, "vkCreateDevice");
        auto getDevProc = (PFN_vkGetDeviceProcAddr)Vk->GetInstanceProcAddr(Vk->Instance, "vkGetDeviceProcAddr");
        if (!enumPhys || !getQProps || !createDevice || !getDevProc) {
            return FALSE;
        }

        UINT32 count = 1;
        if (enumPhys(Vk->Instance, &count, &Vk->Physical) < 0 || !count) {
            return FALSE;
        }

        UINT32 qCount = 0;
        getQProps(Vk->Physical, &qCount, nullptr);
        if (!qCount || qCount > 16) {
            return FALSE;
        }
        VkQueueFamilyProperties qProps[16] = {};
        getQProps(Vk->Physical, &qCount, qProps);
        Vk->QueueFamily = UINT32_MAX;
        for (UINT32 i = 0; i < qCount; i++) {
            if (qProps[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT)) {
                Vk->QueueFamily = i;
                break;
            }
        }
        if (Vk->QueueFamily == UINT32_MAX) {
            return FALSE;
        }

        float priority = 1.0f;
        VkDeviceQueueCreateInfo qInfo = {};
        qInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qInfo.queueFamilyIndex = Vk->QueueFamily;
        qInfo.queueCount = 1;
        qInfo.pQueuePriorities = &priority;

        const char *exts[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
        VkDeviceCreateInfo devInfo = {};
        devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        devInfo.queueCreateInfoCount = 1;
        devInfo.pQueueCreateInfos = &qInfo;
        devInfo.enabledExtensionCount = ImportHost ? 1 : 0;
        devInfo.ppEnabledExtensionNames = ImportHost ? exts : nullptr;
        if (createDevice(Vk->Physical, &devInfo, nullptr, &Vk->Device) != VK_SUCCESS) {
            return FALSE;
        }

#define LOAD_DEV(field, name) \
        if (!(Vk->field = (decltype(Vk->field))getDevProc(Vk->Device, name))) return FALSE
        LOAD_DEV(DestroyDevice, "vkDestroyDevice");
        LOAD_DEV(GetDeviceQueue, "vkGetDeviceQueue");
        LOAD_DEV(CreateBuffer, "vkCreateBuffer");
        LOAD_DEV(DestroyBuffer, "vkDestroyBuffer");
        LOAD_DEV(GetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
        if (ImportHost) {
            LOAD_DEV(GetMemoryHostPointerPropertiesEXT, "vkGetMemoryHostPointerPropertiesEXT");
        }
        Vk->GetDeviceProcAddr = getDevProc;
        LOAD_DEV(AllocateMemory, "vkAllocateMemory");
        LOAD_DEV(FreeMemory, "vkFreeMemory");
        LOAD_DEV(BindBufferMemory, "vkBindBufferMemory");
        LOAD_DEV(CreateCommandPool, "vkCreateCommandPool");
        LOAD_DEV(DestroyCommandPool, "vkDestroyCommandPool");
        LOAD_DEV(AllocateCommandBuffers, "vkAllocateCommandBuffers");
        LOAD_DEV(ResetCommandPool, "vkResetCommandPool");
        LOAD_DEV(BeginCommandBuffer, "vkBeginCommandBuffer");
        LOAD_DEV(EndCommandBuffer, "vkEndCommandBuffer");
        LOAD_DEV(CmdPipelineBarrier, "vkCmdPipelineBarrier");
        LOAD_DEV(CmdCopyBufferToImage, "vkCmdCopyBufferToImage");
        LOAD_DEV(QueueSubmit, "vkQueueSubmit");
        LOAD_DEV(QueueWaitIdle, "vkQueueWaitIdle");
        LOAD_DEV(CreateFence, "vkCreateFence");
        LOAD_DEV(DestroyFence, "vkDestroyFence");
        LOAD_DEV(WaitForFences, "vkWaitForFences");
        LOAD_DEV(ResetFences, "vkResetFences");
#undef LOAD_DEV
    }

    Vk->GetDeviceQueue(Vk->Device, Vk->QueueFamily, 0, &Vk->Queue);

    return TRUE;
}

static UINT32 FirstVkMemoryType(UINT32 Bits)
{
    UINT32 Type = 0;
    while (Type < 32 && !(Bits & (1u << Type))) Type++;
    return Type;
}

static VkResult VkMakeCommand(VK_CONTEXT *Vk, VkCommandPool *Pool, VkCommandBuffer *Command, VkFence *Fence)
{
    VkCommandPoolCreateInfo PoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    PoolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    PoolInfo.queueFamilyIndex = Vk->QueueFamily;
    VkResult Result = Vk->CreateCommandPool(Vk->Device, &PoolInfo, nullptr, Pool);
    if (Result != VK_SUCCESS) return Result;
    VkCommandBufferAllocateInfo CmdInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    CmdInfo.commandPool = *Pool;
    CmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    CmdInfo.commandBufferCount = 1;
    Result = Vk->AllocateCommandBuffers(Vk->Device, &CmdInfo, Command);
    if (Result != VK_SUCCESS) return Result;
    VkFenceCreateInfo FenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return Vk->CreateFence(Vk->Device, &FenceInfo, nullptr, Fence);
}

static BOOL VkInitComposition(VK_COMPOSITION *Native)
{
    VK_CONTEXT *Vk = &Native->Vk;
    if (!VkInitDevice(Vk, false)) return FALSE;
    auto GetApi = (A830_GET_COMPOSITION_API)Vk->GetInstanceProcAddr(Vk->Instance, "vkGetA830CompositionInterface");
    Native->Api = GetApi ? GetApi() : nullptr;
    if (!Native->Api || Native->Api->version != A830_COMPOSITION_VERSION ||
        Native->Api->size != sizeof(*Native->Api)) return FALSE;

    auto Fill = (PFN_vkCmdFillBuffer)Vk->GetDeviceProcAddr(Vk->Device, "vkCmdFillBuffer");
    if (!Fill || VkMakeCommand(Vk, &Native->Pool, &Native->Command, &Native->Fence) != VK_SUCCESS) return FALSE;

    VkBufferCreateInfo Buffer = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    Buffer.size = 4;
    Buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (Vk->CreateBuffer(Vk->Device, &Buffer, nullptr, &Native->Marker) != VK_SUCCESS) return FALSE;
    VkMemoryRequirements Requirements;
    Vk->GetBufferMemoryRequirements(Vk->Device, Native->Marker, &Requirements);
    VkMemoryAllocateInfo Memory = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    Memory.allocationSize = Requirements.size;
    Memory.memoryTypeIndex = FirstVkMemoryType(Requirements.memoryTypeBits);
    if (Memory.memoryTypeIndex == 32 ||
        Vk->AllocateMemory(Vk->Device, &Memory, nullptr, &Native->Memory) != VK_SUCCESS ||
        Vk->BindBufferMemory(Vk->Device, Native->Marker, Native->Memory, 0) != VK_SUCCESS) return FALSE;
    VkCommandBufferBeginInfo Begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (Vk->BeginCommandBuffer(Native->Command, &Begin) != VK_SUCCESS) return FALSE;
    Fill(Native->Command, Native->Marker, 0, 4, 0);
    return Vk->EndCommandBuffer(Native->Command) == VK_SUCCESS;
}

static BOOL VkInit(VK_PRESENTER *Vk, void *Base, UINT64 Size)
{
    Vk->ApertureBase = (const UINT8 *)Base;
    Vk->ApertureSize = Size;
    if (!Base || !Size || ((uintptr_t)Base & 4095) || (Size & 4095)) return FALSE;
    if (!VkInitDevice(Vk, true) || !VkInitComposition(&Vk->Composition)) goto fail;

    {
        VkExternalMemoryBufferCreateInfo extBuf = {};
        extBuf.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        extBuf.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;

        VkBufferCreateInfo bufInfo = {};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.pNext = &extBuf;
        bufInfo.size = Size;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (Vk->CreateBuffer(Vk->Device, &bufInfo, nullptr, &Vk->ApertureBuf) != VK_SUCCESS) {
            goto fail;
        }

        VkMemoryRequirements req = {};
        Vk->GetBufferMemoryRequirements(Vk->Device, Vk->ApertureBuf, &req);
        if (req.size > Size) {
            goto fail;
        }

        VkMemoryHostPointerPropertiesEXT hostProps = {};
        hostProps.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
        if (Vk->GetMemoryHostPointerPropertiesEXT(
                Vk->Device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                Base, &hostProps) != VK_SUCCESS) {
            goto fail;
        }

        UINT32 mask = req.memoryTypeBits & hostProps.memoryTypeBits;
        UINT32 memType = 0;
        while (memType < 32 && !(mask & (1u << memType))) {
            memType++;
        }
        if (memType >= 32) {
            goto fail;
        }

        VkImportMemoryHostPointerInfoEXT importInfo = {};
        importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
        importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        importInfo.pHostPointer = Base;

        VkMemoryAllocateInfo allocInfo = {};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &importInfo;
        allocInfo.allocationSize = Size;
        allocInfo.memoryTypeIndex = memType;
        if (Vk->AllocateMemory(Vk->Device, &allocInfo, nullptr, &Vk->ApertureMem) != VK_SUCCESS) {
            goto fail;
        }
        if (Vk->BindBufferMemory(Vk->Device, Vk->ApertureBuf, Vk->ApertureMem, 0) != VK_SUCCESS) {
            goto fail;
        }
    }

    if (VkMakeCommand(Vk, &Vk->Pool, &Vk->Cmd, &Vk->Fence) != VK_SUCCESS) goto fail;

    Vk->Ready = TRUE;
    fprintf(stderr, "Vulkan presentation imported the %llu MiB GPU aperture\n",
            (unsigned long long)(Size >> 20));
    return TRUE;

fail:
    VkDestroy(Vk);
    Vk->ApertureBase = (const UINT8 *)Base;
    Vk->ApertureSize = Size;
    return FALSE;
}

HRESULT GhD3dOpen(HWND Window, GH_D3D11 **Out)
{
    auto D3d = new (std::nothrow) GH_D3D11;
    if (!D3d) {
        return E_OUTOFMEMORY;
    }

    ComPtr<IDXGIDevice> Dxgi;
    ComPtr<IDXGIAdapter> Adapter;
    HRESULT Status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &D3d->Device, nullptr, &D3d->Context);
    ComPtr<ID3D11Multithread> Multithread;
    if (SUCCEEDED(Status)) Status = D3d->Context.As(&Multithread);
    if (SUCCEEDED(Status)) Multithread->SetMultithreadProtected(TRUE);
    if (SUCCEEDED(Status)) Status = D3d->Device.As(&Dxgi);
    if (SUCCEEDED(Status)) Status = Dxgi->GetAdapter(&Adapter);
    if (SUCCEEDED(Status)) Status = Adapter->GetParent(IID_PPV_ARGS(&D3d->Factory));
    if (SUCCEEDED(Status)) {
        Status = DCompositionCreateDevice(Dxgi.Get(), IID_PPV_ARGS(&D3d->Composition));
    }
    if (SUCCEEDED(Status)) Status = D3d->Composition->CreateTargetForHwnd(Window, TRUE, &D3d->Target);
    if (SUCCEEDED(Status)) Status = D3d->Composition->CreateVisual(&D3d->Visual);
    if (SUCCEEDED(Status)) Status = D3d->Target->SetRoot(D3d->Visual.Get());
    if (SUCCEEDED(Status)) {
        Status = D3d->Visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    if (FAILED(Status)) {
        delete D3d;
        return Status;
    }
    *Out = D3d;
    return S_OK;
}

void GhD3dSetAperture(GH_D3D11 *D3d, void *Base, UINT64 Size)
{
    if (!D3d) {
        return;
    }
    if (!VkInit(&D3d->Vk, Base, Size)) {
        fprintf(stderr, "Zero-copy Vulkan GPU presentation unavailable; falling back to D3D11\n");
    }
}

HANDLE GhD3dFrameReady(GH_D3D11 *D3d)
{
    return D3d && !D3d->FrameAvailable ? D3d->FrameReady : nullptr;
}

void GhD3dFrameAvailable(GH_D3D11 *D3d)
{
    D3d->FrameAvailable = TRUE;
}

static HRESULT AcquireFrame(GH_D3D11 *D3d)
{
    if (D3d->FrameAvailable) {
        D3d->FrameAvailable = FALSE;
        return S_OK;
    }
    DWORD Ready = WaitForSingleObject(D3d->FrameReady, 0);
    return Ready == WAIT_OBJECT_0 ? S_OK :
           Ready == WAIT_TIMEOUT ? DXGI_ERROR_WAS_STILL_DRAWING : HRESULT_FROM_WIN32(GetLastError());
}

static VkResult VkOpenTarget(VK_PRESENTER *Vk, IDXGISwapChain1 *Chain,
                             UINT32 Index, UINT32 Width, UINT32 Height)
{
    auto &Native = Vk->Composition;
    auto &NativeTarget = Native.Targets[Index];
    VkResult Result = Native.Api->open_image(Native.Vk.Device, Chain, Index, &NativeTarget);
    if (Result != VK_SUCCESS) return Result;

    const auto *Shared = static_cast<const A830_SHARED_IMAGE *>(NativeTarget.data);
    if (!Shared || !Shared->Address) return VK_ERROR_INVALID_EXTERNAL_HANDLE;

    auto CreateImage = (PFN_vkCreateImage)Vk->GetDeviceProcAddr(Vk->Device, "vkCreateImage");
    auto Requirements = (PFN_vkGetImageMemoryRequirements)Vk->GetDeviceProcAddr(Vk->Device, "vkGetImageMemoryRequirements");
    auto Layout = (PFN_vkGetImageSubresourceLayout)Vk->GetDeviceProcAddr(Vk->Device, "vkGetImageSubresourceLayout");
    auto BindImage = (PFN_vkBindImageMemory)Vk->GetDeviceProcAddr(Vk->Device, "vkBindImageMemory");
    if (!CreateImage || !Requirements || !Layout || !BindImage) return VK_ERROR_INITIALIZATION_FAILED;

    VkImageCreateInfo Image = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    Image.imageType = VK_IMAGE_TYPE_2D;
    Image.format = VK_FORMAT_B8G8R8A8_UNORM;
    Image.extent = {Width, Height, 1};
    Image.mipLevels = 1;
    Image.arrayLayers = 1;
    Image.samples = VK_SAMPLE_COUNT_1_BIT;
    Image.tiling = VK_IMAGE_TILING_LINEAR;
    Image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    auto &Target = Vk->Targets[Index];
    Result = CreateImage(Vk->Device, &Image, nullptr, &Target.image);
    if (Result != VK_SUCCESS) return Result;

    VkMemoryRequirements Need;
    VkImageSubresource Subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout Actual;
    Requirements(Vk->Device, Target.image, &Need);
    Layout(Vk->Device, Target.image, &Subresource, &Actual);
    UINT32 Type = FirstVkMemoryType(Need.memoryTypeBits);
    if (Actual.offset || Actual.rowPitch != Shared->Pitch || Need.size > Shared->Size || Type == 32) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }

    VkMemoryOpaqueCaptureAddressAllocateInfo Address = {VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO};
    Address.opaqueCaptureAddress = Shared->Address;
    VkMemoryDedicatedAllocateInfo Dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    Dedicated.pNext = &Address;
    Dedicated.image = Target.image;
    VkMemoryAllocateInfo Memory = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    Memory.pNext = &Dedicated;
    Memory.allocationSize = Shared->Size;
    Memory.memoryTypeIndex = Type;
    Result = Vk->AllocateMemory(Vk->Device, &Memory, nullptr, &Target.memory);
    return Result == VK_SUCCESS ? BindImage(Vk->Device, Target.image, Target.memory, 0) : Result;
}

static VkResult VkSubmitAndWait(VK_CONTEXT *Vk, VkCommandBuffer Command, VkFence Fence)
{
    VkSubmitInfo Submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    Submit.commandBufferCount = 1;
    Submit.pCommandBuffers = &Command;
    VkResult Result = Vk->ResetFences(Vk->Device, 1, &Fence);
    if (Result == VK_SUCCESS) Result = Vk->QueueSubmit(Vk->Queue, 1, &Submit, Fence);
    if (Result == VK_SUCCESS) Result = Vk->WaitForFences(Vk->Device, 1, &Fence, VK_TRUE, 100000000ULL);
    return Result;
}

static HRESULT SetScanout(GH_D3D11 *D3d, UINT32 Width, UINT32 Height, BOOL UseVk)
{
    VkCloseTargets(&D3d->Vk);
    if (D3d->FrameReady) {
        CloseHandle(D3d->FrameReady);
        D3d->FrameReady = nullptr;
    }
    D3d->Buffer.Reset();
    D3d->Chain.Reset();
    D3d->FrameAvailable = FALSE;
    D3d->UsingVk = FALSE;
    D3d->PresentedVk = FALSE;

    if (Width && Height) {
        DXGI_SWAP_CHAIN_DESC1 Desc = {};
        Desc.Width = Width;
        Desc.Height = Height;
        Desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        Desc.SampleDesc.Count = 1;
        Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        Desc.BufferCount = 2;
        Desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        Desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        Desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

        HRESULT Status = E_FAIL;
        if (UseVk && D3d->Vk.Ready) {
            IDXGISwapChain1 *RawChain = nullptr;
            auto &Native = D3d->Vk.Composition;
            Status = Native.Api->create(Native.Vk.Device, &Desc, reinterpret_cast<void **>(&RawChain));
            if (SUCCEEDED(Status)) {
                D3d->Chain.Attach(RawChain);
                VkResult Vr = VkOpenTarget(&D3d->Vk, D3d->Chain.Get(), 0, Width, Height);
                if (Vr == VK_SUCCESS) {
                    Vr = VkOpenTarget(&D3d->Vk, D3d->Chain.Get(), 1, Width, Height);
                }
                if (Vr != VK_SUCCESS) {
                    fprintf(stderr, "Zero-copy Vulkan swapchain open_image failed (%d); falling back to D3D11\n", (int)Vr);
                    VkCloseTargets(&D3d->Vk);
                    D3d->Chain.Reset();
                    D3d->Vk.Ready = FALSE;
                    Status = E_FAIL;
                } else {
                    D3d->UsingVk = TRUE;
                }
            } else {
                fprintf(stderr, "Zero-copy Vulkan swapchain create failed (0x%08lx); falling back to D3D11\n",
                        (unsigned long)Status);
                D3d->Vk.Ready = FALSE;
            }
        }
        if (!D3d->UsingVk) {
            Status = D3d->Factory->CreateSwapChainForComposition(
                D3d->Device.Get(), &Desc, nullptr, &D3d->Chain);
            if (SUCCEEDED(Status)) {
                Status = D3d->Chain->GetBuffer(0, IID_PPV_ARGS(&D3d->Buffer));
            }
        }
        ComPtr<IDXGISwapChain2> Chain2;
        if (SUCCEEDED(Status)) Status = D3d->Chain.As(&Chain2);
        if (SUCCEEDED(Status)) Status = Chain2->SetMaximumFrameLatency(1);
        if (FAILED(Status)) {
            VkCloseTargets(&D3d->Vk);
            D3d->Buffer.Reset();
            D3d->Chain.Reset();
            D3d->UsingVk = FALSE;
            return Status;
        }
        D3d->FrameReady = Chain2->GetFrameLatencyWaitableObject();
        if (!D3d->FrameReady) {
            VkCloseTargets(&D3d->Vk);
            D3d->Buffer.Reset();
            D3d->Chain.Reset();
            D3d->UsingVk = FALSE;
            return E_FAIL;
        }
    }
    D3d->Width = Width;
    D3d->Height = Height;
    HRESULT Status = D3d->Visual->SetContent(D3d->Chain.Get());
    if (SUCCEEDED(Status)) Status = D3d->Composition->Commit();
    if (SUCCEEDED(Status) && D3d->UsingVk) {
        fprintf(stderr, "Vulkan composition swapchain active (%ux%u)\n", Width, Height);
    }
    return Status;
}

static HRESULT UpdateViewport(GH_D3D11 *D3d, UINT32 Width, UINT32 Height, RECT Viewport)
{
    if (EqualRect(&D3d->Viewport, &Viewport)) {
        return S_OK;
    }
    D2D_MATRIX_3X2_F Transform = {};
    Transform._11 = float(Viewport.right - Viewport.left) / Width;
    Transform._22 = float(Viewport.bottom - Viewport.top) / Height;
    Transform._31 = float(Viewport.left);
    Transform._32 = float(Viewport.top);
    HRESULT Status = D3d->Visual->SetTransform(Transform);
    if (SUCCEEDED(Status)) Status = D3d->Composition->Commit();
    if (SUCCEEDED(Status)) {
        D3d->Viewport = Viewport;
    }
    return Status;
}

HRESULT GhD3dPresent(GH_D3D11 *D3d, const UINT32 *Pixels, UINT32 Pitch,
                     UINT32 Width, UINT32 Height, RECT Viewport, BOOL Changed,
                     ID3D11Resource *Image, UINT32 X, UINT32 Y)
{
    if (D3d->Width != Width || D3d->Height != Height || (Width && Height && D3d->UsingVk)) {
        HRESULT Status = SetScanout(D3d, Width, Height, FALSE);
        if (FAILED(Status)) {
            return Status;
        }
        D3d->Viewport = {};
        Changed = TRUE;
    }
    if ((!Pixels && !Image) || IsRectEmpty(&Viewport)) {
        return S_OK;
    }
    HRESULT Status = UpdateViewport(D3d, Width, Height, Viewport);
    if (FAILED(Status)) {
        return Status;
    }
    if (Changed) {
        Status = AcquireFrame(D3d);
        if (FAILED(Status)) return Status;
        if (Image) {
            D3D11_BOX Box = {X, Y, 0, X + Width, Y + Height, 1};
            D3d->Context->CopySubresourceRegion(D3d->Buffer.Get(), 0, 0, 0, 0, Image, 0, &Box);
        } else {
            D3d->Context->UpdateSubresource(D3d->Buffer.Get(), 0, nullptr, Pixels, Pitch, 0);
        }
        Status = D3d->Chain->Present(1, 0);
        if (Status == DXGI_ERROR_DEVICE_REMOVED || Status == DXGI_ERROR_DEVICE_RESET) {
            fprintf(stderr, "D3D11 device removed reason %#lx\n",
                    (unsigned long)D3d->Device->GetDeviceRemovedReason());
        }
        return Status;
    }
    return S_OK;
}

HRESULT GhD3dPresentAperture(GH_D3D11 *D3d, UINT64 Offset, UINT32 Pitch,
                             UINT32 Width, UINT32 Height, RECT Viewport,
                             BOOL Changed)
{
    VK_PRESENTER *Vk = &D3d->Vk;
    if (!Vk->Ready) {
        const UINT32 *Pixels = (Vk->ApertureBase && Offset < Vk->ApertureSize) ?
                               (const UINT32 *)(Vk->ApertureBase + Offset) : nullptr;
        return GhD3dPresent(D3d, Pixels, Pitch, Width, Height, Viewport, Changed, nullptr, 0, 0);
    }
    if (D3d->Width != Width || D3d->Height != Height || !D3d->UsingVk) {
        HRESULT Status = SetScanout(D3d, Width, Height, TRUE);
        if (FAILED(Status)) {
            return Status;
        }
        if (!D3d->UsingVk) {
            const UINT32 *Pixels = (Vk->ApertureBase && Offset < Vk->ApertureSize) ?
                                   (const UINT32 *)(Vk->ApertureBase + Offset) : nullptr;
            return GhD3dPresent(D3d, Pixels, Pitch, Width, Height, Viewport, TRUE, nullptr, 0, 0);
        }
        D3d->Viewport = {};
        Changed = TRUE;
    }
    if (!Width || !Height || IsRectEmpty(&Viewport)) {
        return S_OK;
    }
    HRESULT Status = UpdateViewport(D3d, Width, Height, Viewport);
    if (FAILED(Status)) {
        return Status;
    }
    if (!Changed) {
        return S_OK;
    }

    UINT64 CopyBytes = (UINT64)Pitch * (Height - 1) + (UINT64)Width * 4;
    if (Offset > Vk->ApertureSize || CopyBytes > Vk->ApertureSize - Offset || Pitch < Width * 4 || (Pitch | Offset) % 4) {
        return S_OK;
    }

    Status = AcquireFrame(D3d);
    if (FAILED(Status)) return Status;

    auto &Native = Vk->Composition;
    unsigned TargetIdx = 0;
    VkResult Vr = Native.Api->prepare(Native.Vk.Device, Native.Targets[0].data, Native.Targets[1].data, &TargetIdx);
    const bool Prepared = Vr == VK_SUCCESS;
    if (Prepared && TargetIdx < 2) {
        Vr = VkSubmitAndWait(&Native.Vk, Native.Command, Native.Fence);
        if (Vr == VK_SUCCESS) Vr = Vk->ResetCommandPool(Vk->Device, Vk->Pool, 0);
    } else if (Prepared) {
        Vr = VK_ERROR_OUT_OF_DATE_KHR;
    }

    VkCommandBuffer Cmd = Vk->Cmd;
    VkCommandBufferBeginInfo Begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    Begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (Vr == VK_SUCCESS) Vr = Vk->BeginCommandBuffer(Cmd, &Begin);
    if (Vr != VK_SUCCESS) {
        if (Prepared) Native.Api->finish(Native.Vk.Device);
        if (Vr == VK_ERROR_OUT_OF_DATE_KHR) {
            HRESULT Recreate = SetScanout(D3d, Width, Height, TRUE);
            return SUCCEEDED(Recreate) ? DXGI_ERROR_WAS_STILL_DRAWING : Recreate;
        }
        fprintf(stderr, "Vulkan acquire failed (%d); falling back to D3D11\n", (int)Vr);
        Vk->Ready = FALSE;
        return GhD3dPresentAperture(D3d, Offset, Pitch, Width, Height, Viewport, TRUE);
    }

    VkBufferMemoryBarrier BufBarrier = {};
    BufBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    BufBarrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    BufBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    BufBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    BufBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    BufBarrier.buffer = Vk->ApertureBuf;
    BufBarrier.offset = Offset;
    BufBarrier.size = CopyBytes;

    VkImageMemoryBarrier PreImg = {};
    PreImg.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    PreImg.srcAccessMask = 0;
    PreImg.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    PreImg.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    PreImg.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    PreImg.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    PreImg.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    PreImg.image = Vk->Targets[TargetIdx].image;
    PreImg.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    Vk->CmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 1, &BufBarrier, 1, &PreImg);

    VkBufferImageCopy Region = {};
    Region.bufferOffset = Offset;
    Region.bufferRowLength = Pitch / 4;
    Region.bufferImageHeight = 0;
    Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    Region.imageOffset = {0, 0, 0};
    Region.imageExtent = {Width, Height, 1};
    Vk->CmdCopyBufferToImage(Cmd, Vk->ApertureBuf, Vk->Targets[TargetIdx].image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Region);

    VkImageMemoryBarrier PostImg = {};
    PostImg.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    PostImg.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    PostImg.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    PostImg.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    PostImg.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    PostImg.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    PostImg.image = Vk->Targets[TargetIdx].image;
    PostImg.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    Vk->CmdPipelineBarrier(Cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &PostImg);

    Vr = Vk->EndCommandBuffer(Cmd);
    if (Vr == VK_SUCCESS) Vr = VkSubmitAndWait(Vk, Cmd, Vk->Fence);
    if (Vr == VK_SUCCESS) Vr = Native.Api->ready(Native.Vk.Device);
    if (Vr == VK_SUCCESS) Status = D3d->Chain->Present(1, 0);
    Native.Api->finish(Native.Vk.Device);
    if (Vr == VK_SUCCESS) {
        if (Status == S_OK && !D3d->PresentedVk) {
            D3d->PresentedVk = TRUE;
            fprintf(stderr, "Vulkan composition presented its first frame (%ux%u)\n", Width, Height);
        }
        return Status;
    }
    fprintf(stderr, "Vulkan copy or presentation sync failed (%d); falling back to D3D11\n", (int)Vr);
    Vk->Ready = FALSE;
    return GhD3dPresentAperture(D3d, Offset, Pitch, Width, Height, Viewport, TRUE);
}

void GhD3dGetDevice(GH_D3D11 *D3d, ID3D11Device **Device, ID3D11DeviceContext **Context)
{
    D3d->Device.CopyTo(Device);
    D3d->Context.CopyTo(Context);
}

void GhD3dClose(GH_D3D11 *D3d)
{
    if (!D3d) {
        return;
    }
    VkCloseTargets(&D3d->Vk);
    if (D3d->FrameReady) {
        CloseHandle(D3d->FrameReady);
    }
    D3d->Buffer.Reset();
    D3d->Chain.Reset();
    VkDestroy(&D3d->Vk);
    delete D3d;
}
