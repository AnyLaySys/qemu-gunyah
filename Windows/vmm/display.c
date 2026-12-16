/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <windowsx.h>
#define COBJMACROS
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "virtio.h"
#include "display.h"
#include "display-d3d11.h"

enum { EV_SYN, EV_KEY, EV_REL, EV_ABS, EV_LED = 17, EV_REP = 20 };
enum { BTN_LEFT = 0x110, AXIS_MAX = 32767 };

typedef struct { UINT16 Type, Code; INT32 Value; } INPUT_EVENT;

typedef struct {
    SRWLOCK Lock;
    UINT8 Config[136], Down[BTN_LEFT + 3];
    INPUT_EVENT Events[256];
    unsigned First, Count;
    BOOLEAN Tablet;
} GH_INPUT;

struct GH_DISPLAY {
    HWND Window;
    GH_D3D11 *D3d;
    HANDLE WakeEvent;
    SRWLOCK FrameLock;
    GH_INPUT Keyboard, Tablet;
    const UINT32 *Pixels;
    ID3D11Resource *Image;
    UINT64 ApertureOffset, FrameSeq;
    UINT32 X, Y;
    UINT32 Pitch, Width, Height;
    BOOLEAN UseAperture, Updated, PendingRetry;
    int Wheel;
};

static void WriteInputConfig(GH_VIRTIO *Device, UINT32 Offset, UINT32 Value)
{
    GH_INPUT *Input = Device->Backend;
    AcquireSRWLockExclusive(&Input->Lock);
    UINT8 *Config = Input->Config, *Data = Config + 8;
    if (Offset > 1) {
        ReleaseSRWLockExclusive(&Input->Lock);
        return;
    }
    Config[Offset] = (UINT8)Value;
    memset(Config + 2, 0, sizeof(Input->Config) - 2);
    switch (Config[0]) {
    case 1: {
        const char *Name = Input->Tablet ? "Virtio Tablet" : "Virtio Keyboard";
        Config[2] = (UINT8)strlen(Name);
        memcpy(Data, Name, Config[2]);
        break;
    }
    case 3:
        Data[0] = 6;
        Config[2] = 8;
        break;
    case 0x11:
        switch (Config[1]) {
        case EV_KEY:
            if (Input->Tablet) {
                Data[BTN_LEFT / 8] = 7;
                Config[2] = BTN_LEFT / 8 + 1;
            } else {
                memset(Data, 0xff, 16);
                Data[0] &= ~1;
                Config[2] = 16;
            }
            break;
        case EV_REL:
            if (Input->Tablet) {
                Data[1] = 1;
                Config[2] = 2;
            }
            break;
        case EV_ABS:
            if (Input->Tablet) {
                Data[0] = 3;
                Config[2] = 1;
            }
            break;
        case EV_LED:
            if (!Input->Tablet) {
                Data[0] = 7;
                Config[2] = 1;
            }
            break;
        case EV_REP:
            if (!Input->Tablet) {
                Config[2] = 1;
            }
            break;
        }
        break;
    case 0x12:
        if (Input->Tablet && Config[1] <= 1) {
            UINT32 Maximum = AXIS_MAX;
            memcpy(Data + 4, &Maximum, sizeof(Maximum));
            Config[2] = 20;
        }
        break;
    }
    ReleaseSRWLockExclusive(&Input->Lock);
}

static BOOLEAN PollInput(GH_VIRTIO *Device)
{
    GH_INPUT *Input = Device->Backend;
    GH_VIRTIO_CHAIN Chain;
    for (unsigned i = 0; i < Device->QueueCount; i++) {
        GH_VIRTIO_QUEUE *Queue = &Device->Queues[i];
        int Next = 0;
        for (;;) {
            INPUT_EVENT Ev = {0};
            BOOLEAN HaveEvent = FALSE;
            if (!i) {
                AcquireSRWLockExclusive(&Input->Lock);
                HaveEvent = Input->Count != 0;
                if (HaveEvent) {
                    Ev = Input->Events[Input->First];
                }
                ReleaseSRWLockExclusive(&Input->Lock);
                if (!HaveEvent) {
                    break;
                }
            }
            if ((Next = GhVirtioNext(Device, Queue, &Chain)) <= 0) {
                break;
            }
            UINT32 Size = 0;
            if (!i && GhVirtioLength(&Chain, TRUE) >= sizeof(INPUT_EVENT)) {
                Size = sizeof(INPUT_EVENT);
                if (!GhVirtioCopy(Device, &Chain, TRUE, 0, &Ev, Size)) {
                    return FALSE;
                }
                AcquireSRWLockExclusive(&Input->Lock);
                if (Input->Count) {
                    Input->First = (Input->First + 1) % ARRAYSIZE(Input->Events);
                    Input->Count--;
                }
                ReleaseSRWLockExclusive(&Input->Lock);
            }
            if (!GhVirtioComplete(Device, Queue, Chain.Head, Size)) {
                return FALSE;
            }
        }
        if (Next < 0) {
            return FALSE;
        }
    }
    return TRUE;
}

