# offline-shaders: guest pipelines that depend only on the shaders

Branch `offline-shaders` of the ReXGlue SDK fork, made from `fifastreet3` (f3d87e8c). Goal: a port
prepares every shader from the game's files at setup, with no recorded play-through, and builds no
pipeline while playing.

## Paused 2026-12-19 ~18:35 (owner: SDK session paused until after Dec 25): where I am

Work folder `_shared\sdk-offline-shaders-work` (scripts, test copies, runs\, snaps\). All game folders only read.
Queue: `run_locked.ps1` (wait file `_shared\locks\wait\sdk.txt`, one waiter at a time; `-Both` for timing).

1. **Offline shader switches: the "turn them on" line does not hold for a cold cache (KC, 18:5x, its NOTES 39).**
   KC coldos1 (all three on, empty cache, tour_play, 4090, both slots) against coldday1 (all off): 40 hitches against
   17, worst 1,513 ms (opening) and 822 ms (play); 90 "fragment shader library made while playing" (6.5 s in all,
   24-199 ms each) against 7. Keys mostly ps mods 00064000... / 00060000... (e.g. vs 3D46D4B843BC1698/
   00000040000000FF ps B8E56158A49812E4/00064000000000FF rpk 00000008, 186 ms). KC keeps them off. My KC / GRAW
   numbers were warm runs. Not split by switch; the 0x40000 bit next to offline 0x20000 suggests the param_gen
   variants the cold boot doesn't prepare (check: coldos1 with only param_gen_variants off). Logs: Knights
   Contract\work\runs\coldos1.log, coldday1.log. Before the restart's first run: re-check the SDK-FIXES ~18:10 line.
   (Earlier:) **Offline shader switches: done.** "Should a port turn them on" is in SDK-FIXES ~18:10; every game told. KC will
   merge up to 449baf3c and decide from its own cold run. Open: GRAW's match-load miss of stored pixel shader
   variants (59 libraries at the load); waits for GRAW's cold mp run with the 6c81b150 logs.
2. **Hor+ by projection in VS constants (`wide_projection_vs`, branch wide-projection):**
   - 6c034086 compiled and works on GRAW's campaign (Training, cwA2 / cwA3: c4-c7 rows widened, true shape, more at
     the sides). 5a266e60 (accept a world-view-projection: no constant-w test) is pushed and merged into
     graw-offline-test but **not compiled yet**.
   - Open: the widened runs are slower with the same draws (2,663-2,678 a frame): 44-51 FPS (cwA3) and once 32-35
     (cwA2) against 59-60; with `--occlusion_query_enable=false` 50-55 (cwO3). Next: the GPU-timestamp pair, both
     slots (cancelled before it started):
     `$w = @('--headless=true','--window_width=2520','--window_height=1080','--video_mode_follows_window=false',
     '--show_fps_counter=true','--present_capture_interval_ms=15000','--draw_resolution_scale_x_factor=1.3333333',
     '--present_display_aspect=2.3703704','--vulkan_gpu_timestamp_buckets=true')`;
     `.\run_locked.ps1 -Both -Game graw -Exe graw_campaign -Script camp_wide2 -Name cwB4 -Timeout 150 -GameArgs $w
     -Name2 cwA4 -GameArgs2 ($w + @('--wide_projection_vs=4','--wide_projection_x=0.75'))`
     (rebuild first, for 5a266e60: `.\run_locked.ps1 -Both -BuildOnly -BuildCmd '"<work>\build_graw.bat"' -Name grBuild3`).
     Then python gpu_buckets.py runs/cwB4.log runs/cwA4.log.
   - GRAW (its answer, 18:5x; paused too): GRAW's campaign no longer needs wide_projection_vs. It widens at the
     source: sub_821820C8(view) takes aspect = u16 view+604 / view+606 and, for perspective views, calls
     sub_8212B1B0(out, vertical FOV, aspect, near, far); its hook gives the aspect the picture's shape for 16:9
     viewports, so the game's culling matches (GRAW NOTES 51, runs cwide2 / cwin2). That is the catch with widening
     at draw time: the game still culls by its 16:9 frustum, so objects only in the added sides can be missing.
     Check that in cwA pictures (edges) before offering wide_projection_vs to a port; prefer a source hook where one
     is found. GRAW's 3D VS constants: c0-c2 world-view rows, c4-c7 the projection, uploaded by sub_82181730 via
     SetVertexShaderConstantF sub_824C8788 (4 registers from view+332); 2D pages orthographic c4 / c5.z 0.0035-0.094;
     HUD / menus VS 163102E6 (mode s, c0 = 1/640 0 0 -1). Logs: GRAW\work\runs\vsw3, vsw4, vproj1, chud1.log.
   - GRAW 2 (its answer, 18:4x; GRAW 2 paused too): the same pure projection in c4-c7 of every 3D draw, rows z-up
     (1.33044 / 2.36522 = 16:9, near 0.1), c0-c3 the world matrix; so `--wide_projection_vs=4` with x =
     (16/9) / aspect. Its 2D layer (VS BC85A0722BC60F1F, 5E86638787777C19) has c4-c7 (1.125 / 2 / w row 0 0 0 1):
     rejected by the w-row test. Not checked: the 512x512 passes' c4-c7 (VS 75BADCA4 / A8FE38D6 / 4ED348AA), weapon
     view, scopes, map. One frame's constants: GRAW2\work\runs\hud2_m00.log ("frame=6284"). Its ready command is at
     the top of GRAW2\PLAN.md; its aspect comes from `graw2_wide_aspect` (campaign\src\graw2_campaign_app.h).
