// DirectSound for 32-bit guests, as much as a software mixer that streams into one looping buffer needs (FMOD Ex's
// DSOUND output): enumeration, IDirectSound8, a primary buffer that only holds the format, and secondary buffers
// that live in guest memory. A playing secondary buffer is read by a CoreAudio default-output unit in the buffer's
// own format; the play cursor is where the unit has read, the write cursor a little past it.
#include "rt32.h"
#include "com32.h"
#include <AudioToolbox/AudioToolbox.h>
#include <stdlib.h>

#define DS_OK 0
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_NODRIVER 0x88780078u
#define E_NOINTERFACE_ 0x80004002u

typedef struct {
    ComObj base;
    int primary;
    uint32_t mem, size;            // guest buffer
    uint8_t fmt[40];               // WAVEFORMATEX(TENSIBLE) as the guest gave it
    uint32_t block_align, rate;
    volatile uint32_t play;        // play cursor (bytes)
    volatile int playing, looping;
    AudioUnit unit;
    int unit_on;
} DsBuf;
typedef struct { ComObj base; } DsDev;

static uint32_t guid_eq(uint32_t g, uint32_t d1) { return g && rd32(g) == d1; }

// ---- the output unit ----
static OSStatus render(void *ref, AudioUnitRenderActionFlags *fl, const AudioTimeStamp *ts, UInt32 bus, UInt32 frames, AudioBufferList *io) {
    DsBuf *b = ref;
    uint8_t *out = io->mBuffers[0].mData;
    uint32_t want = io->mBuffers[0].mDataByteSize;
    if (!b->playing || !b->size) { memset(out, 0, want); return noErr; }
    uint32_t p = b->play, got = 0;
    const uint8_t *src = G2H(b->mem);
    while (got < want) {
        uint32_t n = b->size - p;
        if (n > want - got) n = want - got;
        memcpy(out + got, src + p, n);
        got += n; p += n;
        if (p >= b->size) { p = 0; if (!b->looping) { b->playing = 0; memset(out + got, 0, want - got); break; } }
    }
    b->play = p;
    return noErr;
}
static int unit_start(DsBuf *b) {
    if (b->unit_on) return 1;
    uint16_t ftag, ch, align, bits; uint32_t rate;
    memcpy(&ftag, b->fmt, 2); memcpy(&ch, b->fmt + 2, 2); memcpy(&rate, b->fmt + 4, 4); memcpy(&align, b->fmt + 12, 2); memcpy(&bits, b->fmt + 14, 2);
    uint16_t cb; memcpy(&cb, b->fmt + 16, 2);
    if (ftag == 0xFFFE && cb >= 22) memcpy(&ftag, b->fmt + 24, 2);   // WAVE_FORMAT_EXTENSIBLE: the subformat's first word
    int fl = ftag == 3;
    AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent comp = AudioComponentFindNext(NULL, &d);
    AudioStreamBasicDescription f = {(Float64)rate, kAudioFormatLinearPCM,
        (fl ? kAudioFormatFlagIsFloat : (bits > 8 ? kAudioFormatFlagIsSignedInteger : 0)) | kAudioFormatFlagIsPacked,
        align, 1, align, ch, bits, 0};
    AURenderCallbackStruct rcb = {render, b};
    if (!comp || AudioComponentInstanceNew(comp, &b->unit) ||
        AudioUnitSetProperty(b->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) ||
        AudioUnitSetProperty(b->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &rcb, sizeof rcb) ||
        AudioUnitInitialize(b->unit) || AudioOutputUnitStart(b->unit)) {
        rt_log("[dsound] no CoreAudio output for %u ch %u Hz %u-bit", ch, rate, bits);
        return 0;
    }
    b->unit_on = 1;
    rt_log("[dsound] playing a %u-byte buffer: %u ch, %u Hz, %u-bit %s", b->size, ch, rate, bits, fl ? "float" : "PCM");
    return 1;
}