static void ResetInput(GH_VIRTIO *Device)
{
    GH_INPUT *Input = Device->Backend;
    AcquireSRWLockExclusive(&Input->Lock);
    memset(Input->Down, 0, sizeof(Input->Down));
    Input->First = Input->Count = 0;
    ReleaseSRWLockExclusive(&Input->Lock);
    WriteInputConfig(Device, 0, 0);
    AcquireSRWLockExclusive(&Input->Lock);
    Input->Config[1] = 0;
    ReleaseSRWLockExclusive(&Input->Lock);
}

static void InitInput(GH_VIRTIO *Device, GH_INPUT *Input, BOOLEAN Tablet)
{
    InitializeSRWLock(&Input->Lock);
    Input->Tablet = Tablet;
    Device->Backend = Input;
    Device->Id = 18;
    Device->QueueCount = 2;
    Device->Config = Input->Config;
    Device->ConfigSize = sizeof(Input->Config);
    Device->ConfigWrite = WriteInputConfig;
    Device->Poll = PollInput;
    Device->Reset = ResetInput;
}

static void EventLocked(GH_INPUT *Input, UINT16 Type, UINT16 Code, INT32 Value)
{
    unsigned Index = (Input->First + Input->Count++) % ARRAYSIZE(Input->Events);
    Input->Events[Index] = (INPUT_EVENT){Type, Code, Value};
}

static void Key(GH_INPUT *Input, UINT16 Code, BOOLEAN Down)
{
    BOOLEAN Added = FALSE;
    AcquireSRWLockExclusive(&Input->Lock);
    if (Code && Code < ARRAYSIZE(Input->Down) && Input->Down[Code] != Down &&
        Input->Count + 2 <= ARRAYSIZE(Input->Events)) {
        Input->Down[Code] = Down;
        EventLocked(Input, EV_KEY, Code, Down);
        EventLocked(Input, EV_SYN, 0, 0);
        Added = TRUE;
    }
    ReleaseSRWLockExclusive(&Input->Lock);
    if (Added) {
        GhIoWake();
    }
}

static UINT16 ScanCode(WPARAM KeyCode, LPARAM State)
{
    static const UINT8 Extended[128] = {
        [0x1c] = 96, [0x1d] = 97, [0x35] = 98, [0x37] = 99, [0x38] = 100,
        [0x5b] = 125, [0x5c] = 126, [0x5d] = 127
    };
    switch (KeyCode) {
    case VK_SPACE:  return 57;
    case VK_NUMLOCK: return 69;
    case VK_HOME:   return 102;
    case VK_UP:     return 103;
    case VK_PRIOR:  return 104;
    case VK_LEFT:   return 105;
    case VK_RIGHT:  return 106;
    case VK_END:    return 107;
    case VK_DOWN:   return 108;
    case VK_NEXT:   return 109;
    case VK_INSERT: return 110;
    case VK_DELETE: return 111;
    case VK_PAUSE:  return 119;
    }

    UINT Scan = ((DWORD_PTR)State >> 16) & 0x7f;
    BOOLEAN IsExtended = (State & (1L << 24)) != 0;
    if (!Scan) {
        UINT Mapped = MapVirtualKeyW((UINT)KeyCode, MAPVK_VK_TO_VSC_EX);
        Scan = Mapped & 0x7f;
        IsExtended = (Mapped >> 8) == 0xe0;
    }
    return IsExtended ? Extended[Scan] : Scan;
}

static RECT Viewport(const GH_DISPLAY *Display, UINT32 FrameWidth, UINT32 FrameHeight)
{
    RECT Rect;
    GetClientRect(Display->Window, &Rect);
    if (FrameWidth && FrameHeight) {
        LONG Width = Rect.right, Height = Rect.bottom;
        LONG FitHeight = (LONG)((INT64)Width * FrameHeight / FrameWidth);
        LONG FitWidth = (LONG)((INT64)Height * FrameWidth / FrameHeight);
        if (FitHeight < Height) {
            Rect.top = (Height - FitHeight) / 2;
            Rect.bottom = Rect.top + FitHeight;
        } else {
            Rect.left = (Width - FitWidth) / 2;
            Rect.right = Rect.left + FitWidth;
        }
    }
    return Rect;
}

