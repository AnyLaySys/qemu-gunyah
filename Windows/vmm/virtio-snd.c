/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>

#include "virtio.h"

enum {
    PCM_INFO = 0x100, PCM_SET_PARAMS, PCM_PREPARE, PCM_RELEASE, PCM_START, PCM_STOP,
    SND_OK = 0x8000, SND_BAD_MSG, SND_NOT_SUPP, SND_IO_ERR,
    PCM_S16 = 5, PCM_44100 = 6, PCM_48000 = 7,
    PCM_TX = 2,
    MAX_PENDING = 8, MAX_PERIOD = 65536
};

typedef struct {
    UINT32 Node, Features;
    UINT64 Formats, Rates;
    UINT8 Direction, MinChannels, MaxChannels, Padding[5];
} PCM_INFO_REPLY;

typedef struct {
    UINT32 Code, Stream, Buffer, Period, Features;
    UINT8 Channels, Format, Rate, Padding;
} PCM_PARAMS;

typedef struct {
    GH_VIRTIO_CHAIN Chain;
    WAVEHDR Wave;
    UINT8 Data[MAX_PERIOD];
} PCM_BUFFER;

typedef struct {
    union { HWAVEIN Input; HWAVEOUT Output; };
    WAVEFORMATEX Format;
    UINT32 Period, First, Count;
    BOOLEAN Running;
    PCM_BUFFER Buffers[MAX_PENDING];
} PCM_STREAM;

typedef struct {
    PCM_STREAM Streams[2];
    UINT32 Config[3];
} GH_SOUND;

static BOOLEAN Finish(GH_VIRTIO *Device, GH_VIRTIO_QUEUE *Queue,
                      GH_VIRTIO_CHAIN *Chain, UINT32 Offset, UINT32 Status)
{
    UINT32 Reply[2] = {Status, 0};
    UINT32 Size = Queue == &Device->Queues[0] ? 4 : sizeof(Reply);
    if (GhVirtioLength(Chain, TRUE) < (UINT64)Offset + Size) {
        return GhVirtioComplete(Device, Queue, Chain->Head, 0);
    }
    return GhVirtioCopy(Device, Chain, TRUE, Offset, Reply, Size) &&
           GhVirtioComplete(Device, Queue, Chain->Head, Offset + Size);
}

static BOOLEAN Collect(GH_VIRTIO *Device, unsigned Index, BOOLEAN Cancel)
{
    GH_SOUND *Sound = Device->Backend;
    PCM_STREAM *Stream = &Sound->Streams[Index];
    GH_VIRTIO_QUEUE *Queue = &Device->Queues[PCM_TX + Index];

    while (Stream->Count) {
        PCM_BUFFER *Buffer = &Stream->Buffers[Stream->First];
        WAVEHDR *Wave = &Buffer->Wave;
        if (!(Wave->dwFlags & WHDR_DONE)) {
            break;
        }

        if (Index) {
            waveInUnprepareHeader(Stream->Input, Wave, sizeof(*Wave));
        } else {
            waveOutUnprepareHeader(Stream->Output, Wave, sizeof(*Wave));
        }
        if (Queue->Ready) {
            UINT32 Bytes = Index ? Wave->dwBufferLength : 0;
            if (Bytes &&
                !GhVirtioCopy(Device, &Buffer->Chain, TRUE, 0, Buffer->Data, Bytes)) {
                return FALSE;
            }
            if (!Finish(Device, Queue, &Buffer->Chain, Bytes,
                        Cancel ? SND_IO_ERR : SND_OK)) {
                return FALSE;
            }
        }
        Stream->First = (Stream->First + 1) % MAX_PENDING;
        Stream->Count--;
    }
    return TRUE;
}

static void ResetStream(PCM_STREAM *Stream, unsigned Index)
{
    Stream->Running = FALSE;
    if (Stream->Output) {
        if (Index) { waveInReset(Stream->Input); }
        else { waveOutReset(Stream->Output); }
    }
}

static BOOLEAN CancelQueued(GH_VIRTIO *Device, unsigned Index)
{
    GH_VIRTIO_QUEUE *Queue = &Device->Queues[PCM_TX + Index];
    GH_VIRTIO_CHAIN Chain;
    int Next;

    while ((Next = GhVirtioNext(Device, Queue, &Chain)) > 0) {
        UINT64 Length = GhVirtioLength(&Chain, TRUE);
        UINT32 StatusOffset = Index && Length >= 8 && Length <= MAX_PERIOD + 8 ?
                              (UINT32)Length - 8 : 0;
        if (!Finish(Device, Queue, &Chain, StatusOffset, SND_IO_ERR)) {
            return FALSE;
        }
    }
    return Next == 0;
}