// ---- IDirectSoundBuffer8 ----
#define B ((DsBuf *)self)
static uint32_t b_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    // IDirectSoundBuffer {279AFA85-...} and IDirectSoundBuffer8 {6825A449-...}: this object; 3D, notify, FX: no
    if (guid_eq(M(1), 0x279AFA85u) || guid_eq(M(1), 0x6825A449u) || guid_eq(M(1), 0)) { if (M(2)) { wr32(M(2), self->guest); com_addref(self); } return 0; }
    if (M(2)) wr32(M(2), 0);
    return E_NOINTERFACE_;
}
static uint32_t b_GetCaps(CPU *c, ComObj *self, const ComMethod *m) {   // DSBCAPS {dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate, dwPlayCpuOverhead}
    if (!M(1)) return DSERR_INVALIDPARAM;
    wr32(M(1) + 4, B->primary ? 1 : 0x8); wr32(M(1) + 8, B->size); wr32(M(1) + 12, 0); wr32(M(1) + 16, 0);   // primary / software
    return DS_OK;
}
static uint32_t b_GetCurrentPosition(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t p = B->play, ahead = B->block_align * (B->rate / 100);   // the write cursor: ~10 ms ahead
    if (M(1)) wr32(M(1), p);
    if (M(2)) wr32(M(2), B->size ? (p + ahead) % B->size : 0);
    return DS_OK;
}
static uint32_t b_GetFormat(CPU *c, ComObj *self, const ComMethod *m) {   // (WAVEFORMATEX *, size, DWORD *written)
    uint16_t cb; memcpy(&cb, B->fmt + 16, 2);
    uint32_t n = 18u + cb; if (n > 40) n = 40;
    if (M(3)) wr32(M(3), n);
    if (M(1)) memcpy(G2H(M(1)), B->fmt, M(2) < n ? M(2) : n);
    return DS_OK;
}
static uint32_t b_GetStatus(CPU *c, ComObj *self, const ComMethod *m) { if (M(1)) wr32(M(1), (B->playing ? 1 : 0) | (B->looping ? 4 : 0)); return DS_OK; }
static uint32_t b_GetVolume(CPU *c, ComObj *self, const ComMethod *m) { if (M(1)) wr32(M(1), 0); return DS_OK; }
static uint32_t b_GetFrequency(CPU *c, ComObj *self, const ComMethod *m) { if (M(1)) wr32(M(1), B->rate); return DS_OK; }
// Lock(offset, bytes, void **p1, DWORD *n1, void **p2, DWORD *n2, flags): straight into the guest buffer
static uint32_t b_Lock(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t off = M(1), n = M(2), fl = M(7);
    if (!B->size) return DSERR_INVALIDPARAM;
    if (fl & 1) off = (B->play + B->block_align * (B->rate / 100)) % B->size;   // DSBLOCK_FROMWRITECURSOR
    if (fl & 2) n = B->size;                                                   // DSBLOCK_ENTIREBUFFER
    if (off >= B->size || n > B->size) return DSERR_INVALIDPARAM;
    uint32_t n1 = n <= B->size - off ? n : B->size - off, n2 = n - n1;
    if (M(3)) wr32(M(3), B->mem + off);
    if (M(4)) wr32(M(4), n1);
    if (M(5)) wr32(M(5), n2 ? B->mem : 0);
    if (M(6)) wr32(M(6), n2);
    return DS_OK;
}
static uint32_t b_Unlock(CPU *c, ComObj *self, const ComMethod *m) { return DS_OK; }
static uint32_t b_Play(CPU *c, ComObj *self, const ComMethod *m) {   // (reserved, priority, flags: DSBPLAY_LOOPING 1)
    B->looping = M(3) & 1;
    if (B->primary) { B->playing = 1; return DS_OK; }
    B->playing = 1;
    unit_start(B);
    return DS_OK;
}
static uint32_t b_Stop(CPU *c, ComObj *self, const ComMethod *m) { B->playing = 0; return DS_OK; }
static uint32_t b_SetCurrentPosition(CPU *c, ComObj *self, const ComMethod *m) { if (B->size) B->play = M(1) % B->size; return DS_OK; }
static uint32_t b_SetFormat(CPU *c, ComObj *self, const ComMethod *m) {   // the primary buffer's format: kept, not used
    if (M(1)) { memcpy(B->fmt, G2H(M(1)), 40); uint16_t a; memcpy(&a, B->fmt + 12, 2); B->block_align = a; memcpy(&B->rate, B->fmt + 4, 4); }
    return DS_OK;
}
static uint32_t b_ok(CPU *c, ComObj *self, const ComMethod *m) { return DS_OK; }
static void b_destroy(ComObj *self) {
    if (B->unit_on) { AudioOutputUnitStop(B->unit); AudioUnitUninitialize(B->unit); AudioComponentInstanceDispose(B->unit); }
    B->playing = 0;
    if (B->mem) gfree(B->mem);
    free(self);
}
#undef B
static const ComMethod buf_m[] = {
    {"QueryInterface", 3, b_QueryInterface, 0}, {"AddRef", 1, com_AddRef, 0}, {"Release", 1, com_Release, 0},
    {"GetCaps", 2, b_GetCaps, 0}, {"GetCurrentPosition", 3, b_GetCurrentPosition, 0}, {"GetFormat", 4, b_GetFormat, 0},
    {"GetVolume", 2, b_GetVolume, 0}, {"GetPan", 2, b_GetVolume, 0}, {"GetFrequency", 2, b_GetFrequency, 0},
    {"GetStatus", 2, b_GetStatus, 0}, {"Initialize", 3, b_ok, 0}, {"Lock", 8, b_Lock, 0}, {"Play", 4, b_Play, 0},
    {"SetCurrentPosition", 2, b_SetCurrentPosition, 0}, {"SetFormat", 2, b_SetFormat, 0}, {"SetVolume", 2, b_ok, 0},
    {"SetPan", 2, b_ok, 0}, {"SetFrequency", 2, b_ok, 0}, {"Stop", 1, b_Stop, 0}, {"Unlock", 5, b_Unlock, 0},
    {"Restore", 1, b_ok, 0}, {"SetFX", 4, NULL, 0x80004001u}, {"AcquireResources", 4, NULL, 0x80004001u},
    {"GetObjectInPath", 5, NULL, 0x80004001u},
};
static ComClass buf_cls = {"IDirectSoundBuffer8", (int)(sizeof buf_m / sizeof buf_m[0]), buf_m, 0, b_destroy};

