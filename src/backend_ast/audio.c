// src/backend_ast/audio.c

#include "audio.h"
#include "core/globals.h" // For EXIT_FAILURE_HANDLER
#include "core/utils.h" // For EXIT_FAILURE_HANDLER
#include "common/path_virtualization.h"
#include <pscal_paths.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // For strdup
#include <unistd.h>
#include "runtime/vproc/vproc.h"
#include "vm/vm.h" // <<< ADDED: For VM struct and runtimeError prototype


#ifdef SDL
#include "backend_ast/pscal_sdl_runtime.h"
#include "backend_ast/sdl_ios_dispatch.h"

/* One device, and one table of sounds, for all who use them. A process is one user, whatever its threads do. The apps run many
 * programs and go on when one ends, so there each task has the sounds that it loaded, and the last to go closes the device. */
static pthread_mutex_t gSoundLock = PTHREAD_MUTEX_INITIALIZER;
static Mix_Chunk* gLoadedSounds[MAX_SOUNDS];
static int gSoundOwners[MAX_SOUNDS];
static int gSoundUsers[MAX_SOUNDS]; /* who is between InitSoundSystem and QuitSoundSystem; 0 for nobody */
static _Atomic int gSoundUserCount = 0;

static int soundTask(void) {
#if defined(PSCAL_TARGET_IOS)
    return pscalSdlProgram();
#else
    return 1;
#endif
}

/* A thread that is ended in the middle of SDL's sound, or with this lock, would leave it in pieces for the programs that go
 * on: a kill waits. Nothing is printed, nor any file read, in between. */
static int soundEnter(void) {
    const int kills = vprocKillsWait();
    pthread_mutex_lock(&gSoundLock);
    return kills;
}

static void soundLeave(int kills) {
    pthread_mutex_unlock(&gSoundLock);
    vprocKillsAct(kills);
}

/* The rest of these with the lock. */
static int* soundUser(int task) {
    for (int i = 0; i < MAX_SOUNDS; ++i) {
        if (gSoundUsers[i] == task) {
            return &gSoundUsers[i];
        }
    }
    return NULL;
}

static int soundFreeSlot(void) {
    for (int i = 0; i < MAX_SOUNDS; ++i) {
        if (gLoadedSounds[i] == NULL) {
            return i;
        }
    }
    return -1;
}

/* The place of a sound that the task may name, or -1. Programs count from 1. */
static int soundPlace(int sound_id, int task) {
    const int place = sound_id - 1;
    return place >= 0 && place < MAX_SOUNDS && gLoadedSounds[place] && gSoundOwners[place] == task ? place : -1;
}

/* Whether a channel plays a sound of the task. With `halt` none does after that. */
static bool soundPlaying(int task, bool halt) {
    bool playing = false;
    const int channels = Mix_AllocateChannels(-1);
    for (int channel = 0; channel < channels; ++channel) {
        if (!Mix_Playing(channel)) {
            continue;
        }
        const Mix_Chunk* chunk = Mix_GetChunk(channel);
        for (int i = 0; chunk && i < MAX_SOUNDS; ++i) {
            if (gLoadedSounds[i] == chunk && gSoundOwners[i] == task) {
                playing = true;
                if (halt) {
                    Mix_HaltChannel(channel);
                }
                break;
            }
        }
    }
    return playing;
}

static bool soundUsed(int task) {
    const int kills = soundEnter();
    const bool used = soundUser(task) != NULL;
    soundLeave(kills);
    return used;
}

static _Thread_local char gAudioLastOpenError[PATH_MAX + 256];
/* 64 MB is far past any sound shipped with PSCAL and keeps a wrong path from
 * trying to read a whole device into memory. */
#define AUDIO_MAX_SOUND_BYTES (64L * 1024L * 1024L)


static bool audioPathHasDirectorySeparator(const char* path) {
    if (!path) {
        return false;
    }
    return strchr(path, '/') != NULL || strchr(path, '\\') != NULL;
}

