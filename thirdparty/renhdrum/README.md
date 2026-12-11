# RenHDrum 0.7.2 bridge

DualSense HD haptics (and HD rumble for other pads) through the
[RenHDrum recomp C bridge](https://github.com/trzz1214/RenHDrum/tree/v0.7.2/integrations/recomp-c),
MIT license (LICENSE-MIT). `renhdrum.h` is from the
[v0.7.2 release](https://github.com/trzz1214/RenHDrum/releases/tag/v0.7.2). The bridge loads the
optional `renhdrum.dll` beside the executable (the player downloads it) and checks its ABI; without
it nothing changes. Windows only.

Copied from Super Odyssey PC Recomp's copy (which keeps SDL event pumping on the host's main thread
and guards the Windows header macro). ReXGlue change: `RH_SDL_STATIC` (SDL is linked statically
into the runtime, so `rh_sdl_static.c` hands the bridge SDL's functions by name instead of
`GetProcAddress` on SDL3.dll). Used by `src/input/sdl/dualsense_haptics.cpp`.