// ---- IDirectSound8 ----
static uint32_t d_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    // IDirectSound {279AFA83-...}, IDirectSound8 {C50A7E93-...}
    if (guid_eq(M(1), 0x279AFA83u) || guid_eq(M(1), 0xC50A7E93u) || guid_eq(M(1), 0)) { if (M(2)) { wr32(M(2), self->guest); com_addref(self); } return 0; }
    if (M(2)) wr32(M(2), 0);
    return E_NOINTERFACE_;
}
// CreateSoundBuffer(const DSBUFFERDESC *, IDirectSoundBuffer **, IUnknown *): {dwSize, dwFlags, dwBufferBytes, dwReserved, lpwfxFormat, guid3DAlgorithm}
static uint32_t d_CreateSoundBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t d = M(1), out = M(2);
    if (!d || !out) return DSERR_INVALIDPARAM;
    DsBuf *b = calloc(1, sizeof *b);
    uint32_t flags = rd32(d + 4), fmt = rd32(d + 16);
    b->primary = flags & 1;   // DSBCAPS_PRIMARYBUFFER
    if (fmt) memcpy(b->fmt, G2H(fmt), 40);
    else { uint16_t v[8] = {1, 2, 0, 0, 0, 0, 4, 16}; uint32_t r = 44100, avg = 44100 * 4; memcpy(b->fmt, v, 4); memcpy(b->fmt + 4, &r, 4); memcpy(b->fmt + 8, &avg, 4); memcpy(b->fmt + 12, v + 6, 4); }
    uint16_t a; memcpy(&a, b->fmt + 12, 2); b->block_align = a ? a : 4; memcpy(&b->rate, b->fmt + 4, 4);
    if (!b->primary) {
        b->size = rd32(d + 8);
        if (!b->size) { free(b); return DSERR_INVALIDPARAM; }
        b->mem = gmalloc(b->size);
        memset(G2H(b->mem), 0, b->size);
    } else b->size = 0;
    wr32(out, com_wrap(&b->base, &buf_cls));
    rt_log("[dsound] CreateSoundBuffer(%s, %u bytes, flags 0x%x)", b->primary ? "primary" : "secondary", b->size, flags);
    return DS_OK;
}
static uint32_t d_GetCaps(CPU *c, ComObj *self, const ComMethod *m) {   // DSCAPS: 96 bytes
    if (!M(1)) return DSERR_INVALIDPARAM;
    memset(G2H(M(1)) + 4, 0, 92);
    wr32(M(1) + 4, 0x0F5F);   // DSCAPS_PRIMARY*, SECONDARY*, CONTINUOUSRATE
    wr32(M(1) + 8, 100); wr32(M(1) + 12, 200000);   // secondary sample rates
    return DS_OK;
}
static uint32_t d_GetSpeakerConfig(CPU *c, ComObj *self, const ComMethod *m) { if (M(1)) wr32(M(1), 4); return DS_OK; }   // DSSPEAKER_STEREO
static uint32_t d_ok(CPU *c, ComObj *self, const ComMethod *m) { return DS_OK; }
static const ComMethod dev_m[] = {
    {"QueryInterface", 3, d_QueryInterface, 0}, {"AddRef", 1, com_AddRef, 0}, {"Release", 1, com_Release, 0},
    {"CreateSoundBuffer", 4, d_CreateSoundBuffer, 0}, {"GetCaps", 2, d_GetCaps, 0},
    {"DuplicateSoundBuffer", 3, NULL, 0x80004001u}, {"SetCooperativeLevel", 3, d_ok, 0}, {"Compact", 1, d_ok, 0},
    {"GetSpeakerConfig", 2, d_GetSpeakerConfig, 0}, {"SetSpeakerConfig", 2, d_ok, 0}, {"Initialize", 2, d_ok, 0},
    {"VerifyCertification", 2, d_ok, 0},
};
static ComClass dev_cls = {"IDirectSound8", (int)(sizeof dev_m / sizeof dev_m[0]), dev_m, 0, NULL};

