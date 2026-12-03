// winmm waveOut on CoreAudio, for engines whose mixer writes blocks to WinMM (FMOD Ex's WINMM output). One device;
// each waveOutOpen gets a default-output AudioUnit in the stream's own format (CoreAudio converts it). waveOutWrite
// copies the block into a queue the render callback drains; a finished block gets WHDR_DONE and the stream's
// notification (CALLBACK_FUNCTION / EVENT / WINDOW) from a notifier thread that can run guest code.
#include "rt32.h"
#include <AudioToolbox/AudioToolbox.h>
#include <stdlib.h>

#define MMSYSERR_NOERROR 0
#define MMSYSERR_BADDEVICEID 2
#define MMSYSERR_INVALHANDLE 5
#define WAVERR_BADFORMAT 32
#define WHDR_DONE 1
#define WHDR_PREPARED 2
#define WHDR_INQUEUE 0x10
#define WOM_OPEN 0x3BB
#define WOM_CLOSE 0x3BC
#define WOM_DONE 0x3BD

RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *t);
int rt_set_event(uint32_t h);
void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

typedef struct Block { struct Block *next; uint32_t hdr; uint8_t *data; uint32_t len, pos; } Block;
typedef struct {
    int used;
    AudioUnit unit;
    uint32_t cb, inst, cbtype, block_align;
    Block *head, *tail;                 // queued, being played
    uint32_t done[1024]; int ndone;     // finished headers, for the notifier
    uint64_t played;                    // bytes handed to the device
} Wave;
static Wave waves[8];
static pthread_mutex_t wmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wcv = PTHREAD_COND_INITIALIZER;
#define HWO(i) (0x57A0000u + (uint32_t)(i))
static Wave *wget_(uint32_t h) { uint32_t i = h - 0x57A0000u; return i < 8 && waves[i].used ? &waves[i] : NULL; }

static OSStatus render(void *ref, AudioUnitRenderActionFlags *fl, const AudioTimeStamp *ts, UInt32 bus, UInt32 frames, AudioBufferList *io) {
    Wave *w = ref;
    uint8_t *out = io->mBuffers[0].mData;
    uint32_t want = io->mBuffers[0].mDataByteSize, got = 0;
    pthread_mutex_lock(&wmu);
    while (got < want && w->head) {
        Block *b = w->head;
        uint32_t n = b->len - b->pos;
        if (n > want - got) n = want - got;
        memcpy(out + got, b->data + b->pos, n);
        b->pos += n; got += n;
        if (b->pos == b->len) {
            w->head = b->next;
            if (!w->head) w->tail = NULL;
            if (w->ndone < 1024) w->done[w->ndone++] = b->hdr;
            free(b->data); free(b);
            pthread_cond_signal(&wcv);
        }
    }
    w->played += got;
    pthread_mutex_unlock(&wmu);
    if (got < want) memset(out + got, 0, want - got);   // underrun: silence
    return noErr;
}

static void notify(CPU *c, Wave *w, uint32_t hwo, uint32_t msg, uint32_t p1) {
    switch (w->cbtype) {
    case 0x30000: { uint32_t a[5] = {hwo, msg, w->inst, p1, 0}; guest_call(c, w->cb, 5, a); break; }   // CALLBACK_FUNCTION
    case 0x50000: rt_set_event(w->cb); break;                                                       // CALLBACK_EVENT
    case 0x10000: rt_post_message(w->cb, msg, hwo, p1); break;                                       // CALLBACK_WINDOW
    default: break;
    }
}
static void *notifier(void *arg) {
    (void)arg;
    RtThread *t = rt_thread_new(0x40000);
    rt_thread_attach(t);
    for (;;) {
        uint32_t hdrs[1024], hwo = 0; int n = 0; Wave *w = NULL;
        pthread_mutex_lock(&wmu);
        for (;;) {
            for (int i = 0; i < 8 && !n; i++) if (waves[i].used && waves[i].ndone) {
                w = &waves[i]; hwo = HWO(i); n = w->ndone; memcpy(hdrs, w->done, sizeof(uint32_t) * (size_t)n); w->ndone = 0;
            }
            if (n) break;
            pthread_cond_wait(&wcv, &wmu);
        }
        pthread_mutex_unlock(&wmu);
        for (int k = 0; k < n; k++) {
            wr32(hdrs[k] + 16, (rd32(hdrs[k] + 16) & ~WHDR_INQUEUE) | WHDR_DONE);
            notify(t->cpu, w, hwo, WOM_DONE, hdrs[k]);
        }
    }
    return NULL;
}