static LONG Axis(LONG Value, LONG Start, LONG End)
{
    return End > Start ? (LONG)((INT64)(min(max(Value, Start), End) - Start) *
                                 AXIS_MAX / (End - Start)) : 0;
}

static void Move(GH_DISPLAY *Display, LPARAM State)
{
    GH_INPUT *Tablet = &Display->Tablet;
    UINT32 FrameW, FrameH;
    AcquireSRWLockShared(&Display->FrameLock);
    FrameW = Display->Width;
    FrameH = Display->Height;
    ReleaseSRWLockShared(&Display->FrameLock);

    RECT Rect = Viewport(Display, FrameW, FrameH);
    BOOLEAN Added = FALSE;
    AcquireSRWLockExclusive(&Tablet->Lock);
    if (Tablet->Count + 3 <= ARRAYSIZE(Tablet->Events)) {
        EventLocked(Tablet, EV_ABS, 0, Axis(GET_X_LPARAM(State), Rect.left, Rect.right));
        EventLocked(Tablet, EV_ABS, 1, Axis(GET_Y_LPARAM(State), Rect.top, Rect.bottom));
        EventLocked(Tablet, EV_SYN, 0, 0);
        Added = TRUE;
    }
    ReleaseSRWLockExclusive(&Tablet->Lock);
    if (Added) {
        GhIoWake();
    }
}

static LRESULT CALLBACK WindowProc(HWND Window, UINT Message, WPARAM WParam, LPARAM LParam)
{
    if (Message == WM_NCCREATE) {
        const CREATESTRUCTW *Create = (const CREATESTRUCTW *)LParam;
        SetWindowLongPtrW(Window, GWLP_USERDATA, (LONG_PTR)Create->lpCreateParams);
    }
    GH_DISPLAY *Display = (GH_DISPLAY *)GetWindowLongPtrW(Window, GWLP_USERDATA);
    if (!Display) {
        return DefWindowProcW(Window, Message, WParam, LParam);
    }
    GH_INPUT *Tablet = &Display->Tablet;

    switch (Message) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (WParam == VK_F4 && Message == WM_SYSKEYDOWN) {
            break;
        }
        Key(&Display->Keyboard, ScanCode(WParam, LParam),
            Message == WM_KEYDOWN || Message == WM_SYSKEYDOWN);
        return 0;
    case WM_KILLFOCUS:
        for (UINT16 Code = 1; Code < 128; Code++) {
            Key(&Display->Keyboard, Code, FALSE);
        }
        return 0;
    case WM_CAPTURECHANGED:
        for (UINT16 Code = BTN_LEFT; Code < BTN_LEFT + 3; Code++) {
            Key(Tablet, Code, FALSE);
        }
        return 0;
    case WM_MOUSEMOVE:
        Move(Display, LParam);
        return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        SetCapture(Window);
        Move(Display, LParam);
        Key(Tablet, BTN_LEFT + (Message - WM_LBUTTONDOWN) / 3, TRUE);
        return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        Move(Display, LParam);
        Key(Tablet, BTN_LEFT + (Message - WM_LBUTTONUP) / 3, FALSE);
        if (!(WParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) {
            ReleaseCapture();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        Display->Wheel += GET_WHEEL_DELTA_WPARAM(WParam);
        BOOLEAN Added = FALSE;
        if (abs(Display->Wheel) >= WHEEL_DELTA) {
            AcquireSRWLockExclusive(&Tablet->Lock);
            if (Tablet->Count + 2 <= ARRAYSIZE(Tablet->Events)) {
                EventLocked(Tablet, EV_REL, 8, Display->Wheel / WHEEL_DELTA);
                EventLocked(Tablet, EV_SYN, 0, 0);
                Display->Wheel %= WHEEL_DELTA;
                Added = TRUE;
            }
            ReleaseSRWLockExclusive(&Tablet->Lock);
        }
        if (Added) {
            GhIoWake();
        }
        return 0;
    }
    case WM_DESTROY:
        Display->Window = NULL;
        return 0;
    }
    return DefWindowProcW(Window, Message, WParam, LParam);
}