/* Hand SDL the bytes rather than the path.
 *
 * SDL opens a file with its own fopen and then refuses anything that is not a
 * regular file or a pipe, testing it with fstat(fileno(fp)). In the app that
 * check says no for a perfectly ordinary file, so every sound failed to load
 * -- the message was only ever "Mix_LoadWAV_RW with NULL src", which named
 * neither the path nor the reason. The sounds are small and we have to resolve
 * the path through the virtual filesystem for SDL anyway, so read the file the
 * way the rest of the VM reads files and give SDL memory it cannot refuse. */
static SDL_RWops* audioOpenRWops(const char* candidate, const char* target, void** owned) {
    *owned = NULL;
#if defined(PSCAL_TARGET_IOS)
    (void)target;
    FILE* f = pscalPathVirtualized_fopen(candidate, "rb");
    if (!f) {
        SDL_SetError("could not open %s: %s", candidate, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        SDL_SetError("could not measure %s: %s", candidate, strerror(errno));
        return NULL;
    }
    long size = ftell(f);
    if (size <= 0 || size > AUDIO_MAX_SOUND_BYTES) {
        fclose(f);
        SDL_SetError("%s is empty or too large (%ld bytes)", candidate, size);
        return NULL;
    }
    rewind(f);
    void* buffer = malloc((size_t)size);
    if (!buffer) {
        fclose(f);
        SDL_SetError("out of memory reading %s", candidate);
        return NULL;
    }
    size_t got = fread(buffer, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buffer);
        SDL_SetError("short read on %s", candidate);
        return NULL;
    }
    /* freesrc frees the RWops; SDL_RWFromMem does not own the buffer, so the
     * caller frees it once Mix has decoded the chunk. */
    SDL_RWops* rw = SDL_RWFromConstMem(buffer, (int)size);
    if (!rw) {
        free(buffer);
        return NULL;
    }
    *owned = buffer;
    return rw;
#else
    (void)candidate;
    return SDL_RWFromFile(target, "rb");
#endif
}

/* The sound's number, or 0. */
static int audioTryLoadChunk(const char* candidate, char* resolved, size_t resolved_size) {
    if (!candidate || candidate[0] == '\0') {
        return 0;
    }
    char host_path[PATH_MAX];
    const char* target = pscalPathVirtualized_hostPath(candidate, host_path);
    /* Open the file here rather than through the Mix_LoadWAV macro: when the
     * open fails, Mix only ever says "Mix_LoadWAV_RW with NULL src", which
     * names neither the reason nor the path SDL actually tried. */
    void* owned_buffer = NULL;
    SDL_RWops* rw = audioOpenRWops(candidate, target, &owned_buffer);
    if (!rw) {
        snprintf(gAudioLastOpenError, sizeof(gAudioLastOpenError),
                 "%s (as '%s'): %s", candidate, target ? target : "(null)", SDL_GetError());
        return 0;
    }
    const int kills = soundEnter();
    const bool used = soundUser(soundTask()) != NULL; /* A thread of the program may have ended that since. */
    const int place = used ? soundFreeSlot() : -1;
    Mix_Chunk* chunk = Mix_LoadWAV_RW(rw, 1);
    free(owned_buffer);
    if (!chunk) {
        snprintf(gAudioLastOpenError, sizeof(gAudioLastOpenError),
                 "%s (as '%s'): %s", candidate, target ? target : "(null)", Mix_GetError());
    } else if (place < 0) {
        Mix_FreeChunk(chunk);
        chunk = NULL;
        snprintf(gAudioLastOpenError, sizeof(gAudioLastOpenError), "%s",
                 used ? "too many sounds are loaded" : "the sound system was closed");
    } else {
        gLoadedSounds[place] = chunk;
        gSoundOwners[place] = soundTask();
    }
    soundLeave(kills);
    if (!chunk) {
        return 0;
    }
    if (resolved && resolved_size > 0) {
        snprintf(resolved, resolved_size, "%s", candidate);
    }
    return place + 1;
}

static int audioTryLoadFromRoot(const char* root,
                                const char* filename,
                                char* resolved,
                                size_t resolved_size) {
    if (!root || root[0] == '\0' || !filename || filename[0] == '\0') {
        return 0;
    }
    char candidate[PATH_MAX];
    int written = snprintf(candidate, sizeof(candidate), "%s/%s", root, filename);
    if (written <= 0 || (size_t)written >= sizeof(candidate)) {
        return 0;
    }
    return audioTryLoadChunk(candidate, resolved, resolved_size);
}

