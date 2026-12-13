/*
 * SDL2's espix audio backend: one output device, on espix_audio_stream.
 *
 * The engine already has what SDL wants: a PCM ring the app writes and the
 * engine drains to whatever sink is connected -- A2DP, an I2S codec -- on its
 * own task. So the driver is small: open a stream at 16-bit stereo 44.1 kHz
 * (the engine adopts the format if the sink can, or converts; SDL converts the
 * application's format to it), and write the mix buffer in PlayDevice. That
 * write blocks while the ring is full, which is the clock: no timer, and no
 * drift against the sink.
 *
 * One device, and no hotplug: espix has no "is a sink connected" query, so the
 * open is the probe and says so when it fails. Capture is not here yet.
 */
#include "SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_ESPIX

#include "SDL_audio.h"

#include "audio/SDL_audio_c.h"
#include "audio/SDL_sysaudio.h"

#include "espix_audio.h"

/* SDL_sysaudio.h undefines _THIS at its end: each driver's own header defines it. */
#define _THIS SDL_AudioDevice *_this

/* The driver's own data, behind the opaque pointer SDL_sysaudio.h declares. */
struct SDL_PrivateAudioData {
    espix_audio_stream_t *stream;
    Uint8                *buf;
    int                   len;
};

static int ESPIXAUDIO_OpenDevice(_THIS, const char *devname)
{
    struct SDL_PrivateAudioData *d;
    espix_audio_format_t fmt = { 44100, 2, 16 };

    (void)devname;
    _this->spec.format   = AUDIO_S16SYS;
    _this->spec.channels = 2;
    _this->spec.freq     = 44100;
    _this->spec.samples  = 1024;
    SDL_CalculateAudioSpec(&_this->spec);

    d = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*d));
    if (d == NULL) {
        return SDL_OutOfMemory();
    }
    d->stream = espix_audio_stream_open(&fmt);
    if (d->stream == NULL) {
        SDL_free(d);
        return SDL_SetError("espix: no audio sink (connect a speaker or an I2S codec)");
    }
    d->len = (int)_this->spec.size;
    d->buf = (Uint8 *)SDL_malloc(d->len);
    if (d->buf == NULL) {
        (void)espix_audio_stream_close(d->stream);
        SDL_free(d);
        return SDL_OutOfMemory();
    }
    _this->hidden = d;
    return 0;
}

static void ESPIXAUDIO_CloseDevice(_THIS)
{
    struct SDL_PrivateAudioData *d = _this->hidden;

    if (d == NULL) {
        return;
    }
    if (d->stream != NULL) {
        (void)espix_audio_stream_close(d->stream);
    }
    SDL_free(d->buf);
    SDL_free(d);
    _this->hidden = NULL;
}

static Uint8 *ESPIXAUDIO_GetDeviceBuf(_THIS)
{
    return _this->hidden->buf;
}

static void ESPIXAUDIO_PlayDevice(_THIS)
{
    struct SDL_PrivateAudioData *d = _this->hidden;
    int              off = 0;

    while (off < d->len) {
        const size_t n = espix_audio_stream_write(d->stream, d->buf + off,
                                                  (size_t)(d->len - off));
        if (n == 0) {
            break;      /* the ring is full and something is wrong; drop the rest */
        }
        off += (int)n;
    }
}

/* PlayDevice blocks until the ring takes the buffer: that is the pacing. */
static void ESPIXAUDIO_WaitDevice(_THIS)
{
    (void)_this;
}

static void ESPIXAUDIO_DetectDevices(void)
{
    SDL_AudioSpec spec;

    SDL_zero(spec);
    spec.format   = AUDIO_S16SYS;
    spec.channels = 2;
    spec.freq     = 44100;
    spec.samples  = 1024;
    SDL_CalculateAudioSpec(&spec);
    SDL_AddAudioDevice(SDL_FALSE, "espix audio", &spec, NULL);
}

static SDL_bool ESPIXAUDIO_Init(SDL_AudioDriverImpl *impl)
{
    impl->DetectDevices = ESPIXAUDIO_DetectDevices;
    impl->OpenDevice    = ESPIXAUDIO_OpenDevice;
    impl->CloseDevice   = ESPIXAUDIO_CloseDevice;
    impl->GetDeviceBuf  = ESPIXAUDIO_GetDeviceBuf;
    impl->PlayDevice    = ESPIXAUDIO_PlayDevice;
    impl->WaitDevice    = ESPIXAUDIO_WaitDevice;

    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    impl->HasCaptureSupport          = SDL_FALSE;
    return SDL_TRUE;
}

AudioBootStrap ESPIXAUDIO_bootstrap = {
    "espix", "SDL espix audio driver", ESPIXAUDIO_Init, SDL_FALSE
};

#endif /* SDL_AUDIO_DRIVER_ESPIX */
