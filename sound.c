#define _GNU_SOURCE
#include "sound.h"

#include <SDL3/SDL.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "speed.h"

#define DELAY_MS 400  // le son met ce temps à sortir (kobo-os, player.c)
#define AHEAD_MS 100  // dont celui-ci dans la file de la carte son

static char connected[PATH_MAX]; // ce fichier est là tant que le casque l'est (rootfs/bin/bt.sh)

static SDL_AudioStream *open_speakers(const SDL_AudioSpec *spec, int *device_ms) {
    if (getenv("KOBO_EMU_MUTE")) return NULL;
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1"); // l'app nous arrête par SIGTERM : tout de suite
    SDL_SetAppMetadata("Kobo Libra Colour", NULL, NULL);
    if (!SDL_Init(SDL_INIT_AUDIO)) return NULL;
    SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, spec, NULL, NULL);
    SDL_AudioSpec device;
    int frames;
    if (stream && SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream), &device, &frames) && device.freq > 0)
        *device_ms = frames * 1000 / device.freq;
    if (stream) SDL_ResumeAudioStreamDevice(stream);
    return stream;
}

int sound_play(int argc, char **argv) {
    Uint64 start = SDL_GetTicks();
    int hz = 44100, channels = 2, device_ms = 0;
    for (int i = 1; i < argc; i++) {
        sscanf(argv[i], "sample-rate=%d", &hz);
        sscanf(argv[i], "num-channels=%d", &channels);
    }
    if (hz <= 0 || channels <= 0) return 1;
    speed_leave();
    const char *dir = getenv("KOBO_EMU_DIR");
    snprintf(connected, sizeof connected, "%s/bluetooth/connected", dir ? dir : "");
    SDL_AudioSpec spec = {SDL_AUDIO_S16LE, channels, hz};
    SDL_AudioStream *stream = open_speakers(&spec, &device_ms);

    int frame = 2 * channels, per_ms = hz * frame / 1000;
    static char sound[65536];
    int piece = hz / 50 * frame < (int)sizeof sound ? hz / 50 * frame : (int)sizeof sound; // 20 ms
    // D'abord du silence dans la file : le son la suit, il sort donc AHEAD_MS après sa lecture.
    Uint64 spent = SDL_GetTicks() - start;
    if (spent < DELAY_MS - AHEAD_MS) SDL_Delay((Uint32)(DELAY_MS - AHEAD_MS - spent));
    for (int silence = AHEAD_MS - device_ms; stream && silence > 0; silence -= 20) SDL_PutAudioStreamData(stream, sound, piece);
    start = SDL_GetTicks();
    long played = 0;
    ssize_t n;
    while ((n = read(0, sound, piece)) > 0) {
        if (access(connected, F_OK) != 0) return 1;
        if (stream) {
            SDL_PutAudioStreamData(stream, sound, (int)n);
            while (SDL_GetAudioStreamQueued(stream) > AHEAD_MS * per_ms) SDL_Delay(2);
            continue;
        }
        played += n;
        long due = played / per_ms; // l'heure où ce morceau finit de jouer
        long now = (long)(SDL_GetTicks() - start);
        if (due > now) SDL_Delay((Uint32)(due - now));
        else if (now - due > 100) start = SDL_GetTicks(), played = 0; // rien reçu un moment : on repart d'ici
    }
    if (stream) SDL_FlushAudioStream(stream);
    while (stream && SDL_GetAudioStreamQueued(stream) > 0 && access(connected, F_OK) == 0) SDL_Delay(5);
    SDL_Delay((Uint32)(stream ? device_ms : AHEAD_MS));
    return 0;
}