static int audioResolveAndLoadChunk(const char* filename,
                                    char* resolved,
                                    size_t resolved_size) {
    int sound = audioTryLoadChunk(filename, resolved, resolved_size);
    if (sound) {
        return sound;
    }
    if (!filename || filename[0] == '\0') {
        return 0;
    }
    if (audioPathHasDirectorySeparator(filename)) {
        return 0;
    }

    const char* searchEnv = getenv("PSCAL_SOUND_PATH");
    if (searchEnv && searchEnv[0] != '\0') {
        size_t envLen = strlen(searchEnv);
        char* roots = (char*)malloc(envLen + 1);
        if (roots) {
            memcpy(roots, searchEnv, envLen + 1);
            char* cursor = roots;
            while (cursor && cursor[0] != '\0') {
                char* sep = strchr(cursor, ':');
                if (sep) {
                    *sep = '\0';
                }
                if (cursor[0] != '\0') {
                    sound = audioTryLoadFromRoot(cursor, filename, resolved, resolved_size);
                    if (sound) {
                        free(roots);
                        return sound;
                    }
                }
                if (!sep) {
                    break;
                }
                cursor = sep + 1;
            }
            free(roots);
        }
    }

    const char* fallbackRoots[] = {
        "/lib/sounds",
        "lib/sounds",
        "../lib/sounds"
    };
    for (size_t i = 0; i < sizeof(fallbackRoots) / sizeof(fallbackRoots[0]); ++i) {
        sound = audioTryLoadFromRoot(fallbackRoots[i], filename, resolved, resolved_size);
        if (sound) {
            return sound;
        }
    }

    const char* installRootResolved = getenv("PSCAL_INSTALL_ROOT_RESOLVED");
    if (installRootResolved && installRootResolved[0] != '\0') {
        char installSounds[PATH_MAX];
        int written = snprintf(installSounds, sizeof(installSounds), "%s/lib/sounds", installRootResolved);
        if (written > 0 && (size_t)written < sizeof(installSounds)) {
            sound = audioTryLoadFromRoot(installSounds, filename, resolved, resolved_size);
            if (sound) {
                return sound;
            }
        }
    }

    const char* installRoot = getenv("PSCAL_INSTALL_ROOT");
    if (installRoot && installRoot[0] != '\0') {
        char installSounds[PATH_MAX];
        int written = snprintf(installSounds, sizeof(installSounds), "%s/lib/sounds", installRoot);
        if (written > 0 && (size_t)written < sizeof(installSounds)) {
            sound = audioTryLoadFromRoot(installSounds, filename, resolved, resolved_size);
            if (sound) {
                return sound;
            }
        }
    }

    sound = audioTryLoadFromRoot(PSCAL_SOUNDS_DIR, filename, resolved, resolved_size);
    if (sound) {
        return sound;
    }

    return 0;
}

// VM-native version of LoadSound.
Value vmBuiltinLoadsound(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "LoadSound expects 1 argument (FileName: String).");
        return makeInt(-1);
    }
    Value fileNameVal = args[0];
    if (!isPascalStringType(VALUE_TYPE(fileNameVal)) || AS_STRING(fileNameVal) == NULL) {
        runtimeError(vm, "LoadSound argument must be a valid String. Got %s.", varTypeToString(VALUE_TYPE(fileNameVal)));
        return makeInt(-1);
    }

    int soundID = audioLoadSound(AS_STRING(fileNameVal));
    return makeInt(soundID);
}

/* With the lock. False with what failed, and why. */
static bool audioOpenDevice(const char** what, char* why, size_t why_size) {
    // MIX_INIT_OGG and MIX_INIT_MP3 require external libraries (libvorbis, libmad/libmpg123).
    int mix_flags = 0;
    #ifdef INCLUDE_OGG_MP3_SUPPORT // Define this macro in your Makefile if you have the libs
    mix_flags |= MIX_INIT_OGG | MIX_INIT_MP3;
    #endif
    // Without a format that was asked for WAV still works.
    (void)Mix_Init(mix_flags);
    // Frequency, format, channels (2 for stereo), size of the audio buffer.
    if (Mix_OpenAudio(MIX_DEFAULT_FREQUENCY, MIX_DEFAULT_FORMAT, 2, 2048) < 0) {
        *what = "Mix_OpenAudio";
        snprintf(why, why_size, "%s", Mix_GetError());
        Mix_Quit();
        return false;
    }
    return true;
}