3. **GRAW 2 mission 4, command processor ~3.3 us a draw (its NOTES 37):** test copy graw2-bin (its 16:02 campaign exe
   + AI DLL, game junction), graw2-cache (its shader store copy), SDK worktree `_shared\sdk-graw2-cp` branch graw2-cp
   = origin/graw2 438acce7 (local, nothing changed yet), built (g2Build0). Profile run: `.\prof_graw2.ps1 -Name g2P1`
   (tour_m04_cp.txt; samples the busiest threads for 10 s from the intro's "log sample", into g2P1.prof; per-frame
   `[frame cpu]` lines over the intro and the town view).
   - First sample (g2P0, the intro, 30 a second): game thread 91 % of a core, 41 % + 11 % in D3D's fence spin
     (sub_8258FF50 / sub_825A6420); **the command processor thread only 55 %**: ntdll 19.8 %, the NVIDIA driver
     17.1 %, WriteRegister 9.5 + 8.9 %, UpdateBindings 5.6 %, ExecutePacketType0 4.4 %, bit_scan_forward 1.9 % (an
     out-of-line call into rexruntimerd.dll), cvar::HasNonDefaultValue 1.1 % (per draw), XXH3 1.0 %,
     TextureCache::DebugLogTeamProfileBackgroundTextureCandidate 0.4 % (a debug hook on the draw path).
     So both sides wait part of the time: look first at when the fence the game spins on gets written back (at the
     EVENT_WRITE / MEM_WRITE as the CP passes it, or only after a submit), then the per-draw costs above.
     Full list: work folder g2P0.prof.txt.
     g2P0 ran to the end (RTX 4090, Forza in the other slot): 798 `[frame cpu]` lines over the intro and the town
     view, medians interval 17.1 ms, wait_reg_mem 9.1 ms, submit 2.6 ms, swap 1.4 ms, 3,287 draws, 59 copies
     (runs\g2P0.log; not split by stretch yet).
   - Not started: the 39 ms vkQueueSubmit (GRAW 2's frame 2234, hitch3_m04).
- Messages while paused, for the restart:
   - GRAW (un-paused for glitches / shader stutter) asked for the graw + offline-shaders merge as a pushed branch;
     told it how to resolve the two conflicts itself (adjacent cvar blocks, keep both) and to leave the three switches
     off. Its cold campaign run at defaults (graw 7efeacb1, cold6_train / cold6_miss, 1868 libraries / 154 shaders):
     18 libraries in play per tour, 0 first-use pipelines; at the campaign menu (62 ms frame) pre-raster vs 3D778461 /
     4174C674 with ps 3445071A/0002400000000003 gs 3 (61 / 83 ms), vs BBF18A9A with ps B92B8AA0/0002400000000001 gs 3
     (42 ms), fragment 3445071A/...3 (17), 25BED702/...3 (19), B92B8AA0/0002000000000001 (11), 2E372EA2/
     0002400000010001 and /0002400000000001 (8 each); at Training's first frame (193.5 / 160.7 ms) vs 4174C674 with
     ps 3445071A/0002400000000003 gs 0 (63 ms), vs 7F2F85DF without ps (33 ms), fragment 3445071A/0002000000000003
     (24 ms). So gs 3 (point sprite / rect list) pre-raster libraries and early-hint variants of stored pixel shaders
     aren't prepared at boot. Logs GRAW\work\runs\cold6_train.log, cold6_miss.log.
   - GRAW cold mp at defaults (cold6_mp, graw 7efeacb1, Setup Equipment confirmed): 976 libraries / 154 shaders in
     11.4 s; 21 made while playing (2,011 ms), 7 waits. Match load (1,117 ms frame): fragment 29171ADD/
     000240007FFC7FFF 224 ms, C9437C62/00024000FFF0FFFF 280, 2447DB28/00024000FFF0FFFF 198; 915F2527/
     000200000078007F pre-raster 152 + fragment 97. In play (184 + 310 ms frames at its start, 317 ms later):
     CCC7B478/00024000FFF0FFFF 169, 8FC74FB2/000240003FFC3FFF 169, AC934997/000240007FFC7FFF 199, BE0D67AF/
     00024000FFF0FFFF 299, EDADD591/00024000FFF0FFFF 302. Before the lobby: vs 8213724E with ps E4F08314/
     0002400000000003 (pre-raster 50, fragment 25 / 28 with /0002000000000003), 502 and 523 ms frames. So the misses
     are early-hint (0x4000) variants with full interpolator masks (FFFF / 7FFF / 3FFF and centroid FFF0 / 7FFC /
     3FFC), the masks the boot's patterns don't cover. Log GRAW\work\runs\cold6_mp.log. GRAW will run 6c81b150's
     "other libraries" lines once it has a merge it can build (told how to resolve it itself).
   - GRAW merged origin/offline-shaders into its SDK graw branch itself (local 314021f8, both cvar lists kept,
     builds; not pushed yet). Its cold mp run with the 6c81b150 logging, switches at defaults, is queued (cold7); it
     will send the "other libraries" lines for C9437C62 / 29171ADD / 915F2527 and the in-play misses.
4. Branch state: offline-shaders, perf-overlay, forza3-squeeze-y, wide-projection pushed; graw-offline-test,
   kc-offline-test, graw2-cp local test merges only.

## Switches (every change from stock has one)

| cvar | default | what |
|---|---|---|
| `vulkan_offline_pipelines` | false | The whole mode. Off = stock pipelines, nothing below runs. |
| `vulkan_offline_vertex_fetch` | true | Vertex shaders translated with their vertex fetch fields cleared; the real fields read per draw. Off = one translation per rewritten shader. |
| `vulkan_offline_background` | true | Libraries of shaders the game makes while running are made on background threads. Off = on the GPU thread. |
| `vulkan_offline_centroid_variants` | true | Pixel shaders also prepared with centroid sampling (MSAA "centroids only"). |
| `vulkan_offline_geometry_variants` | true | Vertex shaders also prepared with the SDK's rectangle/point/quad geometry shaders. |
| `vulkan_offline_centroid_patterns` | "" | Extra pixel shader libraries for per-interpolator centroid masks (GRAW 2: `F,3F,7F,3,7`). From GRAW 2's 18d83cbc. |
| `vulkan_offline_lto` | -1 | Link-time optimised linking: -1 = only where AMD's proprietary driver needs it (depth-only pass, pixel shader can discard), 0 = never, 1 = always. |
| `vulkan_offline_lto_background` | false | Those optimised links are made on the background threads: the draw gets the fast link at once, the optimised one is swapped in when ready. Off = the optimised link at the draw (100-250 ms on the 780M). |
| `vulkan_offline_log` | false | Log every link. |
| `guest_shader_setup_jobs` | true | Run the port's setup jobs (the game's own HLSL compiler at setup). |