GH_DISPLAY *GhDisplayOpen(GH_VIRTIO *Keyboard, GH_VIRTIO *Tablet)
{
    GH_DISPLAY *Display = calloc(1, sizeof(*Display));
    if (!Display) {
        return NULL;
    }
    InitializeSRWLock(&Display->FrameLock);
    Display->WakeEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!Display->WakeEvent) {
        free(Display);
        return NULL;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE Instance = GetModuleHandleW(NULL);
    WNDCLASSW Class = {
        .style = CS_HREDRAW | CS_VREDRAW, .lpfnWndProc = WindowProc,
        .hInstance = Instance, .hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)),
        .hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH),
        .lpszClassName = L"GunyahDisplay"
    };
    if (RegisterClassW(&Class)) {
        RECT Rect = {0, 0, 960, 540};
        AdjustWindowRect(&Rect, WS_OVERLAPPEDWINDOW, FALSE);
        Display->Window = CreateWindowW(Class.lpszClassName, L"Ubuntu - Gunyah",
            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
            Rect.right - Rect.left, Rect.bottom - Rect.top, NULL, NULL, Instance, Display);
    }
    if (!Display->Window) {
        CloseHandle(Display->WakeEvent);
        free(Display);
        return NULL;
    }

    InitInput(Keyboard, &Display->Keyboard, FALSE);
    InitInput(Tablet, &Display->Tablet, TRUE);
    HRESULT Status = GhD3dOpen(Display->Window, &Display->D3d);
    if (FAILED(Status)) {
        fprintf(stderr, "D3D11 initialization failed (0x%08lx)\n", (unsigned long)Status);
        GhDisplayClose(Display);
        return NULL;
    }
    ShowWindow(Display->Window, SW_SHOWMAXIMIZED);
    return Display;
}

UINT32 GhDisplayRefreshRate(GH_DISPLAY *Display)
{
    MONITORINFOEXW Monitor = {.cbSize = sizeof(Monitor)};
    UINT32 Refresh = 60;
    if (!GetMonitorInfoW(MonitorFromWindow(Display->Window, MONITOR_DEFAULTTONEAREST),
                         (MONITORINFO *)&Monitor)) return Refresh;

    UINT32 PathCount, ModeCount;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &PathCount, &ModeCount) == ERROR_SUCCESS) {
        DISPLAYCONFIG_PATH_INFO *Paths = calloc(PathCount, sizeof(*Paths));
        DISPLAYCONFIG_MODE_INFO *Modes = calloc(ModeCount, sizeof(*Modes));
        if (Paths && Modes && QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &PathCount, Paths,
                                                &ModeCount, Modes, NULL) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < PathCount; i++) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME Name = {0};
                Name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                Name.header.size = sizeof(Name);
                Name.header.adapterId = Paths[i].sourceInfo.adapterId;
                Name.header.id = Paths[i].sourceInfo.id;
                DISPLAYCONFIG_RATIONAL Rate = Paths[i].targetInfo.refreshRate;
                if (DisplayConfigGetDeviceInfo(&Name.header) == ERROR_SUCCESS &&
                    wcscmp(Name.viewGdiDeviceName, Monitor.szDevice) == 0 && Rate.Denominator) {
                    Refresh = (Rate.Numerator + Rate.Denominator / 2) / Rate.Denominator;
                    break;
                }
            }
        }
        free(Paths);
        free(Modes);
    }
    return Refresh >= 24 && Refresh <= 240 ? Refresh : 60;
}

void GhDisplaySetAperture(GH_DISPLAY *Display, void *Base, UINT64 Size)
{
    if (Display && Display->D3d) {
        GhD3dSetAperture(Display->D3d, Base, Size);
    }
}

void GhDisplayWake(GH_DISPLAY *Display)
{
    if (Display && Display->WakeEvent) {
        SetEvent(Display->WakeEvent);
    }
}