SHIM(winmm_waveOutGetNumDevs, 0) { return 1; }
// WAVEOUTCAPS{A,W}: wMid, wPid, vDriverVersion, szPname[32], dwFormats, wChannels, wReserved1, dwSupport
static uint32_t caps(uint32_t p, int wide) {
    if (!p) return 11;   // MMSYSERR_INVALPARAM
    const char *name = "Built-in Output";
    uint32_t namebytes = wide ? 64 : 32;
    memset(G2H(p), 0, 8 + namebytes + 12);
    wr16(p, 1); wr16(p + 2, 2); wr32(p + 4, 0x0100);
    for (int i = 0; name[i]; i++) { if (wide) wr16(p + 8 + 2 * i, (uint8_t)name[i]); else wr8(p + 8 + i, (uint8_t)name[i]); }
    uint32_t q = p + 8 + namebytes;
    wr32(q, 0xFFFFF); wr16(q + 4, 2); wr32(q + 8, 0x2C);   // all formats, stereo, volume / L-R volume / sample accurate
    return 0;
}
SHIM(winmm_waveOutGetDevCapsA, 3) { return ARG(0) > 0 && ARG(0) != 0xFFFFFFFFu ? MMSYSERR_BADDEVICEID : caps(ARG(1), 0); }
SHIM(winmm_waveOutGetDevCapsW, 3) { return ARG(0) > 0 && ARG(0) != 0xFFFFFFFFu ? MMSYSERR_BADDEVICEID : caps(ARG(1), 1); }

