/* rh_sdl_static.c - ReXGlue: the SDL3 functions the RenHDrum bridge looks up by name, for a
   build where SDL is linked statically (RH_SDL_STATIC). Names not listed come back NULL, as an
   SDL without them would give (the bridge checks each pointer before use). */
#include <string.h>

#include <SDL3/SDL.h>

typedef struct {
    const char *name;
    void *proc;
} RhSdlProc;

#define RH_P(fn) {#fn, (void *)&fn}

static const RhSdlProc kProcs[] = {
    RH_P(SDL_ClearAudioStream),        RH_P(SDL_CloseGamepad),
    RH_P(SDL_DestroyAudioStream),      RH_P(SDL_GetAudioDeviceFormat),
    RH_P(SDL_GetAudioDeviceName),      RH_P(SDL_GetAudioPlaybackDevices),
    RH_P(SDL_GetBooleanProperty),      RH_P(SDL_GetGamepadAxis),
    RH_P(SDL_GetGamepadButton),        RH_P(SDL_GetGamepadConnectionState),
    RH_P(SDL_GetGamepadJoystick),      RH_P(SDL_GetGamepadPath),
    RH_P(SDL_GetGamepadProduct),       RH_P(SDL_GetGamepadSteamHandle),
    RH_P(SDL_GetGamepadType),          RH_P(SDL_GetGamepadVendor),
    RH_P(SDL_GetJoystickID),           RH_P(SDL_GetJoystickPath),
    RH_P(SDL_GetJoystickProperties),   RH_P(SDL_IsJoystickVirtual),
    RH_P(SDL_OpenAudioDeviceStream),   RH_P(SDL_PauseAudioStreamDevice),
    RH_P(SDL_PutAudioStreamData),      RH_P(SDL_ResumeAudioStreamDevice),
    RH_P(SDL_RumbleGamepad),           RH_P(SDL_RumbleJoystick),
    RH_P(SDL_RumbleJoystickTriggers),  RH_P(SDL_SendJoystickEffect),
    RH_P(SDL_free),                    RH_P(SDL_hid_open_path),
    RH_P(SDL_hid_write),               RH_P(SDL_hid_close),
    RH_P(SDL_hid_enumerate),           RH_P(SDL_hid_free_enumeration),
};

void *rh_static_sdl_proc(const char *name) {
    for (size_t i = 0; i < sizeof(kProcs) / sizeof(kProcs[0]); ++i) {
        if (strcmp(kProcs[i].name, name) == 0) {
            return kProcs[i].proc;
        }
    }
    return NULL;
}