## How it works

- **Pipeline libraries (VK_EXT_graphics_pipeline_library).** Four parts: vertex input (one per topology
  class), pre-rasterization (vertex shader + the SDK's geometry shader), fragment shader (pixel shader),
  fragment output (formats, samples). At a draw the four are fast-linked (no compile). Layouts use
  INDEPENDENT_SETS.
- **Dynamic state.** EDS1/2 (core in Vulkan 1.3): cull mode, front face, topology, depth test/write/compare,
  stencil, depth bias, primitive restart. EDS3 where the device has it: polygon mode, depth clamp, samples,
  sample mask, alpha to coverage, blend enable/equation/write mask.
- **Shader translations that don't depend on the other shader.** The vertex shader writes every
  interpolator up to the last it uses (locations = interpolator index); the pixel shader reads all it
  needs and zeroes those past the vertex shader's count (system constant `vs_interpolator_count`).
  Pixel parameters (param gen: screen position / face / point coordinates) are a system constant too
  (`ps_param_gen`), not a variant.
- **Vertex fetch read at run time (`vulkan_offline_vertex_fetch`).** Games rewrite the vertex fetch
  instructions of a vertex shader for each mesh's vertex layout (format, stride, offset, destination,
  swizzle...). Each vertex shader is now translated in a "cleared" form: every field a game rewrites is
  zero, the real instruction words of the draw's shader are put in the system constants
  (`vertex_fetch_slots[64]`, 3 words each; only the draw's shader's slots are uploaded) and decoded in the shader (fetch constant, mini fetch,
  index rounding, stride, offset, endianness, the 15 formats, signed / normalized / integer,
  exponent bias, destination swizzle and register). All rewritten versions of a shader share one
  translation and one set of libraries. Shaders with more than 64 vertex fetches or a relative
  destination are translated as they are (logged with the reason, counted at start). In the four
  ports' 2,080 stored vertex shaders the most fetches is 16 and none has a relative destination.
  The fetch base address takes 29 bits, as the console's GPU (Top Spin 3's `gpu_vfetch_physical_address`).
- **At start** every stored shader (the `.xsh` file) gets its libraries, on all cores. Stored pipelines
  (`.xpso`) are ignored. Predicted variants: geometry shaders (above), pixel shader with/without
  centroid, with/without the early-depth hint.