static void audioCloseDevice(void) {
    int open_freq, open_channels;
    Uint16 open_format;
    Mix_HaltGroup(-1);
    Mix_HaltMusic();
    if (Mix_QuerySpec(&open_freq, &open_format, &open_channels) != 0) {
        Mix_CloseAudio();
    }
}

typedef struct {
    int task;
    const char* failed; /* what did, if anything */
    char why[256];
} SoundStart;

static void soundStart(void* arg) {
    SoundStart* start = (SoundStart*)arg;
    if (!sdlStart(SDL_INIT_AUDIO, start->why, sizeof(start->why))) {
        start->failed = "SDL_Init(SDL_INIT_AUDIO)";
        return;
    }
    bool added = false;
    const int kills = soundEnter();
    int* place = soundUser(start->task) ? NULL : soundUser(0);
    if (place && (atomic_load(&gSoundUserCount) > 0 || audioOpenDevice(&start->failed, start->why, sizeof(start->why)))) {
        *place = start->task;
        atomic_fetch_add(&gSoundUserCount, 1);
        added = true;
    }
    soundLeave(kills);
    if (!added) {
        sdlStop(SDL_INIT_AUDIO);
    }
}

// Initialize the SDL audio subsystem and SDL_mixer
void audioInitSystem(void) {
    SoundStart start = { .task = soundTask() };
#if defined(PSCAL_TARGET_IOS)
    /* SDL's thread for the device is of the task that opens it, and the main thread is of none: so it goes on when the program
     * that came first has ended, and no kill ends it. Nobody waits for the main thread with the lock. */
    pscalSdlOnMain(NULL, soundStart, &start);
#else
    soundStart(&start);
#endif
    if (start.failed) {
        fprintf(stderr, "Runtime error: %s failed: %s\n", start.failed, start.why);
#if !defined(PSCAL_TARGET_IOS) /* There the program goes on without its sounds. */
        EXIT_FAILURE_HANDLER();
#endif
    }
}

/* What the task has of the sound goes. */
void audioTaskEnded(int task) {
    if (atomic_load(&gSoundUserCount) == 0) {
        return;
    }
    const int kills = soundEnter();
    int* user = soundUser(task);
    if (user) {
        (void)soundPlaying(task, true);
        for (int i = 0; i < MAX_SOUNDS; ++i) {
            if (gLoadedSounds[i] && gSoundOwners[i] == task) {
                Mix_FreeChunk(gLoadedSounds[i]);
                gLoadedSounds[i] = NULL;
            }
        }
        *user = 0;
        if (atomic_fetch_sub(&gSoundUserCount, 1) == 1) {
            audioCloseDevice();
        }
    }
    soundLeave(kills);
    if (user) {
        sdlStop(SDL_INIT_AUDIO);
    }
}

// Shut down SDL_mixer and the SDL audio subsystem
void audioQuitSystem(void) {
    audioTaskEnded(soundTask());
}

void audioCleanupAtExit(void) {
    audioQuitSystem();
    Mix_Quit();
}