static BOOLEAN CloseStream(GH_VIRTIO *Device, unsigned Index, BOOLEAN Complete)
{
    GH_SOUND *Sound = Device->Backend;
    PCM_STREAM *Stream = &Sound->Streams[Index];
    if (!Stream->Output) {
        return !Complete || CancelQueued(Device, Index);
    }

    ResetStream(Stream, Index);
    if (!Complete) {
        Device->Queues[PCM_TX + Index].Ready = FALSE;
    }
    BOOLEAN Ok = Collect(Device, Index, TRUE);
    if (Index) { waveInClose(Stream->Input); }
    else { waveOutClose(Stream->Output); }
    Stream->Output = NULL;
    Stream->First = Stream->Count = 0;
    return Ok && (!Complete || CancelQueued(Device, Index));
}

static void ResetSound(GH_VIRTIO *Device)
{
    GH_SOUND *Sound = Device->Backend;
    for (unsigned i = 0; i < Sound->Config[1]; i++) {
        CloseStream(Device, i, FALSE);
        Sound->Streams[i].Period = 0;
    }
}

static UINT32 SetParams(GH_VIRTIO *Device, unsigned Index, PCM_STREAM *Stream,
                        const PCM_PARAMS *Params)
{
    if (Stream->Running || Params->Features || Params->Format != PCM_S16 ||
        (Params->Rate != PCM_44100 && Params->Rate != PCM_48000) ||
        (Params->Channels != 1 && Params->Channels != 2) ||
        !Params->Period || Params->Period > MAX_PERIOD ||
        Params->Period % (2 * Params->Channels) ||
        Params->Buffer < Params->Period || Params->Buffer % Params->Period) {
        return SND_BAD_MSG;
    }
    if (Stream->Output && !CloseStream(Device, Index, TRUE)) {
        return SND_IO_ERR;
    }
    Stream->Format = (WAVEFORMATEX){
        .wFormatTag = WAVE_FORMAT_PCM, .nChannels = Params->Channels,
        .nSamplesPerSec = Params->Rate == PCM_48000 ? 48000 : 44100,
        .nBlockAlign = 2 * Params->Channels, .wBitsPerSample = 16
    };
    Stream->Format.nAvgBytesPerSec = Stream->Format.nSamplesPerSec * Stream->Format.nBlockAlign;
    Stream->Period = Params->Period;
    return SND_OK;
}

static BOOLEAN Control(GH_VIRTIO *Device, GH_VIRTIO_CHAIN *Chain)
{
    GH_SOUND *Sound = Device->Backend;
    GH_VIRTIO_QUEUE *Queue = &Device->Queues[0];
    UINT32 Header[2], Reply[4] = {0};
    UINT32 Status = SND_BAD_MSG;

    if (!GhVirtioCopy(Device, Chain, FALSE, 0, Header, sizeof(Header))) {
        return Finish(Device, Queue, Chain, 0, Status);
    }
    if (Header[0] == PCM_INFO) {
        PCM_INFO_REPLY Info[2] = {0};
        if (!GhVirtioCopy(Device, Chain, FALSE, 0, Reply, sizeof(Reply))) {
            return Finish(Device, Queue, Chain, 0, Status);
        }
        UINT32 Start = Reply[1], Count = Reply[2], Size = Reply[3];
        if (Start <= Sound->Config[1] && Count <= Sound->Config[1] - Start &&
            Size == sizeof(Info[0]) &&
            GhVirtioLength(Chain, TRUE) >= 4 + Count * Size) {
            for (UINT32 i = 0; i < Count; i++) {
                Info[i].Formats = 1ULL << PCM_S16;
                Info[i].Rates = (1ULL << PCM_44100) | (1ULL << PCM_48000);
                Info[i].Direction = (UINT8)(Start + i);
                Info[i].MinChannels = 1;
                Info[i].MaxChannels = 2;
            }
            Status = SND_OK;

            return GhVirtioCopy(Device, Chain, TRUE, 0, &Status, sizeof(Status)) &&
                   GhVirtioCopy(Device, Chain, TRUE, 4, Info, Count * Size) &&
                   GhVirtioComplete(Device, Queue, Chain->Head, 4 + Count * Size);
        }
        return Finish(Device, Queue, Chain, 0, Status);
    }

    unsigned Index = Header[1];
    if (Index >= Sound->Config[1]) {
        return Finish(Device, Queue, Chain, 0, Status);
    }
    PCM_STREAM *Stream = &Sound->Streams[Index];

    switch (Header[0]) {
    case PCM_SET_PARAMS: {
        PCM_PARAMS Params;
        if (GhVirtioCopy(Device, Chain, FALSE, 0, &Params, sizeof(Params))) {
            Status = SetParams(Device, Index, Stream, &Params);
        }
        break;
    }
    case PCM_PREPARE:
        if (Stream->Output && !Stream->Running) {
            Status = SND_OK;
        } else if (Stream->Period && !Stream->Output) {
            MMRESULT Result = Index ?
                waveInOpen(&Stream->Input, WAVE_MAPPER, &Stream->Format, 0, 0, CALLBACK_NULL) :
                waveOutOpen(&Stream->Output, WAVE_MAPPER, &Stream->Format, 0, 0, CALLBACK_NULL);
            Status = Result == MMSYSERR_NOERROR ? SND_OK : SND_IO_ERR;
        }
        break;
    case PCM_RELEASE:
        Status = CloseStream(Device, Index, TRUE) ? SND_OK : SND_IO_ERR;
        break;
    case PCM_START:
        if (Stream->Output) {
            Stream->Running = !Index || waveInStart(Stream->Input) == MMSYSERR_NOERROR;
            Status = Stream->Running ? SND_OK : SND_IO_ERR;
        }
        break;
    case PCM_STOP:
        ResetStream(Stream, Index);
        Status = Collect(Device, Index, TRUE) ? SND_OK : SND_IO_ERR;
        break;
    default:
        Status = SND_NOT_SUPP;
        break;
    }
    return Finish(Device, Queue, Chain, 0, Status);
}