void GhDisplayWait(GH_DISPLAY *Display, DWORD TimeoutMs)
{
    HANDLE Handles[2] = {Display->WakeEvent};
    DWORD Count = 1;
    if (Display->PendingRetry) {
        HANDLE Ready = GhD3dFrameReady(Display->D3d);
        if (Ready) Handles[Count++] = Ready;
    }
    DWORD Result = MsgWaitForMultipleObjectsEx(Count, Handles, TimeoutMs,
                                              QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (Count == 2 && Result == WAIT_OBJECT_0 + 1) {
        GhD3dFrameAvailable(Display->D3d);
    }
}

HRESULT GhDisplayPoll(GH_DISPLAY *Display)
{
    MSG Message;
    for (unsigned i = 0; i < 64 && PeekMessageW(&Message, NULL, 0, 0, PM_REMOVE); i++) {
        DispatchMessageW(&Message);
    }
    if (!Display->Window || IsIconic(Display->Window)) {
        return Display->Window ? S_OK : S_FALSE;
    }

    AcquireSRWLockShared(&Display->FrameLock);
    const BOOLEAN UseAperture = Display->UseAperture;
    const UINT64 ApertureOffset = Display->ApertureOffset;
    const UINT64 Seq = Display->FrameSeq;
    const UINT32 *Pixels = Display->Pixels;
    ID3D11Resource *Image = Display->Image;
    const UINT32 X = Display->X, Y = Display->Y;
    const UINT32 Pitch = Display->Pitch, Width = Display->Width, Height = Display->Height;
    const BOOLEAN Updated = Display->Updated;
    if (Image) ID3D11Resource_AddRef(Image);
    if (!Pixels) ReleaseSRWLockShared(&Display->FrameLock);

    const BOOLEAN Continuous = UseAperture && Width && Height;
    const BOOLEAN Changed = Updated || Continuous;
    RECT View = Viewport(Display, Width, Height);
    HRESULT Status = UseAperture ?
        GhD3dPresentAperture(Display->D3d, ApertureOffset, Pitch, Width, Height, View, Changed) :
        GhD3dPresent(Display->D3d, Pixels, Pitch, Width, Height, View, Changed, Image, X, Y);
    if (Pixels) ReleaseSRWLockShared(&Display->FrameLock);
    if (Image) ID3D11Resource_Release(Image);
    if (Status == DXGI_ERROR_WAS_STILL_DRAWING) {
        Display->PendingRetry = TRUE;
        return S_OK;
    }
    Display->PendingRetry = Continuous;
    AcquireSRWLockExclusive(&Display->FrameLock);
    if (Display->FrameSeq == Seq) {
        Display->Updated = FALSE;
    }
    ReleaseSRWLockExclusive(&Display->FrameLock);
    return Status;
}

void GhDisplayClose(GH_DISPLAY *Display)
{
    if (Display) {
        GhD3dClose(Display->D3d);
        if (Display->Window) {
            DestroyWindow(Display->Window);
        }
        if (Display->WakeEvent) {
            CloseHandle(Display->WakeEvent);
        }
        free(Display);
    }
}

GH_D3D11 *GhDisplayD3d(GH_DISPLAY *Display)
{
    return Display->D3d;
}

void GhDisplayFrame(GH_DISPLAY *Display, const UINT32 *Pixels, UINT32 Pitch,
                    UINT32 Width, UINT32 Height)
{
    AcquireSRWLockExclusive(&Display->FrameLock);
    Display->UseAperture = FALSE;
    Display->Image = NULL;
    Display->Pixels = Pixels;
    Display->Pitch = Pitch;
    Display->Width = Width;
    Display->Height = Height;
    Display->FrameSeq++;
    Display->Updated = TRUE;
    ReleaseSRWLockExclusive(&Display->FrameLock);
    SetEvent(Display->WakeEvent);
}

void GhDisplayApertureFrame(GH_DISPLAY *Display, UINT64 Offset, UINT32 Pitch,
                            UINT32 Width, UINT32 Height)
{
    AcquireSRWLockExclusive(&Display->FrameLock);
    Display->UseAperture = TRUE;
    Display->ApertureOffset = Offset;
    Display->Image = NULL;
    Display->Pixels = NULL;
    Display->Pitch = Pitch;
    Display->Width = Width;
    Display->Height = Height;
    Display->FrameSeq++;
    Display->Updated = TRUE;
    ReleaseSRWLockExclusive(&Display->FrameLock);
    SetEvent(Display->WakeEvent);
}

void GhDisplayImage(GH_DISPLAY *Display, ID3D11Resource *Image, UINT32 X, UINT32 Y,
                    UINT32 Width, UINT32 Height)
{
    AcquireSRWLockExclusive(&Display->FrameLock);
    Display->UseAperture = FALSE;
    Display->Pixels = NULL;
    Display->Pitch = 0;
    Display->Image = Image;
    Display->X = X;
    Display->Y = Y;
    Display->Width = Width;
    Display->Height = Height;
    Display->FrameSeq++;
    Display->Updated = TRUE;
    ReleaseSRWLockExclusive(&Display->FrameLock);
    SetEvent(Display->WakeEvent);
}