// Load a sound file (like a .wav). Returns an integer ID (1-based index) or -1 on error.
int audioLoadSound(const char* filename) {
    if (!soundUsed(soundTask())) {
        fprintf(stderr, "Runtime error: Sound system not initialized. Call InitSoundSystem before LoadSound.\n");
        return -1; // Indicate error by returning -1
    }
    if (!filename || filename[0] == '\0') {
        fprintf(stderr, "Runtime error: LoadSound requires a valid filename string.\n");
        return -1;
    }
    const int kills = soundEnter();
    const bool full = soundFreeSlot() < 0;
    soundLeave(kills);
    if (full) {
        fprintf(stderr, "Runtime error: Maximum number of loaded sounds (%d) reached. Cannot load '%s'.\n", MAX_SOUNDS, filename);
        return -1; // Indicate error
    }

    // For bare filenames, fall back to common lib/sounds roots.
    char resolved_path[PATH_MAX];
    resolved_path[0] = '\0';
    gAudioLastOpenError[0] = '\0';
    const int sound = audioResolveAndLoadChunk(filename, resolved_path, sizeof(resolved_path));
    if (sound == 0) {
        fprintf(stderr, "Runtime error: could not load sound '%s': %s\n", filename, gAudioLastOpenError);
        return -1; // Indicate error
    }
    DEBUG_PRINT("[DEBUG AUDIO] Loaded sound '%s' from '%s' as %d.\n", filename, resolved_path, sound);
    return sound;
}

// Play a loaded sound effect once. Takes the 1-based sound ID.
void audioPlaySound(int soundID) {
    const int task = soundTask();
    char why[256] = "";
    const int kills = soundEnter();
    const bool used = soundUser(task) != NULL;
    const int place = soundPlace(soundID, task);
    // Channel -1 is the first free one, loops 0 plays it once.
    const int channel = place >= 0 ? Mix_PlayChannel(-1, gLoadedSounds[place], 0) : -1;
    if (place >= 0 && channel < 0) {
        snprintf(why, sizeof(why), "%s", Mix_GetError());
    }
    soundLeave(kills);
    if (!used) {
        DEBUG_PRINT("[DEBUG AUDIO] Sound system not initialized. Skipping PlaySound(ID: %d).\n", soundID);
    } else if (place < 0) {
        fprintf(stderr, "Runtime warning: PlaySound called with an invalid or unloaded SoundID %d.\n", soundID);
    } else if (channel < 0) {
        fprintf(stderr, "Runtime warning: Mix_PlayChannel failed for SoundID %d: %s\n", soundID, why);
    }
}

// Free a loaded sound effect from memory. Takes the 1-based sound ID.
void audioFreeSound(int soundID) {
    const int task = soundTask();
    const int kills = soundEnter();
    const bool used = soundUser(task) != NULL;
    const int place = soundPlace(soundID, task);
    if (place >= 0) {
        Mix_FreeChunk(gLoadedSounds[place]);
        gLoadedSounds[place] = NULL;
    }
    soundLeave(kills);
    if (used && place < 0) {
        fprintf(stderr, "Runtime warning: FreeSound called with invalid or unloaded SoundID %d.\n", soundID);
    }
}

// Stop all currently playing sounds without tearing down the sound system. Safe to call even if nothing is playing.
void audioStopAllSounds(void) {
    const int kills = soundEnter();
    if (soundUser(soundTask())) {
        (void)soundPlaying(soundTask(), true);
    }
    soundLeave(kills);
}

// The builtins (assuming these are correctly placed after Audio_... function definitions)

Value vmBuiltinInitsoundsystem(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) runtimeError(vm, "InitSoundSystem expects 0 arguments.");
    else audioInitSystem();
    return makeVoid();
}

Value vmBuiltinPlaysound(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "PlaySound expects 1 integer argument.");
    } else {
        audioPlaySound((int)AS_INTEGER(args[0]));
    }
    return makeVoid();
}

Value vmBuiltinFreesound(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "FreeSound expects 1 integer argument.");
    } else {
        audioFreeSound((int)AS_INTEGER(args[0]));
    }
    return makeVoid();
}

Value vmBuiltinStopallsounds(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "StopAllSounds expects 0 arguments.");
    } else {
        audioStopAllSounds();
    }
    return makeVoid();
}

Value vmBuiltinQuitsoundsystem(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) runtimeError(vm, "QuitSoundSystem expects 0 arguments.");
    else audioQuitSystem();
    return makeVoid();
}

Value vmBuiltinIssoundplaying(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "IsSoundPlaying expects 0 arguments.");
        return makeBoolean(false);
    }
    const int kills = soundEnter();
    const bool playing = soundUser(soundTask()) && soundPlaying(soundTask(), false);
    soundLeave(kills);
    return makeBoolean(playing);
}
#endif