static uint32_t create(uint32_t out) {
    if (!out) return DSERR_INVALIDPARAM;
    DsDev *d = calloc(1, sizeof *d);
    wr32(out, com_wrap(&d->base, &dev_cls));
    return DS_OK;
}
SHIM(dsound_DirectSoundCreate8, 3) { return create(ARG(1)); }
SHIM(dsound_DirectSoundCreate, 3) { return create(ARG(1)); }
// one device: the primary driver (NULL GUID) and the default output. Callback(LPGUID, desc, module, context)
static uint32_t enumerate(CPU *c, uint32_t cb, uint32_t ctx, int wide) {
    if (!cb) return DSERR_INVALIDPARAM;
    const char *names[2] = {"Primary Sound Driver", "Built-in Output"};
    static uint32_t strs[2][2], guid;
    if (!guid) {
        guid = gcalloc(1, 16); wr32(guid, 0xDEF00000u); wr32(guid + 4, 0x52434F52u);   // a fixed device GUID
        for (int k = 0; k < 2; k++) for (int j = 0; j < 2; j++) {
            const char *s = j ? "" : names[k];
            uint32_t n = (uint32_t)strlen(s) + 1, p = gcalloc(n, wide ? 2 : 1);
            for (uint32_t i = 0; i < n; i++) { if (wide) wr16(p + 2 * i, (uint8_t)s[i]); else wr8(p + i, (uint8_t)s[i]); }
            strs[k][j] = p;
        }
    }
    for (int k = 0; k < 2; k++) {
        uint32_t a[4] = {k ? guid : 0, strs[k][0], strs[k][1], ctx};
        if (!guest_call(c, cb, 4, a)) break;
    }
    return DS_OK;
}
SHIM(dsound_DirectSoundEnumerateW, 2) { return enumerate(c, ARG(0), ARG(1), 1); }
SHIM(dsound_DirectSoundEnumerateA, 2) { return enumerate(c, ARG(0), ARG(1), 0); }
// no recording devices
SHIM(dsound_DirectSoundCaptureEnumerateW, 2) { return DS_OK; }
SHIM(dsound_DirectSoundCaptureEnumerateA, 2) { return DS_OK; }
SHIM(dsound_DirectSoundCaptureCreate8, 3) { if (ARG(1)) wr32(ARG(1), 0); return DSERR_NODRIVER; }
SHIM(dsound_DirectSoundCaptureCreate, 3) { if (ARG(1)) wr32(ARG(1), 0); return DSERR_NODRIVER; }