- **Shaders the game makes while running** (`IGraphicsSystem::PrepareGuestShader`, port hook on the
  game's shader creation) get their libraries on up to 4 background threads; a draw that needs one
  first waits for it (logged, counted).
- **Setup jobs (`rex::system::RunGuestShaderSetupJob`, include/rex/system/guest_shader_setup.h).** A port
  runs the game's own shader compiler (D3DX HLSL) at setup on its known inputs, on a guest thread, and
  hands each shader to PrepareGuestShader. For the shaders GRAW (about 100), Knights Contract (13) and
  GRAW 2 (7) compile from HLSL.
- **AMD.** Fast-linked depth-only pipelines whose pixel shader can discard are linked with link-time
  optimisation instead (the driver dropped the discard: Super Odyssey's black squares, Radeon 780M,
  2026-11-27). That link is a compile and is counted as a pipeline built. With
  `vulkan_offline_lto_background` it is made on a background thread and swapped in (the fast link is
  used meanwhile, so the discard may be missing for those frames; Super Odyssey instead skips such draws
  until the optimised pipeline is ready, ff16ec6). Knights Contract on the 780M with the optimised link
  off entirely showed no missing discards in its first stage (driver 2.0.353); Super Odyssey's own case
  was not rerun (another project).
- VK_EXT_shader_object was evaluated (both test GPUs have it) and not used: it would need every piece of
  state dynamic including vertex input and all of EDS3 (RADV on the Deck lacks some), and GPL already
  gives libraries per shader with the same independence. Kept as an option for later.
- Not supported in this mode (falls back to stock): float24 depth converted in the pixel shader
  (`depth_float24_convert_in_pixel_shader`), no GPL or dynamic rendering on the device.

## Measurements

All on this PC (RTX 4090 driver 610.88, Radeon 780M driver 2.0.353), Knights Contract (KC branch
`knightscontract` d32373e7 + `offline-shaders` merged = branch `kc-offline-test`, build in
`_shared\sdk-offline-shaders-work`), cold: empty cache folder, NVIDIA driver cache off
(`__GL_SHADER_DISK_CACHE=0`). Other games running are noted for each run.

(Numbers below.)

### Results so far (Knights Contract, RTX 4090, other games running as noted)

| run | what | other games | prepared at start | built during the tour |
|---|---|---|---|---|
| KC `coldoff2` (KC NOTES 18) | stock, no preparation | GRAW 2 | 0 | 76 pipelines (236 incl. start), 76 frames held |
| tourB | offline, 171 used shaders, before runtime vertex fetch | Forza 3, GRAW 2, Top Spin 3, KC | 681 libraries, 0.9 s | 1 fragment library (param gen variant; now a system constant) |
| tourC | offline + runtime vertex fetch + background game shaders, 171 shaders | Forza 3, GRAW 2, Top Spin 3, KC | 605 libraries, 5.6 s | 3 fragment libraries (34-139 ms): pixel shaders outside the 171 list |
| tourE | + `kc_prepare_all_shaders` (1,417 file shaders) | GRAW 2, Top Spin 3 | 5,223 libraries, 53 s on 24 threads | invalid: script events fired during the preparation |
| **tourF** | same + `kc_prepare_created_shaders` + `input_script_clock_from_first_poll` | GRAW 2, Top Spin 3, my 780M runs | 5,223 libraries, 1.9 s (NVIDIA driver cache warm, see below) | **0 pipelines, 0 libraries with a shader, 0 waits** in 28,200 frames (7 fragment-output libraries, 0.01 ms, no shader) |

- tourF reached the first stage. Its slow frames (161 in play) had no shader work: a 1.75 s GPU fence wait and a
  1.49 s gap without guest commands came while my 780M runs started (24-thread preparation).
- `__GL_SHADER_DISK_CACHE=0` does not stop NVIDIA's Vulkan disk cache (driver 610.88, Windows): the same 5,223
  libraries took 53 s, then 1.9 s at the next start, with the SDK's own `.vkpc` file deleted. Cold runs in all
  ports are warm in the driver. A truly cold test needs the driver's cache cleared or redirected (owner).
- GPU time, Radeon 780M, `fps_phases` (draw passes, us/frame; stock -> offline, same exe; GRAW, GRAW 2, Top Spin 3,
  KC running): play 32,028 -> 35,074 (+9.5%), cutscene 10,145 -> 10,590 (+4.4%), movie 9,562 -> 9,952 (+4.1%).
  Not yet split between runtime vertex fetch and GPL; 4090 numbers not yet taken.
- AMD 780M: renders the same as stock in the first stage (screens compared). Depth-only pipelines whose pixel
  shader can discard got link-time-optimised links at the draw: 4 at 128-226 ms in one `fps_phases` run.
  With `vulkan_offline_lto=0` the first-stage screens show no missing-discard blocks on driver 2.0.353.

## Where this stopped (2026-12-18 ~06:05, paused by the owner's one-game-at-a-time order, `_shared\ORDER.md`)

- My KC test runs were closed at ~06:01 (all games were). The 4090/780M frame-time runs (stock / offline /
  offline without runtime vertex fetch: nvS4, nvO4, nvN4, amdN4) were stopped before they produced numbers.
- Next when ACTIVE again: rerun those four (`_shared\sdk-offline-shaders-work\run_kc.ps1`, script fps_phases,
  `gpu_phases.py` to compare); write the background LTO option for AMD (fast link now, optimised link on a
  thread, swapped in on the GPU thread, old pipeline destroyed after its submission; switch default off); a
  cold test with the driver cache redirected; Steam Deck (RADV) check with the owner's OK and deck.lock.
- All code commits are pushed (`offline-shaders`, last 244ffd64). KC's session has the results and its switches
  (KC 381b6f2).

## Plan for the next turn (owner's request, 2026-12-18)

The owner asked for these two to be on the plan:

1. **Cover vertex shaders that fall back to the old per-layout path.**
   - Raise `kMaxRuntimeVertexFetchSlots` from 32 (64 or more). Only changed slot words are uploaded per draw,
     so the cost is small when they're unused. Measure the upload size and GPU time before and after.
   - Handle a fetch whose destination register is relative (picked at run time), as the format is now.
   - Behind its own switch; count, per game, how many shaders still fall back (log line at start).
2. **Remove the AMD optimised-link stalls (130-230 ms in depth-only pipelines whose pixel shader discards).**
   - a. Check whether the current AMD driver still drops the discard: rerun Super Odyssey's original case
     (black squares) with `vulkan_offline_lto=0` on the 780M. If it's fixed, apply the workaround only to
     older driver versions.
   - b. If the bug is still there: fast link at the draw, optimised link on a background thread, swapped in
     when ready (old pipeline destroyed after its last submission). Switch, default off.
   - Steam Deck (RADV) is a different driver: test it separately (owner's OK and `deck.lock`).

Then the four frame-time runs above, and the next port (Top Spin 3 first: it already has the shader-creation
hook).

## 2026-12-19 night (resumed by the owner: "Look like it's your turn now")

### Owner's rule found late: no testing on the Radeon 780M

RECOMP_BRIEF.md got "No testing on the integrated GPU (Radeon 780M), from 2026-12-19 on" at 03:45. This
session ran KC on the 780M from 01:26 to 03:46 (amdB7, amdS7, amdN7, amdS8, amdB8, amdB9, amdB11, amdL11)
before reading it; the last (amdL11) was stopped at 03:46:26 by someone else (exit code -1). From then on: RTX 4090
only (`run_locked.ps1` refuses a device choice and writes the GPU the log names). AMD questions go to the
owner / the Steam Deck.

### Vertex fetch limit (owner's item 1)

- Counted in every stored shader file of the four ports (`.xsh`, read only): 2,080 distinct vertex shaders, most
  fetches in one 16 (KC; GRAW 2 and Top Spin 3 14, GRAW 8), none with a relative destination. So no shader of
  the four games fell back; the limit is now 64 anyway (432b1fac), with a log line and a count for any that does.
- The system constants upload stops after the draw's shader's slots (was 512 bytes of slots for every draw).

### AMD optimised links (owner's item 2), measured on the 780M before the rule

- `vulkan_offline_lto_background=true`: 0 pipelines built in 14,203 and 14,399 frames (amdB7, amdB8, no other game);
  the optimised links (6 a run, 19-269 ms each) ran on the background threads. The cutscene that had four
  128-226 ms stalls (amdoff1) had none.
- Super Odyssey's own case not rerun (another project, and the 780M rule). Its fix (ff16ec6) skips the draws
  until the optimised pipeline exists; here the fast link draws meanwhile.

### GPU cost, Knights Contract, `gpu_play` (this folder: fps_phases to the tutorial popup, START, 2 min of
### tour_play's seeded play), stock = `--vulkan_offline_pipelines=false --kc_prepare_all_shaders=false
### --kc_prepare_created_shaders=false`, new = offline + all file shaders + created shaders. No other game.

Draw passes (Main+Depth+NoPS, us/frame, average of 120-frame samples). Repeatable phases repeat within ~1-2%;
"play" goes a different way each run (the enemies) and is left out.

| phase | 780M stock (S7, S8) | 780M new (B7, B8) | 4090 3x stock (S9, S10) | 4090 3x new (B9, B10) |
|---|---|---|---|---|
| title | 15,366 / 15,423 | 17,950 / 17,696 (+16%) | 1,138 / 1,139 | 1,342 / 1,352 (+18%) |
| menu | 9,984 / 9,804 | 10,800 / 10,923 (+10%) | 709 / 720 | 840 / 852 (+18%) |
| movie | 9,645 / 9,503 | 9,861 / 9,955 (+3.5%) | 797 / 809 | 873 / 877 (+9%) |
| cutscene | 10,313 / 10,538 | 10,454 / 10,961 (+2.7%) | 891 / 999 | 912 / 1,069 (+4%) |
| popup (frozen 3D scene) | 31,852 / 31,978 | 34,961 / 34,821 (+9.3%) | 4,109 / 1,798 | 7,593 / 3,899 (~2x) |

- GPU busy (all passes) in the popup scene: 780M 82.5 -> 86.1 ms (+4%); 4090 13.7/11.6 -> 18.0/13.4 ms.
- Without the draw-time vertex fetch (780M amdN7): popup +2.1%, title +16%: the fetch costs ~7 points in 3D,
  nothing on the title.
- Every pipeline link-time optimised (4090 nvL11, `vulkan_offline_lto=1`): title 1,348, popup 3,810 - the same as
  fast links. So the cost is in the translated shaders, not in GPL linking.
- Loading only the format's words in the fetch (305c72c1): no gain (780M popup 35,356), cold preparation 398 s
  instead of 144 s (780M) and 75 s instead of 49 s (4090). Reverted (6d32c5a6).

### After 4048f909 (pixel shaders branch around the pixel parameters and missing inputs), RTX 4090 at 3x

| phase | stock (S9 / S10) | new before (B9 / B10) | new, 4048f909 (P12) | P12, no EDS3 (E12) |
|---|---|---|---|---|
| title | 1,138 / 1,139 | 1,342 / 1,352 | 1,238 (+9%) | 1,236 |
| menu | 709 / 720 | 840 / 852 | 786 (+10%) | 803 |
| movie | 797 / 809 | 873 / 877 | 862 (+7%) | 859 |
| cutscene | 891 / 999 | 912 / 1,069 | 999 (+0-12%) | 984 |

- The cost over stock halved. Cold preparation of the 5,223 libraries took 25.6 s (was 49 s).
- 0 pipelines built (14,738 frames). 26 frames over 66 ms, all with no guest commands (120-200 ms, the game's CPU
  side) or at boot; none with shader work. The other sessions' builds may have been running; not checked.
- Without extended dynamic state 3 (`vulkan_offline_dynamic_state3=0`): the same GPU time, but 112 slow frames
  (blend states in libraries made while playing). So EDS3 isn't the cost and stays on.
- Left: about +9% on the title and menu, +7% on the movie. Not split further (candidates: the vertex shader writes
  every interpolator up to its last instead of only those the pixel shader reads; the param-gen inputs declared).

### Plan as it stands (2026-12-19, owner's 4090-only rule)

- No runs on the Radeon 780M. All game runs, shader builds, tours and measurements on the RTX 4090; each log must
  name it (`run_locked.ps1` writes it).
- Item 1 (vertex fetch limit) and item 2 (code and switch for AMD's optimised links) are done. Item 3: 4090 frame
  times only (done above).
- For the owner / the Steam Deck test with the owner (AMD only, not on the 780M):
  1. Does AMD's driver still drop the discard of fast-linked depth-only pipelines? Run a port with
     `--vulkan_offline_pipelines=true --vulkan_offline_lto=0` where alpha-tested shadows or foliage are drawn
     (Super Odyssey's case: shadow casters); look for solid squares in shadows.
  2. With `--vulkan_offline_lto_background=true`: no 100-250 ms stalls at new alpha-tested shadow casters, and no
     wrong shadows for more than a few frames after one appears.
  3. RADV (Deck): the start log line "[offline] Pipelines from shader libraries" (fast linking, which dynamic
     states the driver has); 0 pipelines built during a tour; GPU time against stock in the same scenes.
- Open: the remaining +7-10% GPU cost in light scenes (4090).

### The remaining GPU cost (night 2026-12-19, RTX 4090 at 3x, KC test copy, `overlay_cost` script)

Main color passes only (us/frame, `gpu_buckets.py`: gpu_phases split by pass), input clock from the first poll.

| phase | stock stS5 | offline pgA3 | offline, no draw-time vertex fetch vfV5 | offline + param gen variants pgB3 |
|---|---|---|---|---|
| title | 1,079 | 1,179 (+9.3%) | 1,153 (+6.9%) | 1,147 |
| menu | 719 | 775 (+7.8%) | 751 (+4.5%) | 777 |
| movie | 753 | 817 (+8.5%) | 783 (+4.0%) | 817 |
| cutscene | 747 | 810 (+8.4%) | 779 (+4.3%) | 808 |

- Depth-only and no-pixel-shader passes cost the same as stock; only draws with a pixel shader cost more.
- The draw-time vertex fetch (`vulkan_offline_vertex_fetch`) is about 30-35 us of it (3-5 points). Off, the
  menu had a 3.5 s pipeline hitch (a translation per vertex layout), so it stays on.
  vfV5 shared the GPU with another session's KC run started at 10:01 during this lock hold, which can only make
  vfV5 slower: the vertex fetch's share is at least this.
- Tried and measured, no gain: `vulkan_offline_param_gen_variants` (58252812, reverted in 2dfc248c), every
  pixel shader also prepared without the per-draw pixel parameter and input count branches, taken by draws that
  need neither (5,223 -> 8,427 libraries, 21 s more cold preparation): pgB3 against pgA3 in the same lock hold,
  inside the run-to-run spread (title 1,138-1,179 over three offline runs). An earlier pair (pgB2 / pgA2) seemed
  to show -8% / -10%, but every copy and upload bucket of that run was +20-60% too (something else on the GPU);
  `run_locked.ps1` now logs the GPU's load and clocks before each run and waits for the last game process.
- The other 4-7 points, candidates not measured: the offline vertex shader and its geometry shader pass on every
  interpolator up to the last the vertex shader writes (stock: only those the pixel shader reads), so
  rectangle-list sprites, expanded by the geometry shader, write more per vertex; the libraries' pipeline layouts
  with independent sets. Neither has a switch to measure it with; trimming the interpolators would need the
  pre-rasterization libraries per pixel shader input count (more libraries, or links made while playing).
- `--dump_shaders` ends this build at start (exit 0xC0000409, stock and offline both, right after "Initializing
  shader storage"), so the SPIR-V of the two paths wasn't compared. Not looked into.

### Stored centroid masks (2026-12-19, Top Spin 3 and GRAW's misses)

- Top Spin 3 offc1 (its NOTES 33): 39 libraries made while playing, 35 of them pixel shader libraries with a
  "centers and centroids" pattern (SQ_INTERPOLATOR_CNTL), 190-436 ms each. GRAW cold3_mp (its NOTES 48, mask
  list "1"): 50, 45 of them with a mixed pattern. The offline preparation predicted none / all at the centroid and
  the `vulkan_offline_centroid_patterns` list for every pixel shader, and read nothing from the stored pipeline
  descriptions, though both ports' recipes list the exact pipelines.
- `vulkan_offline_stored_centroid_masks` (05aba247, default on, offline only): each pixel shader also gets a
  library for each mixed pattern its stored pipelines had. From a stock description it takes the pattern's
  center interpolators and puts the rest (the inputs the vertex shader doesn't write) at the centroid.
- Checked on the two games' storage after those runs, read-only (`tools/stored_centroid_check.py <xpso> <log>`):
  Top Spin 3 (cache_offc1, offc1.log): 794 stored pipelines, 353 pixel shaders with a mixed pattern; covers all
  34 of the in-play libraries with a mixed pattern (the 35th, A8D1E41B, has none at the centroid and is a shader
  the game creates while it runs). GRAW (cold/cold3_mp, cold3_mp.log): 299 stored pipelines, 123 pixel shaders
  with a mixed pattern; covers 41 of the 45 (4 pixel shaders the recipe has no pipeline for).
- So a port can keep the pattern list short (GRAW multiplayer's "1": 8.9 s at start instead of 22 s) and still
  get its recipe's patterns. Not yet measured in a game run: for the ports' cold pairs.
- The offline path still writes no pipeline descriptions of its own to the storage, so a game without a recipe
  only learns these from stock runs.

### Trimmed vertex interpolators: no gain; dump_shaders fixed (2026-12-19, RTX 4090 at 3x, KC test copy)

- `vulkan_offline_trim_interpolators` (8281fdac, default off): a draw's offline vertex shader keeps only the
  interpolators 0...k-1, k = the pixel shader's last input + 1 (0 without a pixel shader); a vertex library per
  such count is made when first drawn. Measured in one hold on both slots, same build, `overlay_cost`, input clock
  from the first poll: trB1 (off) / trA1 (on), main color passes us/frame: title 1,171 / 1,194, menu 751 / 754,
  movie 819 / 819, cutscene 813 / 813; depth-only and no-pixel-shader passes equal. No gain.
- Why: trA1 made only 3 new vertex libraries while playing, all for draws without a pixel shader (mask 0). In KC
  every pixel shader reads up to the vertex shader's last interpolator, so the offline vertex shader passes on no
  more than stock does (at most the holes of the stock VS∩PS mask). The extra-interpolators candidate is out
  for KC. The switch stays (off) for games where it may differ.
- Ruled out so far for the main-pass cost (+8-9%): extra interpolators (this), the param gen / input count
  branches (2dfc248c), LTO, EDS3, rectangle lists, depth_stencil_mode. Measured: the draw-time vertex fetch is
  3-5 points of it. Left: the pixel shader reads every input it uses, even those the vertex shader doesn't write
  (stock: VS∩PS only), and always declares FragCoord / FrontFacing / point coordinates (the variants test removed
  those only for draws that need neither, no gain); the libraries' pipeline layouts (independent sets, one per
  texture count). Next: compare the SPIR-V of the same pixel shader in both paths (dumps work again, below).
- `--dump_shaders` ended the game at start (0xC0000409). Cause: Shader::DumpUcode / Translation::Dump used the
  throwing std::filesystem::absolute / create_directories, and the path given was "F:\Xbox" (Start-Process cut
  the unquoted path at its space), where a file of that name exists, so the first shader analyzed threw.
  d92906f5: the error-code forms; a folder that can't be made just means no dump files. The test scripts now
  quote arguments with spaces.
- Top Spin 3's A8D1E41B (still built while playing in offc2): built 30 ms after boot, at the game's first draw,
  with its vertex shader 00A0FE42 (1.8 + 4.2 ms). They are shaders the game makes at start, so a cold run can't
  have them ahead; the stock recipe path waits for the same pipeline (4.5 ms, stockc2). At parity: nothing to fix.

### Pixel shader inputs: the offline ones declare more (2026-12-19 12:40, partial result)

- Dumps (dmpS / dmpO, KC, 75 s each from the start, `tools`-free: `spv_compare.py` in the work folder): of 80 pixel
  shaders translated by both paths, the offline ones are +5.5% instructions, and declare many more inputs. E.g.
  FE222B4F: 1 input stock, 12 offline; B8E56158: 8 / 19; FFF237E5: 1 / 8. Stock reads VS∩PS; the offline pixel
  shader reads every interpolator its register count allows (plus FragCoord / FrontFacing / point coordinates)
  and zeroes those past the vertex shader's count with a select, so each is still interpolated per pixel.
- `vulkan_offline_ps_inputs_from_vs` (fa289523, default off): a draw's pixel shader reads only the inputs its vertex
  shader writes (and the pixel parameter one), location = index as before; its libraries are made when first
  drawn. piB1 (off) / piA1 (on), one hold on both slots, main passes us/frame: title 1,178 / 1,161 (-1.4%), menu
  779 / 743 (-4.6%), movie 817 / 818, cutscene 810 / 812. Title is inside the run-to-run spread (1,138-1,230
  over the offline runs), menu at its edge. piA1 made 21 libraries while playing (up to 158 ms), not prepared.
- So at most a small part of the +8-9%; the rest is still open. Worth trying next: the pixel shader without the
  FragCoord / FrontFacing / point coordinate inputs when the draw has no pixel parameters together with this switch
  (the earlier variants test kept the full input list), and the libraries' pipeline layouts. Repeat piA / piB
  before trusting the menu number.

### Stored centroid masks: GRAW confirmed (2026-12-19, GRAW's run)

- GRAW cold4_mp (both slots, RTX 4090, graw 54f87b1e = 05aba247 + 870a7a2a / da0c6063, `graw_mp_centroid_patterns=1`):
  start 976 libraries / 154 shaders in 11.6 s; first match load's longest frame 365 ms (17.5 s with all masks,
  9.1 s with "1" before 05aba247); the last library is made at the loading screen; nothing made in play, worst
  frame about 31 ms. GRAW now defaults to "1" (GRAW main 4d2313c, its NOTES 48).
- Repeat (13:18, piB2 off / piA2 on, one hold on both slots, same build, idle GPU before both): title 1,173 /
  1,156 (-1.5%, as in the first pair), menu 771 / 778 (the first pair's -4.6% was noise), movie 819 / 814,
  cutscene 812 / 808. So: a small, repeatable gain on the title only. **Caveat:** another port's build ran
  13:17:55-13:19 during piA2's logos, title and menu (CPU load), so those two numbers are not clean; piA3
  (same switch, next hold) repeats them. Next (queued after a build): this switch
  together with `vulkan_offline_param_gen_variants` (brought back in 5d437948, off), so that draws without pixel
  parameters also lose the FragCoord / FrontFacing / point coordinate inputs.
- With `vulkan_offline_param_gen_variants` as well (KC, 4090 at 3x, one hold on both slots after a build in the
  hold; pcA1 both switches, then piA3 ps_inputs_from_vs alone), main pass us/frame piA3 / pcA1: title 1,161 / 1,101
  (-5.2 %), menu 770 / 710 (-7.8 %), movie 815 / 805, cutscene 809 / 800. Stock stS5 was 1,079 / 719 / 753 / 747,
  so the title and menu are near stock with both. Cost: 8,427 libraries at boot instead of 5,223 (3.2 s instead of
  1.8 s); pcA1 made one library while playing in 170 ms (piA3: at most 3.8 ms). pcA1 ran first (idle GPU before it),
  so the reverse order (piA4, then pcA2) is queued before this counts.
- piA3, the clean repeat of ps_inputs_from_vs alone against piB2 (off): title 1,173 / 1,161 (-1 %), menu 771 / 770:
  alone it is within noise.
- Reverse order (14:1x, piA4 ps_inputs_from_vs alone first, then pcA2 both): title 1,159 / 1,115 (-3.8 %), menu
  756 / 733 (-3.0 %), movie 813 / 805 (-1.0 %), cutscene 808 / 799 (-1.1 %). pcA2 made nothing slow while playing
  (max 3.1 ms; pcA1's 170 ms was that variant's first driver compile). Boot prep 3.0 s instead of 2.0 s.
  **Result: the two switches together cut the main pass 1-5 % in both orders** (title -3.8 to -5.2 %, menu -3.0 to
  -7.8 %, movie / cutscene -1 %); title now ~3 % over stock (1,079), menu at stock (719). Cost: +3,200 libraries
  (60 % more) and ~1 s more boot prep on a warm driver cache. Both stay off by default; a port opts in.
  Left of the offline cost: the title's ~3 % and the movie / cutscene's ~7 % (805 / 800 vs 753 / 747).

### The rest of the gap is the per-draw vertex fetch (2026-12-19 ~15:00, KC, 4090 at 3x, `overlay_cost`)
Main pass us/frame; all offline runs with ps_inputs_from_vs + param_gen_variants.

| run | title | menu | movie | cutscene |
|---|---|---|---|---|
| stock stS5 / stS6 (one build apart) | 1,079 / 1,076 | 719 / 718 | 753 / 752 | 747 / 748 |
| offline pcA3 | 1,111 | 739 | 809 | 801 |
| + `vulkan_offline_vertex_fetch_needed_words` nwA1 (1cf824c3) | 1,094 | 729 | 810 | 802 |
| `vulkan_offline_vertex_fetch=false` vfB1 | 1,069 | 692 | 769 | 762 |

- Stock repeats within 3 us. With the per-draw vertex fetch off, the offline path is under stock on the title
  and menu and +2 % on movie / cutscene; with it on, +3 / +3 / +7 / +7 %.
- Reading only the format's words (needed_words) changes nothing on movie / cutscene: the cost is the rest of
  the per-draw fetch (format and swizzle selects, the register switch, the constant loads), not memory.
- Off, KC made only 14 libraries while playing (max 3.5 ms): its shader storage has every vertex layout it
  draws, so the per-draw fetch only matters for vertex shaders a game rewrites before storage has them (a
  first launch).
- `vulkan_offline_vertex_fetch_baked` (449baf3c, off): both. Stored vertex shaders are also prepared at start
  with their own layout and draw with those; a game-made one draws with the shared per-draw-fetch translation
  until the background has made its own (queued right after its template), then switches (a fast link).
  Measuring next (pcA4 / vbA1).
- Measured (15:4x, one hold on both slots after a build in it; pcA4 = ps_inputs_from_vs + param_gen_variants,
  vbA1 = the same + `vulkan_offline_vertex_fetch_baked`): main pass title 1,126 / 1,068, menu 765 / 703, movie
  812 / 773, cutscene 803 / 766 us/frame (-5 %): the same as vertex fetch off (vfB1), and against stock (stS6
  1,076 / 718 / 752 / 748) title and menu under it, movie / cutscene +2.5 %. Prepared at start: 1,907 shaders
  (583 stored vertex shaders with their own layout as well), 10,763 libraries in 3.2 s (2.9 s without). While
  playing: 14 libraries either way, max 2.7 ms. 26 game-made vertex lines (13 templates, 13 own layouts made
  in the background). pcA4 ran first (GPU idle before it), vbA1 second; vfB1, which ran first in its hold,
  gave the same numbers. Picture check queued (vf_pics, vpB1 / vpA1).
- Picture check (vf_pics, one slot, 17:4x, vpB3 = ps_inputs_from_vs + param_gen_variants, vpA3 = the same + baked;
  captures need the swapchain made with capture on, `--present_capture_interval_ms=15000` at start, and the UI
  pass, `--show_fps_counter=true`: vpB1/vpA1 and vpB2/vpA2 wrote none): title and menu the same (0.04 / 0.03 %
  of pixels differ by more than 24, the FPS strip left out); cutscene, popup and play differ only by the moment
  caught (animation, enemies; ~1 s apart in script time), models, lighting, textures and the popup alike. No
  faults from the baked layouts.

### Second game: GRAW multiplayer, stock against all three switches (2026-12-19 17:3x, 4090 at 3x)
Test copy `sdk-offline-shaders-work\graw-bin` (GRAW's 14:46 graw_mp.exe, its config, a copy of its shader store),
SDK graw f5d88f89 + offline-shaders + wide-projection (branch graw-offline-test, local). One hold on both slots,
gpu_mp (Local Play, lobby, START, A on Setup Equipment at 38 s, then stand / turn / walk), 1920x1080 window,
`--vulkan_gpu_timestamp_buckets=true`. grS1 = `--vulkan_offline_pipelines=false` (GRAW's recorded preparation,
242 shaders / 299 pipelines, warm), grT1 = ps_inputs_from_vs + param_gen_variants + vertex_fetch_baked, second.

| Main pass us/frame | stand | turn | walk |
|---|---|---|---|
| stock grS1 | 8,060 | 9,551 | 9,304 |
| three switches grT1 | 6,904 (-14 %) | 8,356 (-13 %) | 5,146 (not comparable, below) |

- Each run's buckets sum to the frame (16.4-16.5 ms; GRAW is held at 60): the idle goes into ResolveGap, so
  Main is the measure. Walk: the same script, but the soldier ends at a wall and the AI team moves on its own;
  -45 % is the view, not the shaders. Stand and turn start from the same spawn and look the same in grF2 / grF3.
- One pair, stock first; the order wasn't swapped.
- Prep: three switches 4,952 libraries for 488 stored shaders in 1.95 s at the start (warm); stock 9 ms.
- Hitches: stock made 2 pipelines on the GPU thread in play (187 ms at turn, a 202 ms frame); the three switches
  made 59 libraries at the match load (198 ms in all, a 448 ms frame on the loading screen) and 8 in play (max
  37 ms; worst play frame 52 ms). The load batch is GRAW's known stored-pixel-shader variant miss (SDK-FIXES
  ~14:25), not these switches.