// waveOutOpen(HWAVEOUT *, UINT device, const WAVEFORMATEX *, DWORD_PTR callback, DWORD_PTR instance, DWORD flags)
SHIM(winmm_waveOutOpen, 6) {
    uint32_t phwo = ARG(0), fmt = ARG(2), flags = ARG(5);
    if (ARG(1) > 0 && ARG(1) != 0xFFFFFFFFu) return MMSYSERR_BADDEVICEID;
    if (!fmt) return 11;
    uint16_t tag = rd16(fmt), ch = rd16(fmt + 2), align = rd16(fmt + 12), bits = rd16(fmt + 14);
    uint32_t rate = rd32(fmt + 4);
    if (tag == 0xFFFE && rd16(fmt + 16) >= 22) tag = rd16(fmt + 24);   // WAVE_FORMAT_EXTENSIBLE: the subformat GUID's first word
    int fl = tag == 3;
    if ((tag != 1 && tag != 3) || !ch || ch > 8 || !rate || (bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
        rt_log("[winmm] waveOutOpen: format %u, %u ch, %u Hz, %u bits not supported", tag, ch, rate, bits);
        return WAVERR_BADFORMAT;
    }
    if (flags & 1) return 0;   // WAVE_FORMAT_QUERY
    pthread_mutex_lock(&wmu);
    int i = 0; while (i < 8 && waves[i].used) i++;
    if (i == 8) { pthread_mutex_unlock(&wmu); return 4; }   // MMSYSERR_ALLOCATED
    Wave *w = &waves[i];
    memset(w, 0, sizeof *w);
    w->used = 1; w->cb = ARG(3); w->inst = ARG(4); w->cbtype = flags & 0x70000; w->block_align = align;
    pthread_mutex_unlock(&wmu);
    AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent comp = AudioComponentFindNext(NULL, &d);
    AudioStreamBasicDescription f = {(Float64)rate, kAudioFormatLinearPCM,
        (fl ? kAudioFormatFlagIsFloat : (bits > 8 ? kAudioFormatFlagIsSignedInteger : 0)) | kAudioFormatFlagIsPacked,
        align, 1, align, ch, bits, 0};
    AURenderCallbackStruct rcb = {render, w};
    if (!comp || AudioComponentInstanceNew(comp, &w->unit) ||
        AudioUnitSetProperty(w->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) ||
        AudioUnitSetProperty(w->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &rcb, sizeof rcb) ||
        AudioUnitInitialize(w->unit) || AudioOutputUnitStart(w->unit)) {
        rt_log("[winmm] waveOutOpen: no CoreAudio output");
        w->used = 0;
        return MMSYSERR_BADDEVICEID;
    }
    static int started;
    if (!started++) { pthread_t th; pthread_create(&th, NULL, notifier, NULL); }
    if (phwo) wr32(phwo, HWO(i));
    rt_log("[winmm] waveOutOpen: %u ch, %u Hz, %u-bit %s, callback type 0x%x -> 0x%x", ch, rate, bits, fl ? "float" : "PCM", w->cbtype, HWO(i));
    if (w->cbtype == 0x30000 || w->cbtype == 0x10000) {   // WOM_OPEN, from this thread like Windows does
        if (w->cbtype == 0x30000) { uint32_t a[5] = {HWO(i), WOM_OPEN, w->inst, 0, 0}; guest_call(c, w->cb, 5, a); }
        else rt_post_message(w->cb, WOM_OPEN, HWO(i), 0);
    } else if (w->cbtype == 0x50000) rt_set_event(w->cb);
    return 0;
}
static void drop_queue(Wave *w, uint32_t *hdrs, int *n) {
    for (Block *b = w->head, *nx; b; b = nx) { nx = b->next; if (*n < 1024) hdrs[(*n)++] = b->hdr; free(b->data); free(b); }
    w->head = w->tail = NULL;
}
SHIM(winmm_waveOutReset, 1) {   // stop and return every queued block as done
    Wave *w = wget_(ARG(0));
    if (!w) return MMSYSERR_INVALHANDLE;
    uint32_t hdrs[1024]; int n = 0;
    pthread_mutex_lock(&wmu); drop_queue(w, hdrs, &n); pthread_mutex_unlock(&wmu);
    for (int k = 0; k < n; k++) { wr32(hdrs[k] + 16, (rd32(hdrs[k] + 16) & ~WHDR_INQUEUE) | WHDR_DONE); notify(c, w, ARG(0), WOM_DONE, hdrs[k]); }
    return 0;
}
SHIM(winmm_waveOutClose, 1) {
    Wave *w = wget_(ARG(0));
    if (!w) return MMSYSERR_INVALHANDLE;
    AudioOutputUnitStop(w->unit); AudioUnitUninitialize(w->unit); AudioComponentInstanceDispose(w->unit);
    uint32_t hdrs[1024]; int n = 0;
    pthread_mutex_lock(&wmu); drop_queue(w, hdrs, &n); w->ndone = 0; pthread_mutex_unlock(&wmu);
    notify(c, w, ARG(0), WOM_CLOSE, 0);
    pthread_mutex_lock(&wmu); w->used = 0; pthread_mutex_unlock(&wmu);
    return 0;
}
// WAVEHDR (32-bit): lpData, dwBufferLength, dwBytesRecorded, dwUser, dwFlags @16, dwLoops, lpNext, reserved
SHIM(winmm_waveOutPrepareHeader, 3) { if (!ARG(1)) return 11; wr32(ARG(1) + 16, rd32(ARG(1) + 16) | WHDR_PREPARED); return 0; }
SHIM(winmm_waveOutUnprepareHeader, 3) {
    if (!ARG(1)) return 11;
    if (rd32(ARG(1) + 16) & WHDR_INQUEUE) return 33;   // WAVERR_STILLPLAYING
    wr32(ARG(1) + 16, rd32(ARG(1) + 16) & ~WHDR_PREPARED);
    return 0;
}
SHIM(winmm_waveOutWrite, 3) {
    Wave *w = wget_(ARG(0));
    uint32_t h = ARG(1);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!h) return 11;
    uint32_t len = rd32(h + 4);
    Block *b = calloc(1, sizeof *b);
    b->hdr = h; b->len = len; b->data = malloc(len ? len : 1);
    if (len) memcpy(b->data, G2H(rd32(h)), len);
    wr32(h + 16, (rd32(h + 16) & ~WHDR_DONE) | WHDR_INQUEUE);
    pthread_mutex_lock(&wmu);
    if (w->tail) w->tail->next = b; else w->head = b;
    w->tail = b;
    pthread_mutex_unlock(&wmu);
    return 0;
}
// MMTIME: wType, then the value (TIME_MS 1, TIME_SAMPLES 2, TIME_BYTES 4)
SHIM(winmm_waveOutGetPosition, 3) {
    Wave *w = wget_(ARG(0));
    uint32_t p = ARG(1);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!p) return 11;
    pthread_mutex_lock(&wmu); uint64_t bytes = w->played; pthread_mutex_unlock(&wmu);
    uint32_t type = rd32(p);
    if (type == 2 && w->block_align) wr32(p + 4, (uint32_t)(bytes / w->block_align));
    else { wr32(p, 4); wr32(p + 4, (uint32_t)bytes); }
    return 0;
}