static BOOLEAN PollStream(GH_VIRTIO *Device, unsigned Index)
{
    GH_SOUND *Sound = Device->Backend;
    PCM_STREAM *Stream = &Sound->Streams[Index];
    GH_VIRTIO_QUEUE *Queue = &Device->Queues[PCM_TX + Index];

    if (!Collect(Device, Index, FALSE)) {
        return FALSE;
    }
    while (Stream->Running && Stream->Count < MAX_PENDING) {
        PCM_BUFFER *Buffer = &Stream->Buffers[(Stream->First + Stream->Count) % MAX_PENDING];
        WAVEHDR *Wave = &Buffer->Wave;
        UINT32 StreamId;
        int Next = GhVirtioNext(Device, Queue, &Buffer->Chain);

        if (Next <= 0) {
            return Next == 0;
        }
        UINT64 Out = GhVirtioLength(&Buffer->Chain, FALSE);
        UINT64 In = GhVirtioLength(&Buffer->Chain, TRUE);
        if (Out < 4 || In < 8 ||
            !GhVirtioCopy(Device, &Buffer->Chain, FALSE, 0, &StreamId, sizeof(StreamId))) {
            return FALSE;
        }
        UINT64 Bytes = Index ? In - 8 : Out - 4;
        if (Bytes > Stream->Period || !Bytes ||
            Bytes % Stream->Format.nBlockAlign || StreamId != Index) {
            if (!Finish(Device, Queue, &Buffer->Chain, 0, SND_BAD_MSG)) {
                return FALSE;
            }
            continue;
        }

        *Wave = (WAVEHDR){.lpData = (LPSTR)Buffer->Data, .dwBufferLength = (DWORD)Bytes};
        if (!Index && !GhVirtioCopy(Device, &Buffer->Chain, FALSE, 4,
                                    Buffer->Data, (UINT32)Bytes)) {
            return FALSE;
        }
        if (Index) {
            ZeroMemory(Buffer->Data, (SIZE_T)Bytes);
        }
        MMRESULT Result = Index ? waveInPrepareHeader(Stream->Input, Wave, sizeof(*Wave)) :
                                  waveOutPrepareHeader(Stream->Output, Wave, sizeof(*Wave));
        if (Result == MMSYSERR_NOERROR) {
            Result = Index ? waveInAddBuffer(Stream->Input, Wave, sizeof(*Wave)) :
                             waveOutWrite(Stream->Output, Wave, sizeof(*Wave));
            if (Result != MMSYSERR_NOERROR) {
                if (Index) { waveInUnprepareHeader(Stream->Input, Wave, sizeof(*Wave)); }
                else { waveOutUnprepareHeader(Stream->Output, Wave, sizeof(*Wave)); }
            }
        }
        if (Result == MMSYSERR_NOERROR) {
            Stream->Count++;
        } else if (!Finish(Device, Queue, &Buffer->Chain, Index ? (UINT32)Bytes : 0, SND_IO_ERR)) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN PollSound(GH_VIRTIO *Device)
{
    GH_SOUND *Sound = Device->Backend;
    GH_VIRTIO_CHAIN Chain;
    int Next;
    while ((Next = GhVirtioNext(Device, &Device->Queues[0], &Chain)) > 0) {
        if (!Control(Device, &Chain)) {
            return FALSE;
        }
    }
    return Next == 0 && PollStream(Device, 0) &&
           (Sound->Config[1] == 1 || PollStream(Device, 1));
}

BOOLEAN GhSoundOpen(GH_VIRTIO *Device)
{
    if (!waveOutGetNumDevs()) {
        fprintf(stderr, "Windows has no audio output endpoint in this session\n");
        return FALSE;
    }
    GH_SOUND *Sound = calloc(1, sizeof(*Sound));
    if (!Sound) {
        return FALSE;
    }
    Sound->Config[1] = waveInGetNumDevs() ? 2 : 1;
    Device->Backend = Sound;
    Device->Id = 25;
    Device->QueueCount = 4;
    Device->Config = Sound->Config;
    Device->ConfigSize = sizeof(Sound->Config);
    Device->Poll = PollSound;
    Device->Reset = ResetSound;
    return TRUE;
}

void GhSoundClose(GH_VIRTIO *Device)
{
    GH_SOUND *Sound = Device->Backend;
    if (Sound) {
        ResetSound(Device);
        free(Sound);
        Device->Backend = NULL;
    }
}
