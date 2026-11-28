// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot: boot a game's ELF and its generated module on the runtime (runtime/host/README.md
// "rt-boot"). It loads the ELF and the module into rt_host, inserts a
// disc image (rt_cdvd) into the host's drive and into an RSPU2DRV HLE (rt_rspu2, registered as
// an rt_sif RPC server on the host's IOP), sends the GS writes to the GS limb (rt_gs SoftGs)
// or only counts them, runs for a number of seconds, vsyncs or EE cycles, and prints a
// numbers-only report: the stop and its PC, learned misses, unknown syscalls, RPC binds and
// calls by server and function, IOP modules requested, GS writes by path, display flips.
//
// The report holds no memory contents and no register values beyond the stop PC. The files it
// can write (the learned-entries facts, a PNG of the displayed frame) are game-derived when the
// inputs are a real game: keep them in the work folder, outside every git work tree.
#include <algorithm>
#include <clocale>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <unordered_map>
#include <memory>
#include <set>
#include <string>
#include <sstream>
#include <thread>
#include <vector>

#include <atomic>



#include "rt_cdvd/cdvd.h"
#include "rt_gs/gs.h"
#include "rt_host/host.h"
#include "rt_host/sim_version.h"
#include "rt_host/page_ring.h"
#include "rt_os/write_track.h"
#include "rt_os/os.h"
#include "rt_rspu2/rspu2.h"
#include "asset_track.h"
#include "bgm_host.h"
#include "rt_spu2/spu2.h"
#include "rt_pad/pad.h"
#include "gs_census.h"
#include "n12a_capture.h"
#include "native_chars.h"
#include "native_hud.h"
#include "native_measure.h"
#include "native_stage.h"
#include "view_flip.h"
#include "native_vu1x.h"
#include "display_clock.h"
#include "key_events.h"
#include "latency.h"
#include "pc_input.h"
#include "pacer.h"
#include "combo_window.h"
#include "fight_input_early.h"
#include "turn_steps.h"
#include "net_session.h"
#include "lobby.h"
#include "local_setup.h"
#include "online_play.h"
#include "cover_bot.h"
#include "rt_net/rendezvous.h"
#include "rt_net/udp.h"
#include "sim_profile.h"
#include "rollback.h"
#include "rollback_bench.h"
#include "logic_hash.h"
#include "sim_skip.h"
#include "state_hash.h"
#include "vs_snap.h"
#include "direct_select.h"
#include "state_probe.h"
#include "unlock_all.h"
#if RT_BOOT_WINDOW
#if defined(_WIN32) && defined(__clang__) && !defined(__PRFCHWINTRIN_H)
// SDL2's SDL_endian.h defines _m_prefetch for clang on Windows unless this guard is set; newer
// clang has it as a builtin, and the definition is then an error.
#define __PRFCHWINTRIN_H
#endif
#define SDL_MAIN_HANDLED  // our own main (no SDL2main), SDL_SetMainReady at its start
#include <SDL.h>
#endif
#if RT_BOOT_METAL
#include <SDL_metal.h>
#endif
#if RT_BOOT_D3D11
#include <SDL_syswm.h>
#endif
#if RT_BOOT_GS_HW
#include "rt_gs_hw/gs_hw.h"
#endif
#if RT_BOOT_RENDER
#include "render_tap.h"
#endif

namespace {

// --gs for the pin's GS (the reference emulator's GS, a development-only build with
// RT_GS_PIN_METAL/RT_GS_PIN_D3D11) on the GPU in this build (the --gs metal options apply to it).
#if RT_BOOT_METAL
constexpr const char* kGsHwMode = "metal";
#elif RT_BOOT_D3D11
constexpr const char* kGsHwMode = "d3d11";
#else
[[maybe_unused]] constexpr const char* kGsHwMode = "";
#endif
#ifndef RT_GS_HW_PIN
#define RT_GS_HW_PIN 0
#endif
// --render's default with --gs metal: our renderer wherever it is built (the default build has no
// pin; the reference build too, now that rt_render holds the paced 60 at 5.625 in the fight);
// `--render auto` or `pin` there for the pin; the pin where rt_render is not built.
#if RT_BOOT_RENDER
constexpr const char* kRenderDefault = "native";
#else
constexpr const char* kRenderDefault = "pin";
#endif

// --press / --latency-probe button names (rt::pad::Button masks); 0 = unknown.
uint16_t button_mask(const std::string& b) {
	static const struct { const char* n; uint16_t m; } names[] = {
		{"start", 0x0008}, {"select", 0x0001}, {"up", 0x0010}, {"right", 0x0020}, {"down", 0x0040},
		{"left", 0x0080}, {"l2", 0x0100}, {"r2", 0x0200}, {"l1", 0x0400}, {"r1", 0x0800},
		{"triangle", 0x1000}, {"circle", 0x2000}, {"cross", 0x4000}, {"square", 0x8000}};
	for (const auto& n : names)
		if (b == n.n) return n.m;
	return 0;
}

void usage() {
	std::fprintf(stderr,
	             "usage: rt-boot [--elf FILE] [--module FILE] [--iso FILE] [--seconds S] [--vsyncs N]\n"
	             "               [--cycles N] [--gs soft|count|metal|d3d11|hw] [--png FILE] [--learned FILE]\n"
	             "               [--frames DIR] [--frame-every N] [--tex-log FILE [--tex-log-from VB]]\n"
	             "               [--argv0 NAME] [--miss stop|end] [--max-dispatches N] [--watch ADDR]...\n"
	             "               [--window [--unpaced]]\n"
	             "  --elf FILE        the boot ELF; default: read from --iso's image (SYSTEM.CNF's BOOT2)\n"
	             "  --module FILE     the game module; default (local translation): the data folder's\n"
	             "                    module, image and card (local_setup.h); without one, --window opens the\n"
	             "                    setup screen (pick the disc image; the module is built on this computer)\n"
	             "  --setup IMAGE     build the game module and the VU modules from this disc image into the\n"
	             "                    data folder, then exit (no window; progress on stdout)\n"
	             "  --setup-cc CLANG  --setup's compiler (default: the release's toolchain/, else the system's)\n"
	             "  --setup-jobs N    --setup's parallel compiles (default: the number of CPUs)\n"
	             "  --data-dir DIR    the data folder (default: data/ beside the program with portable.txt,\n"
	             "                    else per user: ~/Library/Application Support/TTT-Native, %%LOCALAPPDATA%%\\TTT-Native)\n"
	             "  --seconds S       wall-clock limit (default 30)\n"
	             "  --vsyncs N        stop after N VBLANK starts\n"
	             "  --cycles N        stop after N EE cycles\n"
	             "  --gs soft         draw into rt_gs SoftGs (default); count: counting sink only;\n"
	             "                    metal (macOS), d3d11 (Windows), hw (the build's one): the pin's\n"
	             "                    GSRendererHW on the GPU in the window (implies --window); the --gs metal\n"
	             "                    options below apply to d3d11 as well;\n"
	             "                    the GIF's packets go raw to the pin's own parser, on a GS thread\n"
	             "  --gs-sync         --gs metal: run the pin on the guest thread (no GS thread)\n"
	             "  --gs-offscreen    --gs metal: no window (a surfaceless device; --frames still read back)\n"
	             "  --gs-repack       --gs metal: decode in rt_gif and re-pack the writes as A+D (the old seam)\n"
	             "  --gs-hash         --gs metal: print a hash of everything handed to the pin (on its thread)\n"
	             "  --gs-scale F      --gs metal: internal resolution F times the GS's (the pin's upscale\n"
	             "                    multiplier, default 1; e.g. 4 or 5.625); --frames read back at that size\n"
	             "  --gs-scale auto   --gs metal: render at the window's resolution: a resizable window whose\n"
	             "                    drawable is in device pixels, scale = the 4:3 picture's / 640x448 rounded\n"
	             "                    down to a whole number (auto-exact: fractional, 1:1 on the display),\n"
	             "                    changed when the window is resized or goes full screen (offscreen:\n"
	             "                    448 * --scale lines)\n"
	             "  --gs-rescale VB:F --gs metal: set the internal scale to F at VBLANK VB (repeatable; checks)\n"
	             "  --gs-display-fbp FROM:TO  --gs metal: while the game displays FBP FROM, show FBP TO\n"
	             "                    progressively instead (TTT: 0x8c:0, its 640x448 render instead of the\n"
	             "                    224-line filtered copy it displays; movies pass through); --gs soft:\n"
	             "                    --frames are buffer TO as a 640x448 frame of width 10\n"
	             "  --gs-textures DIR --gs metal: load replacement textures from DIR/SCPS-56002/replacements\n"
	             "                    (the pin's names, tools/ttt_tex/pin_pack.py builds the folder)\n"
	             "  --gs-dump-textures DIR  --gs metal: the pin's dump mode: write every replaceable\n"
	             "                    texture once as DIR/SCPS-56002/dumps/<name>.png (game-derived)\n"
	             "  --gs-serial S     --gs metal: the serial the texture folders are named after (SCPS-56002)\n"
	             "  --gs-hpo N, --gs-round-sprite N, --gs-native-scaling N, --gs-filter N\n"
	             "                    --gs metal: the pin's half-pixel offset (0-5), round sprite (0-2), native\n"
	             "                    scaling (0-4) and texture filtering (0 nearest, 1 forced, 2 PS2, 3 forced\n"
	             "                    except sprites); default: the pin's defaults\n"
	             "  --gs-no-align-sprite  --gs metal: drop the game database's alignSprite fix (upscaled only)\n"
	             "  --gs-estimate-region 0|1  --gs metal: the pin's EstimateTextureRegion (hash only the UV\n"
	             "                    rectangle of a large clamped texture); default on with --gs-textures or\n"
	             "                    --gs-dump-textures, else off\n"
	             "  --gs-textures-sync  --gs metal: load each replacement texture when first drawn (a stall)\n"
	             "  --gs-asset-textures DIR  --gs metal: asset-keyed replacement textures: DIR/f<file>-<offset>\n"
	             "                    [-c<clut file>-<clut offset>].png, found by where each upload's data were\n"
	             "                    loaded from (asset_track.h; tools/ttt_tex/asset_pack.py), before --gs-textures;\n"
	             "                    .zst images (asset_pack.py --format zst) are taken over .png. Decoded and\n"
	             "                    composed on worker threads, swapped in at a VBLANK (native texels meanwhile);\n"
	             "                    run-time images (no file holds them: the boot logo) as f4095-<content key>\n"
	             "                    (--asset-log's runtime_key column)\n"
	             "  --gs-asset-sync   --gs metal: decode and compose asset textures on the GS thread at the\n"
	             "                    first draw instead (a stall; that draw already gets the replacement)\n"
	             "  --gs-asset-workers N  --gs metal: worker threads for the asset textures (default 0: 3)\n"
	             "  --gs-asset-wait-ms MS  --gs metal: at most this long per VBLANK, a draw waits for images\n"
	             "                    being decoded since their upload (default 100; --render native: 20, 0 with\n"
	             "                    --lobby or --net-*: an online frame never waits; 0: never)\n"
	             "  --gs-asset-prefetch-mb MB  --render native: decode the pack's 2D images (kinds.tsv) in the\n"
	             "                    background from the start (the boot, the title movie, the lobby), below the\n"
	             "                    game's threads, up to MB of decoded images (default 1536; 0: none)\n"
	             "  --asset-log FILE  --gs metal: a TSV of every GS transfer with the EE address of its data and\n"
	             "                    the TEKKEN.BIN file and offset it was loaded from (asset_track.h), or the\n"
	             "                    content key of a run-time image\n"
	             "                    instead of in the background (a picture drawn once, like the VS\n"
	             "                    screen's portraits, otherwise keeps the native texels)\n"
	             "  --trace-speed     print the wall time and the emulation thread's CPU time every 100\n"
	             "                    VBLANKs; with --gs metal/d3d11 also the GPU time, the GS thread's busy\n"
	             "                    time and its waits, the render thread's work, present calls and idle\n"
	             "                    time (runtime/host/README.md)\n"
	             "  --press BTN@VB[:DUR]  hold a pad-1 button from VBLANK VB for DUR VBLANKs (default 6); BTN: start\n"
	             "                    select up down left right cross circle square triangle l1 r1 l2 r2\n"
	             "  --wav FILE        write the SPU2 limb's output (48 kHz stereo, 16-bit) as a WAV file;\n"
	             "                    with --window the sound also plays live (SDL2 audio)\n"
	             "  --bgm-host MODE   the background music from the host's own player: on, off or auto (the\n"
	             "                    default: on in an online session). It follows the game's BGM player at\n"
	             "                    confirmed frames and reads the tracks from the --iso image itself, so the\n"
	             "                    music goes on while the game waits for the peer or re-runs frames; the\n"
	             "                    simulation, the hashes and --wav do not change (runtime/host/README.md)\n"
	             "  --wav-device FILE write what the audio device gets (with --bgm-host: the guest's sound\n"
	             "                    without its BGM plus the host's music); headless it is mixed once a VBLANK,\n"
	             "                    or with --realtime by a 48 kHz clock thread as a device would\n"
	             "  --no-audio        do not run the SPU2 limb (the RSPU2DRV HLE only logs sound commands)\n"
	             "  --trace-sound     print the RSPU2DRV sound byte-code (0x7f0f) and the stream/BGM state\n"
	             "                    whenever it changes, with the VBLANK\n"
	             "  --trace-voices FILE  write a TSV of core 1's sounding voices every VBLANK (vblank, voice,\n"
	             "                    key status, start address, volume L/R, envelope level): which sounds play\n"
	             "                    and how loud, for sound comparisons\n"
	             "  --sound-bgm-ready  report a cued BGM track as ready (RSPU2 status bit 4, as the IRX): the\n"
	             "                    arcade ending and the attract demo stop waiting 10 s and 5 s for it;\n"
	             "                    changes the simulation in those scenes (off by default)\n"
	             "  --sound-voices-idle  answer the voice status poll (0x6418) with every voice idle, as before\n"
	             "                    the limb's key status (a comparison: sounds then cut each other off)\n"
	             "  --time-every N    print the wall-clock seconds since the start every N VBLANKs\n"
	             "  --vu-tier a|c     VU1/VU0 micro arithmetic: a = Tier A, bit-exact; c = Tier C, host float\n"
	             "                    (default c; a when --hash-vsyncs is given)\n"
	             "  --vu1-aot FILE    a VU1 module (rc-vucodegen's C built as a shared library): translated\n"
	             "                    VU1 programs run in place of rt_vu (Tier C only)\n"
	             "  --vu1-dump DIR    write the VU1 micro images and start PCs seen (manifest.txt, for\n"
	             "                    rc-vucodegen) and print every MPG upload (address, size, hash)\n"
	             "  --vu1-profile A:B per VU1 start PC from VBLANK A to B: calls, time (own and XGKICK),\n"
	             "                    cycles, XGKICK qwords and the VIF1 UNPACKs before it, by format\n"
	             "  --vu1-capture DIR@V  every VU1 start during VBLANK V: registers and data memory before\n"
	             "                    and after, XGKICK packets (DIR/calls.bin, DIR/micro.bin; game-derived)\n"
	             "  --vu0-aot FILE    a VU0 module (rc-vucodegen --vu0, a shared library): translated VU0\n"
	             "                    micro programs (VCALLMS/VCALLMSR) run in place of rt_vu (Tier C only)\n"
	             "  --no-vu0-direct   every VCALLMS through the host, no direct calls from the module\n"
	             "  --vu0-dump DIR    write the VU0 micro images and start PCs seen (manifest.txt, for\n"
	             "                    rc-vucodegen --vu0); print VIF0 MPG uploads and calls per start PC\n"
	             "  --vu0-capture DIR@V  every VU0 micro call during VBLANK V: registers before and after,\n"
	             "                    the data and micro memories when they change (DIR/calls.bin, data.bin,\n"
	             "                    micro.bin; game-derived); no direct VU0 calls during V\n"
	             "  --trace-scene     print the scene id (0x5f2420) whenever it changes\n"
	             "  --state-probe FILE[@N]  every N VBLANKs (default 1) a line of save-state measures: hashes of\n"
	             "                    guest memory and registers, pages changed, save/restore/hash wall time\n"
	             "                    (measurement only; state_probe.h)\n"
	             "  --trace-word ADDR print the 32-bit word at ADDR at each VBLANK where it changed\n"
	             "                    (repeatable; a state variable)\n"
	             "  --hold-word ADDR=VALUE  write VALUE to the 32-bit word at ADDR at every VBLANK (a test aid,\n"
	             "                    e.g. 0x5f2738=1: the echo stage's sound echo on any stage)\n"
	             "  --poke ADDR=VALUE@VB[:BYTES]  write VALUE (BYTES 1, 2 or 4, default 4) at ADDR once, at\n"
	             "                    VBLANK VB (repeatable; a test aid, e.g. a jump to a scene)\n"
	             "  --window          live window (SDL2) every VBLANK; keyboard = pad 1: WASD/arrows, J/I/K/L=\n"
	             "                    Square/Triangle/Cross/Circle, U/O=L1/R1, H/;=L2/R2, Return=Start, Backspace=Select,\n"
	             "                    Esc the pause menu (--render native with the UI font; else Esc stops), closing\n"
	             "                    the window stops; F11 (also Cmd+Ctrl+F on a Mac, Alt+Enter on Windows) switches\n"
	             "                    full screen; --scale N sets the window size (default 2); full screen from\n"
	             "                    RT_BOOT_FULLSCREEN, else online.ini's fullscreen= beside the program (default 1);\n"
	             "                    paced to 59.94 VBLANK/s (the audio device's clock when live audio plays, the\n"
	             "                    host clock otherwise; never waits when the guest is behind)\n"
	             "  --title-stats     with --window: the title shows VBLANK/s and guest frames/s (VBLANKs with a new\n"
	             "                    display buffer) and the online session's numbers\n"
	             "  --from-launcher   single play started from the lobby's launcher (TTT.command, TTT.bat): the pause\n"
	             "                    menu offers \"Return to Launcher\" (exit 0); Quit and closing the window exit 22\n"
	             "  --unpaced         with --window: run as fast as the host can (benchmarks)\n"
	             "  --pace MODE       with --window: display (default with --gs metal|d3d11 and --gs-vsync 1: the\n"
	             "                    display's refresh (each VBLANK one refresh at 60 Hz, two at 120 Hz), each\n"
	             "                    VBLANK at the phase that reaches the display soonest; the audio stretched by\n"
	             "                    a sample now and then; a display at another rate, e.g. 144 Hz, falls back to\n"
	             "                    locked), locked (default\n"
	             "                    otherwise with live audio: the host clock's even timeline, following the\n"
	             "                    audio device's queue over seconds), host (the host clock only) or audio\n"
	             "                    (the device queue's length: VBLANKs come in bursts; the old pacing)\n"
	             "  --pace-phase MS   --pace display: the phase to start from, ms after a refresh (default 6)\n"
	             "  --pace-adapt 0|1  --pace display: move that phase toward the latch's deadline (default 1)\n"
	             "  --pace-log FILE   write the wall time (s) each VBLANK was released, one per line\n"
	             "  --gs-vsync 0|1    --gs metal: present on the display's refresh (default 1 in a paced window)\n"
	             "  --present-log FILE  --gs metal|d3d11: write when each presented frame reached the display (s, 0:\n"
	             "                    never shown) and report the intervals (\"present intervals\")\n"
	             "  --latency-log FILE  follow every pad-1 press to the display: one line per press (key event,\n"
	             "                    poll, pad buffer, game read, response frame, its GS/GPU/display steps)\n"
	             "  --latency-probe BTN@VB[:EVERY[:COUNT]]  press BTN at VBLANK VB (a paced window: at a random\n"
	             "                    time within that VBLANK), again every EVERY VBLANKs, and print the same lines\n"
	             "  --latency-frames FILE  every VBLANK's way to the display (--gs metal), ms after its vsync\n"
	             "  --input-poll vblank|read  read the keyboard at each VBLANK only, or also right before each\n"
	             "                    scePadRead (default read in a paced window; needs its override slot 0x40d4c0)\n"
	             "  --input-chord-ms N  the window's chord window: a button and a change from down to a down\n"
	             "                    diagonal within N ms reach the same game read (f,n,d,df+2; each input waits\n"
	             "                    one read at most); 0 off; default 17, or RT_BOOT_INPUT_CHORD_MS\n"
	             "  --gs-drawables N  --gs metal: CAMetalLayer maximumDrawableCount (2 or 3)\n"
	             "  --gs-lead N       --gs metal: VBLANKs the guest may run ahead of the GS thread (default 2)\n"
	             "  --gs-queue N      --gs metal, paced window: release a VBLANK only once at most N frames are on\n"
	             "                    their way to the display (0: off)\n"
	             "  --latency-game-vb K  the game's VBLANKs from its pad read to the response (default 4) when\n"
	             "                    --latency-ref does not detect it\n"
	             "  --frame-hashes FILE[@A:B]  write \"VBLANK hash\" of the displayed frame at every VBLANK A..B\n"
	             "  --latency-ref FILE|prev  a --frame-hashes file of the same run without the probe (or prev: this\n"
	             "                    run's previous VBLANK, for a still scene): the response is the first\n"
	             "                    VBLANK after the read whose frame differs (reads every frame back)\n"
	             "  --png FILE        write the displayed frame as a PNG at the end\n"
	             "  --frames DIR      write the displayed frame as DIR/vNNNNNN.png every --frame-every VBLANKs\n"
	             "                    (default 60); SoftGs: field-mode frames are line-doubled; --gs metal: the\n"
	             "                    presented (deinterlaced) picture read back from the GPU\n"
	             "  --frames-from VB  write --frames only from VBLANK VB on (default 0)\n"
	             "  --learned FILE    write the learned misses as [[learned]] facts tables\n"
	             "  --card DIR        memory card 1 as a folder (none: no card inserted)\n"
	             "  --watch ADDR      print the 32-bit word at ADDR at the end (a state variable)\n"
	             "  --hash-vsyncs N   print an FNV-1a hash of every GS write (registers, IMAGE data,\n"
	             "                    privileged writes) up to VBLANK N, and stop there\n"
	             "  --tex-log FILE    write the textured primitives by texture key (TEX0, CLUT, CLAMP) with\n"
	             "                    their texel-space bounds and VBLANK range as TSV at the end\n"
	             "  --tex-log-from VB start the texture log at VBLANK VB (default 0)\n"
	             "  --gs-census FILE  write, per scene and substate (0x5f2420; movie flag 0x5f34c0), the GS state of\n"
	             "                    every drawn primitive, the transfers and display writes (gs_census.h; TSV)\n"
	             "  --n12a-capture DIR@V  write what a native renderer of VBLANK V needs into DIR: every GS\n"
	             "                    write of V with the register state at its start, EE memory and (--gs soft)\n"
	             "                    GS local memory at both ends, the frame, and --vu0-capture's files\n"
	             "  --native-chars    draw TTT's fighters with native skinning: skin_mesh_draw 0x343bd0 replaced\n"
	             "                    through the module's override slot (rc-codegen --override 0x343bd0; N12a)\n"
	             "  --native-chars-measure  run the translated skin_mesh_draw through the slot and measure its\n"
	             "                    guest cycles and wall time (RT_NATIVE_CHARS_LOG=1: one line per call)\n"
	             "  --native-stage    run TTT's VU1 meshes (the stage) off the main thread: vu1_mesh_send 0x341f18\n"
	             "                    replaced through the module's override slot (rc-codegen --override 0x341f18)\n"
	             "  --native-stage-measure  run the translated vu1_mesh_send through the slot and measure it\n"
	             "                    (RT_NATIVE_STAGE_LOG=1: one line per call; RT_NATIVE_STAGE_DUMP=DIR: the meshes)\n"
	             "  --native-stage-gpu  with --native-stage and --gs metal: draw the meshes of VU1 0x0280 on the\n"
	             "                    GPU from a static form (VU1 0x0280 as compute kernels, the strips drawn in\n"
	             "                    the pin's targets); other meshes keep the workers (N12a stage GPU)\n"
	             "  --native-vu1x     with --native-stage: the player shadows (VU1 0x2ad0/0x1900) and the weather\n"
	             "                    particles (0x3840/0x3b98) off the main thread too (N12a step 4; override\n"
	             "                    slots 0x3426f8 0x342c78 0x3ec500 0x3433b8)\n"
	             "  --render MODE     --gs metal: who presents the picture: native (our own renderer on the GS\n"
	             "                    thread, the default; the native producers and --gs-asset-textures are\n"
	             "                    rt_render's), pin (the pin's GS: the reference; builds with\n"
	             "                    RT_GS_PIN_METAL=ON only) or auto (those builds: rt_render for the scene\n"
	             "                    keys of --render-scenes, the pin for the others, which it draws at scale 1\n"
	             "                    meanwhile); runtime/render/README.md\n"
	             "  --render-scenes LIST  --render auto: scene keys (0x5f2420's scene id | substate << 8 | movie\n"
	             "                    << 16), comma-separated (default: the boot logos, the main menu, the loads,\n"
	             "                    the character select, the VS screen, every movie (0x10000) and the fight\n"
	             "                    (0x0204, 0x0604, 0x0704, 0x0804, 0x0904): render_tap.h kRenderAutoScenes);\n"
	             "                    all: the same; nofight: the fight left to the pin (R6's default)\n"
	             "  --render-exact    rt_render above --gs-scale 1: R6's shaders without fast math (slower; the\n"
	             "                    default is fast math above scale 1; scale 1 is always exact)\n"
	             "  --native-hud      --gs metal: draw TTT's fight HUD from sprite records on the GS thread\n"
	             "  --view-flip [always]  (O3c prototype, --gs metal with --native-chars/--native-stage) draw the fight\n"
	             "                    from the opposite side: the camera turned 180 degrees about the vertical axis\n"
	             "                    through the fighters (render only; only in the plain fight states unless always)\n"
	             "  --net-view left|game  online: left = each player sees himself on the left (the P2 side gets\n"
	             "                    --view-flip and its pad's left/right swapped before the exchange)\n"	             "                    (sprite2d_emit 0x3d1b38 and the HUD functions' override slots; N12a step 4)\n"
	             "  --hud-font MODE   the HUD glyphs' source: game (default), bitmap (DIR/font.png, an upscaled\n"
	             "                    copy of the font sheet) or sdf (DIR/hudfont_sdf.png, tools/ttt_tex/hudfont.py)\n"
	             "  --hud-font-dir DIR  where --hud-font finds its files\n"
	             "  --hud-squeeze K   move every HUD element toward its anchor and narrow it by K (0.75: 16:9)\n"
	             "  --unlock-all      TTT: every character, TEKKEN BOWL, THEATER (all endings) and GALLERY unlocked,\n"
	             "                    also over a loaded save (override slots 0x3c3bc0 0x35f240)\n"
	             "  --combo-window N  TTT: two buttons pressed up to N VBLANKs apart count as pressed together\n"
	             "                    (LP+RP and the other two-button moves; 1-255, default 2 = the game's own\n"
	             "                    window, unchanged; other values need override slot 0x36a1e0; combo_window.h)\n"
	             "  --fight-input-early  TTT: a fight takes each pad read one VBLANK sooner (the input step of\n"
	             "                    Battle_UpdateFrame moved to the start of its next call, after that VBLANK's\n"
	             "                    pad read): a move's first frame shows at read + 3 VBLANKs instead of 4. Changes\n"
	             "                    guest state (simulation profile); offline only; override slots 0x36ead8\n"
	             "                    0x36d690 0x373ec8 (fight_input_early.h)\n"
	             "  --input-delay-off the same as --fight-input-early (the only game-side cut; the host's are defaults)\n"
	             "  --turn-steps MASK (checks, O3f) the turned view's sidesteps offline for the pad ports in MASK (1 P1,\n"
	             "                    2 P2; online the session agrees on them: turn_steps.h; RT_TURN_STEPS_LOG=1)\n"
	             "  --measure-fn LIST@VB  measure the game functions LIST (comma-separated addresses with override\n"
	             "                    slots) from VBLANK VB on: calls, guest cycles, wall time, VU1 starts\n"
	             "  --dump-dir DIR    where state dumps go (default .): SIGUSR1, SIGINFO (Ctrl+T) where the system\n"
	             "                    has it, or Ctrl+Break on Windows, dump the EE kernel, DMAC, VIF/GIF/GS, SIF and the last\n"
	             "                    syscalls to stderr and DIR/rt-boot-dump-PID-N.txt at the next checkpoint\n"
	             "  --stall-vblanks K dump once when no EE thread ran for K VBLANKs while VBLANKs tick, or when a\n"
	             "                    dispatch miss ended a thread (default 180 with --window, else 0 = off)\n"
	             "  --watchdog S      note in the dump folder when no checkpoint came for S wall seconds (the host\n"
	             "                    is stuck inside guest code; default 10 with --window, else 0 = off)\n"
	             "                    With --stall-vblanks on also: the game's main loop (its frame counter 0x5f2418)\n"
	             "                    still for 600 VBLANKs while EE threads run (a guest freeze): a 'freeze' line\n"
	             "                    with the EE PCs of the next 60 VBLANKs and a dump (not while data still goes to\n"
	             "                    the IPU: a movie plays)\n"
	             "                    A crash (abort, std::terminate, an access violation, a fatal signal) writes a\n"
	             "                    report with the stack to stderr and DIR/rt-boot-crash-PID.txt (Windows: and a\n"
	             "                    minidump .dmp; the PDB beside the program names the functions)\n"
	             "  --crash-test KIND (checks) crash at once to test the report: throw-thread, abort, segv\n"
	             "  --record FILE     write every change of the two pads' states with its VBLANK (text, format 2:\n"
	             "                    VBLANK P1 P2; --replay's input; with --net, the match's input)\n"
	             "  --input-log FILE  (--window) the keyboard's and controllers' pad-1 state changes with SDL's event\n"
	             "                    time (\"e MS STATE\") and what each game read got (\"r|v VBLANK MS GOT NOW\":\n"
	             "                    GOT = NOW plus the buttons tapped since the previous read); tools/input_record.py\n"
	             "  --replay FILE     feed a --record file back: format 1 (VBLANK P1) as pad 1, format 2 as both pads\n"
	             "                    (the keyboard is ignored); with --net, this side's pad only (format 2: its column)\n"
	             "  --state-hash-parts  with --state-hash: each part's hash after SCENE (state_hash.h parts())\n"
	             "  --state-hash FILE[@N]  every N VBLANKs (default 1) \"VBLANK CYCLES HASH SCENE\": the per-VBLANK state hash\n"
	             "                    (state_hash.h; tools/state_hash_cmp.py compares two runs)\n"
	             "  --print-profile   print the simulation profile (the settings that change guest state, sim_profile.h)\n"
	             "                    and its id, then exit\n"
	             "  --net-host PORT   online versus (O2 prototype, net_session.h): wait for a peer on UDP PORT and play\n"
	             "                    as P1 in delay-based lockstep; no memory card (the save block must be the same)\n"
	             "  --net-join HOST:PORT  join a --net-host as P2\n"
	             "  --net-broker HOST[:PORT]  online versus through a broker (O3, runtime/net; default port 47700): find\n"
	             "                    an opponent in a room, punch through both NATs (or be relayed) and play; the\n"
	             "                    room's creator is P1\n"
	             "  --net-room NAME   with --net-broker: join the open room NAME or create it (default: the first open\n"
	             "                    room with the same game settings, else a new room named after --net-name)\n"
	             "  --net-force-relay with --net-broker: skip the hole punch and play through the broker (tests)\n"
	             "  --net-delay D     frames of input delay, 1-8 (default 2; the host's value is the session's)\n"
	             "  --net-rollback N|auto|off  (O5c, rollback.h) offer a rollback window of N frames (1-7; auto, the\n"
	             "                    default since O5d: the VS-select file's measurement (FILE.window, this\n"
	             "                    machine's only), after a match the match's own, else 2 on macOS and 1 on\n"
	             "                    Windows); needs the render model on both sides (online by default); rounds\n"
	             "                    roll back, the rest stays lockstep; the session's window is the smaller offer;\n"
	             "                    O5g: with auto it is measured again in the match's rounds and may rise or fall\n"
	             "                    before each round (both sides' affordances, sent with the inputs)\n"
	             "  --net-delay0 on|off  (O5g, rollback.h round_delay) rounds at input delay 0 when the lockstep\n"
	             "                    delay is 1, the window at least 1 and the session's round trip at most\n"
	             "                    17.3 ms (default on; both sides O5g)\n"
	             "  --rollback-test LAG[:force][:p1]  (O5c sync test, offline) with a two-pad --replay and --render-model:\n"
	             "                    pad 2's (p1: pad 1's) inputs reach the game LAG frames late in rounds (predicted):\n"
	             "                    every change rolls back (force: every prediction is wrong, a rollback of LAG + 1\n"
	             "                    frames every frame); --logic-hash/--state-hash/--record write confirmed frames\n"
	             "  --net-sim SPEC    simulate a network on what this side sends: delay=MS,jitter=MS,loss=PCT\n"
	             "  --net-rounds N    the match length, rounds to win (1-5; online_play.h RoundRule): the host's value is\n"
	             "                    the session's (--net-host/--net-join/--net-broker; --lobby: the room's, online.ini\n"
	             "                    rounds=, default 3); without it, or with an older peer, the game's own setting\n"
	             "  --net-name NAME   the nickname shown to the peer\n"
	             "  --net-hash-every N  exchange the state hash every N VBLANKs (default 1)\n"
	             "  --net-hash-slices N  each exchanged hash covers the clock, the registers and 1/N of the memory\n"
	             "                    (the slice by VBLANK, the same on both sides; default 8; 1: all, about 1.8 ms)\n"
	             "  --net-desync stop|log  on a state-hash mismatch: end the match (default) or note it and go on\n"
	             "  --net-ignore-profile  play even when the simulation profiles differ (tests: a forced desync)\n"
	             "  --net-wait S      seconds to wait for the peer (default 300)\n"
	             "  --net-timeout S   seconds without a packet from the peer before the match ends (default 10)\n"
	             "  --realtime        without a window: pace the VBLANKs at 59.94/s by the host clock (net tests)\n"
	             "  --snapshot-test SAVE:LOAD  (O3d check) take the in-process machine snapshot after VBLANK SAVE's work,\n"
	             "                    load it after LOAD's and run on (the --state-hash lines of SAVE+1..LOAD come twice)\n"
	             "  --rollback-bench FROM:TO:DEPTH[:EVERY[:alloc|ring]]  (measurement, rollback_bench.h) from FROM to TO a\n"
	             "                    machine snapshot after every VBLANK into a ring; every EVERY VBLANKs (default\n"
	             "                    4 * DEPTH) the one of DEPTH VBLANKs ago is loaded and they run again; the times\n"
	             "  --lobby           (lobby.h): the online lobby before the boot (launcher, broker,\n"
	             "                    rooms, room, side select) in a 16:9 window (needs --window --gs metal|d3d11\n"
	             "                    --render native and the online flags); the match starts at VS select (the\n"
	             "                    room's creator is P1); after it the program ends with 21 and the resume keys\n"
	             "                    in online.ini (started again with --lobby-resume: back in the room); 20: the\n"
	             "                    launcher's original game was chosen; 0: quit\n"
	             "  --lobby-ini FILE  the lobby's settings (default: online.ini beside the program)\n"
	             "  --lobby-font DIR  uifont.png and uifont.txt (tools/ui_font_atlas.py; default: uifont/ beside\n"
	             "                    the program)\n"
	             "  --lobby-resume    go back to the room of the last match (online.ini's resume keys)\n"
	             "  --lobby-connect HOST  (checks) connect to the broker at once as --net-name\n"
	             "  --lobby-script S  (checks) lobby input by frame: \"F:key[,F:key...]\", keys up down left right ok\n"
	             "  --lobby-script2 S (checks, O3d) the same for the room between matches: \"[N@]F:key,...\", F counted\n"
	             "                    from each return, N the return (1, 2, ...; none: every one); also \"quit\"\n"
	             "  --vs-snapshot FILE|none  (O3g) the VS-select snapshot file of --lobby: the first match starts at VS\n"
	             "                    character select from it (no boot) when both players have one of this build and\n"
	             "                    profile; else the boot and the autopilot, its sound muted (default: vs-select.snap\n"
	             "                    beside the program or in its parent folder)\n"
	             "  --make-vs-snapshot FILE  (O3g) write that file and exit: the boot and the autopilot to VS select\n"
	             "                    (with the lobby's default input delay), unpaced, muted; give the play script's\n"
	             "                    simulation flags (module, ELF, --iso, the native and online flags) without --lobby;\n"
	             "                    O5d: then on into a CPU round to measure the rollback window (FILE.window; not\n"
	             "                    with --net-rollback off)\n"
	             "  --online-direct on|off  (O5h) --lobby: offer the direct way to VS select (default on): with a peer\n"
	             "                    that offers it too, the match boots alone on each side, unpaced and with no\n"
	             "                    input, and goes from the boot's end through the main menu straight to VS (no\n"
	             "                    title, no menu presses, no snapshot file); the exchange starts at VBLANK 240\n"
	             "  --online-offer O[,O...]  (checks, O3d) the start points offered at each return to the room (the\n"
	             "                    last for the rest): all (continue in place when both can), select (the VS\n"
	             "                    select snapshot or a boot), boot (the boot snapshot), direct (O5h: the direct way\n"
	             "                    from the boot snapshot, or a boot)\n"
	             "                    back tab create refresh shot text=WORD; F counts the lobby's frames\n"
	             "  --lobby-shots DIR (checks) a PNG of every lobby screen and of the match's overlays (F12: one more)\n"
	             "  --online-cpu      (O3e) this side's player is the game's CPU fighter: its fights are played by the\n"
	             "                    game's own AI in both simulations (the session tells the peer; both need O3e),\n"
	             "                    its characters picked at random at every character select; the local pad is\n"
	             "                    ignored\n"
	             "  --online-cpu-level L[:S]  (O3e) the AI's difficulty: row L 0-4 and column S 0-7 of the game's AI\n"
	             "                    table (VS: 1:0, the game's own; arcade: the options' difficulty and the stage)\n"
	             "  --lobby-auto ROOM (O3e) unattended: connect (online.ini's broker and nickname, or --lobby-connect\n"
	             "                    and --net-name), create ROOM, choose the side in online.ini and get ready\n"
	             "                    whenever an opponent is in the room; again after every match\n"
	             "  --cover-bot SPEC  (O5d checks, cover_bot.h) offline: the boot to VS select, then both pads walk the\n"
	             "                    select grid's characters (four picks a match, the costume buttons cycling), each\n"
	             "                    match on the next stage row (0-19), both fighters the CPU AI; the run ends at the\n"
	             "                    select after the last match; SPEC: matches=N,stage=R,level=L:S,offset=K,health=H,\n"
	             "                    rounds=W (rounds to win, 1-5; default the game's own) (with --replay of its\n"
	             "                    --record only its guest writes)\n"
	             "  --online-bot SPEC (checks) this side's pad from the scene: picks characters (a different pair each\n"
	             "                    match), P1 attacks in the fight; SPEC: matches=N (leave at the select after\n"
	             "                    N matches; 0: never),leaver=1|2,steps=1 (P2 taps up and down in the fight)\n"
	             "  --sim-skip LIST@VB  measurement only (sim_skip.h): from VBLANK VB on, draw (the render phase draws\n"
	             "                    nothing: draw flags 0x5f3300-0x5f330c cleared at the vsync) and/or audio (the\n"
	             "                    SPU2 limb is not rendered)\n"
	             "  --render-cycles FILE  write each VBLANK's render-phase guest cycles (override slot 0x3a9670)\n"
	             "  --render-model CYCLES[:END]|off  OPT1: the render phase takes CYCLES guest cycles in every frame, drawn\n"
	             "                    (online the default is 2000000:4200000 since O5d; off: none, the older profile)\n"
	             "                    or skipped (charged at the end of 0x3a9670), the frame END cycles up to main's\n"
	             "                    RCNT0 read after sceGsSyncPath (sim_skip.h; a simulation profile key); and the\n"
	             "                    render phase steps its own copy of rand()'s state (OPT1b, profile key render_rng);\n"
	             "                    a skipped render phase (--sim-skip) keeps the effects pass (flag 0x5f330c)\n"
	             "  --sim-skip-charge FILE  with --sim-skip draw: charge a --render-cycles file's cycles per VBLANK\n"
	             "  --state-pages FILE@N  every N VBLANKs one hash per 4 KiB page of EE RAM (binary; sim_skip.h)\n"
	             "  --logic-hash FILE[@N]  every N VBLANKs \"VBLANK CYCLES HASH SCENE\" of the logic state only (the\n"
	             "                    clock, the registers but the temporaries, rand()'s state, the EE RAM ranges of\n"
	             "                    logic_hash.h): equal in drawn and render-skipped frames; with --state-hash-parts\n"
	             "                    each range's hash too\n");
}

// --- state dumps (SIGINFO / SIGUSR1 / no progress / watchdog) -------------------------------
// The handler only sets a flag; the dump is written by the guest thread at its next checkpoint.
std::atomic<int> g_dump_request{0};
void rt_boot_dump_request() { g_dump_request.store(1, std::memory_order_relaxed); }

void install_dump_signals() { rt::os::on_dump_request(rt_boot_dump_request); }

// --record / --replay: "rt-boot-input 2" then one "VBLANK P1 P2" line (decimal, hex masks of
// rt::pad::Button bits, 1 = pressed) per change of either pad; the state holds from that VBLANK on.
// Format 1 ("rt-boot-input 1", "VBLANK BUTTONS": pad 1 only) is still read.
struct InputTrack {
	struct Ev {
		uint64_t vb;
		uint16_t p[2];
	};
	std::vector<Ev> ev;
	size_t at = 0;
	uint16_t cur[2] = {0, 0};
	bool two = false;  // format 2: both pads
	uint64_t profile = 0;  // the simulation profile it was recorded with (its "# ... profile 0x..." line), 0 unknown
	bool load(const std::string& path) {
		std::FILE* f = std::fopen(path.c_str(), "r");
		if (!f) return false;
		char line[256];
		while (std::fgets(line, sizeof line, f)) {
			if (std::strncmp(line, "rt-boot-input 2", 15) == 0) two = true;
			if (line[0] == '#' && !profile)
				if (const char* pp = std::strstr(line, "profile 0x")) profile = std::strtoull(pp + 8, nullptr, 16);
			unsigned long long vb = 0;
			unsigned b = 0, b2 = 0;
			if (line[0] >= '0' && line[0] <= '9') {
				const int n = std::sscanf(line, "%llu %x %x", &vb, &b, &b2);
				if (n >= 2) ev.push_back({uint64_t(vb), {uint16_t(b), uint16_t(n == 3 ? b2 : 0)}});
			}
		}
		std::fclose(f);
		std::stable_sort(ev.begin(), ev.end(), [](const Ev& x, const Ev& y) { return x.vb < y.vb; });
		return true;
	}
	// The pads' states at VBLANK vb (monotonic: vb must not go back).
	void advance(uint64_t vb) {
		while (at < ev.size() && ev[at].vb <= vb) {
			cur[0] = ev[at].p[0];
			cur[1] = ev[at].p[1];
			++at;
		}
	}
	uint16_t at_vblank(uint64_t vb) {
		advance(vb);
		return cur[0];
	}
	// A pad's column: format 1 has pad 1's only, which also drives `port` (--net: this side's pad).
	uint16_t column(int port) const { return two ? cur[port & 1] : cur[0]; }
	// O5c (--rollback-test): pad `port`'s state at VBLANK vb, any vb (the position is not moved).
	uint16_t value_at(uint64_t vb, int port) const {
		const auto it = std::upper_bound(ev.begin(), ev.end(), vb, [](uint64_t v, const Ev& e) { return v < e.vb; });
		return it == ev.begin() ? 0 : std::prev(it)->p[port & 1];
	}
};

// Counts the display flips (DISPFB1/DISPFB2 writes), optionally hashes every GS write (a
// behaviour check across runtime changes: same inputs, same hash), and forwards everything to
// the GS limb.
class FlipSink final : public rt::gif::GsSink {
public:
	explicit FlipSink(rt::gif::GsSink* next) : next_(next) {}
	void gs_write(const rt::gif::GsWrite& w) override {
		if (hashing) {
			mix(w.reg);
			mix(w.value);
			mix(uint64_t(w.path));
		}
		if (next_) next_->gs_write(w);
	}
	void gs_image(rt::gif::Path p, const rt::gif::Qword* d, size_t n) override {
		if (hashing)
			for (size_t i = 0; i < n; ++i) {
				mix(d[i].lo);
				mix(d[i].hi);
			}
		if (next_) next_->gs_image(p, d, n);
	}
	void gs_packet_end(rt::gif::Path p) override {
		if (next_) next_->gs_packet_end(p);
	}
	void gs_priv_write(uint32_t offset, uint64_t value) override {
		const uint32_t r = offset & 0xFF0u;
		if (r == 0x070u || r == 0x090u) ++flips;  // DISPFB1, DISPFB2 [T GS User's Manual]
		if (r == 0x000u) ++pmode_writes;
		if (hashing) {
			mix(offset);
			mix(value);
		}
		if (next_) next_->gs_priv_write(offset, value);
	}
	uint64_t flips = 0, pmode_writes = 0;
	bool hashing = false;
	uint64_t hash = 0xcbf29ce484222325ull;

private:
	void mix(uint64_t v) {
		for (int i = 0; i < 8; ++i, v >>= 8) hash = (hash ^ (v & 0xffu)) * 0x100000001b3ull;
	}
	rt::gif::GsSink* next_;
};

// --tex-log: a pass-through sink that tracks the GS drawing state (PRIM/PRMODE/PRMODECONT,
// TEX0/TEX2, CLAMP per context, ST, UV, RGBAQ.Q) and, for every textured primitive the vertex
// kicks draw, accumulates the texel-space bounds of its vertices by texture key (TEX0 fields,
// CLUT fields, CLAMP). Only in the chain when the option is given. [T GS User's Manual]
class TexLog final : public rt::gif::GsSink {
public:
	explicit TexLog(rt::gif::GsSink* next) : next_(next) {}
	uint64_t vb = 0, from = 0;

	void gs_write(const rt::gif::GsWrite& w) override {
		const uint64_t v = w.value;
		switch (w.reg) {
		case 0x00:  // PRIM: the queue restarts
			prim_ = uint32_t(v & 0x7ffu);
			nv_ = 0;
			break;
		case 0x01: q_ = f32(uint32_t(v >> 32)); break;
		case 0x02:
			s_ = f32(uint32_t(v));
			t_ = f32(uint32_t(v >> 32));
			break;
		case 0x03:
			u_ = uint32_t(v & 0x3fffu);
			v_ = uint32_t((v >> 16) & 0x3fffu);
			break;
		case 0x04: case 0x05: vertex(true); break;   // XYZF2, XYZ2: drawing kick
		case 0x0c: case 0x0d: vertex(false); break;  // XYZF3, XYZ3: no drawing
		case 0x06: case 0x07: tex0_[w.reg - 0x06] = v; break;
		case 0x08: case 0x09: clamp_[w.reg - 0x08] = v; break;
		case 0x16: case 0x17: {  // TEX2: PSM (25:20) and CBP..CLD (63:37) of TEX0
			const uint64_t m = (0x3full << 20) | (~0ull << 37);
			uint64_t& t = tex0_[w.reg - 0x16];
			t = (t & ~m) | (v & m);
			break;
		}
		case 0x1a: prmodecont_ = uint32_t(v & 1u); break;
		case 0x1b: prmode_ = uint32_t(v & 0x7f8u); break;
		default: break;
		}
		if (next_) next_->gs_write(w);
	}
	void gs_image(rt::gif::Path p, const rt::gif::Qword* d, size_t n) override {
		if (next_) next_->gs_image(p, d, n);
	}
	void gs_packet_end(rt::gif::Path p) override {
		if (next_) next_->gs_packet_end(p);
	}
	void gs_priv_write(uint32_t offset, uint64_t value) override {
		if (next_) next_->gs_priv_write(offset, value);
	}

	bool write_tsv(const std::string& path) const {
		std::FILE* f = std::fopen(path.c_str(), "w");
		if (!f) return false;
		std::fprintf(f, "tbp\ttbw\tpsm\ttw\tth\tcbp\tcpsm\tcsm\tcsa\twms\twmt\tminu\tmaxu\tminv\tmaxv\tcount\t"
		                "umin\tumax\tvmin\tvmax\tfirst_flip\tlast_flip\n");
		for (const auto& [k, a] : acc_) {
			const uint64_t t = k.tex0, c = k.clamp;
			std::fprintf(f, "0x%x\t%u\t%u\t%u\t%u\t0x%x\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llu\t%.2f\t%.2f\t%.2f\t%.2f\t%llu\t%llu\n",
			             unsigned(t & 0x3fffu), unsigned((t >> 14) & 0x3fu), unsigned((t >> 20) & 0x3fu),
			             unsigned((t >> 26) & 0xfu), unsigned((t >> 30) & 0xfu), unsigned((t >> 37) & 0x3fffu),
			             unsigned((t >> 51) & 0xfu), unsigned((t >> 55) & 1u), unsigned((t >> 56) & 0x1fu),
			             unsigned(c & 3u), unsigned((c >> 2) & 3u), unsigned((c >> 4) & 0x3ffu),
			             unsigned((c >> 14) & 0x3ffu), unsigned((c >> 24) & 0x3ffu), unsigned((c >> 34) & 0x3ffu),
			             (unsigned long long)a.count, double(a.umin), double(a.umax), double(a.vmin), double(a.vmax),
			             (unsigned long long)a.first, (unsigned long long)a.last);
		}
		std::fclose(f);
		return true;
	}
	size_t keys() const { return acc_.size(); }
	uint64_t prims = 0;

private:
	struct Key {
		uint64_t tex0, clamp;  // TEX0 without TCC/TFX/CLD, CLAMP
		bool operator<(const Key& o) const { return tex0 != o.tex0 ? tex0 < o.tex0 : clamp < o.clamp; }
		bool operator==(const Key& o) const { return tex0 == o.tex0 && clamp == o.clamp; }
	};
	struct Acc {
		uint64_t count = 0, first = 0, last = 0;
		float umin = INFINITY, umax = -INFINITY, vmin = INFINITY, vmax = -INFINITY;
	};
	struct Vtx {
		float u, v;
		bool ok;
	};
	static float f32(uint32_t b) {
		float f;
		std::memcpy(&f, &b, 4);
		return f;
	}
	void vertex(bool kick) {
		const uint32_t type = prim_ & 7u;
		if (type == 7) return;
		const uint32_t attr = prmodecont_ ? prim_ : prmode_;
		const int ctx = (attr >> 9) & 1;
		Vtx x{0, 0, false};
		if (attr & 0x10u) {  // TME
			if (attr & 0x100u) {  // FST: UV in 1/16 texel
				x = {float(u_) / 16.0f, float(v_) / 16.0f, true};
			} else if (q_ != 0.0f && std::isfinite(q_)) {
				const uint64_t t = tex0_[ctx];
				x = {s_ / q_ * float(1u << ((t >> 26) & 0xfu)), t_ / q_ * float(1u << ((t >> 30) & 0xfu)), true};
				x.ok = std::isfinite(x.u) && std::isfinite(x.v);
			}
		}
		static const uint8_t need[8] = {1, 2, 2, 3, 3, 3, 2, 0};
		const bool list = type == 0 || type == 1 || type == 3 || type == 6;
		if (type == 5) {  // fan: v0 stays
			if (nv_ < 3) q3_[nv_] = x;
			else { q3_[1] = q3_[2]; q3_[2] = x; }
		} else if (list) {
			q3_[nv_] = x;
		} else {  // strips
			if (nv_ < need[type]) q3_[nv_] = x;
			else { q3_[0] = q3_[1]; q3_[1] = q3_[2]; q3_[need[type] - 1] = x; }
		}
		if (nv_ < need[type]) ++nv_;
		if (nv_ < need[type]) return;
		if (kick && (attr & 0x10u) && vb >= from) draw(ctx, need[type]);
		if (list) nv_ = 0;
	}
	void draw(int ctx, int n) {
		++prims;
		const Key k{tex0_[ctx] & ~((3ull << 34) | (7ull << 61)), clamp_[ctx] & ((1ull << 44) - 1)};
		Acc* a = last_ && k == last_key_ ? last_ : nullptr;
		if (!a) {
			auto [it, fresh] = acc_.try_emplace(k);
			a = &it->second;
			if (fresh) a->first = vb;
			last_ = a;
			last_key_ = k;
		}
		++a->count;
		a->last = vb;
		for (int i = 0; i < n; ++i) {
			if (!q3_[i].ok) continue;
			a->umin = std::min(a->umin, q3_[i].u);
			a->umax = std::max(a->umax, q3_[i].u);
			a->vmin = std::min(a->vmin, q3_[i].v);
			a->vmax = std::max(a->vmax, q3_[i].v);
		}
	}
	rt::gif::GsSink* next_;
	uint32_t prim_ = 0, prmode_ = 0, prmodecont_ = 1, u_ = 0, v_ = 0, nv_ = 0;
	float s_ = 0, t_ = 0, q_ = 1.0f;
	uint64_t tex0_[2] = {}, clamp_[2] = {};
	Vtx q3_[3] = {};
	std::map<Key, Acc> acc_;
	Acc* last_ = nullptr;
	Key last_key_{0, 0};
};

// ---- the audio output: a streaming WAV writer (RIFF, PCM 16-bit stereo 48 kHz) -------------

class WavOut {
public:
	bool open(const std::string& path) {
		f_ = std::fopen(path.c_str(), "wb");
		if (!f_) return false;
		uint8_t hdr[44] = {};
		std::fwrite(hdr, 1, sizeof hdr, f_);  // patched in close()
		return true;
	}
	void write(const int16_t* s, size_t frames) {
		if (!f_) return;
		for (size_t i = 0; i < 2 * frames; ++i) {
			const uint8_t b[2] = {uint8_t(uint16_t(s[i])), uint8_t(uint16_t(s[i]) >> 8)};
			std::fwrite(b, 1, 2, f_);
		}
		frames_ += frames;
	}
	uint64_t frames() const { return frames_; }
	void close() {
		if (!f_) return;
		const uint32_t data = uint32_t(frames_ * 4);
		uint8_t h[44];
		auto put32 = [&](int o, uint32_t v) {
			for (int i = 0; i < 4; ++i) h[o + i] = uint8_t(v >> (8 * i));
		};
		auto put16 = [&](int o, uint16_t v) {
			h[o] = uint8_t(v);
			h[o + 1] = uint8_t(v >> 8);
		};
		std::memcpy(h, "RIFF", 4);
		put32(4, 36 + data);
		std::memcpy(h + 8, "WAVEfmt ", 8);
		put32(16, 16);
		put16(20, 1);  // PCM
		put16(22, 2);
		put32(24, rt::spu2::kRate);
		put32(28, rt::spu2::kRate * 4);
		put16(32, 4);
		put16(34, 16);
		std::memcpy(h + 36, "data", 4);
		put32(40, data);
		std::fseek(f_, 0, SEEK_SET);
		std::fwrite(h, 1, sizeof h, f_);
		std::fclose(f_);
		f_ = nullptr;
	}
	~WavOut() { close(); }

private:
	std::FILE* f_ = nullptr;
	uint64_t frames_ = 0;
};

// ---- a minimal PNG writer (stored deflate blocks; RFC 1950, 1951, 2083) ----------------------

uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0) {
	c = ~c;
	for (size_t i = 0; i < n; ++i) {
		c ^= p[i];
		for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return ~c;
}

void be32(std::vector<uint8_t>& o, uint32_t v) {
	for (int i = 3; i >= 0; --i) o.push_back(uint8_t(v >> (8 * i)));
}

void chunk(std::vector<uint8_t>& o, const char* type, const std::vector<uint8_t>& data) {
	be32(o, uint32_t(data.size()));
	std::vector<uint8_t> t(type, type + 4);
	t.insert(t.end(), data.begin(), data.end());
	o.insert(o.end(), t.begin(), t.end());
	be32(o, crc32(t.data(), t.size()));
}

bool write_png(const std::string& path, const rt::gs::Frame& f) {
	if (f.width == 0 || f.height == 0) return false;
	std::vector<uint8_t> raw;
	raw.reserve(size_t(f.height) * (f.width * 3 + 1));
	for (uint32_t y = 0; y < f.height; ++y) {
		raw.push_back(0);  // filter: none
		for (uint32_t x = 0; x < f.width; ++x) {
			const uint8_t* px = &f.rgba[(size_t(y) * f.width + x) * 4];
			raw.insert(raw.end(), px, px + 3);
		}
	}
	std::vector<uint8_t> z{0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t v : raw) {
		a = (a + v) % 65521u;
		b = (b + a) % 65521u;
	}
	for (size_t at = 0; at < raw.size() || at == 0;) {
		const size_t n = std::min<size_t>(65535, raw.size() - at);
		const bool last = at + n >= raw.size();
		z.push_back(last ? 1 : 0);
		z.push_back(uint8_t(n));
		z.push_back(uint8_t(n >> 8));
		z.push_back(uint8_t(~n));
		z.push_back(uint8_t(~n >> 8));
		z.insert(z.end(), raw.begin() + long(at), raw.begin() + long(at + n));
		at += n;
		if (last) break;
	}
	be32(z, (b << 16) | a);
	std::vector<uint8_t> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
	std::vector<uint8_t> ihdr;
	be32(ihdr, f.width);
	be32(ihdr, f.height);
	ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});  // 8-bit RGB
	chunk(png, "IHDR", ihdr);
	chunk(png, "IDAT", z);
	chunk(png, "IEND", {});
	std::ofstream out(path, std::ios::binary);
	out.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
	return bool(out);
}

const char* xfer_name(uint32_t kind) {
	switch (kind) {
	case RC_XFER_JUMP: return "jr";
	case RC_XFER_CALL: return "jalr";
	default: return "other";
	}
}

}  // namespace

#if RT_BOOT_WINDOW
// --window: the displayed frame every VBLANK, the keyboard as pad 1 (port 0, slot 0).
// The window's title (the player's name for the program; the game's name is the disc's).
constexpr const char* kWindowTitle = "TTT-Native";

struct Window {
	SDL_Window* win = nullptr;
	SDL_Renderer* ren = nullptr;
	SDL_Texture* tex = nullptr;
	uint32_t tw = 0, th = 0;
	bool quit = false;
	// O3 phase B (--lobby): a 16:9 window; Esc does not quit (the overlay takes it); the key, text
	// and pad events kept for the overlay (ui_events).
	bool ui_mode = false;
	std::vector<SDL_Event> ui_events;
	// Single play: Esc (or a pad's Guide) asks for the pause menu instead of quitting, when the
	// program can draw it (menu_ok); menu_req is the request, taken at the next VBLANK.
	bool menu_ok = false, menu_req = false;
	// The full-screen hotkey (F11; Cmd+Ctrl+F on a Mac, Alt+Enter on Windows) switched the window
	// since the flag was last cleared.
	bool fs_toggled = false;
	void toggle_fullscreen() {
		const bool on = (SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
		const int rc = SDL_SetWindowFullscreen(win, on ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
		fs_toggled = true;
		if (rc == 0) std::fprintf(stderr, "rt-boot: window: full screen %s (hotkey)\n", on ? "off" : "on");
		else std::fprintf(stderr, "rt-boot: window: full screen %s (hotkey) refused: '%s'\n", on ? "off" : "on", SDL_GetError());
	}
	bool fullscreen_now() const {
		return (SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
	}
	static bool fullscreen_hotkey(const SDL_Event& e) {
		if (e.type != SDL_KEYDOWN || e.key.repeat) return false;
		// (by the key's place: RT_BOOT_VPAD's "key-S" events carry the scancode only)
		const SDL_Scancode k = e.key.keysym.scancode;
		const uint16_t m = e.key.keysym.mod;
		if (k == SDL_SCANCODE_F11) return true;
#ifdef __APPLE__
		if (k == SDL_SCANCODE_F && (m & KMOD_GUI) && (m & KMOD_CTRL)) return true;
#endif
#ifdef _WIN32
		if ((k == SDL_SCANCODE_RETURN || k == SDL_SCANCODE_KP_ENTER) && (m & KMOD_ALT)) return true;
#endif
		(void)m;
		return false;
	}
	// The setup screen (local_setup.h): a file dropped on the window; Ctrl+V or Cmd+V pressed.
	std::string dropped;
	bool paste = false;
	// The game controllers (SDL's mapping), in every mode, hot-plugged: all of them read as pad 1
	// together with the keyboard (pc_input.h: the stick's 8 sectors, the held taps).
	std::vector<SDL_GameController*> pads;
	rt::boot::pcin::Collector input;
	int width(int scale) const { return ui_mode ? (448 * scale * 16 + 8) / 9 : 640 * scale; }
	void open_pad() {
		for (int i = 0; i < SDL_NumJoysticks(); ++i) {
			if (!SDL_IsGameController(i)) continue;
			const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
			bool open = false;
			for (SDL_GameController* p : pads)
				if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(p)) == id) open = true;
			if (open) continue;
			if (SDL_GameController* p = SDL_GameControllerOpen(i)) {
				pads.push_back(p);
				std::fprintf(stderr, "rt-boot: pad: %s\n", SDL_GameControllerName(p));
			}
		}
	}
	void close_removed_pads() {
		for (size_t i = 0; i < pads.size();)
			if (!SDL_GameControllerGetAttached(pads[i])) {
				std::fprintf(stderr, "rt-boot: pad removed: %s\n", SDL_GameControllerName(pads[i]));
				SDL_GameControllerClose(pads[i]);
				pads.erase(pads.begin() + std::ptrdiff_t(i));
			} else {
				++i;
			}
	}
	// A controller as pad buttons: D-pad and left stick = directions, A/B/X/Y = Cross/Circle/
	// Square/Triangle (the PS2 face layout), LB/RB = L1/R1, the triggers (past half) = L2/R2,
	// Start, Back = Select.
	static uint16_t pad_buttons(SDL_GameController* pad) {
		using B = rt::pad::Button;
		uint16_t b = 0;
		auto on = [&](SDL_GameControllerButton k, uint16_t m) { if (SDL_GameControllerGetButton(pad, k)) b |= m; };
		on(SDL_CONTROLLER_BUTTON_DPAD_UP, B::kUp); on(SDL_CONTROLLER_BUTTON_DPAD_DOWN, B::kDown);
		on(SDL_CONTROLLER_BUTTON_DPAD_LEFT, B::kLeft); on(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, B::kRight);
		on(SDL_CONTROLLER_BUTTON_A, B::kCross); on(SDL_CONTROLLER_BUTTON_B, B::kCircle);
		on(SDL_CONTROLLER_BUTTON_X, B::kSquare); on(SDL_CONTROLLER_BUTTON_Y, B::kTriangle);
		on(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, B::kL1); on(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, B::kR1);
		on(SDL_CONTROLLER_BUTTON_START, B::kStart); on(SDL_CONTROLLER_BUTTON_BACK, B::kSelect);
		if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) b |= B::kL2;
		if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) b |= B::kR2;
		b |= rt::boot::pcin::stick_dirs(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX),
		                                SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY));
		return b;
	}
	uint16_t pad_buttons() const {
		uint16_t b = 0;
		for (SDL_GameController* p : pads) b |= pad_buttons(p);
		return b;
	}
#if RT_BOOT_METAL
	SDL_MetalView view = nullptr;
	// --gs metal: no SDL renderer; the pin's GSDeviceMTL puts its CAMetalLayer on the view.
	// `follow` (--gs-scale auto): a resizable window whose drawable is in device pixels
	// (ALLOW_HIGHDPI: Retina backing pixels), so the picture can be rendered at that size.
	bool open_metal(int scale, bool follow = false) {
		if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
		// RT_BOOT_FULLSCREEN=1: a desktop-sized full-screen window, 2: an exclusive mode switch (latency tests).
		const char* fs = std::getenv("RT_BOOT_FULLSCREEN");
		const uint32_t fsf = !fs || !*fs || *fs == '0' ? 0
		                     : *fs == '2'               ? uint32_t(SDL_WINDOW_FULLSCREEN)
		                                                : uint32_t(SDL_WINDOW_FULLSCREEN_DESKTOP);
		const uint32_t ff = follow ? uint32_t(SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI) : 0u;
		SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
		open_pad();
		win = SDL_CreateWindow(kWindowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width(scale),
		                       448 * scale, SDL_WINDOW_METAL | fsf | ff);
		if (!win) return false;
		view = SDL_Metal_CreateView(win);
		return view != nullptr;
	}
	void* native() const { return view; }
	// rt_render's surface: the view's CAMetalLayer.
	void* render_layer() const { return SDL_Metal_GetLayer(view); }
	// The view's size in device pixels (what a drawable must be to map 1:1 onto the screen). Not
	// SDL_Metal_GetDrawableSize: that reads the view's layer, which is the pin's own CAMetalLayer
	// (it returns the drawable size we set, not the window's).
	void drawable_size(int* w, int* h) const { SDL_GetWindowSizeInPixels(win, w, h); }
#endif
#if RT_BOOT_D3D11
	// --gs d3d11: no SDL renderer; the pin's GSDevice11 makes a DXGI swap chain on the HWND.
	bool open_metal(int scale, bool follow = false) {
		if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
		// RT_BOOT_FULLSCREEN as on macOS: 1 a desktop-sized full-screen window, 2 an exclusive mode.
		const char* fs = std::getenv("RT_BOOT_FULLSCREEN");
		const uint32_t fsf = !fs || !*fs || *fs == '0' ? 0
		                     : *fs == '2'               ? uint32_t(SDL_WINDOW_FULLSCREEN)
		                                                : uint32_t(SDL_WINDOW_FULLSCREEN_DESKTOP);
		SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
		open_pad();
		const uint32_t base = follow ? uint32_t(SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI) : 0u;
		if (fsf == uint32_t(SDL_WINDOW_FULLSCREEN)) {
			// The exclusive mode at the desktop's size and a refresh the display pacer can lock
			// to: RT_BOOT_REFRESH=HZ if given, else the desktop's rate if it locks (60, 120 Hz), else
			// the one with the fewest refreshes per VBLANK (on a 144 Hz QHD display:
			// 60 Hz, one refresh per VBLANK, holds 60.0 with even frames; 120 Hz needs sync interval
			// 2 and queues more), else the desktop's.
			win = SDL_CreateWindow(kWindowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width(scale),
			                       448 * scale, base);
			if (!win) return false;
			const int di = std::max(0, SDL_GetWindowDisplayIndex(win));
			SDL_DisplayMode desk{}, best{};
			if (SDL_GetDesktopDisplayMode(di, &desk) == 0) {
				best = desk;
				const char* want_env = std::getenv("RT_BOOT_REFRESH");
				const int want = want_env ? std::atoi(want_env) : 0;
				const bool desk_locks = rt::boot::DisplayPacer::lockable_hz(desk.refresh_rate);
				if (want > 0 || !desk_locks) {
					for (int i = 0, n = SDL_GetNumDisplayModes(di); i < n; ++i) {
						SDL_DisplayMode m{};
						if (SDL_GetDisplayMode(di, i, &m) != 0 || m.w != desk.w || m.h != desk.h) continue;
						using DP = rt::boot::DisplayPacer;
						if (want > 0 ? m.refresh_rate == want
						             : DP::lockable_hz(m.refresh_rate) &&
						                   (!DP::lockable_hz(best.refresh_rate) ||
						                    DP::refreshes_per_vblank(1.0 / m.refresh_rate) <
						                        DP::refreshes_per_vblank(1.0 / best.refresh_rate)))
							best = m;
					}
				}
				SDL_SetWindowDisplayMode(win, &best);
				std::printf("window exclusive mode %dx%d %d Hz (desktop %d Hz)\n", best.w, best.h, best.refresh_rate,
				            desk.refresh_rate);
			}
			if (SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN) != 0)
				std::fprintf(stderr, "rt-boot: exclusive mode: %s\n", SDL_GetError());
			return true;
		}
		win = SDL_CreateWindow(kWindowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width(scale),
		                       448 * scale, base | fsf);
		return win != nullptr;
	}
	void drawable_size(int* w, int* h) const { SDL_GetWindowSize(win, w, h); }  // (not DPI-aware: pixels)
	void* native() const {
		SDL_SysWMinfo wm;
		SDL_VERSION(&wm.version);
		if (!win || !SDL_GetWindowWMInfo(win, &wm) || wm.subsystem != SDL_SYSWM_WINDOWS) return nullptr;
		return wm.info.win.window;
	}
	// Rt_render's surface: the HWND (its D3D11 backend makes the swap chain).
	void* render_layer() const { return native(); }
#endif
	bool open(int scale) {
		if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
		SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
		open_pad();
		win = SDL_CreateWindow(kWindowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 640 * scale, 448 * scale,
		                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
		if (!win) return false;
		ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);  // no vsync wait: the guest sets the pace
		if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
		return ren != nullptr;
	}
	void show(const rt::gs::Frame& f) {
		if (!f.width || !f.height) return;
		if (!tex || tw != f.width || th != f.height) {
			if (tex) SDL_DestroyTexture(tex);
			tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, int(f.width), int(f.height));
			tw = f.width;
			th = f.height;
		}
		SDL_UpdateTexture(tex, nullptr, f.rgba.data(), int(f.width * 4));
		SDL_RenderClear(ren);
		SDL_RenderCopy(ren, tex, nullptr, nullptr);  // stretched to the window (interlaced fields to 4:3)
		SDL_RenderPresent(ren);
	}
	// Keyboard to the pad: WASD or arrows = D-pad; J/I/K/L = Square/Triangle/Cross/Circle laid out
	// like the face buttons (TTT: LP/RP/LK/RK); U/O = L1/R1, H/; = L2/R2; Return = Start,
	// Backspace = Select.
	static uint16_t key_buttons(const Uint8* k) {
		using B = rt::pad::Button;
		uint16_t b = 0;
		auto on = [&](SDL_Scancode sc, uint16_t m) { if (k[sc]) b |= m; };
		on(SDL_SCANCODE_UP, B::kUp); on(SDL_SCANCODE_DOWN, B::kDown);
		on(SDL_SCANCODE_LEFT, B::kLeft); on(SDL_SCANCODE_RIGHT, B::kRight);
		on(SDL_SCANCODE_W, B::kUp); on(SDL_SCANCODE_S, B::kDown);
		on(SDL_SCANCODE_A, B::kLeft); on(SDL_SCANCODE_D, B::kRight);
		on(SDL_SCANCODE_RETURN, B::kStart); on(SDL_SCANCODE_BACKSPACE, B::kSelect);
		on(SDL_SCANCODE_J, B::kSquare); on(SDL_SCANCODE_I, B::kTriangle);
		on(SDL_SCANCODE_K, B::kCross); on(SDL_SCANCODE_L, B::kCircle);
		on(SDL_SCANCODE_U, B::kL1); on(SDL_SCANCODE_O, B::kR1);
		on(SDL_SCANCODE_H, B::kL2); on(SDL_SCANCODE_SEMICOLON, B::kR2);
#ifdef _WIN32
		if (k[SDL_SCANCODE_LALT] || k[SDL_SCANCODE_RALT]) b &= uint16_t(~B::kStart);  // Alt+Enter: full screen
#endif
		return b;
	}
	// The devices' state as the events tell it, event by event (SDL's own tables already hold the
	// state after the last pumped event): the keys down and each controller's buttons and axes.
	Uint8 ev_keys[SDL_NUM_SCANCODES] = {};
	struct PadEv {
		SDL_JoystickID id;
		uint16_t buttons;  // the mapped digital buttons (D-pad, face, shoulders, Start, Back)
		int16_t lx, ly, lt, rt;
	};
	std::vector<PadEv> ev_pads;
	PadEv& ev_pad(SDL_JoystickID id) {
		for (PadEv& p : ev_pads)
			if (p.id == id) return p;
		ev_pads.push_back({id, 0, 0, 0, 0, 0});
		return ev_pads.back();
	}
	uint16_t ev_state() const {
		using B = rt::pad::Button;
		uint16_t b = key_buttons(ev_keys);
		for (const PadEv& p : ev_pads) {
			b |= p.buttons;
			if (p.lt > 16000) b |= B::kL2;
			if (p.rt > 16000) b |= B::kR2;
			b |= rt::boot::pcin::stick_dirs(p.lx, p.ly);
		}
		return b;
	}
	static uint16_t pad_button_bit(uint8_t button) {
		using B = rt::pad::Button;
		switch (button) {
		case SDL_CONTROLLER_BUTTON_DPAD_UP: return B::kUp;
		case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return B::kDown;
		case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return B::kLeft;
		case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return B::kRight;
		case SDL_CONTROLLER_BUTTON_A: return B::kCross;
		case SDL_CONTROLLER_BUTTON_B: return B::kCircle;
		case SDL_CONTROLLER_BUTTON_X: return B::kSquare;
		case SDL_CONTROLLER_BUTTON_Y: return B::kTriangle;
		case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return B::kL1;
		case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return B::kR1;
		case SDL_CONTROLLER_BUTTON_START: return B::kStart;
		case SDL_CONTROLLER_BUTTON_BACK: return B::kSelect;
		default: return 0;
		}
	}
	// RT_BOOT_VPAD (checks): a virtual game controller driven by a script of "VB:NAME[:DUR]" items
	// (comma-separated): NAME a controller button (a b x y lb rb start back up down left right) held
	// for DUR VBLANKs, "lx=V" / "ly=V" / "lt=V" / "rt=V" an axis at V for DUR VBLANKs, or with DUR 0
	// a tap: pressed and released before the next pump (both events inside one frame); "key-S"
	// (S an SDL scancode number) a keyboard tap through SDL's event queue.
	SDL_Joystick* vjoy = nullptr;
	struct VpadStep {
		uint64_t vb;
		std::string name;
		uint64_t dur;
	};
	std::vector<VpadStep> vpad_script;
	std::vector<std::pair<uint64_t, std::string>> vpad_release;  // (VBLANK, name) to let go
	void vpad_open(const char* spec) {
		SDL_VirtualJoystickDesc d;
		SDL_zero(d);
		d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
		d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
		d.naxes = SDL_CONTROLLER_AXIS_MAX;
		d.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
		d.name = "rt-boot virtual pad";
		const int idx = SDL_JoystickAttachVirtualEx(&d);
		if (idx < 0 || !(vjoy = SDL_JoystickOpen(idx))) {
			std::fprintf(stderr, "rt-boot: RT_BOOT_VPAD: %s\n", SDL_GetError());
			return;
		}
		for (int i = SDL_CONTROLLER_AXIS_TRIGGERLEFT; i <= SDL_CONTROLLER_AXIS_TRIGGERRIGHT; ++i) SDL_JoystickSetVirtualAxis(vjoy, i, -32768);
		open_pad();
		std::stringstream ss(spec);
		std::string item;
		while (std::getline(ss, item, ',')) {
			const size_t c1 = item.find(':');
			if (c1 == std::string::npos) continue;
			const size_t c2 = item.find(':', c1 + 1);
			vpad_script.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1),
			                       c2 == std::string::npos ? 1 : std::strtoull(item.c_str() + c2 + 1, nullptr, 10)});
		}
	}
	void vpad_set(const std::string& name, bool on) {
		static const char* const kNames[] = {"a", "b", "x", "y", "back", "guide", "start", "ls", "rs", "lb", "rb", "up", "down", "left", "right"};
		static const char* const kAxes[] = {"lx", "ly", "rx", "ry", "lt", "rt"};
		const size_t eq = name.find('=');
		if (eq != std::string::npos) {
			// (a trigger at rest is the raw axis' minimum: SDL maps -32768..32767 to 0..32767)
			for (int i = 0; i < 6; ++i)
				if (name.compare(0, eq, kAxes[i]) == 0)
					SDL_JoystickSetVirtualAxis(vjoy, i, on ? int16_t(std::atoi(name.c_str() + eq + 1)) : int16_t(i >= 4 ? -32768 : 0));
			return;
		}
		for (int i = 0; i < 15; ++i)
			if (name == kNames[i]) SDL_JoystickSetVirtualButton(vjoy, i, on ? 1 : 0);
	}
	// At VBLANK vb (before the poll): this VBLANK's script steps.
	void vpad_tick(uint64_t vb) {
		if (!vjoy && vpad_script.empty()) return;
		for (size_t i = 0; i < vpad_release.size();)
			if (vpad_release[i].first <= vb) {
				vpad_set(vpad_release[i].second, false);
				vpad_release.erase(vpad_release.begin() + std::ptrdiff_t(i));
			} else {
				++i;
			}
		for (const VpadStep& st : vpad_script) {
			if (st.vb != vb) continue;
			if (st.name.compare(0, 4, "key-") == 0) {
				SDL_Event e;
				SDL_zero(e);
				e.type = SDL_KEYDOWN;
				e.key.timestamp = SDL_GetTicks();
				e.key.state = SDL_PRESSED;
				e.key.keysym.scancode = SDL_Scancode(std::atoi(st.name.c_str() + 4));
				SDL_PushEvent(&e);
				e.type = SDL_KEYUP;
				e.key.state = SDL_RELEASED;
				SDL_PushEvent(&e);
				continue;
			}
			if (!vjoy) continue;
			vpad_set(st.name, true);
			if (st.dur == 0) {
				SDL_PumpEvents();  // the press's events are queued; the release follows in the same frame
				vpad_set(st.name, false);
			} else {
				vpad_release.push_back({vb + st.dur, st.name});
			}
		}
	}
	// SDL's timestamp (ms, SDL_GetTicks) of the first key event this call pumped; 0: none.
	uint32_t key_ms = 0;
	// The window changed size (a resize, full screen on or off) since the flag was last cleared.
	bool resized = false;
	// Pumps the window's events: the devices' state now (keyboard and controllers, OR-ed). The
	// state changes the events made are fed to `input` (its held taps; pc_input.h).
	uint16_t buttons() {
		SDL_Event e;
		key_ms = 0;
		const bool typing = ui_mode && SDL_IsTextInputActive();  // typing in the lobby is not the game's input
		while (SDL_PollEvent(&e)) {
			if (fullscreen_hotkey(e)) {
				toggle_fullscreen();
			} else if (ui_mode) {
				if (e.type == SDL_QUIT) quit = true;
				if (e.type == SDL_DROPFILE && e.drop.file) {
					dropped = e.drop.file;
					SDL_free(e.drop.file);
				}
				if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_v && (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI))) paste = true;
				if ((e.type == SDL_KEYDOWN || e.type == SDL_TEXTINPUT || e.type == SDL_TEXTEDITING ||
				     e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERAXISMOTION) && ui_events.size() < 256)
					ui_events.push_back(e);
			} else if (e.type == SDL_QUIT) {
				quit = true;
			} else if (e.type == SDL_KEYDOWN && (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) {
				if (!menu_ok) quit = true;
				else if (!e.key.repeat) menu_req = true;
			} else if (e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE && menu_ok) {
				menu_req = true;
			}
			if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad();
			if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
				for (size_t i = 0; i < ev_pads.size(); ++i)
					if (ev_pads[i].id == e.cdevice.which) {
						ev_pads.erase(ev_pads.begin() + std::ptrdiff_t(i));
						break;
					}
				close_removed_pads();
			}
			if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) resized = true;
			if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && !e.key.repeat && !key_ms) key_ms = e.key.timestamp ? e.key.timestamp : 1;
			// The event's state change (key repeats change nothing).
			bool changed = false;
			uint32_t ms = 0;
			if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && e.key.keysym.scancode < SDL_NUM_SCANCODES) {
				ev_keys[e.key.keysym.scancode] = e.type == SDL_KEYDOWN ? 1 : 0;
				changed = true;
				ms = e.key.timestamp;
			} else if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) {
				PadEv& p = ev_pad(e.cbutton.which);
				const uint16_t m = pad_button_bit(e.cbutton.button);
				p.buttons = e.type == SDL_CONTROLLERBUTTONDOWN ? uint16_t(p.buttons | m) : uint16_t(p.buttons & ~m);
				changed = true;
				ms = e.cbutton.timestamp;
			} else if (e.type == SDL_CONTROLLERAXISMOTION) {
				PadEv& p = ev_pad(e.caxis.which);
				switch (e.caxis.axis) {
				case SDL_CONTROLLER_AXIS_LEFTX: p.lx = e.caxis.value; break;
				case SDL_CONTROLLER_AXIS_LEFTY: p.ly = e.caxis.value; break;
				case SDL_CONTROLLER_AXIS_TRIGGERLEFT: p.lt = e.caxis.value; break;
				case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: p.rt = e.caxis.value; break;
				default: break;
				}
				changed = true;
				ms = e.caxis.timestamp;
			}
			if (changed && !typing) input.on_state(ms, ev_state());
		}
		// The event-built state follows SDL's tables after the pump (a key released while the window
		// was not focused, a missed event): no press from a correction.
		const Uint8* k = SDL_GetKeyboardState(nullptr);
		std::memcpy(ev_keys, k, sizeof ev_keys);
		ev_pads.clear();
		for (SDL_GameController* p : pads) {
			PadEv v{SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(p)), 0, 0, 0, 0, 0};
			for (int bt = 0; bt < SDL_CONTROLLER_BUTTON_MAX; ++bt)
				if (SDL_GameControllerGetButton(p, SDL_GameControllerButton(bt))) v.buttons |= pad_button_bit(uint8_t(bt));
			v.lx = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTX);
			v.ly = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTY);
			v.lt = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
			v.rt = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
			ev_pads.push_back(v);
		}
		const uint16_t now = typing ? uint16_t(0) : uint16_t(key_buttons(k) | pad_buttons());
		input.resync(now);
		return now;
	}
	~Window() {
		for (SDL_GameController* p : pads) SDL_GameControllerClose(p);
		if (vjoy) SDL_JoystickClose(vjoy);
		if (tex) SDL_DestroyTexture(tex);
		if (ren) SDL_DestroyRenderer(ren);
#if RT_BOOT_METAL
		if (view) SDL_Metal_DestroyView(view);
#endif
		if (win) SDL_DestroyWindow(win);
		SDL_Quit();
	}
};

// The window's kept events as the lobby's input (edges): keys, text and the IME's
// composition (`text`: a text field has the focus), a pad's buttons and its left stick.
rt::boot::lobby::UiInput take_ui_input(Window& w, bool text) {
	rt::boot::lobby::UiInput in;
	static int stick_x = 0, stick_y = 0;
	static std::string editing;
	for (const SDL_Event& e : w.ui_events) {
		switch (e.type) {
		case SDL_KEYDOWN: {
			const SDL_Keycode k = e.key.keysym.sym;
			in.pad = false;
			if (k == SDLK_UP) in.up = true;
			else if (k == SDLK_DOWN) in.down = true;
			else if (k == SDLK_LEFT) in.left = true;
			else if (k == SDLK_RIGHT) in.right = true;
			else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) in.ok = (!e.key.repeat && !(e.key.keysym.mod & KMOD_ALT)) || in.ok;
			else if (k == SDLK_ESCAPE) in.back = in.menu = !e.key.repeat || in.back;
			else if (k == SDLK_TAB) in.tab = true;
			else if (k == SDLK_BACKSPACE) in.backspace = true;
			else if (k == SDLK_F5) in.refresh = true;
			else if (k == SDLK_F12) in.shot = true;
			else if (k == SDLK_F1) in.help = true;
			else if (!text && k == SDLK_c) in.create = true;
			else if (!text && k == SDLK_r) in.refresh = true;
			break;
		}
		case SDL_TEXTINPUT:
			if (text) in.text += e.text.text;
			editing.clear();
			break;
		case SDL_TEXTEDITING: editing = e.edit.text; break;
		case SDL_CONTROLLERBUTTONDOWN:
			in.pad = true;
			switch (e.cbutton.button) {
			case SDL_CONTROLLER_BUTTON_A: case SDL_CONTROLLER_BUTTON_START: in.ok = true; break;
			case SDL_CONTROLLER_BUTTON_B: in.back = true; break;
			case SDL_CONTROLLER_BUTTON_BACK: in.back = in.menu = true; break;
			case SDL_CONTROLLER_BUTTON_GUIDE: in.menu = true; break;
			case SDL_CONTROLLER_BUTTON_X: in.create = true; break;
			case SDL_CONTROLLER_BUTTON_Y: in.refresh = true; break;
			case SDL_CONTROLLER_BUTTON_DPAD_UP: in.up = true; break;
			case SDL_CONTROLLER_BUTTON_DPAD_DOWN: in.down = true; break;
			case SDL_CONTROLLER_BUTTON_DPAD_LEFT: in.left = true; break;
			case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: in.right = true; break;
			default: break;
			}
			break;
		case SDL_CONTROLLERAXISMOTION: {
			const int v = e.caxis.value;
			int* st = e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX ? &stick_x : e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY ? &stick_y : nullptr;
			if (!st) break;
			const int n = v < -20000 ? -1 : v > 20000 ? 1 : (std::abs(v) < 12000 ? 0 : *st);
			if (n != *st && n != 0) {
				in.pad = true;
				if (st == &stick_x) (n < 0 ? in.left : in.right) = true;
				else (n < 0 ? in.up : in.down) = true;
			}
			*st = n;
			break;
		}
		default: break;
		}
	}
	w.ui_events.clear();
	in.editing = text ? editing : std::string();
	if (!text) editing.clear();
	return in;
}
#endif

extern "C" const char rc_provenance[];  // "TTT-PROVENANCE <commit> <clean|dirty>" (recomp/cmake/provenance.cmake)

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
		std::printf("rt-boot %s\n", rc_provenance + sizeof("TTT-PROVENANCE ") - 1);
		return 0;
	}
	const double t_launch = rt::net::steady_now();  // (the select's time after the launch)
#if RT_BOOT_WINDOW
	SDL_SetMainReady();
#endif
	std::string elf, module, iso, png, learned_path, gs_mode = "soft", argv0 = "cdrom0:\\SCPS_560.02;1";
	// Local translation (local_setup.h): --setup IMAGE, its compiler and jobs, the data folder;
	// the ELF read from the image when no --elf is given (elf_bytes).
	std::string setup_iso, setup_cc, data_dir;
	int setup_jobs = 0;
	std::vector<uint8_t> elf_bytes;
	[[maybe_unused]] bool setup_screen = false;
	[[maybe_unused]] std::string setup_why;
	[[maybe_unused]] std::string setup_auto;  // an upgrade: the image to build again from, unasked
	double seconds = 30;
	uint64_t vsyncs = 0, cycles = 0, max_dispatches = 0, hash_vsyncs = 0;
	bool miss_stop = false;
	std::vector<uint32_t> watch;
	std::string card, frames_dir, n12a_dir;
	uint64_t n12a_at = 0;
	uint64_t frame_every = 60, frames_from = 0;
	bool window = false;
	bool unpaced = false;
	bool realtime = false;          // --realtime: headless, paced by the host clock
	uint64_t snap_test_save = 0, snap_test_load = 0;  // --snapshot-test SAVE:LOAD
	std::string vs_snap_path, make_vs_path;           // --vs-snapshot, --make-vs-snapshot
	bool snap_test_done = false;
	rt::boot::RollbackBench rbench;  // --rollback-bench (the rollback study)
	rt::boot::HostPacer rt_pacer;   // its pacer
	std::string pace_mode, pace_log_path, present_log_path;
	[[maybe_unused]] std::string gs_profile_path;  // --gs-profile FILE
	[[maybe_unused]] double pace_phase_ms = 6.0;  // --pace-phase MS (--pace display: the target's start)
	[[maybe_unused]] bool pace_adapt = true;       // --pace-adapt 0|1
	[[maybe_unused]] int gs_vsync = -1;
	bool trace_scene = false;
	std::string state_probe_spec;  // --state-probe FILE[@N]
	int native_chars = 0;     // --native-chars 1, --native-chars-measure 2
	int native_stage = 0;     // --native-stage 1, --native-stage-measure 2
	int view_flip = 0;        // --view-flip 1 (fight states), --view-flip always 2 (render only)
	bool net_view_left = false;  // --net-view left: the P2 side turns its view and its pad
	// O3 phase B (lobby.h, online_play.h): --lobby, its settings file, font, the checks' screenshots,
	// scripted lobby input and bot.
	[[maybe_unused]] bool lobby_mode = false, lobby_resume = false;
	std::string lobby_ini_path, lobby_font_dir, lobby_connect, lobby_script, lobby_shots, online_bot;
	std::string lobby_script2;  // --lobby-script2: the room between matches, by its own frame
	[[maybe_unused]] bool title_stats = false;   // --title-stats: the window title's VBLANK/s, frames/s and net numbers
	[[maybe_unused]] bool from_launcher = false; // --from-launcher: single play from the launcher (the pause menu, exit 22)
	std::vector<int> online_offer{0};  // --online-offer (checks), per room pause: 0 all, 1 no "continue", 2 a boot
	[[maybe_unused]] int room_pauses = 0;  // the room between matches so far
	// --online-cpu (this side's fights are the game's CPU AI's, its picks a random bot's),
	// --online-cpu-level L[:S], --lobby-auto ROOM (create ROOM, ready whenever an opponent is in).
	[[maybe_unused]] bool online_cpu = false;
	[[maybe_unused]] bool online_direct = true;  // --online-direct (direct_select.h)
	[[maybe_unused]] std::string lobby_auto;
	[[maybe_unused]] bool native_stage_gpu = false;  // --native-stage-gpu (the RT_BOOT_GS_HW build)
	bool native_vu1x = false, native_hud = false;  // N12a step 4
	[[maybe_unused]] std::string hud_font = "game", hud_font_dir;  // (read in the RT_BOOT_GS_HW build)
	[[maybe_unused]] double hud_squeeze = 1.0;
	std::atomic<uint64_t>* hud_vblank = nullptr;  // NativeHud::vblank once installed
	std::atomic<uint64_t>* measure_vblank = nullptr;
	std::string measure_fns;  // --measure-fn LIST@FROM
	bool unlock_all = false;  // --unlock-all
	int combo_window = 0;     // --combo-window N
	bool fight_input_early = false;  // --fight-input-early, --input-delay-off (fight_input_early.h)
	int turn_steps = 0;       // --turn-steps MASK (checks)
	uint64_t time_every = 0;  // --time-every N: print the wall time every N VBLANKs
	bool trace_speed = false;
	bool gs_sync = false, gs_repack = false, gs_hash = false;  // --gs metal variants
	[[maybe_unused]] bool gs_offscreen = false;
	// --gs metal picture quality (HwOptions): scale, replacement and dump folders, hardware fixes.
	// (Read only in the RT_BOOT_GS_HW build.)
	[[maybe_unused]] double gs_scale = 1.0;
	// --gs-scale auto: the internal scale follows the window's drawable height / 448 (set at open,
	// changed when the window is resized or goes full screen); --gs-rescale VB:F changes it at a
	// VBLANK (headless checks of the change).
	[[maybe_unused]] bool gs_scale_auto = false;
	[[maybe_unused]] bool gs_scale_exact = false;  // --gs-scale auto-exact: the fractional 1:1 scale
	[[maybe_unused]] std::vector<std::pair<uint64_t, double>> gs_rescale;
	[[maybe_unused]] int gs_display_fbp = -1, gs_display_fbp_from = -1;
	[[maybe_unused]] std::string gs_textures, gs_dump, gs_serial = "SCPS-56002";
	[[maybe_unused]] int gs_hpo = -1, gs_round_sprite = -1, gs_native_scaling = -1, gs_filter = -1;
	[[maybe_unused]] bool gs_align_sprite = true;
	[[maybe_unused]] int gs_estimate_region = -1;
	[[maybe_unused]] bool gs_textures_sync = false;
	[[maybe_unused]] double gs_textures_sync_ms = 8;  // --gs-textures-sync-ms
	std::vector<uint32_t> trace_words;
	std::vector<std::pair<uint32_t, uint32_t>> hold_words;  // --hold-word ADDR=VALUE
	struct Poke {
		uint32_t addr, value, bytes;
		uint64_t vb;
	};
	std::vector<Poke> pokes;  // --poke ADDR=VALUE@VB[:BYTES]
	std::unique_ptr<rt::boot::cover::CoverBot> cover;  // --cover-bot SPEC (cover_bot.h)
	bool audio = true;
	bool trace_sound = false, sound_voices_idle = false, sound_bgm_ready = false;
	std::string vu1_aot_path, vu1_dump_dir, vu0_aot_path, vu0_dump_dir;
	bool no_vu0_direct = false;
	uint64_t prof_from = 0, prof_to = 0, cap_at = 0, cap0_at = 0;
	std::string cap_dir, cap0_dir;
	std::string vu_tier;  // empty: c, or a with --hash-vsyncs (the behaviour check)
	std::string wav_path;
	std::string bgm_host_mode = "auto", wav_dev_path;  // --bgm-host, --wav-device
	std::string trace_voices_path;  // --trace-voices FILE
	struct Press { uint16_t mask; uint64_t at, dur; };
	std::vector<Press> presses;
	// --latency-* (latency.h): the probe button, its first VBLANK, period and count; the log;
	// the game's own VBLANKs to assume; the frame hashes (written, or compared with a reference).
	uint16_t probe_mask = 0;
	uint64_t probe_at = 0, probe_every = 0, probe_count = ~uint64_t(0);
	std::string latency_log_path, latency_ref_path, frame_hash_path;
	std::string input_poll, latency_frames_path;  // --input-poll vblank|read; --latency-frames FILE
	[[maybe_unused]] long input_chord_ms = -1;     // --input-chord-ms N (-1: RT_BOOT_INPUT_CHORD_MS, else pcin::kChordDefaultMs)
	[[maybe_unused]] int gs_drawables = -1, gs_lead = -1;
	[[maybe_unused]] int gs_queue = 0;  // --gs-queue N: frames on their way to the display before a VBLANK is released  // --gs-drawables N, --gs-lead N (-1: default)
	int latency_game_vb = 4;  // TTT: 4 in a fight (a jab), 3 on the main menu (measured with --latency-ref)
	uint64_t fh_from = 0, fh_to = ~uint64_t(0);
	int window_scale = 2;
	std::string tex_log_path;
	std::string gs_census_path;
	std::string render_mode;  // --render pin|native|auto (native where rt_render is built, else pin)
	[[maybe_unused]] std::string render_scenes;  // --render-scenes (default render_tap.h kRenderAutoScenes)
	[[maybe_unused]] bool render_exact = false;  // --render-exact (no fast math above scale 1)
	std::string asset_log_path;  // --asset-log
	[[maybe_unused]] std::string gs_asset_textures;  // --gs-asset-textures
	[[maybe_unused]] bool gs_asset_sync = false;     // --gs-asset-sync
	[[maybe_unused]] int gs_asset_workers = 0;       // --gs-asset-workers
	[[maybe_unused]] double gs_asset_wait_ms = -1;  // --gs-asset-wait-ms (-1: the default, below)
	[[maybe_unused]] uint32_t gs_asset_prefetch_mb = 1536;  // --gs-asset-prefetch-mb
	uint64_t tex_log_from = 0;
	std::string dump_dir = ".", record_path, replay_path, input_log_path;
	// Online versus: --state-hash, --print-profile, --net-* (net_session.h).
	std::string state_hash_spec;
	bool shash_parts = false;  // --state-hash-parts: each part's own hash on the lines too
	bool print_profile = false;
	// Measurement (sim_skip.h): --sim-skip, --render-cycles, --sim-skip-charge, --state-pages.
	rt::boot::SimSkip simskip;
	rt::boot::PageDump page_dump;
	std::string logic_hash_spec;  // --logic-hash FILE[@N]
	rt::boot::LogicHash lhash;
	std::FILE* logic_out = nullptr;
	uint64_t logic_every = 1;
	std::string ram_dump_dir;  // RT_DBG_RAM_DUMP (measurement)
	uint64_t ram_dump_every = 0, ram_dump_from = 0, ram_dump_to = ~0ull;
	std::set<uint64_t> ram_dump_at;  // RT_DBG_RAM_DUMP=DIR@at@VB,VB,...: those VBLANKs only
	bool simskip_on = false;
	std::string render_cycles_path, sim_charge_path, state_pages_spec;
	double audio_render_s = 0;  // --trace-speed: the SPU2 limb's render time on the guest thread
	rt::boot::net::Config net_cfg;
	bool net_on = false, net_desync_stop = true;
	int net_rollback = -1;     // --net-rollback: the window offered (-1 auto, the default; 0 off)
	[[maybe_unused]] bool net_rollback_set = false;  // (read by --lobby: a render build)
	bool render_model_set = false;  // --render-model given (online sessions default to the model)
	int rb_bench = -1;  // The window of the VS-select file's measurement (FILE.window), -1: none
	rt::boot::rb::WindowFile rb_file;  // That file (its costs are the match's reference)
	uint64_t rb_test_lag = 0;  // --rollback-test LAG (sync test)
	bool rb_test_force = false;  // --rollback-test LAG:force
	int rb_test_port = 1;        // --rollback-test LAG:p1: pad 1 is the late one
	uint64_t net_hash_every = 1;
	uint32_t net_hash_slices = 8;  // --net-hash-slices: the session's hash covers 1/N of the memory each time
	double net_wait_s = 300;
	std::string net_broker, net_room;  // --net-broker, --net-room
	bool net_force_relay = false;
	std::vector<uint8_t> net_broker_bye;  // the broker's BYE for this client (sent at the end)
	rt::boot::NativeStage* stage_for_speed = nullptr;  // --trace-speed: the stage workers' time
	rt::boot::NativeChars* chars_for_snap = nullptr;   // The producers' marker numbers in a snapshot
	rt::boot::NativeHud* hud_for_snap = nullptr;
	int64_t stall_vblanks = -1;  // -1: the default (180 with --window, else off)
	double watchdog_s = -1;      // -1: the default (10 with --window, else off)
	std::string crash_test_kind;  // --crash-test
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		auto next = [&]() -> std::string {
			if (i + 1 >= argc) {
				usage();
				std::exit(2);
			}
			return argv[++i];
		};
		if (a == "--elf") elf = next();
		else if (a == "--setup") setup_iso = next();
		else if (a == "--setup-cc") setup_cc = next();
		else if (a == "--setup-jobs") setup_jobs = std::atoi(next().c_str());
		else if (a == "--data-dir") data_dir = next();
		else if (a == "--module") module = next();
		else if (a == "--iso") iso = next();
		else if (a == "--seconds") seconds = std::atof(next().c_str());
		else if (a == "--vsyncs") vsyncs = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--cycles") cycles = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--gs") gs_mode = next();
		else if (a == "--gs-sync") gs_sync = true;
		else if (a == "--gs-offscreen") gs_offscreen = true;
		else if (a == "--gs-repack") gs_repack = true;
		else if (a == "--gs-hash") gs_hash = true;
		else if (a == "--gs-scale") {
			const std::string v = next();
			gs_scale_exact = v == "auto-exact";
			gs_scale_auto = v == "auto" || gs_scale_exact;
			gs_scale = gs_scale_auto ? 1.0 : std::atof(v.c_str());
			if (!(gs_scale >= 1.0 && gs_scale <= 16.0)) {
				std::fprintf(stderr, "rt-boot: --gs-scale: want a number from 1 to 16, auto or auto-exact\n");
				return 2;
			}
		}
		else if (a == "--gs-rescale") {
			const std::string v = next();
			char* e = nullptr;
			const unsigned long long at = std::strtoull(v.c_str(), &e, 0);
			const double f = e && *e == ':' ? std::atof(e + 1) : 0.0;
			if (!(f >= 1.0 && f <= 16.0)) {
				std::fprintf(stderr, "rt-boot: --gs-rescale %s: want VBLANK:F, F from 1 to 16\n", v.c_str());
				return 2;
			}
			gs_rescale.emplace_back(uint64_t(at), f);
		}
		else if (a == "--gs-display-fbp") {
			const std::string v = next();
			char* e = nullptr;
			gs_display_fbp_from = int(std::strtol(v.c_str(), &e, 0));
			if (!e || *e != ':') {
				std::fprintf(stderr, "rt-boot: --gs-display-fbp %s: want FROM:TO (TTT: 0x8c:0)\n", v.c_str());
				return 2;
			}
			gs_display_fbp = int(std::strtol(e + 1, nullptr, 0));
		}
		else if (a == "--gs-textures") gs_textures = next();
		else if (a == "--gs-dump-textures") gs_dump = next();
		else if (a == "--gs-serial") gs_serial = next();
		else if (a == "--gs-hpo") gs_hpo = std::atoi(next().c_str());
		else if (a == "--gs-round-sprite") gs_round_sprite = std::atoi(next().c_str());
		else if (a == "--gs-native-scaling") gs_native_scaling = std::atoi(next().c_str());
		else if (a == "--gs-filter") gs_filter = std::atoi(next().c_str());
		else if (a == "--gs-no-align-sprite") gs_align_sprite = false;
		else if (a == "--gs-estimate-region") gs_estimate_region = std::atoi(next().c_str()) != 0;
		else if (a == "--gs-textures-sync") gs_textures_sync = true;
		else if (a == "--gs-textures-sync-ms") gs_textures_sync_ms = std::strtod(next().c_str(), nullptr);
		else if (a == "--png") png = next();
		else if (a == "--window") { window = true; if (gs_mode != "metal" && gs_mode != "d3d11" && gs_mode != "hw") gs_mode = "soft"; }
		else if (a == "--unpaced") unpaced = true;
		else if (a == "--realtime") realtime = true;
		else if (a == "--snapshot-test") {
			const std::string v = next();
			const size_t c = v.find(':');
			snap_test_save = std::strtoull(v.c_str(), nullptr, 0);
			snap_test_load = c == std::string::npos ? 0 : std::strtoull(v.c_str() + c + 1, nullptr, 0);
			if (!snap_test_save || snap_test_load <= snap_test_save) {
				std::fprintf(stderr, "rt-boot: --snapshot-test SAVE:LOAD needs 0 < SAVE < LOAD\n");
				return 2;
			}
		}
		else if (a == "--rollback-bench") {
			std::string why;
			if (!rbench.parse(next(), &why)) {
				std::fprintf(stderr, "rt-boot: --rollback-bench: %s\n", why.c_str());
				return 2;
			}
		}
		else if (a == "--pace") pace_mode = next();
		else if (a == "--pace-phase") pace_phase_ms = std::atof(next().c_str());
		else if (a == "--pace-adapt") pace_adapt = std::atoi(next().c_str()) != 0;
		else if (a == "--pace-log") pace_log_path = next();
		else if (a == "--gs-vsync") gs_vsync = std::atoi(next().c_str());
		else if (a == "--present-log") present_log_path = next();
		else if (a == "--gs-profile") gs_profile_path = next();
		else if (a == "--trace-scene") trace_scene = true;
		else if (a == "--state-probe") state_probe_spec = next();
		else if (a == "--vu1-aot") vu1_aot_path = next();
		else if (a == "--vu1-dump") vu1_dump_dir = next();
		else if (a == "--vu0-aot") vu0_aot_path = next();
		else if (a == "--vu0-dump") vu0_dump_dir = next();
		else if (a == "--no-vu0-direct") no_vu0_direct = true;
		else if (a == "--vu1-profile") {
			const std::string v = next();
			const size_t c = v.find(':');
			prof_from = std::strtoull(v.c_str(), nullptr, 0);
			prof_to = c == std::string::npos ? prof_from + 100 : std::strtoull(v.c_str() + c + 1, nullptr, 0);
		} else if (a == "--vu1-capture") {
			const std::string v = next();
			const size_t c = v.rfind('@');
			cap_dir = v.substr(0, c);
			cap_at = c == std::string::npos ? 0 : std::strtoull(v.c_str() + c + 1, nullptr, 0);
		} else if (a == "--vu0-capture") {
			const std::string v = next();
			const size_t c = v.rfind('@');
			cap0_dir = v.substr(0, c);
			cap0_at = c == std::string::npos ? 0 : std::strtoull(v.c_str() + c + 1, nullptr, 0);
		}
		else if (a == "--n12a-capture") {
			const std::string v = next();
			const size_t c = v.rfind('@');
			n12a_dir = v.substr(0, c);
			n12a_at = c == std::string::npos ? 0 : std::strtoull(v.c_str() + c + 1, nullptr, 0);
		}
		else if (a == "--native-chars") native_chars = 1;
		else if (a == "--native-chars-measure") native_chars = 2;
		else if (a == "--native-stage") native_stage = 1;
		else if (a == "--native-stage-measure") native_stage = 2;
		else if (a == "--native-stage-gpu") native_stage_gpu = true;
		else if (a == "--native-vu1x") native_vu1x = true;
		else if (a == "--native-hud") native_hud = true;
		else if (a == "--lobby") lobby_mode = true;
		else if (a == "--lobby-ini") lobby_ini_path = next();
		else if (a == "--lobby-font") lobby_font_dir = next();
		else if (a == "--title-stats") title_stats = true;
		else if (a == "--from-launcher") from_launcher = true;
		else if (a == "--lobby-resume") lobby_resume = true;
		else if (a == "--lobby-connect") lobby_connect = next();
		else if (a == "--lobby-script") lobby_script = next();
		else if (a == "--lobby-shots") lobby_shots = next();
		else if (a == "--online-bot") online_bot = next();
		else if (a == "--online-cpu") net_cfg.cpu_local = online_cpu = true;
		else if (a == "--online-cpu-level") {
			const std::string v = next();
			net_cfg.cpu_level = rt::boot::online::CpuControl::parse_level(v.c_str());
			if (net_cfg.cpu_level < 0) {
				std::fprintf(stderr, "rt-boot: --online-cpu-level: L or L:S with L 0-4, S 0-7 (got %s)\n", v.c_str());
				return 2;
			}
		}
		else if (a == "--lobby-auto") lobby_auto = next();
		else if (a == "--lobby-script2") lobby_script2 = next();
		else if (a == "--vs-snapshot") vs_snap_path = next();
		else if (a == "--make-vs-snapshot") make_vs_path = next();
		else if (a == "--online-direct") {
			const std::string v = next();
			if (v != "on" && v != "off") {
				std::fprintf(stderr, "rt-boot: --online-direct: want on or off (got %s)\n", v.c_str());
				return 2;
			}
			online_direct = v == "on";
		}
		else if (a == "--online-offer") {
			online_offer.clear();
			std::stringstream ss(next());
			std::string v;
			while (std::getline(ss, v, ',')) {
				const int o = v == "all" ? 0 : v == "select" ? 1 : v == "boot" ? 2 : v == "direct" ? 3 : -1;
				if (o < 0) {
					std::fprintf(stderr, "rt-boot: --online-offer all|select|boot|direct[,...]\n");
					return 2;
				}
				online_offer.push_back(o);
			}
			if (online_offer.empty()) online_offer.push_back(0);
		}
		else if (a == "--net-view") {
			const std::string v = next();
			if (v == "left") net_view_left = true;
			else if (v != "game") {
				std::fprintf(stderr, "rt-boot: --net-view left|game\n");
				return 2;
			}
		}
		else if (a == "--view-flip") {
			view_flip = 1;
			if (i + 1 < argc && std::string(argv[i + 1]) == "always") {
				view_flip = 2;
				++i;
			}
		}
		else if (a == "--measure-fn") measure_fns = next();
		else if (a == "--unlock-all") unlock_all = true;
		else if (a == "--combo-window") combo_window = std::atoi(next().c_str());
		else if (a == "--fight-input-early" || a == "--input-delay-off") fight_input_early = true;
		else if (a == "--turn-steps") turn_steps = int(std::strtol(next().c_str(), nullptr, 0)) & 3;
		else if (a == "--hud-font") hud_font = next();
		else if (a == "--hud-font-dir") hud_font_dir = next();
		else if (a == "--hud-squeeze") hud_squeeze = std::strtod(next().c_str(), nullptr);
		else if (a == "--time-every") time_every = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--trace-speed") trace_speed = true;
		else if (a == "--trace-word") trace_words.push_back(uint32_t(std::strtoul(next().c_str(), nullptr, 0)));
		else if (a == "--hold-word") {
			const std::string v = next();
			const size_t eq = v.find('=');
			if (eq == std::string::npos) {
				std::fprintf(stderr, "rt-boot: --hold-word wants ADDR=VALUE\n");
				return 2;
			}
			hold_words.emplace_back(uint32_t(std::strtoul(v.substr(0, eq).c_str(), nullptr, 0)),
			                        uint32_t(std::strtoul(v.substr(eq + 1).c_str(), nullptr, 0)));
		}
		else if (a == "--cover-bot") {
			cover = std::make_unique<rt::boot::cover::CoverBot>();
			if (!cover->parse(next())) {
				std::fprintf(stderr, "rt-boot: --cover-bot wants matches=N,stage=R,level=L:S,offset=K\n");
				return 2;
			}
		}
		else if (a == "--poke") {
			const std::string v = next();
			const size_t eq = v.find('='), at = v.find('@');
			const size_t colon = at == std::string::npos ? std::string::npos : v.find(':', at);
			const uint32_t bytes = colon == std::string::npos ? 4u : uint32_t(std::strtoul(v.c_str() + colon + 1, nullptr, 0));
			if (eq == std::string::npos || at == std::string::npos || at < eq || (bytes != 1 && bytes != 2 && bytes != 4)) {
				std::fprintf(stderr, "rt-boot: --poke wants ADDR=VALUE@VB[:BYTES]\n");
				return 2;
			}
			pokes.push_back({uint32_t(std::strtoul(v.substr(0, eq).c_str(), nullptr, 0)),
			                 uint32_t(std::strtoul(v.substr(eq + 1, at - eq - 1).c_str(), nullptr, 0)), bytes,
			                 std::strtoull(v.c_str() + at + 1, nullptr, 0)});
		}
		else if (a == "--wav") wav_path = next();
		else if (a == "--wav-device") wav_dev_path = next();
		else if (a == "--bgm-host") {
			bgm_host_mode = next();
			if (bgm_host_mode != "on" && bgm_host_mode != "off" && bgm_host_mode != "auto") {
				std::fprintf(stderr, "rt-boot: --bgm-host: on, off or auto\n");
				return 2;
			}
		}
		else if (a == "--trace-voices") trace_voices_path = next();
		else if (a == "--no-audio") audio = false;
		else if (a == "--trace-sound") trace_sound = true;
		else if (a == "--sound-voices-idle") sound_voices_idle = true;
		else if (a == "--sound-bgm-ready") sound_bgm_ready = true;
		else if (a == "--vu-tier") {
			const std::string t = next();
			if (t != "a" && t != "c") {
				std::fprintf(stderr, "rt-boot: --vu-tier %s: want a or c\n", t.c_str());
				return 2;
			}
			vu_tier = t;
		}
		else if (a == "--press") {
			// BTN@VB[:DUR]: hold BTN from VBLANK VB for DUR VBLANKs (default 6).
			const std::string v = next();
			const size_t at = v.find('@');
			const uint16_t m = button_mask(v.substr(0, at));
			if (!m || at == std::string::npos) {
				std::fprintf(stderr, "rt-boot: --press %s: want BTN@VB[:DUR]\n", v.c_str());
				return 2;
			}
			const std::string rest = v.substr(at + 1);
			const size_t colon = rest.find(':');
			presses.push_back({m, std::strtoull(rest.c_str(), nullptr, 0),
			                   colon == std::string::npos ? 6 : std::strtoull(rest.c_str() + colon + 1, nullptr, 0)});
		}
		else if (a == "--latency-probe") {
			// BTN@VB[:EVERY[:COUNT]]: press BTN at VBLANK VB, again every EVERY VBLANKs, COUNT times.
			const std::string v = next();
			const size_t at = v.find('@');
			probe_mask = button_mask(v.substr(0, at));
			if (!probe_mask || at == std::string::npos) {
				std::fprintf(stderr, "rt-boot: --latency-probe %s: want BTN@VB[:EVERY[:COUNT]]\n", v.c_str());
				return 2;
			}
			char* e = nullptr;
			probe_at = std::strtoull(v.c_str() + at + 1, &e, 0);
			if (e && *e == ':') probe_every = std::strtoull(e + 1, &e, 0);
			if (e && *e == ':') probe_count = std::strtoull(e + 1, &e, 0);
			if (!probe_every) probe_count = 1;
		}
		else if (a == "--latency-log") latency_log_path = next();
		else if (a == "--latency-frames") latency_frames_path = next();
		else if (a == "--input-poll") {
			input_poll = next();
			if (input_poll != "vblank" && input_poll != "read") {
				std::fprintf(stderr, "rt-boot: --input-poll %s: want vblank or read\n", input_poll.c_str());
				return 2;
			}
		}
		else if (a == "--gs-drawables") gs_drawables = std::atoi(next().c_str());
		else if (a == "--gs-lead") gs_lead = std::atoi(next().c_str());
		else if (a == "--gs-queue") gs_queue = std::atoi(next().c_str());
		else if (a == "--latency-game-vb") latency_game_vb = std::atoi(next().c_str());
		else if (a == "--latency-ref") latency_ref_path = next();
		else if (a == "--frame-hashes") {
			// FILE[@A:B]: the displayed frame's hash at every VBLANK from A to B.
			const std::string v = next();
			const size_t at = v.rfind('@');
			frame_hash_path = v.substr(0, at);
			if (at != std::string::npos) {
				char* e = nullptr;
				fh_from = std::strtoull(v.c_str() + at + 1, &e, 0);
				if (e && *e == ':') fh_to = std::strtoull(e + 1, nullptr, 0);
			}
		}
		else if (a == "--scale") window_scale = std::max(1, std::atoi(next().c_str()));
		else if (a == "--frames") frames_dir = next();
		else if (a == "--frame-every") frame_every = std::max<uint64_t>(1, std::strtoull(next().c_str(), nullptr, 0));
		else if (a == "--frames-from") frames_from = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--learned") learned_path = next();
		else if (a == "--argv0") argv0 = next();
		else if (a == "--miss") miss_stop = next() == "stop";
		else if (a == "--card") card = next();
		else if (a == "--watch") watch.push_back(uint32_t(std::strtoul(next().c_str(), nullptr, 0)));
		else if (a == "--hash-vsyncs") hash_vsyncs = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--tex-log") tex_log_path = next();
		else if (a == "--asset-log") asset_log_path = next();
		else if (a == "--gs-asset-textures") gs_asset_textures = next();
		else if (a == "--gs-asset-sync") gs_asset_sync = true;
		else if (a == "--gs-asset-workers") gs_asset_workers = int(std::strtol(next().c_str(), nullptr, 0));
		else if (a == "--gs-asset-wait-ms") gs_asset_wait_ms = std::strtod(next().c_str(), nullptr);
		else if (a == "--gs-asset-prefetch-mb") gs_asset_prefetch_mb = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
		else if (a == "--gs-census") gs_census_path = next();
		else if (a == "--render") render_mode = next();
		else if (a == "--render-scenes") render_scenes = next();
		else if (a == "--render-exact") render_exact = true;
		else if (a == "--tex-log-from") tex_log_from = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--max-dispatches") max_dispatches = std::strtoull(next().c_str(), nullptr, 0);
		else if (a == "--dump-dir") dump_dir = next();
		else if (a == "--stall-vblanks") stall_vblanks = std::strtoll(next().c_str(), nullptr, 0);
		else if (a == "--watchdog") watchdog_s = std::atof(next().c_str());
		else if (a == "--crash-test") crash_test_kind = next();
		else if (a == "--record") record_path = next();
		else if (a == "--input-log") input_log_path = next();
		else if (a == "--input-chord-ms") {
			input_chord_ms = std::strtol(next().c_str(), nullptr, 10);
			if (input_chord_ms < 0 || input_chord_ms > 50) {
				std::fprintf(stderr, "rt-boot: --input-chord-ms %ld: want 0 (off) to 50\n", input_chord_ms);
				return 2;
			}
		}
		else if (a == "--replay") replay_path = next();
		else if (a == "--state-hash") state_hash_spec = next();
		else if (a == "--state-hash-parts") shash_parts = true;
		else if (a == "--print-profile") print_profile = true;
		else if (a == "--sim-skip") {
			std::string why;
			if (!simskip.parse(next(), &why)) {
				std::fprintf(stderr, "rt-boot: --sim-skip: %s\n", why.c_str());
				return 2;
			}
			simskip_on = true;
		}
		else if (a == "--render-cycles") render_cycles_path = next();
		else if (a == "--render-model") {
			char* e = nullptr;
			const std::string v = next();
			render_model_set = true;
			if (v == "off") {  // Online without the model (lockstep only; the old profile)
				simskip.model = simskip.model_end = 0;
				continue;
			}
			simskip.model = std::strtoull(v.c_str(), &e, 0);
			if (e && *e == ':') simskip.model_end = std::strtoull(e + 1, &e, 0);
			if (!simskip.model || (e && *e) || (simskip.model_end && simskip.model_end <= simskip.model)) {
				std::fprintf(stderr, "rt-boot: --render-model: want CYCLES[:END] with END > CYCLES > 0\n");
				return 2;
			}
			// Bundled with the model (RT_DBG_RENDER_RNG=0: OPT1's model alone, for measurements)
			const char* rr = std::getenv("RT_DBG_RENDER_RNG");
			simskip.render_rng = !(rr && std::string(rr) == "0");
		}
		else if (a == "--sim-skip-charge") sim_charge_path = next();
		else if (a == "--state-pages") state_pages_spec = next();
		else if (a == "--logic-hash") logic_hash_spec = next();
		else if (a == "--net-host" || a == "--net-join") {
			const std::string v = next();
			net_on = true;
			net_cfg.host = a == "--net-host";
			const size_t c = v.rfind(':');
			if (net_cfg.host) net_cfg.port = uint16_t(std::strtoul(v.c_str(), nullptr, 10));
			else if (c != std::string::npos) {
				net_cfg.peer_host = v.substr(0, c);
				net_cfg.peer_port = uint16_t(std::strtoul(v.c_str() + c + 1, nullptr, 10));
			}
			if (net_cfg.host ? net_cfg.port == 0 : (net_cfg.peer_host.empty() || net_cfg.peer_port == 0)) {
				std::fprintf(stderr, "rt-boot: %s %s: want %s\n", a.c_str(), v.c_str(), net_cfg.host ? "PORT" : "HOST:PORT");
				return 2;
			}
		}
		else if (a == "--net-broker") {
			net_on = true;
			net_broker = next();
		}
		else if (a == "--net-room") net_room = next();
		else if (a == "--net-force-relay") net_force_relay = true;
		else if (a == "--net-delay") net_cfg.delay = std::atoi(next().c_str());
		else if (a == "--net-rollback") {
			const std::string v = next();
			net_rollback = v == "auto" ? -1 : v == "off" ? 0 : std::atoi(v.c_str());
			net_rollback_set = true;
			if (net_rollback < -1 || net_rollback > rt::boot::rb::kMaxWindow) {
				std::fprintf(stderr, "rt-boot: --net-rollback: want 1-%d, auto or off\n", rt::boot::rb::kMaxWindow);
				return 2;
			}
		}
		else if (a == "--net-delay0") {
			const std::string v = next();
			if (v != "on" && v != "off") {
				std::fprintf(stderr, "rt-boot: --net-delay0: want on or off\n");
				return 2;
			}
			net_cfg.delay0 = v == "on";
		}
		else if (a == "--rollback-test") {
			const std::string v = next();
			rb_test_lag = std::strtoull(v.c_str(), nullptr, 0);
			rb_test_force = v.find(":force") != std::string::npos;
			rb_test_port = v.find(":p1") != std::string::npos ? 0 : 1;
			if (rb_test_lag < 1 || rb_test_lag > uint64_t(rt::boot::rb::kMaxWindow)) {
				std::fprintf(stderr, "rt-boot: --rollback-test: want 1-%d\n", rt::boot::rb::kMaxWindow);
				return 2;
			}
		}
		else if (a == "--net-sim") {
			const std::string v = next();
			if (!rt::boot::net::parse_sim(v, &net_cfg.sim)) {
				std::fprintf(stderr, "rt-boot: --net-sim %s: want delay=MS,jitter=MS,loss=PCT\n", v.c_str());
				return 2;
			}
		}
		else if (a == "--net-name") net_cfg.nickname = next();
		else if (a == "--net-rounds") {
			const std::string v = next();
			net_cfg.rounds = std::atoi(v.c_str());
			if (net_cfg.rounds < rt::boot::online::RoundRule::kMin || net_cfg.rounds > rt::boot::online::RoundRule::kMax) {
				std::fprintf(stderr, "rt-boot: --net-rounds %s: want 1-5\n", v.c_str());
				return 2;
			}
		}
		else if (a == "--net-hash-every") net_hash_every = std::max<uint64_t>(1, std::strtoull(next().c_str(), nullptr, 0));
		else if (a == "--net-hash-slices") net_hash_slices = uint32_t(std::max(1, std::atoi(next().c_str())));
		else if (a == "--net-desync") net_desync_stop = next() != "log";
		else if (a == "--net-ignore-profile") net_cfg.ignore_profile = true;
		else if (a == "--net-wait") net_wait_s = std::atof(next().c_str());
		else if (a == "--net-timeout") net_cfg.peer_timeout_s = std::atof(next().c_str());
		else {
			usage();
			return 2;
		}
	}
#if !RT_BOOT_GS_HW
	(void)gs_sync, (void)gs_repack, (void)gs_hash;
#endif
	if (gs_mode == "hw") gs_mode = kGsHwMode;  // the build's GPU backend
	// Our renderer presents by default; the pin (a development build with RT_GS_PIN_METAL=ON and the
	// reference emulator's GS sources) is the reference and the fallback (--render pin or auto).
	if (render_mode.empty()) render_mode = gs_mode == kGsHwMode ? kRenderDefault : "pin";
	if (render_mode == "native") {
		// What only the pin draws or applies: said once, then off.
		auto pin_only = [](const char* flag, const char* what) {
			std::fprintf(stderr, "rt-boot: %s: %s with --render native (the pin's; --render pin with a "
			                     "RT_GS_PIN_METAL=ON build)\n", flag, what);
		};
		if (native_stage_gpu) {
			pin_only("--native-stage-gpu", "not drawn; the stage's worker packets are used");
			native_stage_gpu = false;
		}
		if (hud_squeeze != 1.0) {
			pin_only("--hud-squeeze", "not applied");
			hud_squeeze = 1.0;
		}
		if (!gs_textures.empty()) pin_only("--gs-textures", "not loaded (rt_render takes --gs-asset-textures)");
		if (!gs_dump.empty()) pin_only("--gs-dump-textures", "nothing dumped");
		if (gs_hpo >= 0 || gs_round_sprite >= 0 || gs_native_scaling >= 0 || gs_filter >= 0 || !gs_align_sprite ||
		    gs_estimate_region >= 0 || gs_textures_sync)
			pin_only("--gs-hpo/--gs-round-sprite/--gs-native-scaling/--gs-filter/--gs-no-align-sprite/"
			         "--gs-estimate-region/--gs-textures-sync", "the pin's settings, not used");
		if (!gs_profile_path.empty()) pin_only("--gs-profile", "not written");
	}
	// --setup IMAGE builds the modules and exits; without --module, the data folder's (the
	// release's way to start), or the setup screen when it has none yet.
	const rt::boot::setup::Paths setup_paths = rt::boot::setup::paths(data_dir);
	if (!setup_iso.empty()) return rt::boot::setup::run_cli(setup_paths, setup_iso, setup_cc, setup_jobs);
	if (module.empty()) {
		const rt::boot::setup::Installed in = rt::boot::setup::installed(setup_paths);
		if (in.ok) {
			module = in.module;
			if (vu1_aot_path.empty()) vu1_aot_path = in.vu1;
			if (vu0_aot_path.empty()) vu0_aot_path = in.vu0;
			if (iso.empty()) iso = in.iso;
			if (card.empty() && !net_on && !lobby_mode) {
				std::error_code ec;
				std::filesystem::create_directories(setup_paths.card_dir, ec);
				card = setup_paths.card_dir;
			}
			std::printf("module %s (data folder %s)\n", module.c_str(), setup_paths.data_dir.c_str());
		} else if (window && gs_mode == kGsHwMode) {
			setup_screen = true;
			setup_why = in.why;
			if (in.rebuild) setup_auto = in.iso;
		} else {
			std::fprintf(stderr, "rt-boot: no game module yet: %s\n  build it once: rt-boot --setup <disc image>\n",
			             in.why.c_str());
			return 2;
		}
	}
	if (!setup_screen && elf.empty() && !iso.empty()) {
		std::string err, boot;
		if (!rt::boot::setup::read_boot_elf(iso, elf_bytes, boot, err)) {
			std::fprintf(stderr, "rt-boot: %s\n", err.c_str());
			return 2;
		}
		argv0 = boot;
	}
	if (!setup_screen && ((elf.empty() && elf_bytes.empty()) || module.empty())) {
		usage();
		return 2;
	}
	// --lobby is an online match (the lockstep session after the lobby) with the opposite
	// camera at hand (a player's side choice turns only his own view).
	rt::boot::lobby::OnlineIni lobby_ini;
	if (lobby_mode) {
#if RT_BOOT_RENDER
		if (!window || gs_mode != kGsHwMode || render_mode != "native" || net_on) {
			std::fprintf(stderr, "rt-boot: --lobby needs --window --gs %s --render native (and no --net-host/--net-join/"
			                     "--net-broker)\n", kGsHwMode);
			return 2;
		}
		net_on = true;
		net_view_left = true;
		std::string base;
		if (char* bp = SDL_GetBasePath()) {
			base = bp;
			SDL_free(bp);
		}
		if (lobby_ini_path.empty()) lobby_ini_path = base + "online.ini";
		if (lobby_font_dir.empty()) lobby_font_dir = base + "uifont";
		lobby_ini.load(lobby_ini_path);
		lobby_ini.set_path(lobby_ini_path);
		// rollback=off|auto|1-7 (online.ini; --net-rollback wins)
		if (!net_rollback_set) {
			const int rk = rt::boot::lobby::rollback_setting(lobby_ini.get("rollback", "auto"));  // Auto by default
			net_rollback = rk == 1 ? -1 : rk == 0 ? 0 : rk - 1;
		}
		// The window's mode from the settings unless the environment says (a script's FULLSCREEN).
		if (!std::getenv("RT_BOOT_FULLSCREEN")) {
#ifdef _WIN32
			_putenv_s("RT_BOOT_FULLSCREEN", lobby_ini.get_int("fullscreen", 1) ? "1" : "0");
#else
			setenv("RT_BOOT_FULLSCREEN", lobby_ini.get_int("fullscreen", 1) ? "1" : "0", 1);
#endif
		}
#else
		std::fprintf(stderr, "rt-boot: --lobby needs a build with --render native (rt_render) and SDL2\n");
		return 2;
#endif
	}
#if RT_BOOT_WINDOW
	// Single play with a window: full screen as the launcher's Display setting says (online.ini's
	// fullscreen= beside the program, or --lobby-ini), unless RT_BOOT_FULLSCREEN says; without that
	// setting, full screen when started from the launcher (its default), else a window.
	if (window && !lobby_mode && !std::getenv("RT_BOOT_FULLSCREEN")) {
		std::string ini_path = lobby_ini_path;
		if (ini_path.empty()) {
			if (char* bp = SDL_GetBasePath()) {
				ini_path = std::string(bp) + "online.ini";
				SDL_free(bp);
			}
		}
		rt::boot::lobby::OnlineIni sini;
		const bool have = !ini_path.empty() && sini.load(ini_path) && !sini.get("fullscreen").empty();
		const bool fs_on = have ? sini.get_int("fullscreen", 1) != 0 : from_launcher;
#ifdef _WIN32
		_putenv_s("RT_BOOT_FULLSCREEN", fs_on ? "1" : "0");
#else
		setenv("RT_BOOT_FULLSCREEN", fs_on ? "1" : "0", 1);
#endif
	}
#endif
	// --make-vs-snapshot: the lobby's boot to VS select alone (the autopilot as the room's P1 with
	// the default input delay, the other pad idle), with the online settings, unpaced; the snapshot's
	// file is written there and the program ends.
	const bool make_vs = !make_vs_path.empty();
	if (make_vs) {
		if (lobby_mode || net_on) {
			std::fprintf(stderr, "rt-boot: --make-vs-snapshot runs alone: no --lobby or --net-*\n");
			return 2;
		}
		net_on = true;         // the online settings below: no card, the pads read at the VBLANK
		net_view_left = true;  // the view object exists as with --lobby (never turned here)
		unpaced = true;
	}
	// Online (a session, the lobby, the VS-select file's maker) the render phase's model is on by
	// default (OPT1's 2,000,000:4,200,000 with OPT1b's render rand()): rollback needs it on both peers, and
	// a lockstep session with it is the same game; --render-model off gives the older profile.
	if (net_on && !render_model_set) {
		simskip.model = 2000000;
		simskip.model_end = 4200000;
		const char* rr = std::getenv("RT_DBG_RENDER_RNG");
		simskip.render_rng = !(rr && std::string(rr) == "0");
	}
	// ---- the simulation profile (sim_profile.h): what changes guest state ----
	if (net_on && fight_input_early) {
		// Its pending input step is host state, which the session's snapshots do not hold.
		std::fprintf(stderr, "rt-boot: --fight-input-early is offline only; ignored online\n");
		fight_input_early = false;
	}
	if (net_on) {
		if (net_cfg.delay < 1 || net_cfg.delay > 8) {
			std::fprintf(stderr, "rt-boot: --net-delay: want 1 to 8 frames\n");
			return 2;
		}
		if (!card.empty()) {
			std::fprintf(stderr, "rt-boot: --net: no memory card online (both sides must start from the same save "
			                     "block); --card %s ignored\n", card.c_str());
			card.clear();
		}
		if (input_poll == "read") {
			std::fprintf(stderr, "rt-boot: --net: --input-poll read is not deterministic; the pads are read at each VBLANK\n");
		}
		input_poll = "vblank";
	}
	rt::boot::SimProfile profile;
	{
		if (!elf_bytes.empty()) {
			// The ELF read from the image: the same hash as file_hash() of the extracted file.
			uint64_t eh = rt::boot::fnv1a64(elf_bytes.data(), elf_bytes.size());
			const uint64_t total = elf_bytes.size();
			eh = rt::boot::fnv1a64(&total, sizeof total, eh);
			char b[24];
			std::snprintf(b, sizeof b, "%016llx", (unsigned long long)(eh ? eh : 1));
			profile.set("elf", b);
		} else {
			profile.set_file("elf", elf);
		}
		profile.set_file("module", module);
		profile.set_file("vu1_aot", vu1_aot_path);
		profile.set_file("vu0_aot", vu0_aot_path);
		profile.set("vu0_direct", no_vu0_direct ? 0 : 1);
		profile.set("vu_tier", vu_tier.empty() ? (hash_vsyncs ? "a" : "c") : vu_tier);
		// The code compiled into rt-boot that changes guest state, by the version table of
		// rt_host/sim_version.h (ipu=d102 since the current IPU replaced the earlier one; sim.KEY=N for a component raised
		// since; nothing for a component at its baseline). A build with another table refuses to
		// match this one.
		rt::host::sim::profile_keys([&](const std::string& k, const std::string& v) { profile.set(k, v); });
		std::string gsp = gs_mode == "count" || gs_mode == "soft" ? gs_mode : (gs_sync ? "hw-sync" : "hw-thread");
		if (gs_repack && gsp != "count" && gsp != "soft") gsp += "-repack";
		profile.set("gs", gsp);
		profile.set("native_chars", native_chars);
		profile.set("native_stage", native_stage);
		profile.set("native_stage_gpu", native_stage_gpu ? 1 : 0);
		profile.set("native_vu1x", native_vu1x ? 1 : 0);
		profile.set("native_hud", native_hud ? 1 : 0);
		profile.set("audio", audio ? "on" : "off");
		profile.set("unlock_all", unlock_all ? 1 : 0);
		profile.set("combo_window", combo_window > 0 ? std::min(combo_window, 255) : 2);
		// Online VS rules (online_play.h VsRules: a random stage, 100 % health, no stage or
		// handicap step): every lobby match, on both peers (and the VS-select file's maker).
		if (lobby_mode || make_vs) profile.set("vs_rules", 1);
		if (turn_steps) profile.set("turn_steps", turn_steps);
		if (simskip.model) {  // (only when on: the id stays otherwise)
			profile.set("render_model", std::to_string(simskip.model) + ":" + std::to_string(simskip.model_end));
			if (simskip.render_rng) profile.set("render_rng", 1);  // The render phase's own rand() (sim_skip.h)
		}
		if (fight_input_early) profile.set("fight_input_early", 1);  // (only when on: the id stays otherwise)  // (checks) online: agreed per session
		std::error_code ec;
		profile.set("iso_bytes", iso.empty() ? 0 : (long long)std::filesystem::file_size(iso, ec));
		if (card.empty()) profile.set("card", "none");
		else {
			// The card folder's files (names and bytes): a card's save block feeds the RNG seed word
			// 0x44271c and the unlocks.
			uint64_t ch = 0xcbf29ce484222325ull;
			std::vector<std::filesystem::path> files;
			for (const auto& e : std::filesystem::recursive_directory_iterator(card, ec))
				if (e.is_regular_file()) files.push_back(e.path());
			std::sort(files.begin(), files.end());
			for (const auto& f : files) {
				const std::string rel = std::filesystem::relative(f, card, ec).generic_string();
				ch = rt::boot::fnv1a64(rel.data(), rel.size(), ch);
				const uint64_t fh = rt::boot::file_hash(f.string());
				ch = rt::boot::fnv1a64(&fh, sizeof fh, ch);
			}
			char b[40];
			std::snprintf(b, sizeof b, "folder-%016llx", (unsigned long long)ch);
			profile.set("card", b);
		}
	}
	// Rollback (a session's offer, or the sync test) needs the render phase's model (the re-run
	// frames skip their render phase in rounds: --sim-skip resim,fight) and the incremental ring.
	if (!net_on && !rb_test_lag) net_rollback = 0;  // (offline: no session)
	if (!rb_test_lag && !net_rollback_set && !simskip.model) net_rollback = 0;  // (--render-model off: lockstep)
	if ((net_rollback != 0 || rb_test_lag) && !simskip.model) {
		std::fprintf(stderr, "rt-boot: --net-rollback/--rollback-test need --render-model (both peers); %s\n",
		             rb_test_lag ? "the sync test cannot run" : "rollback off");
		if (rb_test_lag) return 2;
		net_rollback = 0;
	}
	if (rb_test_lag && (net_on || window || rbench.on())) {
		std::fprintf(stderr, "rt-boot: --rollback-test runs offline, headless, without --rollback-bench\n");
		return 2;
	}
	if (rbench.on() && net_rollback != 0) {
		std::fprintf(stderr, "rt-boot: --rollback-bench is offline only; --net-rollback off\n");
		net_rollback = 0;
	}
	const bool rb_possible = (net_on && net_rollback != 0) || rb_test_lag != 0;
	if (rb_possible) {
		simskip.draw = simskip.resim_only = simskip.fight_only = true;  // a re-run frame in a round skips drawing
		simskip_on = true;
	}
	// --make-vs-snapshot measures the rollback window too (FILE.window, rollback.h WindowFile): after
	// the file it plays on into a CPU round (cover_bot.h, one match) and rolls back there with
	// --rollback-bench's machinery (the incremental ring, two re-run frames every three frames, 600 frames),
	// unless --net-rollback off.
	const bool make_bench = make_vs && rb_possible;
	if (make_bench) {
		rbench.depth = 2;
		rbench.every = 3;
		rbench.incremental = true;
		rbench.from = rbench.to = ~uint64_t(0) - 64;  // set when the round is reached
	}
	const uint64_t build_id = std::filesystem::exists(argv[0]) ? rt::boot::file_hash(argv[0]) : 0;
	std::printf("profile id 0x%016llx build 0x%016llx %s\n", (unsigned long long)profile.id(), (unsigned long long)build_id,
	            rt::host::sim::label().c_str());
	if (print_profile) {
		std::fputs(profile.text().c_str(), stdout);
		return 0;
	}
	net_cfg.profile_text = profile.text();
	net_cfg.profile_id = profile.id();
	net_cfg.build_id = build_id;
	// The VS-select snapshot file (vs_snap.h), read before the first match's handshake: offered as
	// the "select" start point when its identity fits this build and profile.
	rt::boot::vssnap::Header vs_hdr{};
	std::vector<uint8_t> vs_body;
	bool vs_ok = false;
	if (lobby_mode && vs_snap_path != "none") {
		std::string dir;
#if RT_BOOT_WINDOW
		if (char* bp = SDL_GetBasePath()) {
			dir = bp;
			SDL_free(bp);
		}
#endif
		if (dir.empty()) {
			std::error_code ec;
			dir = std::filesystem::absolute(argv[0], ec).parent_path().string();
		}
		if (vs_snap_path.empty()) vs_snap_path = rt::boot::vssnap::default_path(dir);
		std::string why;
		const auto t0 = std::chrono::steady_clock::now();
		vs_ok = rt::boot::vssnap::read(vs_snap_path, build_id, profile.id(), &vs_hdr, &vs_body, &why);
		std::printf("vs-snapshot %s: %s", vs_snap_path.c_str(), vs_ok ? "ok" : why.c_str());
		if (vs_ok)
			std::printf(" start point %llu hash 0x%016llx bytes %zu (%.1f ms)", (unsigned long long)vs_hdr.frame,
			            (unsigned long long)vs_hdr.state_hash, vs_body.size(),
			            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1e3);
		std::printf("\n");
		std::fflush(stdout);
		if (!vs_ok) vs_body.clear();
		// The window measured with the file (make-vs-snapshot): offered from the first match on. Read
		// whether or not the snapshot itself is there or usable (the window file names its build, profile and
		// machine), since the first match may start at VS select by the direct way.
		{
			rt::boot::rb::WindowFile wf;
			std::string wwhy;
			if (rt::boot::rb::read_window_file(vs_snap_path + ".window", build_id, profile.id(), rt::os::machine_id(), &wf,
			                                   &wwhy)) {
				rb_bench = wf.window;
				rb_file = wf;
				std::printf("rollback window file: window %d (live %.2f ms, load %.2f, re-run frame %.2f)\n", wf.window,
				            wf.live_ms, wf.load_ms, wf.rerun_ms);
			} else std::printf("rollback window file %s.window: %s\n", vs_snap_path.c_str(), wwhy.c_str());
			std::fflush(stdout);
		}
	}
	// Else the window the last match on this machine measured (online.ini rollback_measured, written at each
	// session's end: the window, then the build, the profile and the machine it is for).
	if (lobby_mode && rb_bench < 0) {
		const std::string v = lobby_ini.get("rollback_measured");
		char want[160];
		std::snprintf(want, sizeof want, "%016llx %016llx %s", (unsigned long long)build_id,
		              (unsigned long long)profile.id(), rt::os::machine_id().c_str());
		const size_t sp = v.find(' ');
		if (sp != std::string::npos && sp > 0 && v.substr(sp + 1) == want) {
			rb_bench = std::clamp(std::atoi(v.c_str()), 0, rt::boot::rb::kMaxWindow);
			std::printf("rollback window %d: the last match's measurement (online.ini)\n", rb_bench);
			std::fflush(stdout);
		}
	}
	if (render_mode != "pin" && render_mode != "native" && render_mode != "auto") {
		std::fprintf(stderr, "rt-boot: --render: want pin, native or auto\n");
		return 2;
	}
#if RT_BOOT_RENDER
	if (render_mode != "pin" && gs_mode != kGsHwMode) {
		std::fprintf(stderr, "rt-boot: --render %s needs --gs %s (rt_render is the GS thread's consumer)\n",
		             render_mode.c_str(), kGsHwMode);
		return 2;
	}
#if !RT_GS_HW_PIN
	if (render_mode != "native" && gs_mode == kGsHwMode) {
		std::fprintf(stderr, "rt-boot: --render %s needs the reference GS build, which this build is not "
		                     "(runtime/limbs/gs-pin/README.md)\n", render_mode.c_str());
		return 2;
	}
#endif
#else
	if (render_mode != "pin") {
		std::fprintf(stderr, "rt-boot: --render %s needs rt_render's Metal backend and --gs metal at build time\n",
		             render_mode.c_str());
		return 2;
	}
#endif
#if !RT_BOOT_METAL
	(void)gs_sync, (void)gs_repack, (void)gs_hash;  // --gs metal variants: parsed, unused here
#endif

	// --pace display: a paced window on --gs metal (or d3d11) presenting on the display's refresh.
	// --pace display is the default for a paced window on the GPU GS presenting on the refresh
	// (the shortest way to the display: runtime/host/README.md "rt-boot latency"). A display
	// whose refresh is not a whole multiple of about 60 Hz falls back to locked once the window is open.
	if (pace_mode.empty() && window && gs_mode == kGsHwMode && !gs_offscreen && !unpaced && gs_vsync != 0 &&
	    render_mode != "auto")
		pace_mode = "display";
	// --render auto presents in two layers (the pin's under rt_render's): no single frame record.
	if (pace_mode == "display" && render_mode == "auto") {
		std::fprintf(stderr, "rt-boot: --pace display needs --render pin or native\n");
		return 2;
	}
	bool pace_display = pace_mode == "display";
	if (pace_display && (gs_mode != kGsHwMode || gs_offscreen || unpaced)) {
		std::fprintf(stderr, "rt-boot: --pace display needs a paced --window with --gs metal or d3d11\n");
		return 2;
	}
	if (!pace_mode.empty() && pace_mode != "display" && pace_mode != "locked" && pace_mode != "host" &&
	    pace_mode != "audio") {
		std::fprintf(stderr, "rt-boot: --pace: display, locked, host or audio\n");
		return 2;
	}
	const bool latency_on = probe_mask != 0 || !latency_log_path.empty() || !latency_frames_path.empty();
	rt::gs::SoftGs soft;
	rt::gif::GsSink* limb = gs_mode == "soft" ? static_cast<rt::gif::GsSink*>(&soft) : nullptr;
#if RT_BOOT_GS_HW
	std::unique_ptr<rt::gs::PinGsHw> metal;  // the pin's GS on the GPU (Metal or D3D11)
	if (gs_mode == kGsHwMode) {
		window = !gs_offscreen;
		metal = std::make_unique<rt::gs::PinGsHw>();
		limb = metal.get();
	}
#endif
#if RT_BOOT_RENDER
	// --render native|auto (render_tap.h): rt_render on the pin's ring.
	std::unique_ptr<rt::boot::RenderTap> rtap;
	if (metal && render_mode != "pin") {
		rtap = std::make_unique<rt::boot::RenderTap>();
		rtap->auto_mode = render_mode == "auto";
		// The default list holds the fight (rt_render holds the paced 60 at 5.625 there);
		// nofight leaves it to the pin as R6 did.
		if (render_scenes.empty() || render_scenes == "all")
			render_scenes = std::string(rt::boot::kRenderAutoScenes) + "," + rt::boot::kRenderFightScenes;
		else if (render_scenes == "nofight") render_scenes = rt::boot::kRenderAutoScenes;
		if (rtap->auto_mode && !rt::boot::RenderTap::parse_scenes(render_scenes, &rtap->scenes)) {
			std::fprintf(stderr, "rt-boot: --render-scenes: want hex keys separated by commas\n");
			return 2;
		}
		if (rtap->auto_mode) rtap->ren.set_presenting(false);
		rtap->pin = metal.get();
		metal->set_tap(rtap.get());
	}
	// Opens rt_render on this (the main) thread: `layer` a CAMetalLayer (nullptr offscreen); with
	// `overlay` a parent layer to stack its own over; the target scale from --gs-scale (or the
	// drawable with --gs-scale auto).
	auto open_render = [&](void* layer, bool overlay, uint32_t dw, uint32_t dh) -> bool {
		if (!rtap) return true;
		rt::render::Options ro;
		ro.scale_x = ro.scale_y = float(gs_scale);
		if (gs_scale_auto && dw && dh) rt::render::auto_scale(dw, dh, &ro.scale_x, &ro.scale_y, !gs_scale_exact);
		ro.overlay = overlay;
		ro.vsync = gs_vsync >= 0 ? gs_vsync != 0 : (window && !unpaced);
		// The replacement pack by asset, sampled per asset rectangle (no composing into pages).
		ro.asset_dir = gs_asset_textures;
		ro.asset_workers = gs_asset_workers;
		// The 2D images are prefetched from the start (AssetPack::prefetch_2d), so a draw rarely
		// finds one being decoded: a short wait covers that in single play; an online match (the
		// lobby, --net-*) never waits (a late picture is drawn native for a few frames instead).
		ro.asset_wait_ms = gs_asset_wait_ms >= 0 ? gs_asset_wait_ms : (lobby_mode || net_on) ? 0.0 : 20.0;
		ro.asset_prefetch_mb = gs_asset_prefetch_mb;
		ro.hud_font = hud_font;  // The HUD glyphs' source (--hud-font, --hud-font-dir)
		ro.hud_font_dir = hud_font_dir;
		ro.exact_scaled = render_exact;  // --render-exact
		std::string err;
		if (!rtap->ren.open(ro, layer, &err)) {
			std::fprintf(stderr, "rt-boot: --render %s: %s\n", render_mode.c_str(), err.c_str());
			return false;
		}
		if (dw && dh) rtap->ren.set_output(dw, dh, ro.scale_x, ro.scale_y);
		std::printf("render %s scale %.6f x %.6f output %ux%u\n", render_mode.c_str(), double(ro.scale_x),
		            double(ro.scale_y), dw, dh);
		return true;
	};
#endif
#if RT_BOOT_GS_HW
	auto hw_options = [&] {
		rt::gs::HwOptions hw;
		hw.threaded = !gs_sync;
		hw.hash_input = gs_hash;
		hw.upscale = float(gs_scale);
		hw.display_fbp = gs_display_fbp;
		hw.display_fbp_from = gs_display_fbp_from;
		hw.textures_dir = gs_textures;
		hw.textures_sync = gs_textures_sync;
		hw.textures_sync_ms = gs_textures_sync_ms;
		hw.asset_textures_dir = gs_asset_textures;
		hw.asset_sync = gs_asset_sync;
		hw.asset_workers = gs_asset_workers;
		hw.asset_wait_ms = gs_asset_wait_ms >= 0 ? gs_asset_wait_ms : 100.0;
		hw.dump_dir = gs_dump;
		hw.serial = gs_serial;
		hw.half_pixel_offset = gs_hpo;
		hw.round_sprite = gs_round_sprite;
		hw.native_scaling = gs_native_scaling;
		hw.texture_filtering = gs_filter;
		hw.align_sprite = gs_align_sprite;
		hw.estimate_region = gs_estimate_region;
		hw.native_chars = native_chars == 1;  // The fighters drawn on the GS thread
		hw.native_stage = native_stage == 1;  // The VU1 meshes' packets made off the guest thread
		hw.native_stage_gpu = native_stage == 1 && native_stage_gpu;  // 0x0280's meshes drawn
		hw.native_hud = native_hud;           // The HUD drawn on the GS thread
		hw.hud_font = hud_font;
		hw.hud_font_dir = hud_font_dir;
		hw.hud_squeeze = float(hud_squeeze);
		hw.vsync = gs_vsync >= 0 ? gs_vsync != 0 : (window && !unpaced);
		hw.present_log = present_log_path;
		hw.profile_path = gs_profile_path;
		hw.frame_timing = latency_on || pace_display || !present_log_path.empty();
		if (gs_drawables >= 2 && gs_drawables <= 3) hw.max_drawables = uint32_t(gs_drawables);
		if (gs_lead >= 1) hw.max_vsyncs_ahead = uint32_t(gs_lead);
		if (render_mode == "native") {
			// The pin takes nothing (rt_render is the ring's only consumer and presents in the
			// window: the present hooks follow its drawables); its texture packs are not loaded.
			hw.pin_off = true;
			hw.present_hooks = !gs_offscreen;
			hw.textures_dir.clear();
			hw.asset_textures_dir.clear();
			hw.dump_dir.clear();
		}
		return hw;
	};
	if (metal && gs_offscreen) {
		// No window: a surfaceless device (the tests' mode); frames are read back as with one.
		// --gs-scale auto takes the window it would have had: 448 * --scale lines.
		if (gs_scale_auto) gs_scale = rt::gs::PinGsHw::output_scale(uint32_t(448 * window_scale));
#if RT_BOOT_RENDER
		if (!open_render(nullptr, false, 0, 0)) return 2;
#endif
		if (!metal->open(nullptr, 640, 448, rt::gs::PinGsMetal::default_shader_source(), hw_options())) {
			std::fprintf(stderr, "rt-boot: --gs %s: %s\n", kGsHwMode, metal->error().c_str());
			return 2;
		}
	}
#endif
	if ((gs_mode == "metal" || gs_mode == "d3d11") && !limb) {
		std::fprintf(stderr, "rt-boot: --gs %s needs RT_GS_PIN_METAL=ON (macOS) or RT_GS_PIN_D3D11=ON (Windows) and SDL2 "
		                     "at build time\n", gs_mode.c_str());
		return 2;
	}
	// --gs-census (gs_census.h): next to the limb, after --tex-log.
	std::unique_ptr<rt::boot::GsCensus> census;
	if (!gs_census_path.empty()) census = std::make_unique<rt::boot::GsCensus>(limb);
	rt::gif::GsSink* const limb_in = census ? static_cast<rt::gif::GsSink*>(census.get()) : limb;
	std::unique_ptr<TexLog> texlog;
	if (!tex_log_path.empty()) {
		texlog = std::make_unique<TexLog>(limb_in);
		texlog->from = tex_log_from;
	}
	rt::boot::GsLog gslog(texlog ? static_cast<rt::gif::GsSink*>(texlog.get()) : limb_in);
	FlipSink flips(&gslog);
	flips.hashing = hash_vsyncs != 0;
	if (hash_vsyncs && (!vsyncs || vsyncs > hash_vsyncs)) vsyncs = hash_vsyncs;
#if RT_BOOT_WINDOW
	std::unique_ptr<Window> win;
	if (window) {
		if (seconds == 30) seconds = 1e9;  // run until the window closes
		win = std::make_unique<Window>();
		win->ui_mode = lobby_mode || setup_screen;
		win->input.log = !input_log_path.empty();
		if (input_chord_ms < 0) {
			const char* e = std::getenv("RT_BOOT_INPUT_CHORD_MS");
			const long v = e && *e ? std::strtol(e, nullptr, 10) : -1;
			input_chord_ms = v >= 0 && v <= 50 ? v : long(rt::boot::pcin::kChordDefaultMs);
		}
		win->input.chord_ms = uint32_t(input_chord_ms);
#if RT_BOOT_GS_HW
		if (metal) {
			if (!win->open_metal(window_scale, gs_scale_auto) || !win->native()) {
				std::fprintf(stderr, "rt-boot: --gs %s: %s\n", kGsHwMode, SDL_GetError());
				return 2;
			}
			uint32_t sw = uint32_t(640 * window_scale), sh = uint32_t(448 * window_scale);
			if (gs_scale_auto) {
				// The drawable in device pixels, and the scale that renders 448 lines at its height.
				int dw = 0, dh = 0;
				win->drawable_size(&dw, &dh);
				if (dw > 0 && dh > 0) {
					sw = uint32_t(dw);
					sh = uint32_t(dh);
				}
				gs_scale = rt::gs::PinGsHw::output_scale(sh);
				std::printf("gs-%s output %ux%u scale %.6f (auto) at open\n", kGsHwMode, sw, sh, gs_scale);
			}
#if RT_BOOT_RENDER
			// --render native: the pin draws offscreen and rt_render presents in the view's layer;
			// --render auto: the pin presents in the view and rt_render on a layer over it.
			const bool pin_shows = !rtap || rtap->auto_mode;
			if (rtap && !rtap->auto_mode && !open_render(win->render_layer(), false, sw, sh)) return 2;
#else
			const bool pin_shows = true;
#endif
			if (!metal->open(pin_shows ? win->native() : nullptr, sw, sh,
			                 rt::gs::PinGsMetal::default_shader_source(), hw_options())) {
				std::fprintf(stderr, "rt-boot: --gs %s: %s\n", kGsHwMode, metal->error().c_str());
				return 2;
			}
#if RT_BOOT_RENDER
			if (rtap && rtap->auto_mode && !open_render(win->render_layer(), true, sw, sh)) return 2;
#endif
		} else
#endif
		if (!win->open(window_scale)) {
			std::fprintf(stderr, "rt-boot: --window: %s\n", SDL_GetError());
			return 2;
		}
		if (const char* vp = std::getenv("RT_BOOT_VPAD")) win->vpad_open(vp);
	}
	// The setup screen (local_setup.h) in the window, before anything of the game: the disc
	// image is picked, the modules are built in process, then rt-boot starts again with the same
	// arguments (and finds them in the data folder).
	if (setup_screen) {
#if RT_BOOT_RENDER
		if (!win || !rtap) {
			std::fprintf(stderr, "rt-boot: the setup screen needs --window --gs %s --render native (or rt-boot --setup IMAGE)\n",
			             kGsHwMode);
			return 2;
		}
		std::string fdir = lobby_font_dir;
		if (fdir.empty()) {
			if (char* bp = SDL_GetBasePath()) {
				fdir = std::string(bp) + "uifont";
				SDL_free(bp);
			}
		}
		rt::boot::lobby::UiFont sfont;
		std::string ferr;
		bool font_ok = sfont.load(fdir + "/uifont.txt", &ferr);
		if (font_ok) {
			const std::string fpng = fdir + "/uifont.png";
			metal->call([t = rtap.get(), fpng, &font_ok, &ferr] { font_ok = t->ren.set_ui_font(fpng, &ferr); });
			metal->sync();
		}
		if (!font_ok) {
			std::fprintf(stderr, "rt-boot: setup: %s (the uifont folder beside the program)\n  or build without a window: "
			                     "rt-boot --setup <disc image>\n", ferr.c_str());
			return 2;
		}
		win->open_pad();
		if (SDL_IsTextInputActive()) SDL_StopTextInput();
		SDL_SetWindowTitle(win->win, "TTT-Native — setup");
		rt::boot::setup::Screen scr(setup_paths, setup_why, setup_auto);
		int last_dw = 0, last_dh = 0;
		// (checks) --lobby-script "F:key,..." by the screen's frame (ok up down back refresh shot,
		// text=PATH as a dropped file); --lobby-shots DIR: a PNG of each screen.
		std::vector<std::pair<uint64_t, std::string>> script;
		{
			std::stringstream ss(lobby_script);
			std::string item;
			while (std::getline(ss, item, ',')) {
				const size_t c = item.find(':');
				if (c != std::string::npos) script.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
			}
		}
		int shots = 0;
		auto setup_shot = [&](const char* name) {
			if (lobby_shots.empty()) return;
			int sw = 0, sh = 0;
			win->drawable_size(&sw, &sh);
			rt::render::Frame f;
			bool ok = false;
			metal->call([t = rtap.get(), &f, &ok, sw, sh] { ok = t->ren.read_screen(uint32_t(sw), uint32_t(sh), false, &f); });
			metal->sync();
			std::error_code ec;
			std::filesystem::create_directories(lobby_shots, ec);
			const std::string path = lobby_shots + "/setup-" + std::to_string(++shots) + "-" + name + ".png";
			rt::gs::Frame g;
			g.width = f.width;
			g.height = f.height;
			g.rgba = std::move(f.rgba);
			std::printf("setup shot %s %s\n", path.c_str(), ok && write_png(path, g) ? "written" : "FAILED");
			std::fflush(stdout);
		};
		int last_state = -1;
		uint64_t shot_at = 0;
		for (uint64_t frame = 0;; ++frame) {
			const double tf = rt::net::steady_now();
			win->buttons();
			win->input.drop_taps();
			if (win->quit) return 0;  // (Screen's destructor cancels a build and waits for it)
			rt::boot::lobby::UiInput in = take_ui_input(*win, false);
			std::string dropped = win->dropped;
			win->dropped.clear();
			for (const auto& [f, key] : script) {
				if (f != frame) continue;
				if (key == "up") in.up = true;
				else if (key == "down") in.down = true;
				else if (key == "ok") in.ok = true;
				else if (key == "back") in.back = true;
				else if (key == "refresh") in.refresh = true;
				else if (key == "shot") in.shot = true;
				else if (key.rfind("text=", 0) == 0) dropped = key.substr(5);
			}
			if (win->paste) {
				win->paste = false;
				if (char* t = SDL_GetClipboardText()) {
					dropped = t;
					SDL_free(t);
				}
				// "Copy as path" quotes it; trim spaces, quotes and line ends.
				while (!dropped.empty() && std::strchr(" \t\r\n\"'", dropped.back())) dropped.pop_back();
				while (!dropped.empty() && std::strchr(" \t\r\n\"'", dropped.front())) dropped.erase(dropped.begin());
			}
			const double now = rt::net::steady_now();
			const rt::boot::setup::Screen::Result r = scr.step(in, dropped, now);
			if (r == rt::boot::setup::Screen::Result::Quit) return 0;
			if (r == rt::boot::setup::Screen::Result::Done) {
				SDL_HideWindow(win->win);  // (Windows waits for the new process: no stale window meanwhile)
				SDL_PumpEvents();
				rt::boot::setup::restart_self(argc, argv);
				return 1;
			}
			int dw = 0, dh = 0;
			win->drawable_size(&dw, &dh);
			if (dw > 0 && dh > 0 && (dw != last_dw || dh != last_dh)) {
				last_dw = dw;
				last_dh = dh;
				float sx = 0, sy = 0;
				if (gs_scale_auto) rt::render::auto_scale(uint32_t(dw), uint32_t(dh), &sx, &sy, !gs_scale_exact);
				metal->call([t = rtap.get(), dw, dh, sx, sy] { t->ren.set_output(uint32_t(dw), uint32_t(dh), sx, sy); });
			}
			rt::boot::lobby::Canvas c(&sfont, float(dw), float(dh));
			scr.draw(c, now);
			std::shared_ptr<const rt::render::UiList> list = c.take();
			metal->call([t = rtap.get(), list] {
				t->ren.set_ui(list);
				t->ren.present_ui(false);
			});
			metal->sync();
			if (scr.state() != last_state) {
				last_state = scr.state();
				shot_at = frame + 20;
			}
			static const char* const kSetupName[4] = {"pick", "building", "failed", "done"};
			if (frame == shot_at || in.shot) setup_shot(kSetupName[scr.state() & 3]);
			const double spent = rt::net::steady_now() - tf;
			if (spent < 1.0 / 60) std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / 60 - spent));
		}
#else
		std::fprintf(stderr, "rt-boot: no game module yet (this build has no setup screen): rt-boot --setup <disc image>\n");
		return 2;
#endif
	}
#else
	if (window) {
		std::fprintf(stderr, "rt-boot: --window needs SDL2 at build time (brew install sdl2, then re-run cmake)\n");
		return 2;
	}
#endif
	// The SPU2 limb, driven by the RSPU2DRV HLE (attached below), rendered once a VBLANK: the
	// NTSC field rate 59.94 Hz gives 48000 * 1001 / 60000 frames per VBLANK.
	rt::spu2::Spu2 spu2;
	rt::rspu2::Driver* spup = nullptr;
	WavOut wav;
	if (!wav_path.empty() && !wav.open(wav_path)) {
		std::fprintf(stderr, "rt-boot: cannot write %s\n", wav_path.c_str());
		return 2;
	}
	uint64_t audio_frames = 0;
	// The device gets silence while an online match boots behind the cover (the autopilot); the
	// SPU2 limb runs as ever (the simulation is unchanged), and --wav still gets its output.
	bool audio_out_muted = false;
	std::vector<int16_t> abuf;
	FILE* tvf = nullptr;
	if (!trace_voices_path.empty()) {
		tvf = std::fopen(trace_voices_path.c_str(), "w");
		if (!tvf) {
			std::fprintf(stderr, "rt-boot: cannot write %s\n", trace_voices_path.c_str());
			return 2;
		}
		std::fprintf(tvf, "vblank\tvoice\tstatus\tssa\tvol_l\tvol_r\tenvx\n");
	}
	// --bgm-host (bgm_host.h): the host's BGM player, created once the disc image is open (below); the
	// device's mix (the guest's ring plus that music) with a live device or --wav-device.
	std::unique_ptr<rt::boot::BgmHost> bgm;
	std::unique_ptr<rt::boot::AudioMix> amix;
	WavOut wav_dev;
	if (!wav_dev_path.empty() && !wav_dev.open(wav_dev_path)) {
		std::fprintf(stderr, "rt-boot: cannot write %s\n", wav_dev_path.c_str());
		return 2;
	}
	// The session's state, filled in once it exists (below): on in an online session (auto), and the frames
	// whose sound state is final (the confirmed ones; without rollback every frame).
	std::function<bool()> bgm_enabled = [] { return false; };
	std::function<uint64_t(uint64_t)> bgm_final = [](uint64_t vb) { return vb + 1; };
	std::map<uint64_t, rt::boot::BgmState> bgm_pending;  // the frames not confirmed yet, by VBLANK
	uint64_t bgm_epoch_seen = ~uint64_t(0), bgm_guest_f0 = 0;
	bool bgm_epoch_own = false, bgm_stream_own = false, bgm_voices_own = false;
	std::vector<int16_t> rbuf, hbuf;  // the guest's mix without the followed BGM; the host's music (headless)
	// RT_DBG_AUDIO_LOG=FILE (measurement): a line a VBLANK: the device queue, the ring's dry runs, the host
	// player's position against the guest's.
	std::FILE* const audio_log = [] {
		const char* p = std::getenv("RT_DBG_AUDIO_LOG");
		std::FILE* f = p && *p ? std::fopen(p, "w") : nullptr;
		if (f)
			std::fprintf(f, "# vblank wall_s queued ring_underruns ring_dry_frames pads host_epoch host_pos guest_pos "
			                "drift_ms host_underruns out\n");
		return f;
	}();
	const auto audio_t0 = std::chrono::steady_clock::now();
#if RT_BOOT_WINDOW
	SDL_AudioDeviceID adev = 0;
#endif
	uint64_t audio_dropped = 0, audio_padded = 0, audio_stretched = 0;
	// out: false in a rollback's re-run frame: the limb renders (its state goes on), nothing is heard
	auto audio_vblank = [&](uint64_t vb, bool out) {
		if (!audio || !spup) return;
		spup->audio_tick();
		if (trace_sound) {
			static size_t ops_seen = 0;
			static std::string last_state;
			const auto& ops = spup->bytecode();
			if (ops_seen > ops.size()) ops_seen = 0;
			for (; ops_seen < ops.size(); ++ops_seen)
				std::printf("sound vblank %llu op %c 0x%02x 0x%02x\n", (unsigned long long)vb, ops[ops_seen].op,
				            ops[ops_seen].b1, ops[ops_seen].b2);
			char st[160];
			std::snprintf(st, sizeof st, "movie_stream %d movie_audio %d bgm_track %d bgm_type %d",
			              spup->stream_active() ? 1 : 0, spup->movie_audio() ? 1 : 0, spup->bgm_track(),
			              spup->bgm_type());
			if (last_state != st) {
				std::printf("sound vblank %llu %s queued_frames %zu\n", (unsigned long long)vb, st, spu2.stream_queued());
				last_state = st;
			}
			// Core 1's key-ons since the last VBLANK (the sound effects and voices), and how many
			// of them restarted a voice that was still sounding.
			static std::array<uint32_t, rt::spu2::kVoices> kon_seen{};
			static uint64_t restarts_seen = 0;
			const auto& kon = spu2.stats().key_ons_by_voice[1];
			std::string ks;
			for (uint32_t v = 0; v < rt::spu2::kVoices; ++v)
				for (; kon_seen[v] < kon[v]; ++kon_seen[v]) ks += " " + std::to_string(v);
			if (!ks.empty()) {
				std::printf("sound vblank %llu keyon core1%s restarts %llu\n", (unsigned long long)vb, ks.c_str(),
				            (unsigned long long)(spu2.stats().restarts - restarts_seen));
				restarts_seen = spu2.stats().restarts;
			}
		}
		if (tvf)
			for (uint32_t v = 0; v < rt::spu2::kVoices; ++v) {
				const uint8_t ks = spu2.key_status(1, v);
				if (!ks) continue;
				const auto& vc = spu2.voice(1, v);
				std::fprintf(tvf, "%llu\t%u\t%u\t0x%x\t%d\t%d\t%d\n", (unsigned long long)vb, v, ks, vc.ssa, vc.vol_l,
				             vc.vol_r, vc.env.value);
			}
		// --bgm-host: this VBLANK's BGM state (read only), kept until its frame is confirmed; the host's player
		// follows the confirmed ones in order. Which part of the guest's mix the device leaves out (the
		// stream, voices 22/23) follows the guest's own timeline: a track the host plays is never heard twice.
		if (bgm) {
			rt::boot::BgmState bs;
			bs.vb = vb;
			bs.v = spup->bgm_view();
			if (bs.v.epoch != bgm_epoch_seen) {  // (a track starts: the host plays it if it is on now)
				bgm_epoch_seen = bs.v.epoch;
				bgm_epoch_own = bgm_enabled();
				bgm_guest_f0 = spu2.stats().stream_frames;
			}
			bs.own = bgm_epoch_own && (bs.v.type == 1 || bs.v.type == 2);
			for (uint32_t k = 0; k < 2; ++k) {
				const rt::spu2::Voice& gv = spu2.voice(0, 22 + k);
				bs.voice[k] = {gv.ssa, gv.pitch, gv.env.r1, gv.env.r2, gv.vol_l, gv.vol_r};
			}
			if (bs.v.movie) {
				bgm_stream_own = false;
			} else if (bs.v.active) {
				bgm_stream_own = bs.own && bs.v.type == 1;
				bgm_voices_own = bs.own && bs.v.type == 2;
			}
			// (frames after this one are of a timeline left behind: a rollback's re-run puts them again, a
			// snapshot load never)
			bgm_pending.erase(bgm_pending.upper_bound(vb), bgm_pending.end());
			bgm_pending[vb] = bs;
			const uint64_t fin = bgm_final(vb);
			while (!bgm_pending.empty() && bgm_pending.begin()->first < fin) {
				bgm->follow(bgm_pending.begin()->second, static_cast<const rt::spu2::Spu2&>(spu2).ram());
				bgm_pending.erase(bgm_pending.begin());
			}
		}
		const uint64_t due = vb * rt::spu2::kRate * 1001u / 60000u;
		if (due <= audio_frames) return;
		const size_t n = size_t(due - audio_frames);
		if (simskip.skip_audio(vb)) {  // --sim-skip audio (measurement): the limb is not rendered
			audio_frames = due;
			return;
		}
		abuf.resize(2 * n);
		const auto ar0 = std::chrono::steady_clock::now();
		if (bgm) {
			rbuf.resize(2 * n);
			rt::spu2::Spu2::Split sp;
			sp.rest = rbuf.data();
			sp.stream = bgm_stream_own;
			sp.voices0 = bgm_voices_own ? rt::rspu2::kBgmVoices : 0u;
			spu2.render(abuf.data(), n, &sp);
		} else {
			spu2.render(abuf.data(), n);
		}
		audio_render_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - ar0).count();
		audio_frames = due;
		if (audio_log) {
			const rt::boot::AudioMix::Stats ms = amix ? amix->stats() : rt::boot::AudioMix::Stats{};
			const uint64_t hpos = bgm ? bgm->position() : 0, gpos = spu2.stats().stream_frames - bgm_guest_f0;
			const uint64_t hep = bgm ? bgm->epoch() : 0;
			std::fprintf(audio_log, "%llu %.4f %zu %llu %llu %llu %llu %llu %llu %.1f %llu %d\n", (unsigned long long)vb,
			             std::chrono::duration<double>(std::chrono::steady_clock::now() - audio_t0).count(),
			             amix ? amix->queued() : size_t(0), (unsigned long long)ms.underruns,
			             (unsigned long long)ms.underrun_frames, (unsigned long long)ms.pads, (unsigned long long)hep,
			             (unsigned long long)hpos, (unsigned long long)gpos,
			             hep ? (double(hpos) - double(gpos)) / 44.1 : 0.0,
			             (unsigned long long)(bgm ? bgm->stats().underruns : 0), out ? 1 : 0);
		}
		if (!out) return;
		wav.write(abuf.data(), n);
		std::vector<int16_t>& d = bgm ? rbuf : abuf;  // what the device gets from the guest
		if (audio_out_muted) std::fill(d.begin(), d.end(), int16_t(0));
		if (!amix) {
			// --wav-device without a live device or a clock: the host's music mixed in step with the guest.
			if (!wav_dev_path.empty()) {
				if (bgm) {
					hbuf.resize(2 * n);
					while (bgm->pump()) {
					}
					bgm->render(hbuf.data(), n);
					if (!audio_out_muted)
						for (size_t i = 0; i < 2 * n; ++i)
							d[i] = int16_t(std::clamp<int32_t>(int32_t(d[i]) + int32_t(hbuf[i]), -0x8000, 0x7FFF));
				}
				wav_dev.write(d.data(), n);
			}
			return;
		}
		// Keep at most a second queued: when the guest runs slower than real time the device runs dry (the
		// ring fades out, then in again); faster, the surplus is dropped.
		const uint32_t queued = uint32_t(amix->queued());
		// The locked pacer (pacer.h) follows the queue's lead only by a fraction of a percent,
		// and a window presenting on the display's refresh cannot run faster than the display:
		// a queue that ran dry (a load, a slow stretch, a wait for the peer) is topped up with silence
		// (faded at both ends) instead of being refilled over a minute at the pacer's rate: to the lead
		// (rt-boot's 4 VBLANKs); with the host's BGM to half of it (only effects and voices wait there, and
		// the stretch below brings the rest back within seconds).
		const uint32_t lead = 4u * rt::spu2::kRate * 1001u / 60000u;
		const bool host_music = bgm && (bgm_stream_own || bgm_voices_own);  // (the music is not in d)
		if (pace_mode != "audio" && pace_mode != "host" && queued < lead / 4u) {
			const uint32_t to = host_music ? lead / 2u : lead;
			amix->pad(to - queued);
			audio_padded += to - queued;
		}
		// --pace display runs the guest at the display's rate (60 Hz: 0.1 % over NTSC): the chunk is stretched
		// or squeezed while the queue is off its lead. Without the host's BGM by one sample frame while more
		// than a VBLANK off (an inaudible 0.1 % at most, music included). With it the device's part is effects
		// and voices only and the lead comes back faster, by up to 8 frames a VBLANK (1 %) once 400 frames
		// off: a stall's lost lead is rebuilt in seconds instead of half a minute, so short stalls no longer
		// add up to a padded gap.
		const uint32_t off = queued > lead ? queued - lead : lead - queued;
		// (Headless --realtime with --wav-device runs at the device's rate too: the same correction.)
		const uint32_t band = host_music ? 400u : 800u;
		if ((pace_display || (realtime && !window)) && n > 16 && off > band) {
			const size_t k = host_music ? std::min<size_t>(8, 1 + (off - band) / 200u) : 1;
			const size_t m = queued > lead ? n - k : n + k;
			std::vector<int16_t> st(2 * m);
			for (size_t i = 0; i < m; ++i) {
				const double x = double(i) * double(n - 1) / double(m - 1);
				const size_t j = std::min(size_t(x), n - 2);
				const double f = x - double(j);
				for (size_t c = 0; c < 2; ++c)
					st[2 * i + c] = int16_t(std::lround(d[2 * j + c] * (1.0 - f) + d[2 * (j + 1) + c] * f));
			}
			d.swap(st);
			++audio_stretched;
		}
		if (queued < rt::spu2::kRate) amix->push(d.data(), d.size() / 2);
		else audio_dropped += n;
	};
	// The device's side (bgm_host.h AudioMix): SDL pulls it from its callback, or headless with --wav-device
	// and --realtime a clock thread does (48 kHz, 1024 frames at a time, as a device would).
	struct DevCtx {
		rt::boot::AudioMix* mix = nullptr;
		WavOut* wav = nullptr;
		void pull(int16_t* out, size_t frames) {
			mix->pull(out, frames);
			if (wav) wav->write(out, frames);
		}
	} devctx;
	std::atomic<bool> vdev_quit{false};
	std::thread vdev;
	struct DevStop {  // (declared after amix and bgm: the device and the clock stop before they go)
		std::function<void()> f;
		~DevStop() {
			if (f) f();
		}
	} dev_stop;
#if RT_BOOT_WINDOW
	if (win && audio && !make_vs) {  // --make-vs-snapshot is silent
		amix = std::make_unique<rt::boot::AudioMix>();
		devctx.mix = amix.get();
		devctx.wav = wav_dev_path.empty() ? nullptr : &wav_dev;
		SDL_AudioSpec want{}, have{};
		want.freq = int(rt::spu2::kRate);
		want.format = AUDIO_S16SYS;
		want.channels = 2;
		want.samples = 1024;
		want.callback = [](void* u, Uint8* stream, int len) {
			static_cast<DevCtx*>(u)->pull(reinterpret_cast<int16_t*>(stream), size_t(len) / 4u);
		};
		want.userdata = &devctx;
		// (no allowed changes: SDL converts to the device's own format and rate behind the callback)
		if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) adev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
		if (adev) {
			SDL_PauseAudioDevice(adev, 0);
		} else {
			std::fprintf(stderr, "rt-boot: no audio device: %s\n", SDL_GetError());
			amix.reset();
		}
	}
#endif
	if (!amix && audio && !window && realtime && !wav_dev_path.empty()) {
		amix = std::make_unique<rt::boot::AudioMix>();
		devctx.mix = amix.get();
		devctx.wav = &wav_dev;
		vdev = std::thread([&] {
			std::vector<int16_t> b(2 * 1024);
			auto t = std::chrono::steady_clock::now();
			const auto period = std::chrono::nanoseconds(1024ull * 1000000000ull / rt::spu2::kRate);
			while (!vdev_quit.load(std::memory_order_relaxed)) {
				t += period;
				std::this_thread::sleep_until(t);
				devctx.pull(b.data(), 1024);
			}
		});
	}
	dev_stop.f = [&] {
#if RT_BOOT_WINDOW
		static bool closed = false;  // (adev keeps its number: the report names the clock it paced by)
		if (adev && !closed) SDL_CloseAudioDevice(adev);
		closed = true;
#endif
		vdev_quit = true;
		if (vdev.joinable()) vdev.join();
	};
	rt::host::HostConfig cfg;
	cfg.gs_sink = &flips;
#if RT_BOOT_GS_HW
	if (metal && !gs_repack) {
		// The GIF's packets go to the pin's own parser; decoding stays on only for what reads
		// decoded writes (the --hash-vsyncs write hash, --tex-log).
		metal->set_raw(true);
		cfg.gs_raw_sink = metal.get();
		cfg.gs_decode = hash_vsyncs != 0 || texlog != nullptr || census != nullptr;
	}
#endif
	// --asset-log: the transfers' provenance (asset_track.h), between the GIF's raw output and the GS.
	// --gs-asset-textures: the same, each upload from a file told to the GS thread (PinGsHw::asset_note).
	std::unique_ptr<rt::boot::AssetTracker> asset;
	FILE* asset_log = nullptr;
	if (!asset_log_path.empty() || !gs_asset_textures.empty()) {
		if (!cfg.gs_raw_sink) {
			std::fprintf(stderr, "rt-boot: --asset-log and --gs-asset-textures need --gs %s (raw GIF packets)\n", kGsHwMode);
			return 2;
		}
		if (!asset_log_path.empty()) {
			asset_log = std::fopen(asset_log_path.c_str(), "w");
			if (!asset_log) {
				std::fprintf(stderr, "rt-boot: --asset-log %s: cannot write\n", asset_log_path.c_str());
				return 2;
			}
		}
		asset = std::make_unique<rt::boot::AssetTracker>(cfg.gs_raw_sink);
		asset->set_log(asset_log);
		cfg.gs_raw_sink = asset.get();
		cfg.on_gif_dma = [a = asset.get()](uint32_t addr, uint32_t qwc) { a->on_gif_dma(addr, qwc); };
#if RT_BOOT_GS_HW
		bool tap_assets = false;
#if RT_BOOT_RENDER
		tap_assets = rtap != nullptr;  // rt_render's replacements (and its asset counts)
#endif
		if (metal && (metal->asset_enabled() || tap_assets)) {
			// TTT's packets: the index's offset is the upload's GIF packet, 0x60 bytes before its data.
			// Run-time images (no file holds them: the boot logos) by their content key, as file
			// kRuntimeFile (asset_track.h).
			asset->set_key_runtime(true);
			asset->on_upload = [m = metal.get()](const rt::boot::AssetUpload& u) {
				if (u.dir != 0) return;
				if (!u.runtime && (!u.verified || u.file < 0 || u.file_off < 0x60)) return;
				rt::gs::AssetNote n;
				n.dbp = u.dbp;
				n.dbw = u.dbw;
				n.dpsm = u.dpsm;
				n.dsax = u.dsax;
				n.dsay = u.dsay;
				n.w = u.w;
				n.h = u.h;
				n.file = u.runtime ? rt::boot::kRuntimeFile : u.file;
				n.offset = u.runtime ? u.runtime_key : u.file_off - 0x60;
				m->asset_note(n);
			};
		}
#endif
	}
	if (vu_tier.empty()) vu_tier = hash_vsyncs ? "a" : "c";
	cfg.vu_tier = vu_tier == "a" ? rt::vu::Tier::A : rt::vu::Tier::C;
	cfg.track_ram = rbench.incremental || rb_possible;  // Main RAM in tracked memory for the incremental ring
	cfg.argv = {argv0};
	for (const std::string* d : {&vu1_dump_dir, &vu0_dump_dir}) {
		std::error_code ec;  // the dump folders are made here (the host writes into them)
		if (!d->empty()) std::filesystem::create_directories(*d, ec);
	}
	cfg.vu1_dump_dir = vu1_dump_dir;
	if (!vu1_aot_path.empty()) {
		void* dl = rt::os::dl_open(vu1_aot_path);
		const auto* tab = dl ? static_cast<const RcVu1Entry*>(rt::os::dl_sym(dl, "rc_vu1_table")) : nullptr;
		const auto* cnt = dl ? static_cast<const uint32_t*>(rt::os::dl_sym(dl, "rc_vu1_table_count")) : nullptr;
		const auto* abi = dl ? static_cast<const uint32_t*>(rt::os::dl_sym(dl, "rc_vu1_abi")) : nullptr;
		if (!tab || !cnt || !abi || *abi != RC_VU1_ABI) {
			std::fprintf(stderr, "rt-boot: --vu1-aot %s: not a VU1 module (%s)\n", vu1_aot_path.c_str(), dl ? "symbols" : rt::os::dl_error().c_str());
			return 2;
		}
		cfg.vu1_aot = tab;
		cfg.vu1_aot_count = *cnt;
		std::printf("vu1-aot: %u entries\n", *cnt);
	}
	cfg.vu0_dump_dir = vu0_dump_dir;
	cfg.vu0_direct = !no_vu0_direct;
	if (!vu0_aot_path.empty()) {
		void* dl = rt::os::dl_open(vu0_aot_path);
		const auto* tab = dl ? static_cast<const RcVu1Entry*>(rt::os::dl_sym(dl, "rc_vu0_table")) : nullptr;
		const auto* cnt = dl ? static_cast<const uint32_t*>(rt::os::dl_sym(dl, "rc_vu0_table_count")) : nullptr;
		const auto* abi = dl ? static_cast<const uint32_t*>(rt::os::dl_sym(dl, "rc_vu0_abi")) : nullptr;
		if (!tab || !cnt || !abi || *abi != RC_VU1_ABI) {
			std::fprintf(stderr, "rt-boot: --vu0-aot %s: not a VU0 module (%s)\n", vu0_aot_path.c_str(), dl ? "symbols" : rt::os::dl_error().c_str());
			return 2;
		}
		cfg.vu0_aot = tab;
		cfg.vu0_aot_count = *cnt;
		std::printf("vu0-aot: %u entries\n", *cnt);
	}
	cfg.max_dispatches = max_dispatches ? max_dispatches : ~uint64_t(0);
	cfg.miss_policy = miss_stop ? rt::host::MissPolicy::Stop : rt::host::MissPolicy::EndThread;
	rt::host::Host* hp = nullptr;
	const auto t0 = std::chrono::steady_clock::now();
	uint64_t last_vblank = 0, polls = 0, frames_written = 0;
	double frame_read_s = 0;
#if RT_BOOT_WINDOW
	// --window pacing (pacer.h): the audio device's queue when live audio plays, else the host
	// clock. Lead kept in the audio queue: 4 VBLANKs of samples (about 67 ms).
	rt::boot::HostPacer pacer;
	rt::boot::AudioLockedPacer locked;
	if (net_on) {  // online: a late VBLANK restarts the timeline (2 ms, as the display pacer)
		pacer.set_max_behind(0.002);
		locked.set_max_behind(0.002);
	}
	double display_hz = 60.0;  // the window's display (SDL: whole Hz), the display pacer's start
	if (win) {
		SDL_DisplayMode dm;
		if (SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(win->win), &dm) == 0 && dm.refresh_rate > 0) {
			display_hz = dm.refresh_rate;
			std::printf("display %dx%d %d Hz\n", dm.w, dm.h, dm.refresh_rate);
		}
	}
	// The display pacer runs the VBLANKs at a whole number of refreshes; a display at another
	// rate (75, 144, 165 Hz) cannot show 59.94 VBLANK/s evenly, so the locked clock paces instead
	// (an exclusive mode, RT_BOOT_FULLSCREEN=2, picks a rate that locks where the display has one).
	[[maybe_unused]] int pace_refreshes = 1;  // refreshes per VBLANK under display pacing
	if (pace_display && win) {
		double rv = 0, rp = 0;
		const bool clock_ok = rt::boot::display_clock_start() && rt::boot::display_clock_now(&rv, &rp);
		const double period = clock_ok ? rp : 1.0 / display_hz;
		if (!rt::boot::DisplayPacer::lockable(period)) {
			std::printf("pacing display %.3f Hz is not a whole multiple of 59.94 Hz: the locked clock paces "
			            "(set the display to 60 or 120 Hz, or RT_BOOT_FULLSCREEN=2)\n", 1.0 / period);
			pace_display = false;
			pace_mode = "locked";
		} else {
			pace_refreshes = rt::boot::DisplayPacer::refreshes_per_vblank(period);
			std::printf("pacing display %.3f Hz, %d refresh(es) per VBLANK (clock %s)\n", 1.0 / period, pace_refreshes,
			            clock_ok ? "refresh" : "presents");
		}
	}
	// The offset adapts on the frames' presented times, which are refresh times only with display sync.
	rt::boot::DisplayPacer dpacer(pace_phase_ms * 1e-3, display_hz, pace_adapt && gs_vsync != 0);
#if RT_BOOT_D3D11 && RT_BOOT_RENDER
	// The period from the frames' display times once measured (the compositor
	// said 60.000 Hz for a 59.952 Hz exclusive mode: frames queued, about 100 ms); at 2+ refreshes
	// per VBLANK no back-off or held VBLANK (pacer.h: 114 lost VBLANKs in 36 s at 120 Hz) and each
	// frame presented with that sync interval so it stays its refreshes when its work crosses a
	// latch (RT_BOOT_SYNC_INTERVAL=N overrides, 0 = the newest frame at the next refresh).
	// A late run leaves one frame out of the display (take_drop) instead of holding a VBLANK. The
	// renderer's calls go through the GS thread (PinGsHw::call), in stream order.
	dpacer.set_trust_presents(true);
	dpacer.set_drop_frames(true);
	if (pace_display && rtap && metal) {
		int si = pace_refreshes > 1 ? pace_refreshes : 0;
		if (const char* e = std::getenv("RT_BOOT_SYNC_INTERVAL")) si = std::atoi(e);
		if (si > 0) {
			rt::boot::RenderTap* t = rtap.get();
			metal->call([t, si] { t->ren.set_sync_interval(si); });
			std::printf("pacing display sync interval %d\n", si);
		}
	}
#endif
	const bool display_clock = pace_display && rt::boot::display_clock_start();
	std::vector<double> pace_log;
	rt::boot::RateMeter meter;
	const uint64_t audio_lead = 4u * rt::spu2::kRate * 1001u / 60000u;
	uint64_t paced_waits = 0, last_flips = 0, queue_waits = 0;
	double queue_wait_s = 0;
	double paced_sleep_s = 0;
	auto wall_now = [&]() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
#else
	(void)unpaced;
	(void)window_scale;
#endif
	// ---- state dumps, the watchdog and the input record/replay ----
	if (stall_vblanks < 0) stall_vblanks = window ? 180 : 0;
	if (watchdog_s < 0) watchdog_s = window ? 10 : 0;
	install_dump_signals();
	rt::os::install_crash_report(dump_dir, "rt-boot");
	if (!crash_test_kind.empty() && !rt::os::crash_test(crash_test_kind)) {
		std::fprintf(stderr, "rt-boot: --crash-test: unknown kind %s\n", crash_test_kind.c_str());
		return 2;
	}
	rt::rspu2::Driver* spu_dump = nullptr;  // the RSPU2DRV HLE (set below), for the dump
	uint16_t pad_now = 0;                   // the pad-1 buttons last handed to rt_pad
	int dumps = 0;
	auto write_dump = [&](const char* why) {
		rt::host::Host& h = *hp;
		std::string d;
		char b[320];
		std::snprintf(b, sizeof b, "dump reason %s wall_s %.2f pid %d pad1 0x%04x audio %s gs %s\n", why,
		              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), rt::os::process_id(),
		              pad_now, audio ? "on" : "off", gs_mode.c_str());
		d += b;
		d += h.state_dump();
		if (spu_dump) {
			const auto& ss = spu_dump->stats();
			std::snprintf(b, sizeof b,
			              "dump rspu2 inited %d chunks %llu read_errors %llu unknown %llu stream starts %llu feeds %llu "
			              "refused %llu errors %llu keyons %llu keyoffs %llu bgm_starts %llu bgm_unplayed %llu\n",
			              spu_dump->initialised() ? 1 : 0, (unsigned long long)ss.chunks,
			              (unsigned long long)ss.read_errors, (unsigned long long)ss.unknown,
			              (unsigned long long)ss.stream_starts, (unsigned long long)ss.stream_feeds,
			              (unsigned long long)ss.stream_refused, (unsigned long long)ss.stream_errors,
			              (unsigned long long)ss.voice_keyons, (unsigned long long)ss.voice_keyoffs,
			              (unsigned long long)ss.bgm_starts, (unsigned long long)ss.bgm_unplayed);
			d += b;
		}
		d += "dump end\n";
		std::fputs(d.c_str(), stderr);
		std::fflush(stderr);
		std::snprintf(b, sizeof b, "%s/rt-boot-dump-%d-%d.txt", dump_dir.c_str(), rt::os::process_id(), ++dumps);
		if (std::FILE* f = std::fopen(b, "w")) {
			std::fputs(d.c_str(), f);
			std::fclose(f);
			std::fprintf(stderr, "rt-boot: state dump written to %s\n", b);
		} else {
			std::fprintf(stderr, "rt-boot: cannot write %s\n", b);
		}
	};
	// Watchdog: the guest thread stamps every checkpoint; a stall of watchdog_s seconds (the host
	// stuck inside guest code, no checkpoint) is noted from this thread with the numbers it can
	// read safely, and a full dump is requested for when checkpoints come back.
	std::atomic<int64_t> wd_stamp{0};
	std::atomic<uint64_t> wd_vblank{0};
	std::atomic<bool> wd_quit{false};
	auto mono_ns = []() {
		return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                   std::chrono::steady_clock::now().time_since_epoch()).count());
	};
	wd_stamp.store(mono_ns());
	std::thread watchdog;
	if (watchdog_s > 0)
		watchdog = std::thread([&]() {
			bool noted = false;
			while (!wd_quit.load()) {
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
				const double idle = double(mono_ns() - wd_stamp.load()) * 1e-9;
				if (idle < watchdog_s) {
					noted = false;
					continue;
				}
				if (noted) continue;
				noted = true;
				char b[256];
				std::snprintf(b, sizeof b,
				              "rt-boot: watchdog: no checkpoint for %.1f s (vblank %llu); the guest thread is inside "
				              "guest or host code; a full dump follows if it comes back\n",
				              idle, (unsigned long long)wd_vblank.load());
				std::fputs(b, stderr);
				char name[256];
				std::snprintf(name, sizeof name, "%s/rt-boot-watchdog-%d.txt", dump_dir.c_str(), rt::os::process_id());
				if (std::FILE* f = std::fopen(name, "a")) {
					std::fputs(b, f);
					std::fclose(f);
				}
				g_dump_request.store(2);
			}
		});
	struct WatchdogJoin {
		std::thread& t;
		std::atomic<bool>& q;
		~WatchdogJoin() {
			q.store(true);
			if (t.joinable()) t.join();
		}
	} wd_join{watchdog, wd_quit};
	InputTrack replay;
	if (!replay_path.empty() && !replay.load(replay_path)) {
		std::fprintf(stderr, "rt-boot: --replay: cannot read %s\n", replay_path.c_str());
		return 2;
	}
	// A recording plays out as it was recorded only under its own simulation profile.
	if (!replay_path.empty() && replay.profile && replay.profile != profile.id())
		std::fprintf(stderr, "rt-boot: --replay: %s was recorded with simulation profile 0x%016llx, this run's is "
		                     "0x%016llx: the game may go another way (--print-profile shows the keys)\n",
		             replay_path.c_str(), (unsigned long long)replay.profile, (unsigned long long)profile.id());
	std::FILE* record = nullptr;
	if (!record_path.empty()) {
		record = std::fopen(record_path.c_str(), "w");
		if (!record) {
			std::fprintf(stderr, "rt-boot: --record: cannot write %s\n", record_path.c_str());
			return 2;
		}
		std::fprintf(record, "rt-boot-input 2\n# VBLANK P1 P2 (hex, 1 = pressed); audio %s gs %s profile 0x%016llx%s %s\n",
		             audio ? "on" : "off", gs_mode.c_str(), (unsigned long long)profile.id(),
		             net_on ? (net_cfg.host ? " net host" : " net join") : "", rt::host::sim::label().c_str());
	}
	std::FILE* input_log = nullptr;
	if (!input_log_path.empty()) {
		input_log = std::fopen(input_log_path.c_str(), "w");
		if (!input_log) {
			std::fprintf(stderr, "rt-boot: --input-log: cannot write %s\n", input_log_path.c_str());
			return 2;
		}
		std::fprintf(input_log, "rt-boot-input-log 1\n# e MS STATE: pad 1's devices changed (SDL ms); r|v VBLANK MS GOT NOW: "
		                        "a game read (r) or a VBLANK poll without one (v)\n");
#if RT_BOOT_WINDOW
		if (win) std::fprintf(input_log, "# chord_ms %u\n", unsigned(win->input.chord_ms));
#endif
		std::fflush(input_log);
	}
	uint16_t recorded = 0, recorded2 = 0;
	uint16_t pad2_now = 0;  // the pad-2 buttons last handed to rt_pad (--replay format 2, --net)
	auto record_line = [&](uint64_t vb) {
		if (!record || (pad_now == recorded && pad2_now == recorded2)) return;
		std::fprintf(record, "%llu %04x %04x\n", (unsigned long long)vb, pad_now, pad2_now);
		std::fflush(record);
		recorded = pad_now;
		recorded2 = pad2_now;
	};
	auto set_pad2 = [&](uint64_t vb, uint16_t buttons) {
		if (buttons == pad2_now) return;
		pad2_now = buttons;
		rt::pad::HostInput in;
		in.buttons = buttons;
		hp->pad().SetInput(1, in);
		record_line(vb);
	};
	// --net: the session (started before the run), this VBLANK's local input, the wait to take out of
	// the pacers' timelines, the window title's part.
	std::unique_ptr<rt::boot::net::Session> net;
	// O3 phase B (--lobby): the match started from the lobby: the autopilot to VS select, the masks,
	// the checks' bot (online_play.h), the overlay (lobby.h) and the leave prompt.
	rt::boot::lobby::UiFont ui_font;
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
	// Single play: Esc opens the pause menu (pause_menu below), drawn with the lobby's UI font; without
	// the font (a development build's folder) Esc quits as before.
	if (win && rtap && metal && !lobby_mode && !net_on && !make_vs && !setup_screen) {
		std::string fdir = lobby_font_dir;
		if (fdir.empty()) {
			if (char* bp = SDL_GetBasePath()) {
				fdir = std::string(bp) + "uifont";
				SDL_free(bp);
			}
		}
		std::string ferr;
		bool ok = !fdir.empty() && ui_font.load(fdir + "/uifont.txt", &ferr);
		if (ok) {
			const std::string fpng = fdir + "/uifont.png";
			metal->call([t = rtap.get(), fpng, &ok, &ferr] { ok = t->ren.set_ui_font(fpng, &ferr); });
			metal->sync();
		}
		win->menu_ok = ok;
		if (!ok) std::fprintf(stderr, "rt-boot: no pause menu (Esc quits): %s\n", ferr.c_str());
	}
#endif
	struct OnlineMatch {
		rt::boot::online::Autopilot ap;
		rt::boot::online::TestBot bot;
		rt::boot::online::CpuPicker picker;  // --online-cpu's picks
		rt::boot::online::GuestView g;
		bool cpu_on = false;
		bool bot_on = false, wants_left = true, host = false, prompt = false, leave = false, bot_leave = false;
		int prompt_sel = 0, port = 0;
		std::string me, peer, room, broker;
		double t0 = 0;
		uint64_t fight_seen = 0, prompt_at = 0, select_at = 0;
		int selects = 0, rounds = 0;
		bool shot_cover = false, shot_fight = false, shot_prompt = false, in_fight = false, in_select = false;
		bool pause_asked = false;  // This side asked the session to pause (the leave prompt)
		// The direct way to VS select (direct_select.h): the VBLANKs before this one run alone (no input,
		// no exchange, unpaced); 0: none. The autopilot starts there (it sees VS select at once).
		uint64_t direct_until = 0;
		rt::boot::online::DirectSelect direct;
		bool direct_hidden = false;  // the run's pictures are not presented
		bool prerun(uint64_t vb) const { return vb < direct_until; }
		void read(rt::host::Host& h) {
			const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
			g.scene = uint16_t(sc);
			g.sub = uint16_t(sc >> 16);
			g.cursor = uint8_t(h.read32(rt::boot::online::kMenuCursor & ~3u) >> (8 * (rt::boot::online::kMenuCursor & 3u)));
			g.scroll = uint16_t(h.read32(rt::boot::online::kMenuScroll & ~3u) >> (8 * (rt::boot::online::kMenuScroll & 3u)));
			g.mode = uint8_t(h.read32(rt::boot::online::kSessionMode & ~3u) >> (8 * (rt::boot::online::kSessionMode & 3u)));
			for (uint32_t s = 0; s < 2; ++s) {
				g.sel_state[s] = h.read32(rt::boot::online::kSelectState + s * rt::boot::online::kSelectStride);
				g.sel_picks[s] = uint16_t(h.read32((rt::boot::online::kSelectPicks + 2 * s) & ~3u) >> (16 * (s & 1u)));
			}
		}
		// This side's buttons as sent (after the view's swap).
		uint16_t local(uint64_t vb, uint16_t b) {
			if (prerun(vb)) return 0;
			const uint16_t a = ap.step(vb, g);
			if (!ap.done()) return host ? a : 0;
			if (cpu_on) b = picker.step(vb, g, port);  // The pad is the picker's; the fights the AI's
			if (bot_on) b = uint16_t(b | bot.step(vb, g, port, &bot_leave));
			if (prompt) b = 0;
			return rt::boot::online::mask(b, g);
		}
	};
	std::unique_ptr<OnlineMatch> om;
	std::unique_ptr<rt::boot::lobby::Lobby> lobby_obj;  // --lobby: lives for the whole run
	// The room between matches, inside the VBLANK hook (set once the lobby and the session's
	// set-up exist): 0 the run stops (quit, the original game, the window closed), 1 go on with this
	// VBLANK's exchange (the same opponent, the game as it is), 2 this VBLANK has no exchange (a
	// snapshot is loaded at the next VBLANK's start).
	std::function<int(rt::host::Host&, uint64_t, bool, int)> room_pause;
	int lobby_exit = 0;  // the program's exit code with --lobby (20 original game, 21 back to the room)
	uint16_t net_local = 0;
	bool cpu_noted = false;  // The "online cpu" line, once per match flow
	bool rounds_noted = false;  // The "online rounds" line, once per select and match flow
	// The round wins (s16) of each side's first fighter (0x875e40, 0x8816e0: +0x5a; 0x370a38 and 0x370cd0
	// compare them with the rounds to win u16 0x5f2470), for the "round wins" note.
	uint32_t round_wins[2] = {0, 0};
	auto note_round_wins = [&](rt::host::Host& h, uint64_t vb) {
		constexpr uint32_t kWinsP1 = 0x00875e9au, kWinsP2 = 0x0088173au;
		if (uint16_t(h.read32(rt::boot::online::kSceneWord)) != 4) return;
		auto half = [&](uint32_t a) { return (h.read32(a & ~3u) >> (8 * (a & 3u))) & 0xffffu; };
		const uint32_t w0 = half(kWinsP1), w1 = half(kWinsP2), to = half(rt::boot::online::RoundRule::kWins);
		if (w0 == round_wins[0] && w1 == round_wins[1]) return;
		round_wins[0] = w0;
		round_wins[1] = w1;
		if (w0 + w1 == 0 || w0 > 5 || w1 > 5) return;
		std::printf("round wins vblank %llu: P1 %u P2 %u (to win %u)%s\n", (unsigned long long)vb, w0, w1, to,
		            w0 >= to || w1 >= to ? ": the match is won" : "");
		std::fflush(stdout);
	};
	std::unique_ptr<rt::boot::ViewFlip> vflip;  // --view-flip, --net-view left
	bool net_swap_pad = false;  // --net-view left, the P2 side (set after the handshake)
	[[maybe_unused]] double net_shift_s = 0, net_hold_s = 0;
	[[maybe_unused]] std::string net_title;
	rt::boot::net::Result net_end = rt::boot::net::Result::Ok;
	bool net_desync_noted = false;
	// The session's end line (at the end of the run, and at each pause between matches).
	auto print_net_end = [&]() {
		if (!net) return;
		const rt::boot::net::Stats ns = net->stats();
		uint64_t dv = 0, dm = 0, dt = 0;
		const bool ds = net->desync(&dv, &dm, &dt);
		std::printf("net end %s frames %llu delay %d base %llu stalls %llu stall_ms %.1f stall_max_ms %.1f rtt_ms %.1f min %.1f "
		            "max %.1f sent %llu received %llu resent %llu sim_dropped %llu bad %llu hashes_compared %llu sync_sleep_ms %.1f "
		            "holds %llu desync %s",
		            rt::boot::net::result_name(net_end), (unsigned long long)ns.frames, net->delay(),
		            (unsigned long long)net->base(), (unsigned long long)ns.stalls, ns.stall_s * 1e3, ns.stall_max_s * 1e3,
		            ns.rtt_ms, ns.rtt_min_ms, ns.rtt_max_ms, (unsigned long long)ns.sent, (unsigned long long)ns.received,
		            (unsigned long long)ns.resent, (unsigned long long)ns.sim_dropped, (unsigned long long)ns.bad,
		            (unsigned long long)ns.hashes_compared, ns.sync_sleep_s * 1e3, (unsigned long long)ns.holds,
		            ds ? "yes" : "none");
		if (ds) std::printf(" at %llu", (unsigned long long)dv);
		std::printf("\n");
		std::fflush(stdout);
	};
	// ---- --latency-* (latency.h) ----
	rt::boot::LatencyTracker lat;
	lat.game_vb = latency_game_vb;
	std::FILE* lat_log = nullptr;
	if (!latency_log_path.empty()) {
		lat_log = std::fopen(latency_log_path.c_str(), "w");
		if (!lat_log) {
			std::fprintf(stderr, "rt-boot: --latency-log: cannot write %s\n", latency_log_path.c_str());
			return 2;
		}
	}
	auto steady_s = [] {
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	};
	// The probe: pressed from a fire time (a paced window: a random point of the VBLANK it is due
	// in, as a key would come), held 6 VBLANKs from the poll that saw it.
	double probe_fire = 0;
	uint64_t probe_seen_vb = 0, probe_n = 0, probe_next = probe_at;
	uint32_t probe_rng = 0x2545F491u;
	bool probe_down = false, probe_seen = false;
	// --frame-hashes / --latency-ref: VBLANK -> hash.
	std::map<uint64_t, uint64_t> fh_ref;
	std::FILE* fh_out = nullptr;
	// "prev": against this run's previous VBLANK (a still scene: the first frame that changes).
	const bool fh_prev = latency_ref_path == "prev";
	uint64_t fh_last = 0;
	if (fh_prev) {
		if (!probe_mask) {
			std::fprintf(stderr, "rt-boot: --latency-ref prev needs --latency-probe\n");
			return 2;
		}
		fh_from = probe_at > 0 ? probe_at - 1 : 0;
		lat.detect = true;
	} else if (!latency_ref_path.empty()) {
		std::FILE* f = std::fopen(latency_ref_path.c_str(), "r");
		if (!f) {
			std::fprintf(stderr, "rt-boot: --latency-ref: cannot read %s\n", latency_ref_path.c_str());
			return 2;
		}
		unsigned long long v = 0, hv = 0;
		while (std::fscanf(f, "%llu %llx", &v, &hv) == 2) fh_ref[v] = hv;
		std::fclose(f);
		if (!fh_ref.empty()) {  // the reference's VBLANKs are the ones compared
			fh_from = fh_ref.begin()->first;
			fh_to = fh_ref.rbegin()->first;
		}
		lat.detect = true;
	}
	if (!frame_hash_path.empty()) {
		fh_out = std::fopen(frame_hash_path.c_str(), "w");
		if (!fh_out) {
			std::fprintf(stderr, "rt-boot: --frame-hashes: cannot write %s\n", frame_hash_path.c_str());
			return 2;
		}
	}
	const bool hashing_frames = fh_out || !fh_ref.empty() || fh_prev;
	std::map<uint64_t, uint64_t> vsync_vb;  // the GS limb's vsync() number -> VBLANK
	std::vector<double> presented_times;     // --present-log: each presenting VBLANK's display time (0: never shown)
	std::vector<double> present_lat;         // ... and its vsync() -> display time (ms), shown frames
	std::FILE* lat_frames = nullptr;  // --latency-frames: every VBLANK's record
	if (!latency_frames_path.empty()) {
		lat_frames = std::fopen(latency_frames_path.c_str(), "w");
		if (!lat_frames) {
			std::fprintf(stderr, "rt-boot: --latency-frames: cannot write %s\n", latency_frames_path.c_str());
			return 2;
		}
		std::fprintf(lat_frames, "# vblank submit gs_begin drawable_begin drawable_end gs_end gpu_done presented "
		                         "(ms after submit; -1: did not happen)\n");
	}
	auto lat_flush = [&](uint64_t vb) {
		for (const std::string& l : lat.take_lines(vb)) {
			std::printf("%s\n", l.c_str());
			if (lat_log) std::fprintf(lat_log, "%s\n", l.c_str());
		}
		std::fflush(stdout);
		if (lat_log) std::fflush(lat_log);
	};
	// ---- pad 1's input: the keyboard, --press, --replay, --latency-probe ----
	// What reaches pad 1 (recorded with its VBLANK); t_key: the key event's own time when the
	// keyboard changed it (0: unknown). Polled at each VBLANK and, with --input-poll read, again
	// right before each scePadRead of port 0 (the buffer is then rewritten: Pad::Refresh).
	bool poll_read = false;  // --input-poll read (set below, once the override slot is bound)
	[[maybe_unused]] uint16_t input_log_last = 0;  // --input-log: the last read's state written (window builds)
	uint16_t in_scripted = 0;  // this VBLANK's --press and --replay buttons
	bool in_replaying = false;
	bool rb_test_pads = false;  // O5c --rollback-test: pad 1 is applied by the test's path, not set_pad
	auto probe_tick = [&](uint64_t vb) {  // a probe press due at this VBLANK fires within it
		if (!probe_mask || probe_down || probe_n >= probe_count || vb < probe_next) return;
		probe_down = true;
		probe_seen = false;
		++probe_n;
		probe_next += probe_every;
		double jit = 0;
		if (window && !unpaced) {
			probe_rng = probe_rng * 1664525u + 1013904223u;
			jit = double(probe_rng >> 8) / 16777216.0 * (1001.0 / 60000.0);
		}
		probe_fire = steady_s() + jit;
	};
	auto probe_now = [&](uint64_t vb) -> uint16_t {  // held 6 VBLANKs from the poll that saw it
		if (!probe_down) return 0;
		if (!probe_seen && steady_s() >= probe_fire) {
			probe_seen = true;
			probe_seen_vb = vb;
		}
		if (probe_seen && vb >= probe_seen_vb + 6) probe_down = false;
		return probe_down && probe_seen ? probe_mask : 0;
	};
	auto set_pad = [&](uint64_t vb, uint16_t buttons, double t_key, uint16_t probe_bits) -> bool {
		if (net_on) {  // --net: the session hands both pads their inputs (net_apply)
			// --net-view left on the turned side: the pad in game space (left/right swapped while
			// the view is turned) before it enters the exchange. Up/down stay: they are jump and
			// crouch, whichever side the camera looks from.
			if (net_swap_pad && vflip && vflip->active_now()) {
				const uint16_t lr = buttons & 0x00a0u;
				buttons = uint16_t((buttons & ~0x00a0u) | ((lr & 0x0080u) >> 2) | ((lr & 0x0020u) << 2));
			}
			if (om) buttons = om->local(vb, buttons);  // --lobby: the autopilot, the bot, the masks
			net_local = buttons;
			return false;
		}
		if (rb_test_pads) return false;  // O5c sync test: pad 1 goes through its own path (RbCtl)
		if (buttons == pad_now) return false;
		if (latency_on) {
			const bool pr = (buttons & ~pad_now & probe_bits) != 0;
			lat.on_poll(steady_s(), vb, pad_now, buttons, pr ? probe_fire : t_key, pr);
		}
		pad_now = buttons;
		record_line(vb);
		rt::pad::HostInput in;
		in.buttons = buttons;
		hp->pad().SetInput(0, in);
		return true;
	};
#if RT_BOOT_WINDOW
	// at_read: the poll right before the game's read (--input-poll read); else a VBLANK's poll. The
	// buttons pressed and released since the game's previous read are held for its next read
	// (pc_input.h); --input-log writes the devices' transitions and what each read got.
	auto poll_window = [&](uint64_t vb, bool at_read) -> bool {
		if (!at_read) win->vpad_tick(vb);
		const uint16_t now = win->buttons();  // pumps the window's events
		const uint32_t now_ms = SDL_GetTicks();  // the events' clock (the chord window)
		const uint16_t keys = at_read ? win->input.at_read(now, vb, now_ms) : win->input.at_vblank(now, vb, poll_read, now_ms);
		if (input_log) {
			const auto tr = win->input.take_transitions();
			for (const auto& [ms, st] : tr) std::fprintf(input_log, "e %u %04x\n", unsigned(ms), st);
			const bool commit = at_read || !poll_read;
			if (commit && (!tr.empty() || keys != input_log_last)) {
				std::fprintf(input_log, "%c %llu %u %04x %04x\n", at_read ? 'r' : 'v', (unsigned long long)vb,
				             unsigned(SDL_GetTicks()), keys, now);
				input_log_last = keys;
				std::fflush(input_log);
			}
		}
		double t_key = 0;
		if (latency_on) {
			const std::vector<double> ev = rt::boot::key_events_take();
			if (!ev.empty()) t_key = ev.front();
			else if (win->key_ms) t_key = steady_s() - double(SDL_GetTicks() - win->key_ms) * 1e-3;
		}
		const uint16_t pb = probe_now(vb);
		return set_pad(vb, uint16_t((in_replaying ? 0 : keys) | in_scripted | pb), t_key, pb);
	};
#endif
#if RT_BOOT_GS_HW
	// After a VBLANK's vsync(): --gs-rescale's changes, and with --gs-scale auto the window's new
	// size once it has stayed for kResizeSettle VBLANKs (a live resize sends many sizes; each change
	// stretches the render targets once).
	std::sort(gs_rescale.begin(), gs_rescale.end());
	size_t rescale_next = 0;
	[[maybe_unused]] uint64_t resize_vb = 0;  // the VBLANK of a size change not yet applied (0: none)
	// --render auto: while rt_render presents, the pin (hidden under it) draws at scale 1; its
	// own scale is restored when it presents again.
	[[maybe_unused]] bool render_ours = false;
	[[maybe_unused]] float pin_scale = float(gs_scale);
	auto follow_output = [&](uint64_t vb) {
		for (; rescale_next < gs_rescale.size() && gs_rescale[rescale_next].first <= vb; ++rescale_next) {
			metal->set_output(0, 0, float(gs_rescale[rescale_next].second));
			std::printf("gs-%s scale %.6f at vblank %llu\n", kGsHwMode, double(metal->upscale()), (unsigned long long)vb);
		}
#if RT_BOOT_WINDOW
		constexpr uint64_t kResizeSettle = 15;
		if (!gs_scale_auto || !win) return;
		// RT_BOOT_WINDOW_AT=VB:WxH|fs|win[,...] (checks): resize the window (points), or turn desktop
		// full screen on or off, at VBLANK VB, as a user would.
		static const char* const script = std::getenv("RT_BOOT_WINDOW_AT");
		static const char* script_pos = script;
		while (script_pos && *script_pos) {
			char* e = nullptr;
			const unsigned long long at = std::strtoull(script_pos, &e, 10);
			if (!e || *e != ':' || at > vb) break;
			const std::string item(e + 1, std::strcspn(e + 1, ","));
			int ww = 0, wh = 0;
			if (item == "fs") SDL_SetWindowFullscreen(win->win, SDL_WINDOW_FULLSCREEN_DESKTOP);
			else if (item == "win") SDL_SetWindowFullscreen(win->win, 0);
			else if (std::sscanf(item.c_str(), "%dx%d", &ww, &wh) == 2) SDL_SetWindowSize(win->win, ww, wh);
			std::printf("window %s at vblank %llu\n", item.c_str(), (unsigned long long)vb);
			script_pos = e + 1 + item.size();
			if (*script_pos == ',') ++script_pos;
		}
		if (win->resized) {
			win->resized = false;
			resize_vb = vb ? vb : 1;
		}
		if (!resize_vb || vb - resize_vb < kResizeSettle) return;
		resize_vb = 0;
		int dw = 0, dh = 0;
		win->drawable_size(&dw, &dh);
		if (dw <= 0 || dh <= 0) return;
		pin_scale = rt::gs::PinGsHw::output_scale(uint32_t(dh));
		metal->set_output(uint32_t(dw), uint32_t(dh), render_ours ? 0.0f : pin_scale);
#if RT_BOOT_RENDER
		if (rtap) {
			float sx = 1, sy = 1;
			rt::render::auto_scale(uint32_t(dw), uint32_t(dh), &sx, &sy, !gs_scale_exact);
			metal->call([t = rtap.get(), dw, dh, sx, sy] { t->ren.set_output(uint32_t(dw), uint32_t(dh), sx, sy); });
			std::printf("render output %dx%d scale %.6f x %.6f at vblank %llu\n", dw, dh, double(sx), double(sy),
			            (unsigned long long)vb);
		}
#endif
		std::printf("gs-%s output %dx%d scale %.6f (auto) at vblank %llu\n", kGsHwMode, dw, dh,
		            double(metal->upscale()), (unsigned long long)vb);
		std::fflush(stdout);
#endif
	};
#endif
	// --state-hash FILE[@N] and the session's hash (regions added once the host exists).
	rt::boot::StateHash shash;
	std::function<void()> shash_regions;  // (re)builds shash's regions (after a snapshot load)
	double shash_s = 0;  // the hash's wall time (--trace-speed's sim-cost line)
	std::FILE* shash_out = nullptr;
	uint64_t shash_every = 1;
	if (!state_hash_spec.empty()) {
		std::string path = state_hash_spec;
		const size_t at = path.rfind('@');
		if (at != std::string::npos) {
			shash_every = std::max<uint64_t>(1, std::strtoull(path.c_str() + at + 1, nullptr, 0));
			path.resize(at);
		}
		shash_out = std::fopen(path.c_str(), "w");
		if (!shash_out) {
			std::fprintf(stderr, "rt-boot: --state-hash: cannot write %s\n", path.c_str());
			return 2;
		}
		std::fprintf(shash_out, "# vblank cycles hash scene; profile 0x%016llx\n", (unsigned long long)profile.id());
	}
	// The rollback session (rollback.h): in
	// rounds (scene 4 substate 8) a snapshot into the incremental ring after every VBLANK's work, the
	// peer's missing inputs predicted (up to the window), and on a wrong prediction the snapshot before
	// it loaded and the frames up to now run again (the re-run frames skip their render phase in rounds,
	// present nothing, play no sound, write no file line); outside rounds lockstep. --rollback-test is
	// the same with pad 2 of a replay "arriving" LAG frames late (the sync test).
	struct RbCtl {
		bool on = false, test = false;
		int window = 0;
		bool round = false;   // this VBLANK's state is a round (read at its hook)
		bool armed = false;   // the ring tracks RAM and holds snapshots
		uint64_t last_saved = 0, save_due = 0, target = 0, from = 0;
		// The rollback's tail after a round: the frames before this one may still predict (window), so
		// the switch to lockstep waits until the peer's inputs come with the lockstep delay (no stall
		// at the round's end); RT_DBG_RB_TAIL=0: none (the switch at once).
		uint64_t tail_until = 0;
		// The live frames' round state (the round's first and last frame), the round's input delay.
		bool live_round_prev = false;
		int round_delay = 1;
		uint64_t rounds = 0, rounds_delay0 = 0;
		rt::boot::rb::InputQueue tq;  // --rollback-test: pad 2
		rt::boot::rb::Deferred d_state{true}, d_logic{true}, d_rec{false};
		std::chrono::steady_clock::time_point t_load{};
		double cpu_load = 0, cpu_rb = 0, cpu_last = -1;
		uint64_t live_round = 0, predicted = 0, rollbacks = 0, rerun = 0, max_depth = 0, failures = 0, refused = 0;
		uint64_t depth[rt::boot::rb::kRingSlots + 1] = {};
		bool fixed = false;  // --net-rollback N (the window is not measured)
		uint64_t stalls_round = 0, stalls_other = 0;
		double stall_round_ms = 0, stall_other_ms = 0, stall_round_max_ms = 0;
		std::vector<double> save_ms, drain_ms, load_ms, rerun_ms, live_cpu_ms;
		void reset_stats() {
			live_round = predicted = rollbacks = rerun = max_depth = failures = refused = 0;
			rounds = rounds_delay0 = 0;
			live_round_prev = false;
			std::fill(std::begin(depth), std::end(depth), 0);
			stalls_round = stalls_other = 0;
			stall_round_ms = stall_other_ms = stall_round_max_ms = 0;
			save_ms.clear();
			load_ms.clear();
			drain_ms.clear();
			rerun_ms.clear();
			live_cpu_ms.clear();
			cpu_last = -1;
		}
		static double q(std::vector<double> v, double f) {
			if (v.empty()) return 0;
			std::sort(v.begin(), v.end());
			return v[std::min(v.size() - 1, size_t(f * double(v.size())))];
		}
		// The costs a window has when this match has too few of its own (the VS-select file's, else the
		// platform's: snapshot, load, re-run frame).
#ifdef _WIN32
		double ref_save = 1.0, ref_load = 1.2, ref_rerun = 4.5;
#else
		double ref_save = 0.7, ref_load = 0.6, ref_rerun = 3.5;
#endif
		// The window this machine affords (rollback.h window_for) from this match's live round frames (by their
		// mean: Windows' thread CPU clock counts in 15.6 ms steps, GetThreadTimes), its loads and re-run frames
		// (the reference values while it has fewer than 20), the snapshot added when the round frames had none
		// (window 0); -1: fewer than 300 live round frames. *why: the figures.
		int measured(std::string* why = nullptr) const {
			if (live_cpu_ms.size() < 300) return -1;
			double live = 0;
			for (double x : live_cpu_ms) live += x;
			live /= double(live_cpu_ms.size());
			const bool saved = save_ms.size() * 2 >= live_cpu_ms.size();
			const double save = saved ? 0.0 : ref_save;
			const bool own = rerun_ms.size() >= 20;
			const double load = own ? q(load_ms, 0.5) : ref_load, rr = own ? q(rerun_ms, 0.5) : ref_rerun;
			const int w = rt::boot::rb::window_for(live + save, load, rr);
			if (why) {
				char b[200];
				std::snprintf(b, sizeof b, "live %.2f ms%s, load %.2f, re-run frame %.2f (%s)", live + save,
				              saved ? "" : " (+ snapshot)", load, rr, own ? "this match" : "reference");
				*why = b;
			}
			return w;
		}
		std::string line(uint64_t vb, double round_s) const {
			char b[720];
			std::string hist;
			for (size_t d = 1; d <= rt::boot::rb::kRingSlots; ++d)
				if (depth[d]) hist += (hist.empty() ? "" : ",") + std::to_string(d) + ":" + std::to_string(depth[d]);
			std::snprintf(b, sizeof b,
			              "rollback vblank %llu window %d round_frames %llu predicted %llu rollbacks %llu per_s %.2f "
			              "rerun_frames %llu max_depth %llu depths %s stalls_round %llu stall_round_ms %.1f max %.1f "
			              "stalls_other %llu stall_other_ms %.1f save_ms %.2f p90 %.2f gs_drain_ms %.2f p90 %.2f "
			              "load_ms %.2f p90 %.2f "
			              "rerun_frame_ms %.2f p90 %.2f live_cpu_ms %.2f p90 %.2f affordable %d refused %llu failures %llu "
			              "rounds %llu delay0 %llu",
			              (unsigned long long)vb, window, (unsigned long long)live_round, (unsigned long long)predicted,
			              (unsigned long long)rollbacks, round_s > 0 ? double(rollbacks) / round_s : 0.0,
			              (unsigned long long)rerun, (unsigned long long)max_depth, hist.empty() ? "-" : hist.c_str(),
			              (unsigned long long)stalls_round, stall_round_ms, stall_round_max_ms,
			              (unsigned long long)stalls_other, stall_other_ms, q(save_ms, 0.5), q(save_ms, 0.9), q(drain_ms, 0.5),
			              q(drain_ms, 0.9), q(load_ms, 0.5),
			              q(load_ms, 0.9), q(rerun_ms, 0.5), q(rerun_ms, 0.9), q(live_cpu_ms, 0.5), q(live_cpu_ms, 0.9),
			              measured(), (unsigned long long)refused, (unsigned long long)failures, (unsigned long long)rounds,
			              (unsigned long long)rounds_delay0);
			return b;
		}
	} rbc;
	// Measurement (RT_DBG_RB_PROF=1): where a rollback session's snapshots go, the live frames' and the
	// re-run frames' apart, printed after the rollback line.
	struct SaveProf {
		bool on = false;
		uint64_t n[2] = {}, host_ns[2] = {}, ring_ns[2] = {}, ring_pages[2] = {}, spu2_ns[2] = {}, drv_ns[2] = {},
		         all_ns[2] = {};
		void print() const {
			for (int k = 0; k < 2; ++k) {
				if (!n[k]) continue;
				const double d = double(n[k]) * 1e6;
				std::printf("rb-prof %s saves %llu all_ms %.3f host_ms %.3f ring_ms %.3f ring_pages %.1f objects_ms %.3f "
				            "spu2_ms %.3f driver_ms %.3f\n",
				            k ? "rerun" : "live", (unsigned long long)n[k], double(all_ns[k]) / d, double(host_ns[k]) / d,
				            double(ring_ns[k]) / d, double(ring_pages[k]) / double(n[k]),
				            double(host_ns[k] - ring_ns[k]) / d, double(spu2_ns[k]) / d, double(drv_ns[k]) / d);
			}
		}
	} sprof;
	sprof.on = std::getenv("RT_DBG_RB_PROF") != nullptr;
	int rb_measured = -1;  // the window the last match measured (--net-rollback auto on a rematch)
	// Writes the deferred lines of the frames that are final (rollback.h Deferred).
	auto rb_flush = [&](uint64_t verified) {
		if (shash_out) rbc.d_state.flush(verified, [&](const std::string& l) { std::fputs(l.c_str(), shash_out); });
		if (logic_out) rbc.d_logic.flush(verified, [&](const std::string& l) { std::fputs(l.c_str(), logic_out); });
		if (record) {
			bool any = false;
			rbc.d_rec.flush(verified, [&](const std::string& l) {
				unsigned long long f = 0;
				unsigned a = 0, b = 0;
				if (std::sscanf(l.c_str(), "%llu %x %x", &f, &a, &b) != 3 || (a == recorded && b == recorded2)) return;
				std::fputs(l.c_str(), record);
				recorded = uint16_t(a);
				recorded2 = uint16_t(b);
				any = true;
			});
			if (any) std::fflush(record);
		}
	};
	// The window this side offers (--net-rollback; auto: the last match's measured window, else the
	// platform's: 3 frames on an M1, 1 on a Ryzen 5 3600 as measured, less a margin on the Mac).
	auto rb_offer = [&]() -> int {
		if (!net_rollback || !simskip.model) return 0;
		if (net_rollback > 0) return net_rollback;
		// After a match, the match's own measurement (real time, the play settings); else the measurement
		// before the first match (FILE.window, this machine's); else the platform's.
		if (rb_measured >= 0) return rb_measured;
		if (rb_bench >= 0) return rb_bench;
#ifdef _WIN32
		return 1;
#else
		return 2;
#endif
	};
	// The most this side allows in the match (auto: any window the match measures; N: N; off: none).
	auto rb_cap = [&]() -> int {
		if (!net_rollback || !simskip.model) return 0;
		return net_rollback > 0 ? net_rollback : rt::boot::rb::kMaxWindow;
	};
	// After a session's handshake: rollback when both offered it; the ring starts empty.
	auto rb_start = [&](rt::host::Host& h) {
		// A session that may roll back (its cap above 0) runs the controller even at window 0, so that the
		// window can rise before a round (window_now(): the cap and both sides' affordances).
		rbc.on = net && net->rollback_capable();
		rbc.window = rbc.on ? net->window_now() : 0;
		rbc.fixed = net_rollback > 0;
		if (rb_bench >= 0 && rb_file.rerun_ms > 0) {
			rbc.ref_load = rb_file.load_ms;
			rbc.ref_rerun = rb_file.rerun_ms;
			if (rb_file.save_ms > 0) rbc.ref_save = rb_file.save_ms;
		}
		rbc.target = rbc.save_due = rbc.last_saved = rbc.tail_until = 0;
		if (rbc.armed) {
			if (stage_for_speed) stage_for_speed->sync_guest();
			h.ring_reset();
			rbc.armed = false;
		}
		rbc.reset_stats();
		rbc.d_state = rt::boot::rb::Deferred(true);
		rbc.d_logic = rt::boot::rb::Deferred(true);
		rbc.d_rec = rt::boot::rb::Deferred(false);
		if (net)
			std::printf("net rollback window %d (offered %d) delay rounds %d lockstep %d cap %d peer %d delay0 %s\n",
			            rbc.window, net_cfg.rollback, net->rollback_delay(), net->delay_lockstep(), net->rollback_cap(),
			            net->afford_peer(), net_cfg.delay0 ? "on" : "off");
		std::fflush(stdout);
	};
	// The session's (or the sync test's) end: the rollback line; the final frames' lines.
	auto rb_end = [&](uint64_t vb) {
		if (!rbc.on && !net) return;
		rb_flush(net ? net->verified() : rbc.tq.verified());
		std::printf("%s\n", rbc.line(vb, double(rbc.live_round) * 1001.0 / 60000.0).c_str());
		if (sprof.on) sprof.print();
		const int m = rbc.fixed ? -1 : rbc.measured();
		if (m >= 0) rb_measured = m;
		// Kept for the next run's first match (it may start without the VS-select file's measurement).
		if (m >= 0 && lobby_obj) {
			char v[200];
			std::snprintf(v, sizeof v, "%d %016llx %016llx %s", m, (unsigned long long)build_id,
			              (unsigned long long)profile.id(), rt::os::machine_id().c_str());
			lobby_ini.set("rollback_measured", v);
			lobby_ini.save();
		}
		std::fflush(stdout);
	};
	// A frame's inputs (both pads) once applied: the record's line, kept until the frame is final.
	auto rb_record = [&](uint64_t vb) {
		if (!record) return;
		char b[48];
		std::snprintf(b, sizeof b, "%llu %04x %04x\n", (unsigned long long)vb, pad_now, pad2_now);
		rbc.d_rec.put(vb, b);
	};
	auto set_pads = [&](const uint16_t io[2]) {
		if (io[0] != pad_now) {
			pad_now = io[0];
			rt::pad::HostInput in;
			in.buttons = io[0];
			hp->pad().SetInput(0, in);
		}
		if (io[1] != pad2_now) {
			pad2_now = io[1];
			rt::pad::HostInput in;
			in.buttons = io[1];
			hp->pad().SetInput(1, in);
		}
	};
	// A re-run frame's inputs (the session's: confirmed or predicted again).
	auto net_rerun = [&](uint64_t vb) {
		uint16_t io[2] = {0, 0};
		net->rerun_inputs(vb, io);
		set_pads(io);
		rb_record(vb);
	};
	// --net: at each VBLANK, after this side's input is known (set_pad keeps it in net_local): the
	// exchange, the desync check, both pads, the record; false ends the run.
	auto net_apply = [&](uint64_t vb) -> bool {
		uint16_t io[2] = {0, 0};
		double waited = 0, hint = 0;
		auto pump = [&]() -> bool {
#if RT_BOOT_WINDOW
			if (win) {
				win->buttons();  // keeps the window answering while the peer is late
				if (win->quit) return false;
			}
#endif
			return true;
		};
		// In a round of a rollback session the peer's input may be missing for up to `window`
		// frames (predicted) once the ring holds the previous frame; elsewhere (and while a pause is
		// agreed) lockstep. The delay follows: the rounds' smaller one (the peer reads inputs by frame).
		int win_now = 0;
		bool pred = false;
		if (rbc.on) {
			// Outside rounds a rollback session plays at the lockstep delay + 1 (menus and poses need no
			// quicker input; the frame covers the link's jitter and the two machines' phase, so fewer waits
			// after a round); RT_DBG_RB_REST=0: the lockstep delay.
			static const int rest_plus = [] {
				const char* e = std::getenv("RT_DBG_RB_REST");
				return e && *e == '0' ? 0 : 1;
			}();
			// Outside rounds the window follows the session (window_now(): it rises or falls between rounds);
			// a round keeps the window and the input delay (round_delay(): 0 on a LAN) it started with. At a
			// round's end this side's affordance is measured again (auto only) and sent with the inputs, taking effect a
			// second later on both sides (window_now(vb): the same value at the same VBLANK; rounds can follow each
			// other with one VBLANK between them).
			const bool round_start = rbc.round && !rbc.live_round_prev, round_end = !rbc.round && rbc.live_round_prev;
			rbc.live_round_prev = rbc.round;
			if (round_end && !rbc.fixed) {
				std::string why;
				const int m = rbc.measured(&why);
				if (m >= 0 && m != net->afford_local()) {
					net->set_afford(m, vb + 60);  // from a second on: both sides switch at that VBLANK
					std::printf("net rollback afford %d from vblank %llu: %s\n", m, (unsigned long long)vb + 60,
					            why.c_str());
					std::fflush(stdout);
				}
			}
			if (!rbc.round) rbc.window = net->window_now(vb);
			// With the lobby's auto delay, the lockstep delay follows the session's own round trip, set at a
			// round's start and end (each side's own choice: the peer reads inputs by frame).
			if (round_start || round_end) {
				const int l = net->lockstep_auto();
				if (l != net->delay_lockstep()) {
					std::printf("net lockstep delay %d (was %d) at vblank %llu: rtt_est_ms %.1f\n", l, net->delay_lockstep(),
					            (unsigned long long)vb, net->rtt_estimate_ms());
					std::fflush(stdout);
					net->set_lockstep(l);
				}
			}
			if (round_start) {
				rbc.round_delay = net->round_delay(rbc.window);
				++rbc.rounds;
				if (rbc.round_delay == 0) ++rbc.rounds_delay0;
				std::printf("net round vblank %llu window %d delay %d rtt_est_ms %.1f afford %d peer %d\n", (unsigned long long)vb,
				            rbc.window, rbc.round_delay, net->rtt_estimate_ms(), net->afford_local(), net->afford_peer());
				std::fflush(stdout);
			}
			const int rest = std::min(8, net->delay_lockstep() + (rbc.window > 0 ? rest_plus : 0));
			net->set_delay(rbc.round ? rbc.round_delay : rest);
			static const bool tail = [] {
				const char* e = std::getenv("RT_DBG_RB_TAIL");
				return !(e && *e == '0');
			}();
			if (rbc.round && tail) rbc.tail_until = vb + uint64_t(rest) + 2;
			if ((rbc.round || vb < rbc.tail_until) && rbc.armed && rbc.last_saved + 1 == vb && !net->pause_frame())
				win_now = rbc.window;
		}
		const rt::boot::net::Result r = net->advance(vb, net_local, win_now, io, pump, &waited, &hint, &pred);
		if (r != rt::boot::net::Result::Ok) {
			net_end = r;
			std::fprintf(stderr, "rt-boot: net: the match ends at vblank %llu: %s\n", (unsigned long long)vb,
			             rt::boot::net::result_name(r));
			return false;
		}
		uint64_t dv = 0, dm = 0, dt = 0;
		if (!net_desync_noted && net->desync(&dv, &dm, &dt)) {
			net_desync_noted = true;
			std::printf("net desync vblank %llu mine 0x%016llx theirs 0x%016llx (found at vblank %llu)\n",
			            (unsigned long long)dv, (unsigned long long)dm, (unsigned long long)dt, (unsigned long long)vb);
			std::fflush(stdout);
			std::fprintf(stderr, "rt-boot: net: DESYNC at vblank %llu (the state hashes differ)%s\n", (unsigned long long)dv,
			             net_desync_stop ? "; the match ends" : "");
			if (net_desync_stop) {
				net_end = rt::boot::net::Result::Desync;
				net->quit(rt::boot::net::Session::kDesync);
				return false;
			}
		}
		set_pads(io);
		// Measurement: RT_DBG_NET_WAITS=FILE writes "VBLANK WAIT_MS ROUND WINDOW PREDICTED DELAY WALL_S" per frame.
		static std::FILE* const waits_log = [] {
			const char* p = std::getenv("RT_DBG_NET_WAITS");
			return p && *p ? std::fopen(p, "w") : nullptr;
		}();
		if (waits_log)
			std::fprintf(waits_log, "%llu %.3f %d %d %d %d %.4f\n", (unsigned long long)vb, waited * 1e3, rbc.round ? 1 : 0,
			             win_now, pred ? 1 : 0, net->delay(),
			             std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
		// The waits by phase (a lockstep session's too: the end line compares the two).
		if (rbc.round) {
			++rbc.live_round;
			if (pred) ++rbc.predicted;
			if (waited > 0.001) {
				++rbc.stalls_round;
				rbc.stall_round_ms += waited * 1e3;
				rbc.stall_round_max_ms = std::max(rbc.stall_round_max_ms, waited * 1e3);
			}
		} else if (waited > 0.001) {
			++rbc.stalls_other;
			rbc.stall_other_ms += waited * 1e3;
		}
		if (rbc.on) {
			rb_record(vb);
			rb_flush(net->verified());
		} else record_line(vb);
		// Time sync (net_session.h): hold this VBLANK a whole frame to let the peer catch up. A paced
		// window moves its pacer's timeline by the frame (its own sleep does the wait, so a window
		// paced by the display keeps its phase); a wait for the peer moves nothing there (the
		// pacer restarts its timeline only when the wait made this side late, so a wait inside the
		// VBLANK's slack costs nothing). Headless --realtime sleeps and moves its timeline by both.
		if (window && !unpaced) {
			if (hint > 0) {
				net_hold_s += hint;
				net->note_sync_sleep(hint);
			}
		} else {
			net_shift_s += waited;
			if (hint > 0 && realtime) {
				std::this_thread::sleep_for(std::chrono::duration<double>(hint));
				net_shift_s += hint;
				net->note_sync_sleep(hint);
			}
		}
		if (vb % 30 == 0) {
			const rt::boot::net::Stats ns = net->stats();
			char b[160];
			std::snprintf(b, sizeof b, " | net P%d vs %s | ping %.0f ms | delay %d%s | stalls %llu", net->local_port() + 1,
			              net->peer_name().c_str(), ns.rtt_ms, net->delay(),
			              rbc.on ? (" | rollback " + std::to_string(rbc.window)).c_str() : "", (unsigned long long)ns.stalls);
			net_title = b;
			if (vb % 600 == 0) {
				std::printf("net vblank %llu rtt_ms %.1f min %.1f max %.1f stalls %llu stall_ms %.1f max_ms %.1f advantage %.2f "
				            "sent %llu received %llu resent %llu sim_dropped %llu hashes %llu\n",
				            (unsigned long long)vb, ns.rtt_ms, ns.rtt_min_ms, ns.rtt_max_ms, (unsigned long long)ns.stalls,
				            ns.stall_s * 1e3, ns.stall_max_s * 1e3, ns.advantage, (unsigned long long)ns.sent,
				            (unsigned long long)ns.received, (unsigned long long)ns.resent,
				            (unsigned long long)ns.sim_dropped, (unsigned long long)ns.hashes_compared);
				if (rbc.on) std::printf("%s\n", rbc.line(vb, double(rbc.live_round) * 1001.0 / 60000.0).c_str());
				std::fflush(stdout);
			}
		}
		return true;
	};
	// A PNG of the window as shown, with the overlay (--lobby-shots; F12).
	[[maybe_unused]] int shot_seq = 0;
	[[maybe_unused]] auto take_shot = [&](const std::string& name, bool picture) {
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
		if (lobby_shots.empty() || !rtap || !win || !metal) return;
		int dw = 0, dh = 0;
		win->drawable_size(&dw, &dh);
		if (dw <= 0 || dh <= 0) return;
		rt::render::Frame f;
		bool ok = false;
		metal->call([t = rtap.get(), &f, &ok, dw, dh, picture] { ok = t->ren.read_screen(uint32_t(dw), uint32_t(dh), picture, &f); });
		metal->sync();
		std::error_code ec;
		std::filesystem::create_directories(lobby_shots, ec);
		char nb[32];
		std::snprintf(nb, sizeof nb, "%02d-", ++shot_seq);
		const std::string path = lobby_shots + "/" + nb + name + ".png";
		rt::gs::Frame g;
		g.width = f.width;
		g.height = f.height;
		g.rgba = std::move(f.rgba);
		std::printf("lobby shot %s %s\n", path.c_str(), ok && write_png(path, g) ? "written" : "FAILED");
		std::fflush(stdout);
#else
		(void)name, (void)picture;
#endif
	};
	// Single play's pause menu (Esc, win->menu_req): the guest waits inside this VBLANK while the menu
	// runs over the last picture (nothing of the game runs, so its results are the same as without the
	// pause); the audio device pauses and the pacers' timelines move by the time paused. Resume, Return to
	// Launcher (--from-launcher: exit 0, the launcher comes back) or Quit (exit 22 from the launcher).
	// True: the run ends. (checks) --lobby-script "F:key,..." by the menu's own frame; --lobby-shots DIR.
	[[maybe_unused]] auto pause_menu = [&](uint64_t vb) -> bool {
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
		if (!win || !rtap || !metal || !ui_font.loaded()) return false;
		std::printf("pause menu at vblank %llu\n", (unsigned long long)vb);
		std::fflush(stdout);
		const double t_pause = wall_now();
		if (adev) SDL_PauseAudioDevice(adev, 1);
		std::vector<std::pair<uint64_t, std::string>> script;
		{
			std::stringstream ss(lobby_script);
			std::string item;
			while (std::getline(ss, item, ',')) {
				const size_t c = item.find(':');
				if (c != std::string::npos) script.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
			}
		}
		const int n = from_launcher ? 3 : 2;
		int sel = 0, choice = -1;
		win->ui_mode = true;  // (Esc and the keys go to the menu)
		win->ui_events.clear();
		for (uint64_t frame = 0; choice < 0; ++frame) {
			const double tf = rt::net::steady_now();
			wd_stamp.store(mono_ns(), std::memory_order_relaxed);
			win->buttons();
			win->input.drop_taps();
			if (win->quit) {
				choice = n - 1;  // closing the window: Quit
				break;
			}
			rt::boot::lobby::UiInput in = take_ui_input(*win, false);
			for (const auto& [f, key] : script) {
				if (f != frame) continue;
				if (key == "up") in.up = true;
				else if (key == "down") in.down = true;
				else if (key == "ok") in.ok = true;
				else if (key == "back") in.back = true;
				else if (key == "shot") in.shot = true;
			}
			if (in.up) sel = (sel + n - 1) % n;
			if (in.down) sel = (sel + 1) % n;
			if (in.back) choice = 0;
			else if (in.ok) choice = sel;
			int dw = 0, dh = 0;
			win->drawable_size(&dw, &dh);
			rt::boot::lobby::Canvas c(&ui_font, float(dw), float(dh));
			rt::boot::lobby::draw_pause_menu(c, sel, from_launcher);
			std::shared_ptr<const rt::render::UiList> list = c.take();
			metal->call([t = rtap.get(), list] {
				t->ren.set_ui(list);
				t->ren.present_ui(true);
			});
			metal->sync();
			if (frame == 20 || in.shot) take_shot("pause-menu", true);
			const double spent = rt::net::steady_now() - tf;
			if (spent < 1.0 / 60) std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / 60 - spent));
		}
		metal->call([t = rtap.get()] { t->ren.set_ui(nullptr); });
		win->ui_mode = false;
		win->ui_events.clear();
		const bool resume = choice == 0 && !win->quit;
		if (resume) {
			// The key or button that chose Resume is not the game's: wait until all are up (at most 1 s).
			const double t_up = wall_now();
			while (win->buttons() != 0 && wall_now() - t_up < 1.0) {
				wd_stamp.store(mono_ns(), std::memory_order_relaxed);
				std::this_thread::sleep_for(std::chrono::milliseconds(8));
			}
			win->input.drop_taps();
			win->menu_req = false;
		}
		const double paused = wall_now() - t_pause;
		pacer.shift(paused);
		locked.shift(paused);
		dpacer.shift(paused);
		if (adev) SDL_PauseAudioDevice(adev, 0);
		const char* const what = resume ? "resume" : (from_launcher && choice == 1) ? "launcher" : "quit";
		std::printf("pause menu %s after %.1f s\n", what, paused);
		std::fflush(stdout);
		if (resume) return false;
		// Return to Launcher: exit 0 (TTT.command shows the launcher again); Quit: 22 from the launcher.
		lobby_exit = from_launcher && choice != 1 ? 22 : 0;
		win->quit = true;
		return true;
#else
		(void)vb;
		return false;
#endif
	};
	// The match's overlay and the leave prompt, every VBLANK (after the window's events).
	[[maybe_unused]] auto online_overlay = [&](uint64_t vb) {
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
		if (!om || !win || !rtap || !metal || !lobby_obj) return;
		const rt::boot::lobby::UiInput in = take_ui_input(*win, false);
		// The checks' bot leaves as a player would: the prompt, "leave" chosen, confirmed a second later.
		if (om->bot_leave && !om->leave) {
			if (!om->prompt) {
				om->prompt = true;
				om->prompt_sel = 1;
				om->prompt_at = vb;
			} else if (vb >= om->prompt_at + 60) {
				om->leave = true;
				om->prompt = false;
			}
		}
		if (!om->prompt) {
			if (in.menu) {
				om->prompt = true;
				om->prompt_sel = 0;
				om->prompt_at = vb;
			}
		} else {
			if (in.left || in.right) om->prompt_sel ^= 1;
			if (in.back) om->prompt = false;
			if (in.ok) {
				if (om->prompt_sel == 1) om->leave = true;
				om->prompt = false;
			}
		}
		int dw = 0, dh = 0;
		win->drawable_size(&dw, &dh);
		rt::boot::lobby::Canvas c(&ui_font, float(dw), float(dh));
		const double rtt = net ? net->stats().rtt_ms : -1;
		if (!om->ap.done())
			rt::boot::lobby::draw_boot_cover(c, om->me, om->peer, om->port == 0, rtt, net ? net->delay() : 0,
			                                 rt::net::steady_now() - om->t0, rbc.on ? rbc.window : 0);
		else
			rt::boot::lobby::draw_fight_corner(c, rtt, net ? net->delay() : 0, om->peer, rbc.on ? rbc.window : 0);
		if (om->prompt) rt::boot::lobby::draw_leave_prompt(c, om->prompt_sel);
		std::shared_ptr<const rt::render::UiList> list = c.take();
		metal->call([t = rtap.get(), list] { t->ren.set_ui(list); });
		// Each fight's characters (the bytes 0x5f2498-0x5f249b: P1's pair, P2's pair, as the VS result
		// 0x35a460 reads them), once a fight runs: the rematches' picks in the log.
		{
			if (om->g.scene == 5 && !om->in_select) {
				++om->selects;
				om->rounds = 0;
				om->select_at = vb;
				// How long the way into character select took (from the match's start, the handshake).
				std::printf("online select %d vblank %llu after %.2f s\n", om->selects, (unsigned long long)vb,
				            rt::net::steady_now() - om->t0);
				std::fflush(stdout);
			}
			om->in_select = om->g.scene == 5;
			const bool fighting = om->g.scene == 4 && om->g.sub == 8;
			if (fighting && !om->in_fight) {
				++om->rounds;
				uint8_t ch[4];
				for (int k = 0; k < 4; ++k) {
					const uint32_t a = 0x005f2498u + uint32_t(k);
					ch[k] = uint8_t(hp->read32(a & ~3u) >> (8 * (a & 3u)));
				}
				const uint32_t st = hp->read32(rt::boot::online::VsRules::kStageId & ~3u) >> (8 * (rt::boot::online::VsRules::kStageId & 3u));
				const uint32_t hw0 = hp->read32(rt::boot::online::VsRules::kHandicap & ~3u), hw1 = hp->read32((rt::boot::online::VsRules::kHandicap + 6u) & ~3u);
				const uint32_t h0 = (hw0 >> (8 * (rt::boot::online::VsRules::kHandicap & 3u))) & 0xffffu;
				const uint32_t h1 = (hw1 >> (8 * ((rt::boot::online::VsRules::kHandicap + 6u) & 3u))) & 0xffffu;
				std::printf("online match %d round %d vblank %llu characters P1 %u %u P2 %u %u view %s stage %u handicap %u %u\n",
				            om->selects, om->rounds, (unsigned long long)vb, ch[0], ch[1], ch[2], ch[3],
				            vflip && vflip->enabled() ? "turned" : "game", st & 0xffffu, h0, h1);
				std::fflush(stdout);
			}
			om->in_fight = fighting;
		}
		// The checks' pictures: the cover, each character select, the first fight, the prompt.
		if (!lobby_shots.empty()) {
			if (!om->shot_cover && vb >= 200 && !om->ap.done()) {
				om->shot_cover = true;
				take_shot("match-boot-cover", true);
			}
			if (om->g.scene == 5 && om->ap.done() && vb == om->select_at + 100)
				take_shot("match-select-" + std::to_string(om->selects), true);
			if (om->g.scene == 4 && om->g.sub == 8 && !om->shot_fight) {
				if (!om->fight_seen) om->fight_seen = vb;
				if (vb >= om->fight_seen + 600) {
					om->shot_fight = true;
					take_shot("match-fight", true);
				}
			}
			if (om->prompt && !om->shot_prompt && vb >= om->prompt_at + 10) {
				om->shot_prompt = true;
				take_shot("match-leave-prompt", true);
			}
			if (in.shot) take_shot("f12", true);
		}
#else
		(void)vb;
#endif
	};
	rt::boot::StateProbe sprobe;  // --state-probe (regions added once the host exists)
	uint64_t last_ran_vb = 0, last_misses = 0;
	bool stall_reported = false;
	// The guest-freeze check (--stall-vblanks): the game's main-loop frame counter and since when.
	// It stands still in loads and in the boot too (up to ~215 VBLANKs seen): 600 VBLANKs (10 s).
	constexpr uint32_t kGameFrameCounter = 0x005f2418u;
	constexpr uint64_t kFreezeVblanks = 600;
	uint32_t frz_ctr = 0;
	uint64_t frz_since = 0, frz_until = 0;
	// A movie (the title's, the endings) holds the counter too while the IPU decodes it: data still
	// going to the IPU (the toIPU channel's quadwords) is progress, not a freeze.
	uint64_t frz_ipu = 0;
	bool frz_armed = false, frz_noted = false;
	std::unordered_map<uint32_t, uint32_t> frz_pcs;  // EE PC at checkpoints -> count, while sampling
	std::map<int, uint32_t> frz_threads;
	// The in-process machine snapshot (rt::host::Host::save_state) and rt-boot's own parts of the
	// simulation: the sound driver HLE and the SPU2 limb, the replay's position, the pads' last
	// inputs. Taken at the start of a VBLANK's work in on_checkpoint; a load there goes back to that
	// point and does the saved VBLANK's work again (the guest code unwinds after the hook and resumes
	// at the saved PC, as the saved run went on after its hook).
	struct MachineSnap {
		std::shared_ptr<const rt::host::Host::Snapshot> host;
		std::unique_ptr<rt::rspu2::Driver> spu;
		std::unique_ptr<rt::spu2::Spu2> spu2;
		InputTrack replay;
		uint16_t pad_now = 0, pad2_now = 0;
		uint64_t vb = 0, hash = 0;  // the VBLANK and the whole state hash (state_hash.h) there
		uint64_t frame = 0;         // the start point: the first VBLANK whose work follows
		uint32_t seq_stage = 0, seq_chars = 0, seq_hud = 0;  // the native producers' marker numbers
		uint64_t audio_frames = 0;  // The SPU2 limb's rendered frames (its voices advance by them)
		std::vector<uint8_t> vram;  // The file only: rt_render's GS local memory (render-only)
		rt::boot::SimSkip::Mark skip_mark;  // --sim-skip-charge's VBLANK (measurement; not in the file)
	};
	std::unique_ptr<MachineSnap> msnap;            // --snapshot-test
	std::vector<std::unique_ptr<MachineSnap>> rb_ring(rbench.on() ? rbench.ring() : 0);  // --rollback-bench
	std::vector<std::unique_ptr<MachineSnap>> rb_slots(rt::boot::rb::kRingSlots);       // The session's ring
	std::unique_ptr<MachineSnap> snap_boot, snap_select;  // --lobby: VBLANK 1, VS character select
	const MachineSnap* load_next = nullptr;        // loaded at the next checkpoint outside a handler
	std::unique_ptr<MachineSnap>* save_want = nullptr;  // saved there
	// reuse (--rollback-bench): assign into *out's old snapshot (no allocation); hash: the state hash;
	// ring (--rollback-bench ...:ring): the host's part into the incremental ring (main RAM by pages).
	auto machine_save = [&](rt::host::Host& h, uint64_t vb, std::unique_ptr<MachineSnap>* out, bool reuse = false,
	                        bool hash = true, bool ring = false) -> bool {
		const bool prof = sprof.on && ring && rbc.on;
		const int pk = rbc.target ? 1 : 0;
		auto pt = [] { return std::chrono::steady_clock::now(); };
		auto pns = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
			return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
		};
		const auto p0 = pt();
		if (stage_for_speed) stage_for_speed->sync_guest();
		std::unique_ptr<MachineSnap> m = (reuse || ring) && *out ? std::move(*out) : std::make_unique<MachineSnap>();
		m->host = ring    ? h.save_state_ring(std::move(m->host), rbc.on ? rt::boot::rb::kRingSlots : rbench.ring_slots())
		          : reuse ? h.save_state(std::move(m->host))
		                  : h.save_state();
		if (!m->host) return false;
		if (prof && h.ring()) {
			++sprof.n[pk];
			sprof.host_ns[pk] += pns(p0, pt());
			sprof.ring_ns[pk] += h.ring()->stats().last_save_ns;
			sprof.ring_pages[pk] += h.ring()->stats().last_save_pages;
		}
		m->hash = hash ? shash.compute(h.time().now(), h.ctx()) : 0;
		if (stage_for_speed) m->seq_stage = stage_for_speed->seq();
		if (chars_for_snap) m->seq_chars = chars_for_snap->seq();
		if (hud_for_snap) m->seq_hud = hud_for_snap->seq();
		const auto p2 = pt();
		if (spu_dump) {
			if (reuse && m->spu) rt::host::SnapAccess::assign(*m->spu, *spu_dump);
			else m->spu = rt::host::SnapAccess::copy(*spu_dump);
		}
		const auto p3 = pt();
		if (reuse && m->spu2) *m->spu2 = spu2;
		else m->spu2 = std::make_unique<rt::spu2::Spu2>(spu2);
		if (prof) {
			sprof.drv_ns[pk] += pns(p2, p3);
			sprof.spu2_ns[pk] += pns(p3, pt());
		}
		m->replay = replay;
		m->pad_now = pad_now;
		m->pad2_now = pad2_now;
		m->audio_frames = audio_frames;
		m->skip_mark = simskip.mark();
		m->vb = vb;
		*out = std::move(m);
		if (prof) sprof.all_ns[pk] += pns(p0, pt());
		return true;
	};
	// rollback (a rollback session's load): the native producers' marker numbers keep counting (they
	// reach only the scratchpad's render packets: render state, outside the logic hash), so the GS thread
	// is not drained and the render tap keeps its queues: the replaced frames' packets are drawn, never
	// shown (RT_DBG_RB_DRAIN=1: drain and number back as for the other loads, a measurement).
	auto machine_load = [&](rt::host::Host& h, const MachineSnap& m, bool rollback = false) -> bool {
		if (stage_for_speed) stage_for_speed->sync_guest();
		static const bool rb_drain = [] {
			const char* e = std::getenv("RT_DBG_RB_DRAIN");
			return e && *e == '1';
		}();
		const bool keep_render = rollback && !rb_drain;
#if RT_BOOT_RENDER
		// The GS thread draws what is queued (the state left), then the render tap's queues go: the
		// producers' numbers go back with the snapshot.
		if (metal && rtap && !keep_render) {
			metal->sync();
			metal->call([t = rtap.get()] { t->drop_queues(); });
			metal->sync();
		}
#endif
		if (!h.load_state(*m.host)) return false;
		if (shash_regions && (shash_out || net_on)) shash_regions();  // The live buffers
		if (!keep_render) {
			if (stage_for_speed) stage_for_speed->set_seq(m.seq_stage);
			if (chars_for_snap) chars_for_snap->set_seq(m.seq_chars);
			if (hud_for_snap) hud_for_snap->set_seq(m.seq_hud);
		}
		if (spu_dump && m.spu) rt::host::SnapAccess::assign(*spu_dump, *m.spu);
		spu2 = *m.spu2;
		replay = m.replay;
		pad_now = m.pad_now;
		pad2_now = m.pad2_now;
		audio_frames = m.audio_frames;
		if (simskip_on || !render_cycles_path.empty() || simskip.model) simskip.set_mark(m.skip_mark);
		return true;
	};
	// A snapshot as the VS-select file's body (vs_snap.h): the host's part, then rt-boot's.
	auto machine_bytes = [&](rt::host::Host& h, const MachineSnap& m, std::vector<uint8_t>* out) -> bool {
		rt::snap::Archive a;
		h.write_state(*m.host, a);
		a.tag("BOOT");
		MachineSnap& w = const_cast<MachineSnap&>(m);  // a writing walk only reads
		rt::snap::fields(a, w.seq_stage, w.seq_chars, w.seq_hud, w.pad_now, w.pad2_now, w.audio_frames, w.replay.cur);
		a.same(uint8_t(w.spu ? 1 : 0), "the sound driver");
		if (w.spu) rt::host::SnapAccess::io(a, *w.spu);
		rt::host::SnapAccess::io(a, *w.spu2);
		// Render-only (outside the state hash): the GS local memory as rt_render holds it, so that the
		// textures the game uploaded during the boot (select's portraits, its stage) are there in a
		// process that never booted.
		a.tag("GSVR");
		std::vector<uint8_t> vram;
#if RT_BOOT_RENDER
		if (metal && rtap) {
			metal->sync();
			metal->call([t = rtap.get(), &vram] {
				const rt::gs::LocalMemory& lm = t->ren.memory();
				vram.assign(lm.data(), lm.data() + rt::gs::LocalMemory::kBytes);
			});
			metal->sync();
		}
#endif
		rt::snap::io(a, vram);
		a.tag("END1");
		if (!a.ok()) return false;
		*out = std::move(a.out());
		return true;
	};
	// The file's body into a snapshot of this machine (callbacks and pointers from the live objects);
	// its state hash computed from the bytes read (the regions shash_regions takes from the live host).
	auto machine_from_bytes = [&](rt::host::Host& h, const std::vector<uint8_t>& body, uint64_t vb, uint64_t frame,
	                              std::string* err) -> std::unique_ptr<MachineSnap> {
		rt::snap::Archive a(body.data(), body.size());
		auto m = std::make_unique<MachineSnap>();
		m->host = h.read_state(a, err);
		if (!m->host) return nullptr;
		a.tag("BOOT");
		rt::snap::fields(a, m->seq_stage, m->seq_chars, m->seq_hud, m->pad_now, m->pad2_now, m->audio_frames, m->replay.cur);
		a.same(uint8_t(spu_dump ? 1 : 0), "the sound driver");
		if (spu_dump) {
			m->spu = rt::host::SnapAccess::copy(*spu_dump);
			rt::host::SnapAccess::io(a, *m->spu);
		}
		m->spu2 = std::make_unique<rt::spu2::Spu2>(spu2);
		rt::host::SnapAccess::io(a, *m->spu2);
		a.tag("GSVR");
		rt::snap::io(a, m->vram);
		a.tag("END1");
		if (a.ok() && !a.at_end()) a.fail("bytes after the end");
		if (!a.ok()) {
			*err = a.error();
			return nullptr;
		}
		// A replay goes on after the snapshot's VBLANK (tests: a record started from the boot).
		const uint16_t cur0 = m->replay.cur[0], cur1 = m->replay.cur[1];
		m->replay = replay;
		m->replay.cur[0] = cur0;
		m->replay.cur[1] = cur1;
		m->replay.at = 0;
		for (; m->replay.at < m->replay.ev.size() && m->replay.ev[m->replay.at].vb <= vb; ++m->replay.at) {
			m->replay.cur[0] = m->replay.ev[m->replay.at].p[0];
			m->replay.cur[1] = m->replay.ev[m->replay.at].p[1];
		}
		m->vb = vb;
		m->frame = frame;
		rt::boot::StateHash sh;
		RtMem* mem = rt::host::Host::snapshot_mem(*m->host);
		for (const RtMemRegion r : {RT_MEM_RAM, RT_MEM_SPR, RT_MEM_VU0_CODE, RT_MEM_VU0_DATA, RT_MEM_VU1_CODE,
		                            RT_MEM_VU1_DATA, RT_MEM_GSPRIV}) {
			uint32_t n = 0;
			const uint8_t* p = rt_mem_region(mem, r, &n);
			if (r == RT_MEM_RAM) sh.add_ee_ram(p, n);
			else sh.add(p, n);
		}
		sh.add(rt::host::Host::snapshot_iop_ram(*m->host), rt::sif::IopSifCmd::kRamSize);
		m->hash = sh.compute(rt::host::Host::snapshot_now(*m->host), rt::host::Host::snapshot_ctx(*m->host));
		return m;
	};
	struct VsBench {  // --make-vs-snapshot's window measurement
		int phase = 0;  // 1 to the round, 2 measuring
		uint64_t started = 0, round_at = 0;
		double cpu0 = 0;
	} vsb;
	bool vs_load_pending = false;  // The first match starts from the file (set after the handshake)
	bool make_vs_ok = false;       // --make-vs-snapshot: the file written and read back
	std::map<uint64_t, uint16_t> make_line;  // --make-vs-snapshot: P1's inputs by the VBLANK they reach the game
	auto make_vs_write = [&](rt::host::Host& h, const MachineSnap& m) -> bool {
		const auto s0 = std::chrono::steady_clock::now();
		std::vector<uint8_t> body;
		if (!machine_bytes(h, m, &body)) {
			std::fprintf(stderr, "rt-boot: --make-vs-snapshot: the state cannot be written (a card file open?)\n");
			return false;
		}
		rt::boot::vssnap::Header hd{};
		hd.build_id = build_id;
		hd.profile_id = profile.id();
		hd.state_hash = m.hash;
		hd.frame = m.frame;
		hd.vblank = m.vb;
		hd.delay = uint32_t(rt::boot::vssnap::kCanonDelay);
		std::string err;
		if (!rt::boot::vssnap::write(make_vs_path, hd, body, &err)) {
			std::fprintf(stderr, "rt-boot: --make-vs-snapshot: %s\n", err.c_str());
			return false;
		}
		// Read back as a lobby run would, and the state hash of what was read.
		rt::boot::vssnap::Header rh{};
		std::vector<uint8_t> rb;
		std::string why;
		std::unique_ptr<MachineSnap> back;
		if (rt::boot::vssnap::read(make_vs_path, build_id, profile.id(), &rh, &rb, &why))
			back = machine_from_bytes(h, rb, rh.vblank, rh.frame, &why);
		const bool ok = back && back->hash == m.hash;
		std::printf("vs-snapshot written %s: vblank %llu start point %llu hash 0x%016llx bytes %zu (+%zu header) profile "
		            "0x%016llx build 0x%016llx read back %s (%.1f ms)\n",
		            make_vs_path.c_str(), (unsigned long long)m.vb, (unsigned long long)m.frame, (unsigned long long)m.hash,
		            body.size(), sizeof(rt::boot::vssnap::Header), (unsigned long long)profile.id(),
		            (unsigned long long)build_id, ok ? "ok" : (why.empty() ? "HASH DIFFERS" : why.c_str()),
		            std::chrono::duration<double>(std::chrono::steady_clock::now() - s0).count() * 1e3);
		std::fflush(stdout);
		return ok;
	};
	cfg.on_checkpoint = [&]() {
		rt::host::Host& h = *hp;
		uint64_t vb = h.time().vblank_count();
		// The in-process machine snapshot is saved and loaded only at a checkpoint outside an
		// interrupt handler (the VBLANK's work below often runs inside the VBLANK handler's code, whose
		// host frames a snapshot cannot hold): the first such checkpoint after the VBLANK's work. A
		// load goes back there; the restored VBLANK's work is done already (its inputs applied), so the
		// next work is the following VBLANK's: a start point's frame is the snapshot's VBLANK + 1. The
		// boot snapshot (--lobby) is the first checkpoint of all, before VBLANK 1: start point 1.
		if (!h.kernel().in_handler()) {
			if (load_next) {
				const MachineSnap& m = *load_next;
				load_next = nullptr;
				const uint64_t from = vb;
				const bool ok = machine_load(h, m);
				vb = h.time().vblank_count();
				last_vblank = vb;
				std::printf("snapshot load at vblank %llu: %s, at vblank %llu (start point %llu)\n", (unsigned long long)from,
				            ok ? "ok" : "REFUSED", (unsigned long long)vb, (unsigned long long)m.frame);
				std::fflush(stdout);
				if (ok) return false;  // the guest code on the host stack unwinds (Host::load_state)
			}
			if (lobby_obj && net && !snap_boot && !save_want && vb == 0) save_want = &snap_boot;
			if (save_want) {
				std::unique_ptr<MachineSnap>* want = save_want;
				save_want = nullptr;
				const auto s0 = std::chrono::steady_clock::now();
				const bool ok = machine_save(h, vb, want);
				if (ok) (*want)->frame = want == &snap_boot ? 1 : vb + 1;
				std::printf("snapshot %s at vblank %llu: %s start point %llu hash 0x%016llx (%.1f ms; %.2f s after the launch, "
				            "%.2f after the match's start)\n",
				            want == &snap_boot ? "boot" : want == &snap_select ? "select" : "test", (unsigned long long)vb,
				            ok ? "ok" : "REFUSED", ok ? (unsigned long long)(*want)->frame : 0ull,
				            ok ? (unsigned long long)(*want)->hash : 0ull,
				            std::chrono::duration<double>(std::chrono::steady_clock::now() - s0).count() * 1e3,
				            rt::net::steady_now() - t_launch, om ? rt::net::steady_now() - om->t0 : 0.0);
				std::fflush(stdout);
				// --make-vs-snapshot: the file, read back and checked; then the run ends.
				if (make_vs && want == &snap_select) {
					if (ok) make_vs_ok = make_vs_write(h, **want);
					if (!make_vs_ok || !make_bench) return true;
					// On into a CPU round for the window's measurement (the run ends there).
					cover = std::make_unique<rt::boot::cover::CoverBot>();
					cover->matches = 1;
					cover->health = 100;
					cover->first_row = 3;  // (0x449210's row 3: a stage of the online random pick)
					vsb.phase = 1;
					vsb.started = vb;
					std::printf("make-vs-snapshot: on into a CPU round to measure the rollback window\n");
					std::fflush(stdout);
				}
			}
			// --rollback-bench: this VBLANK's snapshot into the ring; a rollback of DEPTH VBLANKs when due.
			if (rbench.save_due && rbench.save_due == vb) {
				rbench.save_due = 0;
				const auto s0 = std::chrono::steady_clock::now();
				std::unique_ptr<MachineSnap>& slot = rb_ring[vb % rbench.ring()];
				const bool ok = machine_save(h, vb, &slot, rbench.reuse, false, rbench.incremental);
				const double sm = rt::boot::RollbackBench::ms_since(s0);
				if (ok && rbench.incremental && h.ring()) {
					const rt::host::PageRing::Stats& rs = h.ring()->stats();
					if (rs.full_saves == 1 && rs.saves == 1) {
						rbench.ring_page = h.ring()->page_size();
						rbench.ring_method = rt::os::WriteTrack::method();
					} else if (!rbench.target) {
						rbench.ring_save_ms.push_back(double(rs.last_save_ns) * 1e-6);
						rbench.ring_save_pages.push_back(double(rs.last_save_pages));
					}
					rbench.ring_bytes = h.ring()->bytes();
					if (h.ram_track()) rbench.ring_faults = h.ram_track()->faults();
					rbench.ring_saves = rs.saves;
				}
				if (rbench.target) {
					rbench.save_resim_ms.push_back(sm);
					rbench.resim_save_ms += sm;
				} else rbench.save_ms.push_back(sm);
				if (rbench.target == vb) {
					const double all = rt::boot::RollbackBench::ms_since(rbench.t_load);
					rbench.resim_ms.push_back(all);
					rbench.resim_net_ms.push_back(all - rbench.resim_save_ms);
					std::printf("rollback-bench vblank %llu depth %llu resim %.2f ms (saves %.2f ms) scene %x\n",
					            (unsigned long long)vb, (unsigned long long)rbench.depth, all, rbench.resim_save_ms,
					            h.read32(0x005f2420u));
					rbench.target = 0;
				} else if (ok && rbench.trigger(vb)) {
					const uint64_t back = vb - rbench.depth;
					MachineSnap* m = rb_ring[back % rbench.ring()].get();
					if (m && m->vb == back) {
						// The GS thread's queued frames first, timed apart (a rollback session need not wait
						// for them: they are presentation; machine_load drains them for its own reasons).
						const auto d0 = std::chrono::steady_clock::now();
#if RT_BOOT_RENDER
						if (metal) metal->sync();
#endif
						rbench.drain_ms.push_back(rt::boot::RollbackBench::ms_since(d0));
						const auto l0 = std::chrono::steady_clock::now();
						const bool lok = machine_load(h, *m);
						rbench.load_ms.push_back(rt::boot::RollbackBench::ms_since(l0));
						if (lok && rbench.incremental && h.ring()) {
							rbench.ring_load_ms.push_back(double(h.ring()->stats().last_restore_ns) * 1e-6);
							rbench.ring_load_pages.push_back(double(h.ring()->stats().last_restore_pages));
						}
						rbench.done = vb;
						if (lok) {
							rbench.target = vb;
							rbench.resim_save_ms = 0;
							// --sim-skip resim: the loaded VBLANK's render phase is a re-run's too.
							if (simskip.resim_only) simskip.clear_flags(h);
							rbench.t_load = std::chrono::steady_clock::now();
							vb = h.time().vblank_count();
							last_vblank = vb;
							return false;  // the guest code unwinds (Host::load_state)
						}
					}
				}
			}
			// This VBLANK's snapshot into the session's ring; a wrong prediction loads the one before
			// it and the frames up to this one run again (re-run frames: rbc.target).
			if (rbc.on && rbc.save_due && rbc.save_due == vb) {
				rbc.save_due = 0;
				const auto s0 = std::chrono::steady_clock::now();
				std::unique_ptr<MachineSnap>& slot = rb_slots[vb % rt::boot::rb::kRingSlots];
				const bool ok = machine_save(h, vb, &slot, true, false, true);
				if (!rbc.target && rbc.armed) rbc.save_ms.push_back(rt::boot::RollbackBench::ms_since(s0));
				if (ok) {
					rbc.last_saved = vb;
					rbc.armed = true;
				} else if (!rbc.refused++) {  // (the run's last VBLANK: the host is stopping)
					std::printf("rollback snapshot refused at vblank %llu (no prediction until one is taken)\n",
					            (unsigned long long)vb);
				}
				if (rbc.target && vb >= rbc.target) {  // the re-run reached the live frame
					const double all = rt::boot::RollbackBench::ms_since(rbc.t_load);
					const uint64_t n = rbc.target - rbc.from + 1;
					rbc.rerun_ms.push_back(all / double(n));
					rbc.cpu_rb += rt::os::thread_cpu_seconds() - rbc.cpu_load;
					rbc.target = 0;
				}
				if (!rbc.target && ok) {  // (a refused save: the host stops; the wrong frame stays unverified)
					const uint64_t w = net ? net->take_rollback() : rbc.tq.take_wrong();
					if (w != rt::boot::rb::kNone) {
						MachineSnap* m = w ? rb_slots[(w - 1) % rt::boot::rb::kRingSlots].get() : nullptr;
						const bool have = w <= vb && m && m->vb == w - 1 && m->host && h.ring_holds(*m->host);
						bool lok = false;
						const double c0 = rt::os::thread_cpu_seconds();
						// RT_DBG_RB_DRAIN=1 (measurement): the GS thread's queued frames first, timed apart (such a load
						// drains and puts the producers' numbers back; by default a rollback's load does neither).
						const auto d0 = std::chrono::steady_clock::now();
#if RT_BOOT_GS_HW
						if (have && metal && std::getenv("RT_DBG_RB_DRAIN")) metal->sync();
#endif
						rbc.drain_ms.push_back(rt::boot::RollbackBench::ms_since(d0));
						const auto l0 = std::chrono::steady_clock::now();
						if (have) lok = machine_load(h, *m, true);
						if (!lok) {
							// Never seen: the ring always holds the frame before a wrong one (rollback.h
							// kMaxWindow). The two games would go apart: the match ends as a desync.
							++rbc.failures;
							std::printf("rollback FAILED at vblank %llu: no snapshot of vblank %llu in the ring\n",
							            (unsigned long long)vb, (unsigned long long)(w - 1));
							std::fflush(stdout);
							if (net) {
								net_end = rt::boot::net::Result::Desync;
								net->quit(rt::boot::net::Session::kDesync);
							}
							return true;
						}
						rbc.load_ms.push_back(rt::boot::RollbackBench::ms_since(l0));
						const uint64_t depth = vb - w + 1;
						++rbc.rollbacks;
						rbc.rerun += depth;
						rbc.max_depth = std::max(rbc.max_depth, depth);
						++rbc.depth[std::min<uint64_t>(depth, rt::boot::rb::kRingSlots)];
						rbc.d_state.drop_from(w);
						rbc.d_logic.drop_from(w);
						rbc.d_rec.drop_from(w);
						rbc.target = vb;
						rbc.from = w;
						rbc.t_load = std::chrono::steady_clock::now();  // the re-run's time: from the load's end
						rbc.cpu_load = c0;
						// The loaded VBLANK's render phase is a re-run's too (skipped in a round).
						if (h.read32(rt::boot::SimSkip::kSceneWord) == 0x00080004u) simskip.clear_flags(h);
						vb = h.time().vblank_count();
						last_vblank = vb;
						return false;  // the guest code unwinds (Host::load_state)
					}
				}
			}
			// The first match starts at VS select from the file: read into a snapshot of this
			// machine after the boot snapshot (start point 1, for a later opponent), its state hash
			// checked, and loaded here (the first checkpoint, before VBLANK 1's work).
			if (vs_load_pending && snap_boot && !save_want) {
				vs_load_pending = false;
				const auto s0 = std::chrono::steady_clock::now();
				std::string err;
				std::unique_ptr<MachineSnap> m = machine_from_bytes(h, vs_body, vs_hdr.vblank, vs_hdr.frame, &err);
				if (m && m->hash != vs_hdr.state_hash) err = "the state hash differs from the file's";
				vs_body.clear();
				vs_body.shrink_to_fit();
				bool ok = false;
				if (m && err.empty()) {
					snap_select = std::move(m);
					ok = machine_load(h, *snap_select);
#if RT_BOOT_RENDER
					if (ok && metal && rtap && snap_select->vram.size() == rt::gs::LocalMemory::kBytes) {
						metal->call([t = rtap.get(), v = snap_select->vram.data()] { t->ren.load_memory(v); });
						metal->sync();
					}
#endif
					snap_select->vram.clear();
					snap_select->vram.shrink_to_fit();
					vb = h.time().vblank_count();
					last_vblank = vb;
				}
				std::printf("vs-snapshot load: %s%s, at vblank %llu (start point %llu) hash 0x%016llx (%.1f ms; %.2f s after the "
				            "launch, %.2f after the match's start)\n",
				            ok ? "ok" : "REFUSED ", ok ? "" : err.empty() ? "the load" : err.c_str(),
				            (unsigned long long)vb, (unsigned long long)vs_hdr.frame,
				            (unsigned long long)vs_hdr.state_hash,
				            std::chrono::duration<double>(std::chrono::steady_clock::now() - s0).count() * 1e3,
				            rt::net::steady_now() - t_launch, om ? rt::net::steady_now() - om->t0 : 0.0);
				std::fflush(stdout);
				if (ok) return false;  // the guest code unwinds (Host::load_state)
				// Refused (never seen: the file's identity and bytes were checked): the peer starts at
				// select, this side at the boot; the first hash compare ends the match (a desync).
				snap_select.reset();
			}
		}
		if (asset) asset->set_vblank(uint32_t(vb));
		if (hud_vblank) hud_vblank->store(vb);
		if (measure_vblank) measure_vblank->store(vb);
		if (watchdog_s > 0) {
			wd_stamp.store(mono_ns(), std::memory_order_relaxed);
			wd_vblank.store(vb, std::memory_order_relaxed);
		}
		if (const int req = g_dump_request.exchange(0, std::memory_order_relaxed))
			write_dump(req == 2 ? "watchdog" : "signal");
		if (h.kernel().current_thread() != 0) {
			last_ran_vb = vb;
			stall_reported = false;
		}
		if (h.stats().misses != last_misses) {
			last_misses = h.stats().misses;
			std::fprintf(stderr,
			             "rt-boot: dispatch miss at vblank %llu: no translated code at a guest PC; thread %d ended "
			             "(rerun the translator with this entry: the report's learned lines)\n",
			             (unsigned long long)vb, h.last_ended_thread());
			if (stall_vblanks > 0) write_dump("dispatch-miss");
		}
		if (stall_vblanks > 0 && !stall_reported && vb - last_ran_vb >= uint64_t(stall_vblanks)) {
			stall_reported = true;
			write_dump("no-ee-progress");
		}
		if (frz_until) {  // a freeze noted: where the EE is, at every checkpoint for 60 VBLANKs
			++frz_pcs[h.ctx().pc & ~uint32_t(RC_PC_UNWIND)];
			++frz_threads[h.kernel().current_thread()];
			if (vb >= frz_until) {
				frz_until = 0;
				std::vector<std::pair<uint32_t, uint32_t>> top(frz_pcs.begin(), frz_pcs.end());
				std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
				std::string l = "rt-boot: freeze: EE PCs at checkpoints (pc:count)";
				char b[64];
				for (size_t i = 0; i < top.size() && i < 16; ++i) {
					std::snprintf(b, sizeof b, " 0x%08x:%u", top[i].first, top[i].second);
					l += b;
				}
				l += "; threads (id:count)";
				for (const auto& [t, n] : frz_threads) {
					std::snprintf(b, sizeof b, " %d:%u", t, n);
					l += b;
				}
				std::fprintf(stderr, "%s\n", l.c_str());
				write_dump("game-freeze");
				frz_pcs.clear();
				frz_threads.clear();
			}
		}
		if (vb != last_vblank) {
			// A rollback's re-run frame does this VBLANK's simulation only (inputs, the hooks' rule
			// writes, the pads' and the sound's state): no window, no presentation, no sound output, no
			// pacing, no file line but the deferred ones.
			const bool rerun = rbc.target && vb <= rbc.target;
			if (rbc.on || net) rbc.round = h.read32(rt::boot::SimSkip::kSceneWord) == 0x00080004u;
			if (rbc.on) {
				// The ring is needed in rounds and until every frame that used a prediction is final.
				const uint64_t ver = net ? net->verified() : rbc.tq.verified();
				// (a session at window 0 takes no snapshot: it predicts nothing)
				if ((rbc.window > 0 && (rbc.round || vb < rbc.tail_until)) || rbc.target || (rbc.armed && ver < vb))
					rbc.save_due = vb;
				else if (rbc.armed) {
					if (stage_for_speed) stage_for_speed->sync_guest();
					h.ring_reset();  // RAM untracked outside rollback
					rbc.armed = false;
				}
			}
			// Snapshots due after this VBLANK's work (saved at the next checkpoint outside a handler).
			if (snap_test_save && vb == snap_test_save && !msnap) save_want = &msnap;
			rbench.on_vblank(vb);
			if (snap_test_load && vb == snap_test_load && msnap && !snap_test_done) {
				snap_test_done = true;
				load_next = msnap.get();
			}
			// --lobby: VS character select, the first VBLANK after the autopilot is done (the same on
			// every machine: the autopilot's presses come from guest words only).
			if (((lobby_obj && net) || make_vs) && !snap_select && !save_want && om && om->ap.done() && !rerun)
				save_want = &snap_select;
			last_vblank = vb;
			if (om && !rerun) om->read(h);
			{
				// The crash report's context line, and the guest-freeze check.
				const uint32_t ctr = h.read32(kGameFrameCounter), scene = h.read32(0x005f2420u);
				char cl[200];
				std::snprintf(cl, sizeof cl, "vblank %llu wall %.1f s scene 0x%x sub 0x%x game frame %u ee thread %d pc 0x%08x",
				              (unsigned long long)vb,
				              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
				              scene & 0xFFFFu, scene >> 16, ctr, h.kernel().current_thread(),
				              h.ctx().pc & ~uint32_t(RC_PC_UNWIND));
				rt::os::crash_context(cl);
				RtDmacStats frz_ds{};
				rt_dmac_stats(h.dmac(), &frz_ds);
				const uint64_t ipu_q = frz_ds.qwords[RT_DMAC_TO_IPU];
				const bool movie = ipu_q != frz_ipu;
				frz_ipu = ipu_q;
				if (ctr != frz_ctr) {
					if (frz_noted)
						std::fprintf(stderr, "rt-boot: freeze: over at vblank %llu (the game's frame counter moves again, "
						                     "%llu VBLANKs)\n",
						             (unsigned long long)vb, (unsigned long long)(vb - frz_since));
					frz_armed = frz_ctr != 0 || frz_armed;
					frz_ctr = ctr;
					frz_since = vb;
					frz_noted = false;
				} else if (movie && !frz_noted) {
					frz_since = vb;  // a movie plays
				} else if (stall_vblanks > 0 && frz_armed && !frz_noted && vb - last_ran_vb < 2 &&
				           vb - frz_since >= kFreezeVblanks) {
					frz_noted = true;
					frz_until = vb + 60;
					std::fprintf(stderr, "rt-boot: freeze: the game's frame counter (0x%08x = %u) has not moved for %llu "
					                     "VBLANKs while EE threads run; %s\n",
					             kGameFrameCounter, ctr, (unsigned long long)(vb - frz_since), cl);
				}
			}
			{
				const bool m = om && !om->ap.done();  // The boot behind the cover is silent
				if (m != audio_out_muted && audio) {
					std::printf("audio output %s at vblank %llu\n", m ? "muted (the boot behind the cover)" : "on",
					            (unsigned long long)vb);
					std::fflush(stdout);
				}
				audio_out_muted = m;
				if (amix) amix->set_bgm_muted(m);
			}
			if (sprobe.on() && !rerun) sprobe.probe(vb, h.time().now(), h.ctx(), h.read32(0x005f2420u));
			// The state hash (state_hash.h) before anything of this VBLANK touches the guest:
			// --state-hash's line and the lockstep session's desync check.
			// The file gets the whole state; the session a slice (vb / every) % slices of it each time.
			// (none for the session during the direct way's run, which is not exchanged; its hashes start there)
			const bool sh_file = shash_out && vb % shash_every == 0,
			           sh_net = net && vb % net_hash_every == 0 && !(om && om->prerun(vb));
			if (rbc.on && (sh_file || sh_net)) {
				// The session's hash is the logic hash (logic_hash.h: equal whether a frame was drawn
				// or re-run without its render phase); the file's line waits until the frame is final.
				const auto sh0 = std::chrono::steady_clock::now();
				if (sh_file) {
					const uint64_t hv = shash.compute(h.time().now(), h.ctx(), 0, 1, true);
					char b[160];
					std::snprintf(b, sizeof b, "%llu %llu %016llx %x\n", (unsigned long long)vb,
					              (unsigned long long)h.time().now(), (unsigned long long)hv, h.read32(0x005f2420u));
					rbc.d_state.put(vb, b);
				}
				if (sh_net) {
					uint32_t ram_size = 0;
					const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
					net->local_hash(vb, lhash.compute(h.time().now(), h.ctx(), ram, ram_size, simskip.game_rand(h)));
				}
				shash_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - sh0).count();
			} else if (sh_file || sh_net) {
				const auto sh0 = std::chrono::steady_clock::now();
				// Between two O3e builds, the session's hash leaves out the host's notes (guest_only).
				const bool go = net && net->guest_hash();
				const uint64_t hv = sh_file ? shash.compute(h.time().now(), h.ctx(), 0, 1, go) : 0;
				if (sh_file)
					std::fprintf(shash_out, "%llu %llu %016llx %x%s\n", (unsigned long long)vb,
					             (unsigned long long)h.time().now(), (unsigned long long)hv, h.read32(0x005f2420u),
					             shash_parts ? shash.parts(h.ctx()).c_str() : "");
				if (sh_net && net->logic_hash_session()) {
					// Between two O5d builds every session compares the logic hash (a lockstep session too:
					// after a rollback match the peers' render state differs, and a rematch may continue there).
					uint32_t ram_size = 0;
					const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
					net->local_hash(vb, lhash.compute(h.time().now(), h.ctx(), ram, ram_size, simskip.game_rand(h)));
				} else if (sh_net)
					net->local_hash(vb, net_hash_slices <= 1 && sh_file
					                        ? hv
					                        : shash.compute(h.time().now(), h.ctx(), uint32_t(vb / net_hash_every),
					                                        net_hash_slices, go));
				shash_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - sh0).count();
			}
			if (page_dump.on() && !rerun) {
				uint32_t ram_size = 0;
				const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
				page_dump.dump(vb, h.time().now(), ram, ram_size);
			}
			if (logic_out && vb % logic_every == 0) {
				uint32_t ram_size = 0;
				const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
				std::string lp;
				const uint64_t lv = lhash.compute(h.time().now(), h.ctx(), ram, ram_size, simskip.game_rand(h),
				                                  shash_parts ? &lp : nullptr);
				if (rbc.on) {  // Written once the frame is final
					char b[160];
					std::snprintf(b, sizeof b, "%llu %llu %016llx %x", (unsigned long long)vb, (unsigned long long)h.time().now(),
					              (unsigned long long)lv, h.read32(0x005f2420u));
					rbc.d_logic.put(vb, b + lp + "\n");
				} else
					std::fprintf(logic_out, "%llu %llu %016llx %x%s\n", (unsigned long long)vb,
					             (unsigned long long)h.time().now(), (unsigned long long)lv, h.read32(0x005f2420u), lp.c_str());
			}
			if (ram_dump_every && vb % ram_dump_every == 0 && vb >= ram_dump_from && vb <= ram_dump_to && !rerun &&
			    (ram_dump_at.empty() || ram_dump_at.count(vb))) {
				uint32_t ram_size = 0;
				const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
				char name[64];
				std::snprintf(name, sizeof name, "/ram-%llu.bin", (unsigned long long)vb);
				if (std::FILE* f = std::fopen((ram_dump_dir + name).c_str(), "wb")) {
					std::fwrite(ram, 1, ram_size, f);
					const uint64_t g = simskip.game_rand(h);  // the game's rand() state after the RAM
					std::fwrite(&g, 8, 1, f);
					std::fwrite(&h.ctx(), 1, offsetof(RcEe, vtab_r), f);  // then the register file
					std::fclose(f);
				}
			}
			if (simskip_on || !render_cycles_path.empty() || simskip.model) {
				simskip.in_resim = (rbench.target != 0 && vb < rbench.target) || (rbc.target != 0 && vb < rbc.target);
				simskip.on_vblank(h, vb);
			}
			if (texlog) texlog->vb = vb;
#if RT_BOOT_RENDER
			if (rtap && !rerun) {
				// The scene key (as --gs-census keys it) for rt_render's refusals and --render auto.
				static uint32_t last_key = ~0u;
				const uint32_t sc = h.read32(0x005f2420u);
				// The movie state 0x5f34c0: 1 idle, 2 requested or playing; 0 before the game set it
				// (VBLANK 1-6 of the boot, which is no movie: R3).
				const uint32_t mst = h.read32(0x005f34c0u) & 0xFFFFu;
				const bool movie = mst != 1u && mst != 0u;
				const uint32_t key = (sc & 0xFFu) | ((sc >> 8) & 0xFF00u) | (movie ? 0x10000u : 0u);
				if (key != last_key) {
					last_key = key;
					if (trace_scene) std::printf("render scene key 0x%05x vblank %llu\n", key, (unsigned long long)vb);
					metal->call([t = rtap.get(), key] { t->scene(key); });
					if (rtap->auto_mode) {
						const bool ours = rtap->listed(key);
						if (ours != render_ours) {
							render_ours = ours;
							if (!ours || metal->upscale() != 1.0f) {
								if (ours) pin_scale = metal->upscale();
								metal->set_output(0, 0, ours ? 1.0f : pin_scale);
							}
						}
					}
				}
			}
#endif
			if (census && !rerun) {
				// Scene id and substate (0x5f2420 low and high halves, 8 bits each) and, while the
				// movie player runs, 0x10000.
				const uint32_t sc = h.read32(0x005f2420u);
				const bool movie = (h.read32(0x005f34c0u) & 0xFFFFu) != 1u;
				census->set_vblank(vb, (sc & 0xFFu) | ((sc >> 8) & 0xFF00u) | (movie ? 0x10000u : 0u));
			}
			uint16_t scripted = 0;
			for (const Press& p : presses)
				if (vb >= p.at && vb < p.at + p.dur) scripted |= p.mask;
			const bool replaying = !replay.ev.empty() || !replay_path.empty();
			// --net: this side's column, read `delay` VBLANKs ahead so that the frame it is applied
			// at is the file's (a match from a replay applies the file's inputs at its VBLANKs).
			if (replaying && net) {
				if (!rerun) {
					replay.advance(vb + uint64_t(net->delay()));
					scripted |= replay.column(net->local_port());
				}
			} else if (replaying) {
				scripted |= replay.at_vblank(vb);
				if (replay.two && !rbc.test) set_pad2(vb, replay.cur[1]);
			}
			if (cover && !net) {  // The coverage bot's writes (any frame) and pads (live, not replaying)
				rt::boot::online::GuestView cg;
				const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
				cg.scene = uint16_t(sc);
				cg.sub = uint16_t(sc >> 16);
				cg.cursor = uint8_t(h.read32(rt::boot::online::kMenuCursor & ~3u) >> (8 * (rt::boot::online::kMenuCursor & 3u)));
				cg.scroll = uint16_t(h.read32(rt::boot::online::kMenuScroll & ~3u) >> (8 * (rt::boot::online::kMenuScroll & 3u)));
				cg.mode = uint8_t(h.read32(rt::boot::online::kSessionMode & ~3u) >> (8 * (rt::boot::online::kSessionMode & 3u)));
				for (uint32_t s = 0; s < 2; ++s) {
					cg.sel_state[s] = h.read32(rt::boot::online::kSelectState + s * rt::boot::online::kSelectStride);
					cg.sel_picks[s] = uint16_t(h.read32((rt::boot::online::kSelectPicks + 2 * s) & ~3u) >> (16 * (s & 1u)));
				}
				auto rd = [&](uint32_t a) { return h.read32(a); };
				if (!rerun) cover->track(vb, cg);
				cover->apply(cg, rd, [&](uint32_t a, uint32_t n, uint32_t v) { rt_mem_write(h.mem(), a, n, v); });
				if (!rerun && !replaying) {
					uint16_t cp[2];
					cover->pads(vb, cg, rd, cp);
					scripted |= cp[0];
					set_pad2(vb, cp[1]);
				}
				if (!rerun && !replaying && cover->done()) {
					std::printf("cover done vblank %llu matches %d\n", (unsigned long long)vb, cover->selects() - 1);
					std::fflush(stdout);
					return true;
				}
			}
			if (vsb.phase && !rerun) {  // --make-vs-snapshot's window measurement
				const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
				const bool round = (sc & 0xffffu) == 4u && (sc >> 16) == 8u;
				if (vsb.phase == 1 && round && !vsb.round_at) vsb.round_at = vb;
				if (vsb.phase == 1 && vsb.round_at && vb >= vsb.round_at + 60) {
					rbench.from = vb + 2;
					rbench.to = vb + 601;
					vsb.phase = 2;
				}
				if (vsb.phase == 2 && vb == rbench.from) vsb.cpu0 = rt::os::thread_cpu_seconds();
				const bool late = vb > vsb.started + 9000;  // no round within 2.5 minutes
				if ((vsb.phase == 2 && vb > rbench.to + 3 && !rbench.target) || late) {
					rt::boot::rb::WindowFile wf;
					wf.build = build_id;
					wf.profile = profile.id();
					wf.machine = rt::os::machine_id();
					double sum_load = 0, sum_resim = 0;
					for (double x : rbench.load_ms) sum_load += x;
					for (double x : rbench.resim_ms) sum_resim += x;
					wf.frames = vsb.phase == 2 ? vb - rbench.from : 0;
					wf.rollbacks = rbench.load_ms.size();
					auto med = [](std::vector<double> v) {
						if (v.empty()) return 0.0;
						std::sort(v.begin(), v.end());
						return v[v.size() / 2];
					};
					if (wf.frames >= 300 && wf.rollbacks >= 20) {
						const double cpu_ms = (rt::os::thread_cpu_seconds() - vsb.cpu0) * 1e3;
						wf.live_ms = (cpu_ms - sum_load - sum_resim) / double(wf.frames);
						wf.load_ms = med(rbench.load_ms);
						wf.rerun_ms = med(rbench.resim_ms) / double(rbench.depth);
						wf.save_ms = med(rbench.save_ms);
						wf.window = rt::boot::rb::window_for(wf.live_ms, wf.load_ms, wf.rerun_ms);
					}
					const std::string wpath = make_vs_path + ".window";
					const bool wok = wf.window >= 0 && rt::boot::rb::write_window_file(wpath, wf);
					std::printf("make-vs-snapshot window %d live_ms %.2f load_ms %.2f rerun_frame_ms %.2f save_ms %.2f machine %s "
					            "frames %llu rollbacks %llu: %s %s\n",
					            wf.window, wf.live_ms, wf.load_ms, wf.rerun_ms, wf.save_ms, wf.machine.c_str(),
					            (unsigned long long)wf.frames,
					            (unsigned long long)wf.rollbacks, wok ? "written" : "NOT MEASURED", wpath.c_str());
					std::fflush(stdout);
					if (!wok) std::remove(wpath.c_str());
					return true;
				}
			}
			in_scripted = scripted;
			in_replaying = replaying;
			if (!rerun) probe_tick(vb);
			if (prof_to) {
				if (vb == prof_from) h.vu1_profile_begin();
				if (vb == prof_to) {
					std::fputs(h.vu1_profile_report().c_str(), stdout);
					std::fflush(stdout);
				}
			}
			if (!cap_dir.empty()) {
				if (vb == cap_at && !h.vu1_capture_begin(cap_dir))
					std::fprintf(stderr, "rt-boot: --vu1-capture: cannot write %s/calls.bin\n", cap_dir.c_str());
				if (vb == cap_at + 1) h.vu1_capture_end();
			}
			if (!cap0_dir.empty()) {
				if (vb == cap0_at && !h.vu0_capture_begin(cap0_dir))
					std::fprintf(stderr, "rt-boot: --vu0-capture: cannot write %s/calls.bin\n", cap0_dir.c_str());
				if (vb == cap0_at + 1) h.vu0_capture_end();
			}
			if (!n12a_dir.empty() && (vb == n12a_at || vb == n12a_at + 1)) {
				// --n12a-capture (n12a_capture.h): both ends of VBLANK n12a_at.
				const bool begin = vb == n12a_at;
				const char* tag = begin ? "begin" : "end";
				std::error_code ec;
				if (begin) std::filesystem::create_directories(n12a_dir, ec);
				uint32_t ram_size = 0;
				const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
				bool ok = ram && rt::boot::write_file(n12a_dir + "/ee_" + tag + ".bin", ram, ram_size);
				if (gs_mode == "soft")
					ok = rt::boot::write_file(n12a_dir + "/vram_" + tag + ".bin", soft.vram(), rt::gs::SoftGs::kVramBytes) && ok;
				if (begin) {
					ok = gslog.open((n12a_dir + "/gs.bin").c_str()) && ok;
					ok = h.vu0_capture_begin(n12a_dir) && ok;
				} else {
					gslog.close();
					h.vu0_capture_end();
					if (gs_mode == "soft") ok = write_png(n12a_dir + "/frame.png", soft.read_frame(true)) && ok;
				}
				std::fprintf(stderr, "rt-boot: --n12a-capture %s at vblank %llu: %s\n", tag, (unsigned long long)vb,
				             ok ? "written" : "FAILED");
			}
			if (time_every && vb % time_every == 0) {
				const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
				const auto& hs = h.stats();
				std::printf("time vblank %llu wall %.3f vu1_starts %llu aot_runs %llu aot_fallbacks %llu aot_exits %llu "
				            "vu0_calls %llu vu0_aot_runs %llu vu0_aot_fallbacks %llu\n",
				            (unsigned long long)vb, s, (unsigned long long)hs.vu1_starts, (unsigned long long)hs.vu1_aot_runs,
				            (unsigned long long)hs.vu1_aot_fallbacks, (unsigned long long)hs.vu1_aot_exits,
				            (unsigned long long)hs.vu0_calls, (unsigned long long)hs.vu0_aot_runs,
				            (unsigned long long)hs.vu0_aot_fallbacks);
				std::fflush(stdout);
			}
			if (trace_scene && !rerun) {
				static uint32_t last_scene = ~0u;
				const uint32_t sc = h.read32(0x005f2420u);  // scene id (low 16) and substate (high 16)
				if (sc != last_scene) {
					std::printf("scene vblank %llu scene 0x%x sub 0x%x\n", (unsigned long long)vb, sc & 0xFFFFu, sc >> 16);
					std::fflush(stdout);
					last_scene = sc;
				}
			}
			for (const auto& [addr, val] : hold_words) rt_mem_write(h.mem(), addr, 4, val);
			for (const Poke& pk : pokes)
				if (pk.vb == vb) rt_mem_write(h.mem(), pk.addr, pk.bytes, pk.value);
			if (!trace_words.empty() && !rerun) {
				static std::vector<uint32_t> last_words;
				if (last_words.size() != trace_words.size()) last_words.assign(trace_words.size(), 0xDEADBEEFu);
				for (size_t i = 0; i < trace_words.size(); ++i) {
					const uint32_t w = h.read32(trace_words[i]);
					if (w == last_words[i]) continue;
					std::printf("word vblank %llu 0x%08x = 0x%08x\n", (unsigned long long)vb, trace_words[i], w);
					last_words[i] = w;
				}
				std::fflush(stdout);
			}
			bool fed = rerun;  // (a re-run frame takes no new input)
#if RT_BOOT_WINDOW
			if (win && !rerun) {
				poll_window(vb, false);  // also pumps the window's events
				fed = true;
				online_overlay(vb);
				if (win->menu_req) {  // single play: Esc's pause menu (online, Esc is the leave prompt)
					win->menu_req = false;
					if (!om && !net && pause_menu(vb)) return true;
				}
				if (win->quit && from_launcher && !om && !net) lobby_exit = 22;  // the window closed: quit all
				// Interlaced field mode alternates the field every VBLANK; showing both makes the
				// picture bounce by half a line, so show one field parity only (30 updates/s at most).
#if RT_BOOT_GS_HW
				if (metal) {
					// The field the GS shows next, as the pin's MTGS passes it: CSR.FIELD read at
					// VBLANK start, before the GS vsync swaps it [V MTGS.cpp:522, Counters.cpp:564-581].
					const uint32_t csr = h.read32(0x12001000u);
					metal->vsync((csr & 0x2000u) ? 0u : 1u);
					if (latency_on) vsync_vb[metal->stats().vsyncs] = vb;
					follow_output(vb);
				} else
#endif
				if ((vb & 1u) == 0) win->show(soft.read_frame(true));
				if (win->quit) return true;
				if (meter.on_vblank(wall_now(), flips.flips != last_flips) && title_stats) {  // (else the title stays)
					char title[256];
					std::snprintf(title, sizeof title, "TTT-Native%s | %.1f VBLANK/s | %.1f fps%s%s",
					              gs_mode == "soft" ? "" : (" (" + gs_mode + ")").c_str(), meter.vblank_rate(), meter.frame_rate(),
					              unpaced ? " | unpaced" : "", net_title.c_str());
					SDL_SetWindowTitle(win->win, title);
				}
				last_flips = flips.flips;
			}
#endif
#if RT_BOOT_GS_HW
			if (metal && !win && !rerun) {
				const uint32_t csr = h.read32(0x12001000u);
				metal->vsync((csr & 0x2000u) ? 0u : 1u);
				if (latency_on) vsync_vb[metal->stats().vsyncs] = vb;
				follow_output(vb);
			}
#endif
			if (rbc.test) {
				// O5c sync test: pad 1 from the replay at once, pad 2 through the input queue: its inputs
				// "arrive" LAG frames late in a round once the ring holds the previous frame (predicted
				// until then), at once elsewhere; a wrong prediction rolls back at this VBLANK's snapshot.
				if (!rerun) {
					const int win_now = rbc.round && rbc.armed && rbc.last_saved + 1 == vb ? rbc.window : 0;
					if (rbc.round) ++rbc.live_round;
					const uint64_t upto = vb >= uint64_t(win_now) ? vb - uint64_t(win_now) : 0;
					for (uint64_t k = rbc.tq.have(); k <= upto; ++k) rbc.tq.put(k, replay.value_at(k, rb_test_port));
					if (rbc.round && !rbc.tq.known(vb)) ++rbc.predicted;
				}
				const uint16_t late = rbc.tq.use(vb);
				const uint16_t io[2] = {rb_test_port == 0 ? late : uint16_t(scripted), rb_test_port == 1 ? late : replay.cur[1]};
				set_pads(io);
				rb_record(vb);
				if (!rerun) rb_flush(rbc.tq.verified());
			} else if (!fed && (!presses.empty() || replaying || record || probe_mask || make_vs || cover)) {
				const uint16_t pb = probe_now(vb);
				set_pad(vb, uint16_t(scripted | pb), 0, pb);
			}
			if (rerun) {
				// (a re-run frame: no pause, no room)
			} else if (om && lobby_obj && net && room_pause) {
				// --lobby: this player leaves: the session pauses at a VBLANK both reach with the
				// same state (net_session.h request_pause), and both go back to the room there.
				if (om->leave && !om->pause_asked && !om->prerun(vb)) {
					om->pause_asked = true;
					net->request_pause(vb + uint64_t(net->delay()) + 1);
				}
				const uint64_t pf = net->pause_frame();
				if (pf && vb == pf) {
					auto pump = [&]() -> bool {
#if RT_BOOT_WINDOW
						if (win) {
							win->buttons();
							win->input.drop_taps();  // (not the game's input)
							if (win->quit) return false;
						}
#endif
						return true;
					};
					const rt::boot::net::Result r = net->wait_pause(vb, pump);
					if (r != rt::boot::net::Result::Ok || net->pause_frame() == vb) {
						if (r == rt::boot::net::Result::Aborted) return true;
						net_end = r;
						const int act = room_pause(h, vb, r == rt::boot::net::Result::Ok, om->leave ? 1 : 0);
						if (act == 0) return true;
						if (act == 2) return false;
					}
				}
			} else if (om && om->leave) {
				return true;
			}
			if (make_vs && !rerun) {
				// The lockstep exchange's timing alone (net_session.h with the lobby's default delay):
				// this side's input reaches the game kCanonDelay VBLANKs later; the other pad stays idle.
				make_line[vb + uint64_t(rt::boot::vssnap::kCanonDelay)] = net_local;
				const auto it = make_line.find(vb);
				const uint16_t b = it == make_line.end() ? 0 : it->second;
				if (it != make_line.end()) make_line.erase(it);
				if (b != pad_now) {
					pad_now = b;
					rt::pad::HostInput in;
					in.buttons = b;
					hp->pad().SetInput(0, in);
				}
				record_line(vb);
			}
			if (net && rerun) net_rerun(vb);
			else if (net && om && om->prerun(vb)) {
				// The direct way to VS select (direct_select.h): this VBLANK alone, no input on either pad;
				// the boot's and the main menu's writes at their hooks. The exchange starts at the start point.
				const uint16_t none[2] = {0, 0};
				set_pads(none);
#if RT_BOOT_RENDER
				// Nothing is shown meanwhile (the window keeps the room's last picture for about a second): the
				// presents would hold the run to the display's rate (2.6 s instead of 1.0 s on the iMac).
				// RT_DBG_DIRECT_HIDE=0: shown (the boot cover over the boot).
				static const bool hide = [] {
					const char* e = std::getenv("RT_DBG_DIRECT_HIDE");
					return !(e && *e == '0');
				}();
				const bool show = vb + 1 >= om->direct_until;
				if (hide && rtap && !rtap->auto_mode && metal && om->direct_hidden == show) {
					om->direct_hidden = !show;
					metal->call([t = rtap.get(), show] { t->ren.set_presenting(show); });
				}
#endif
				om->direct.apply(
				    vb, [&](uint32_t a, uint32_t n) { return uint32_t(rt_mem_read(h.mem(), a, n)); },
				    [&](uint32_t a, uint32_t n, uint32_t v) { rt_mem_write(h.mem(), a, n, v); });
				if (vb + 1 == om->direct_until) {
					std::printf("direct select run done at vblank %llu (%.2f s after the handshake)%s\n",
					            (unsigned long long)vb, rt::net::steady_now() - om->t0,
					            om->direct.done() ? "" : ": NOT at VS select");
					std::fflush(stdout);
				}
			} else if (net && !net_apply(vb)) {
				bool closed = false;
#if RT_BOOT_WINDOW
				closed = win && win->quit;
#endif
				if (!(om && lobby_obj && room_pause) || closed) return true;
				const int act = room_pause(h, vb, false, 2);  // the link lost, the peer gone, a desync
				if (act == 0) return true;
				if (act == 2) return false;
				if (!net_apply(vb)) return true;
			}
			// The session's CPU ports (online_play.h CpuControl): both peers write the game's CPU
			// flag at the same VBLANK from the same guest words, after this VBLANK's hash and exchange.
			if (net && net->cpu_mask()) {
				rt::boot::online::GuestView cg;
				const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
				cg.scene = uint16_t(sc);
				cg.sub = uint16_t(sc >> 16);
				cg.mode = uint8_t(h.read32(rt::boot::online::kSessionMode & ~3u) >> (8 * (rt::boot::online::kSessionMode & 3u)));
				if (rt::boot::online::CpuControl::due(cg) && !cpu_noted) {
					cpu_noted = true;
					std::printf("online cpu vblank %llu ports 0x%x level %d\n", (unsigned long long)vb, net->cpu_mask(),
					            net->cpu_level());
					std::fflush(stdout);
				}
				if (!rt::boot::online::CpuControl::due(cg)) cpu_noted = false;
				rt::boot::online::CpuControl::apply(cg, net->cpu_mask(), net->cpu_level(),
				                                     [&](uint32_t a, uint32_t n, uint32_t v) { rt_mem_write(h.mem(), a, n, v); });
			}
			// The online VS rules (online_play.h VsRules: no handicap or stage step, 100 %
			// health, the game's random stage): both peers, the same VBLANKs, after the hash and the
			// exchange.
			if (net && om) {
				rt::boot::online::GuestView vg;
				const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
				vg.scene = uint16_t(sc);
				vg.sub = uint16_t(sc >> 16);
				vg.mode = uint8_t(h.read32(rt::boot::online::kSessionMode & ~3u) >> (8 * (rt::boot::online::kSessionMode & 3u)));
				rt::boot::online::VsRules::apply(
				    vg, [&](uint32_t a) { return h.read32(a); },
				    [&](uint32_t a, uint32_t n, uint32_t v) { rt_mem_write(h.mem(), a, n, v); });
			}
			// The room's match length (online_play.h RoundRule): both peers, the same VBLANKs, from the
			// session's value (0: the game's own, nothing written).
			if (net && net->rounds()) {
				rt::boot::online::GuestView rg;
				const uint32_t sc = h.read32(rt::boot::online::kSceneWord);
				rg.scene = uint16_t(sc);
				rg.sub = uint16_t(sc >> 16);
				rg.mode = uint8_t(h.read32(rt::boot::online::kSessionMode & ~3u) >> (8 * (rt::boot::online::kSessionMode & 3u)));
				if (rt::boot::online::RoundRule::due(rg) && !rounds_noted && !rerun) {
					rounds_noted = true;
					const uint32_t was = (h.read32(rt::boot::online::RoundRule::kOption & ~3u) >>
					                      (8 * (rt::boot::online::RoundRule::kOption & 3u))) & 0xffffu;
					std::printf("online rounds vblank %llu: rounds to win %d (the game's own %u)\n", (unsigned long long)vb,
					            net->rounds(), was + 1);
					std::fflush(stdout);
				}
				if (!rt::boot::online::RoundRule::due(rg)) rounds_noted = false;
				rt::boot::online::RoundRule::apply(rg, net->rounds(),
				                                    [&](uint32_t a, uint32_t n, uint32_t v) { rt_mem_write(h.mem(), a, n, v); });
			}
			// The fight's round wins (a note only: reads): a line whenever a side's count changes.
			if ((net || cover) && !rerun) note_round_wins(h, vb);
			if (trace_speed && vb % 100 == 0 && !rerun) {
				const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
				// The emulation thread's own CPU time: comparable between runs while other
				// processes load the machine (wall time is not).
				const double cpu = rt::os::thread_cpu_seconds();
#if RT_BOOT_GS_HW
				if (metal) {
					static bool timing = false;
					if (!timing) metal->set_gpu_timing(timing = true);
					// The GS thread's busy time and the stage workers' (all three) since the last line.
					static uint64_t worker_ns = 0;
					const uint64_t wn = stage_for_speed ? stage_for_speed->worker_ns() : 0;
					// With our renderer (--render native): its backend's GPU time, and where the GS
					// thread's busy time went: handing frames to the render thread (D3D11's queue
					// full), waiting for stage streams; the render thread's driver calls, present
					// calls and idle time (BackendTimes, rt_render/render.h).
					struct Times {
						uint64_t gpu_ns = 0, gpu_frames = 0, gpu_idle_ns = 0, submit_wait_ns = 0, exec_ns = 0, present_ns = 0, idle_ns = 0;
					};
					static Times last_bt;
					static uint64_t last_stage_wait = 0;
					Times bt;
					uint64_t stage_wait = 0;
#if RT_BOOT_RENDER
					if (rtap) {
						const rt::render::BackendTimes r = rtap->ren.backend_times();
						bt = {r.gpu_ns, r.gpu_frames, r.gpu_idle_ns, r.submit_wait_ns, r.exec_ns, r.present_ns, r.idle_ns};
						stage_wait = rtap->stage_wait_ns.load(std::memory_order_relaxed);
					}
#endif
					auto d = [](uint64_t a, uint64_t b) { return double(a - b) * 1e-6; };
					const uint64_t gpu_frames = bt.gpu_frames - last_bt.gpu_frames;
					std::printf("speed vblank %llu wall %.3f gpu_ms %.1f cpu %.3f gs_busy_ms %.1f workers_ms %.1f gs_submit_wait_ms %.1f "
					            "gs_stage_wait_ms %.1f rt_exec_ms %.1f rt_present_ms %.1f rt_idle_ms %.1f gpu_frames %llu gpu_idle_ms %.1f\n",
					            (unsigned long long)vb, s, metal->gpu_ms() + d(bt.gpu_ns, last_bt.gpu_ns), cpu, metal->busy_ms(),
					            double(wn - worker_ns) * 1e-6, d(bt.submit_wait_ns, last_bt.submit_wait_ns), d(stage_wait, last_stage_wait),
					            d(bt.exec_ns, last_bt.exec_ns), d(bt.present_ns, last_bt.present_ns), d(bt.idle_ns, last_bt.idle_ns),
					            (unsigned long long)gpu_frames, d(bt.gpu_idle_ns, last_bt.gpu_idle_ns));
					worker_ns = wn;
					last_bt = bt;
					last_stage_wait = stage_wait;
				} else
#endif
				std::printf("speed vblank %llu wall %.3f cpu %.3f\n", (unsigned long long)vb, s, cpu);
				// Parts of the guest thread's time since the start (online versus O1: what a
				// re-simulated frame may leave out): the SPU2 limb's render and the state hash.
				std::printf("sim-cost vblank %llu audio_render_s %.3f state_hash_s %.3f\n", (unsigned long long)vb,
				            audio_render_s, shash_s);
				std::fflush(stdout);
			}
			h.pad().Vsync();
			// The live round frame's guest CPU (its snapshot in, the rollbacks' work out): the
			// affordable window (RbCtl::measured).
			if (rbc.on && !rerun) {
				const double c = rt::os::thread_cpu_seconds();
				if (rbc.round && rbc.cpu_last >= 0) rbc.live_cpu_ms.push_back((c - rbc.cpu_last - rbc.cpu_rb) * 1e3);
				rbc.cpu_last = rbc.round ? c : -1;
				rbc.cpu_rb = 0;
			}
			if (latency_on && !rerun) lat.on_pad(steady_s(), vb, pad_now);
			audio_vblank(vb, !rerun);
			if (rerun) {
				// (the rest is presentation and pacing)
			} else {
			// RT_DBG_STALL=EVERY:MS[:FROM] (measurement): the guest thread waits MS ms every EVERY VBLANKs from
			// VBLANK FROM on, as a wait for a late peer does (the simulation is unchanged; headless --realtime
			// moves its timeline by the wait as for a net wait).
			{
				static const std::array<unsigned long long, 3> stall = [] {
					std::array<unsigned long long, 3> r{0, 0, 0};
					if (const char* e = std::getenv("RT_DBG_STALL"))
						std::sscanf(e, "%llu:%llu:%llu", &r[0], &r[1], &r[2]);
					return r;
				}();
				if (stall[0] && stall[1] && vb >= stall[2] && vb % stall[0] == 0) {
					std::this_thread::sleep_for(std::chrono::milliseconds(stall[1]));
					net_shift_s += double(stall[1]) * 1e-3;
				}
			}
#if RT_BOOT_GS_HW
			if (metal && (latency_on || pace_display || !present_log_path.empty())) {
				for (const rt::gs::FrameTiming& f : metal->take_frame_timings()) {
#if RT_BOOT_WINDOW
					if (pace_display) dpacer.on_frame(f.submit, f.presented);
#endif
					if (!present_log_path.empty() && f.presenting) {
						presented_times.push_back(f.presented);
						if (f.presented > f.submit && f.submit > 0) present_lat.push_back((f.presented - f.submit) * 1e3);
					}
					const auto it = vsync_vb.find(f.vsync);
					if (it == vsync_vb.end()) continue;
					lat.on_frame(it->second, {f.submit, f.gs_end, f.drawable_begin, f.drawable_end, f.gpu_done, f.presented});
					if (lat_frames) {
						auto rel = [&](double t) { return t > 0 ? (t - f.submit) * 1000.0 : -1.0; };
						std::fprintf(lat_frames, "%llu %.6f %.3f %.3f %.3f %.3f %.3f %.3f\n", (unsigned long long)it->second,
						             f.submit, rel(f.gs_begin), rel(f.drawable_begin), rel(f.drawable_end), rel(f.gs_end),
						             rel(f.gpu_done), rel(f.presented));
					}
					vsync_vb.erase(vsync_vb.begin(), std::next(it));
				}
			}
#endif
			if (hashing_frames && vb >= fh_from && vb <= fh_to) {
				// The displayed frame (SoftGs: its display circuit; --gs metal: read back after a sync).
				uint64_t hv = 0;
				bool ok = false;
#if RT_BOOT_GS_HW
				if (metal) {
					rt::gs::Frame f;
					ok = metal->read_frame(&f.width, &f.height, &f.rgba);
					if (ok) hv = rt::boot::frame_hash(f.rgba.data(), f.rgba.size());
				} else
#endif
				if (gs_mode == "soft") {
					const rt::gs::Frame f = soft.read_frame(true);
					ok = true;
					hv = rt::boot::frame_hash(f.rgba.data(), f.rgba.size());
				}
				if (ok) {
					if (fh_out) std::fprintf(fh_out, "%llu %016llx\n", (unsigned long long)vb, (unsigned long long)hv);
					const auto r = fh_ref.find(vb);
					if (r != fh_ref.end()) lat.frame_changed(vb, r->second != hv);
					if (fh_prev && vb > fh_from) lat.frame_changed(vb, hv != fh_last);
					fh_last = hv;
				}
			}
			if (latency_on) lat_flush(vb);
			if (!frames_dir.empty() && gs_mode == "soft" && vb >= frames_from && vb % frame_every == 0) {
				const auto r0 = std::chrono::steady_clock::now();
				rt::gs::Frame f = soft.read_frame(true);
				if (gs_display_fbp >= 0) {
					// With --gs-display-fbp FROM:TO, SoftGs's frames are buffer TO as the game's
					// 640x448 frame (TTT's FB0, FBW 10) instead of the displayed (filtered) copy, so
					// rt_render's frames can be judged against SoftGs's in the game.
					soft.sync();
					f.width = 640;
					f.height = 448;
					f.rgba.assign(size_t(640) * 448 * 4, 0);
					for (uint32_t y = 0; y < 448; ++y)
						for (uint32_t x = 0; x < 640; ++x) {
							const uint32_t c = soft.read_pixel(rt::gs::psm::kCt32, uint32_t(gs_display_fbp) * 32, 10, int(x), int(y));
							uint8_t* d = &f.rgba[(size_t(y) * 640 + x) * 4];
							d[0] = uint8_t(c);
							d[1] = uint8_t(c >> 8);
							d[2] = uint8_t(c >> 16);
							d[3] = 255;
						}
				}
				frame_read_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - r0).count();
				char name[32];
				std::snprintf(name, sizeof name, "/v%06llu.png", (unsigned long long)vb);
				if (write_png(frames_dir + name, f)) ++frames_written;
			}
#if RT_BOOT_GS_HW
			if (!frames_dir.empty() && metal && vb >= frames_from && vb % frame_every == 0) {
				const auto r0 = std::chrono::steady_clock::now();
				rt::gs::Frame f;
#if RT_BOOT_RENDER
				// --render native (and auto while rt_render presents): rt_render's picture.
				bool ok = false;
				if (rtap) metal->sync();
				if (rtap && rtap->ren.presenting()) {
					rt::render::Frame rf;
					ok = rtap->ren.read_frame(&rf);
					f.width = rf.width;
					f.height = rf.height;
					f.rgba = std::move(rf.rgba);
				} else {
					ok = metal->read_frame(&f.width, &f.height, &f.rgba);
				}
#else
				const bool ok = metal->read_frame(&f.width, &f.height, &f.rgba);
#endif
				frame_read_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - r0).count();
				char name[32];
				std::snprintf(name, sizeof name, "/v%06llu.png", (unsigned long long)vb);
				if (ok && write_png(frames_dir + name, f)) ++frames_written;
			}
#endif
#if RT_BOOT_WINDOW
			if (win && !unpaced && !(om && om->prerun(vb))) {  // (the direct way's run is unpaced)
				double w = 0;
				if (net_hold_s > 0) {  // --net: the time sync's held VBLANK moves the timeline by a frame
					pacer.shift(net_hold_s);
					locked.shift(net_hold_s);
					dpacer.shift(net_hold_s);
					net_hold_s = 0;
				}
				if (pace_display) {
					double rv = 0, rp = 0;
					if (rt::boot::display_clock_now(&rv, &rp)) dpacer.on_refresh(rp);
					w = dpacer.on_vblank(steady_s());
#if RT_BOOT_D3D11 && RT_BOOT_RENDER
					if (dpacer.take_drop() && rtap && metal) {
						rt::boot::RenderTap* t = rtap.get();
						metal->call([t] { t->ren.skip_next_present(); });
					}
#endif
				} else if (adev && amix && pace_mode == "audio") {
					const uint64_t queued = amix->queued();
					w = std::min(rt::boot::audio_wait(queued, audio_lead, rt::spu2::kRate), 0.05);
				} else if (adev && amix && pace_mode != "host") {
					const uint64_t queued = amix->queued();
					w = locked.on_vblank(wall_now(), (double(queued) - double(audio_lead)) / double(rt::spu2::kRate));
				} else {
					w = pacer.on_vblank(wall_now());
				}
				if (w > 0) {
					++paced_waits;
					paced_sleep_s += w;
					rt::boot::precise_sleep(w);  // Windows' sleep_for overshoots by 1-2 ms
				}
#if RT_BOOT_GS_HW
				// --gs-queue N: release the VBLANK only once at most N frames are on their way to
				// the display, so the game reads its pad that much later instead of the frame
				// waiting in the display's queue; the timeline moves by the wait (no catch-up burst
				// that would fill the queue again). At most two refreshes: a lost callback must not
				// stop the guest.
				if (metal && gs_queue > 0) {
					const double q0 = wall_now();
					while (metal->frames_in_flight() > uint32_t(gs_queue) && wall_now() - q0 < 0.034)
						std::this_thread::sleep_for(std::chrono::microseconds(200));
					const double qw = wall_now() - q0;
					if (qw > 0.0002) {
						pacer.shift(qw);
						locked.shift(qw);
						dpacer.shift(qw);
						++queue_waits;
						queue_wait_s += qw;
					}
				}
#endif
				if (!pace_log_path.empty()) pace_log.push_back(wall_now());
			}
#endif
			if (realtime && !window) {  // --realtime: headless at 59.94 VBLANK/s (net tests)
				if (net_shift_s > 0) {
					rt_pacer.shift(net_shift_s);
					net_shift_s = 0;
				}
				const double w = rt_pacer.on_vblank(
				    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
				if (w > 0) std::this_thread::sleep_for(std::chrono::duration<double>(w));
			}
			}  // !rerun
		}
		if (vsyncs && vb >= vsyncs) return true;
		if (cycles && h.time().now() >= cycles) return true;
		if ((++polls & 0x3Fu) == 0) {
			const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			if (s >= seconds) return true;
		}
		return false;
	};
	auto host = std::make_unique<rt::host::Host>(cfg);
	hp = host.get();
	rt::host::Host& h = *host;
	if (!h.error().empty()) {
		std::printf("error %s\n", h.error().c_str());
		return 1;
	}

	rt::cdvd::Image img;
	if (!iso.empty()) {
		if (img.open(iso) != rt::cdvd::OpenError::None) {
			std::printf("error cannot open the disc image\n");
			return 1;
		}
		h.cdvd().insert(&img);
	}
	// The game's own IOP modules (the boot ELF's table): accepted by name, served by HLE.
	// The game links the SCE libmc; the card is a folder (fresh unless --card names one).
	h.iop_hle().set_mc_abi(rt::iop::McAbi::Sce);
	if (!card.empty()) h.mc().SetCardDir(0, card);
	h.mc().Init();
	for (const char* m : {"SIO2MAN", "PADMAN", "MTAPMAN", "MCMAN", "MCSERV", "RSPU2DRV", "LIBSD", "CDVDMAN", "CDVDFSV"})
		h.iop_hle().accept_module(m);
	RtMem* mem = h.mem();
	rt::rspu2::Driver spu([mem, a = asset.get()](uint32_t pa, std::span<const uint8_t> b) {
		uint32_t size = 0;
		uint8_t* ram = rt_mem_region(mem, RT_MEM_RAM, &size);
		if (!ram || uint64_t(pa) + b.size() > size) return false;
		std::memcpy(ram + pa, b.data(), b.size());
		if (a) a->on_ee_chunk(pa, b);
		return true;
	});
	if (asset) {
		asset->set_mem(mem);
		spu.set_read_fn([a = asset.get()](bool to_spu, uint32_t sector, uint32_t dest, uint32_t bytes) {
			a->on_read(to_spu, sector, dest, bytes);
		});
	}
	if (!iso.empty()) spu.insert(&img);
	spu.set_bgm_ready_status(sound_bgm_ready);  // (with or without the audio device: guest-visible)
	if (audio) {
		spu.attach_spu2(&spu2);
		spu.set_voices_idle(sound_voices_idle);
		spup = &spu;
	}
	// --bgm-host: the host's own reader on the same image (its reads hold the image's lock), the worker
	// unless headless without a clock (then the mix is made in step with the guest, for comparisons). Only
	// where something hears it: a device, or --wav-device.
	if (audio && !iso.empty() && bgm_host_mode != "off" && (amix || !wav_dev_path.empty())) {
		bgm = std::make_unique<rt::boot::BgmHost>(
		    [&img](uint32_t lsn, uint32_t n, uint8_t* out) {
			    for (uint32_t k = 0; k < n; ++k)
				    if (!img.read_user(lsn + k, out + size_t(k) * rt::cdvd::kSector)) return false;
			    return true;
		    },
		    amix != nullptr);
		if (amix) amix->set_bgm(bgm.get());
		bgm_enabled = [&] { return bgm_host_mode == "on" || net != nullptr; };
		bgm_final = [&](uint64_t vb) -> uint64_t {
			if (rbc.on) return net ? net->verified() : rbc.tq.verified();  // (lockstep: every frame is final)
			return vb + 1;
		};
	}
	// (the player reads the image: on any way out it stops before the image goes, the device first)
	struct BgmStop {
		std::function<void()> f;
		~BgmStop() { f(); }
	} bgm_stop{[&] {
		dev_stop.f();
		if (amix) amix->set_bgm(nullptr);
		bgm.reset();
	}};
	spu.register_with(h.iop(), 0x00080000u, 0x00080100u);
	spu_dump = &spu;
	if (!state_probe_spec.empty()) {
		if (!sprobe.open(state_probe_spec)) {
			std::fprintf(stderr, "rt-boot: --state-probe: cannot write %s\n", state_probe_spec.c_str());
			return 2;
		}
		const std::pair<const char*, RtMemRegion> regs[] = {
		    {"ram", RT_MEM_RAM},           {"spr", RT_MEM_SPR},           {"vu0_code", RT_MEM_VU0_CODE},
		    {"vu0_data", RT_MEM_VU0_DATA}, {"vu1_code", RT_MEM_VU1_CODE}, {"vu1_data", RT_MEM_VU1_DATA},
		    {"gspriv", RT_MEM_GSPRIV}};
		for (const auto& [name, r] : regs) {
			uint32_t n = 0;
			uint8_t* p = rt_mem_region(h.mem(), r, &n);
			sprobe.add(name, p, n);
		}
		sprobe.add("iop_ram", h.iop().ram(), rt::sif::IopSifCmd::kRamSize);
		sprobe.add("spu2_ram", spu2.ram(), rt::spu2::kRamBytes);
	}
	// The state hash's regions (again after a machine snapshot's load: the memories may have new buffers).
	shash_regions = [&]() {
		shash.clear();
		for (const RtMemRegion r : {RT_MEM_RAM, RT_MEM_SPR, RT_MEM_VU0_CODE, RT_MEM_VU0_DATA, RT_MEM_VU1_CODE,
		                            RT_MEM_VU1_DATA, RT_MEM_GSPRIV}) {
			uint32_t n = 0;
			const uint8_t* p = rt_mem_region(h.mem(), r, &n);
			if (r == RT_MEM_RAM) shash.add_ee_ram(p, n);
			else shash.add(p, n);
		}
		shash.add(h.iop().ram(), rt::sif::IopSifCmd::kRamSize);
	};
	if (shash_out || net_on) shash_regions();

	if (!h.load_module(module) || !(elf_bytes.empty() ? h.load_elf(elf) : h.load_elf_bytes(elf_bytes))) {
		std::printf("error %s\n", h.error().c_str());
		return 1;
	}
	if (view_flip || net_view_left)
		vflip = std::make_unique<rt::boot::ViewFlip>(
		    h, view_flip == 2 ? rt::boot::ViewFlip::Gate::kAlways : rt::boot::ViewFlip::Gate::kFight);
	if (vflip && !vflip->install_fx())
		std::fprintf(stderr, "rt-boot: --view-flip: no override slots for the effects (0x345cc8, 0x345a68): they stay "
		                     "where the game's camera puts them\n");
	std::unique_ptr<rt::boot::NativeChars> nchars;
	if (native_chars) {
		nchars = std::make_unique<rt::boot::NativeChars>(
		    h, native_chars == 2 ? rt::boot::NativeChars::Mode::kMeasure : rt::boot::NativeChars::Mode::kNative);
		chars_for_snap = nchars.get();
		if (!nchars->install()) {
			std::fprintf(stderr, "rt-boot: --native-chars: the module has no override slot for 0x%08x (translate it with "
			                     "rc-codegen --override 0x%08x)\n", rt::boot::NativeChars::kSkinMeshDraw,
			             rt::boot::NativeChars::kSkinMeshDraw);
			return 2;
		}
#if RT_BOOT_GS_HW
		if (metal && native_chars == 1) {
			nchars->set_gpu(metal.get());
			nchars->set_view_flip(vflip.get());
		}
#endif
	}
	std::unique_ptr<rt::boot::NativeStage> nstage;
	if (native_stage) {
		nstage = std::make_unique<rt::boot::NativeStage>(
		    h, native_stage == 2 ? rt::boot::NativeStage::Mode::kMeasure : rt::boot::NativeStage::Mode::kNative);
#if RT_BOOT_GS_HW
		if (metal && native_stage == 1) {
			nstage->set_gpu(metal.get());
			nstage->set_stage_gpu(native_stage_gpu);
			nstage->set_view_flip(vflip.get());
		}
#endif
		stage_for_speed = nstage.get();
		(void)stage_for_speed;  // read only by the GPU builds' speed lines
		if (!nstage->install()) {
			std::fprintf(stderr, "rt-boot: --native-stage: the module has no override slot for 0x%08x (translate it with "
			                     "rc-codegen --override 0x%08x)\n", rt::boot::NativeStage::kMeshSend,
			             rt::boot::NativeStage::kMeshSend);
			return 2;
		}
	}
	std::unique_ptr<rt::boot::NativeVu1x> nvu1x;
	if (native_vu1x) {
		if (!nstage || native_stage != 1) {
			std::fprintf(stderr, "rt-boot: --native-vu1x needs --native-stage\n");
			return 2;
		}
		nvu1x = std::make_unique<rt::boot::NativeVu1x>(h, *nstage);
		if (!nvu1x->install()) {
			std::fprintf(stderr, "rt-boot: --native-vu1x: the module lacks an override slot (rc-codegen --override");
			for (uint32_t a : rt::boot::NativeVu1x::addrs()) std::fprintf(stderr, " 0x%08x", a);
			std::fprintf(stderr, ")\n");
			return 2;
		}
	}
	// Yoshimitsu's sword trail and glow (projected on the EE) turned with the view.
	if (vflip) {
		if (nvu1x) {
			if (vflip->install_sword(false))
				nvu1x->set_other_send([v = vflip.get()](RcEe* c, uint32_t d) { return v->sword_send(c, d); });
			else
				std::fprintf(stderr, "rt-boot: --view-flip: no override slot for 0x351108: the sword's trail stays "
				                     "where the game's camera puts it\n");
		} else if (!vflip->install_sword(true)) {
			std::fprintf(stderr, "rt-boot: --view-flip: no override slots for 0x351108 and 0x3433b8: the sword's trail "
			                     "stays where the game's camera puts it\n");
		}
	}
	std::unique_ptr<rt::boot::NativeHud> nhud;
	if (native_hud) {
		nhud = std::make_unique<rt::boot::NativeHud>(h);
		hud_for_snap = nhud.get();
#if RT_BOOT_GS_HW
		if (metal && metal->hud_enabled()) nhud->set_gpu(metal.get());
		nhud->set_view_flip(vflip.get());
#endif
		if (!nhud->install()) {
			std::fprintf(stderr, "rt-boot: --native-hud: the module lacks an override slot (rc-codegen --override");
			for (uint32_t a : rt::boot::NativeHud::addrs()) std::fprintf(stderr, " 0x%08x", a);
			std::fprintf(stderr, ")\n");
			return 2;
		}
		hud_vblank = &nhud->vblank;
	}
	std::unique_ptr<rt::boot::NativeMeasure> nmeasure;
	if (!measure_fns.empty()) {
		nmeasure = std::make_unique<rt::boot::NativeMeasure>(h);
		std::string why;
		if (!nmeasure->install(measure_fns, &why)) {
			std::fprintf(stderr, "rt-boot: --measure-fn: %s\n", why.c_str());
			return 2;
		}
		measure_vblank = &nmeasure->vblank;
	}
	if (!render_cycles_path.empty() || !sim_charge_path.empty() || simskip.model) {
		std::string why;
		if (!simskip.install(h, render_cycles_path, sim_charge_path, &why)) {
			std::fprintf(stderr, "rt-boot: --render-cycles/--sim-skip-charge/--render-model: %s\n", why.c_str());
			return 2;
		}
	}
	if (rb_test_lag) {  // The sync test (see RbCtl)
		if (!replay.two) {
			std::fprintf(stderr, "rt-boot: --rollback-test needs a --replay with both pads (rt-boot-input 2)\n");
			return 2;
		}
		rbc.on = rbc.test = rb_test_pads = true;
		rbc.window = int(rb_test_lag);
		rbc.tq.reset(1);
		if (rb_test_force) rbc.tq.set_predict_xor(0x0040);  // every prediction wrong: a rollback every frame
		std::printf("rollback test lag %llu pad %d%s\n", (unsigned long long)rb_test_lag, rb_test_port + 1,
		            rb_test_force ? " forced" : "");
	}
	if (!logic_hash_spec.empty()) {
		std::string path = logic_hash_spec;
		const size_t at = path.rfind('@');
		if (at != std::string::npos) {
			logic_every = std::max<uint64_t>(1, std::strtoull(path.c_str() + at + 1, nullptr, 0));
			path.resize(at);
		}
		std::string why;
		if (const char* lr = std::getenv("RT_DBG_LOGIC_RANGES"); lr && !lhash.load(lr, &why)) {
			std::fprintf(stderr, "rt-boot: RT_DBG_LOGIC_RANGES: %s\n", why.c_str());
			return 2;
		}
		logic_out = std::fopen(path.c_str(), "w");
		if (!logic_out) {
			std::fprintf(stderr, "rt-boot: --logic-hash: cannot write %s\n", path.c_str());
			return 2;
		}
		std::fprintf(logic_out, "# vblank cycles logic-hash scene; profile 0x%016llx; %zu ranges, %zu bytes\n",
		             (unsigned long long)profile.id(), lhash.ranges().size(), lhash.bytes());
	}
	// Measurement: RT_DBG_RAM_DUMP=DIR@EVERY@FROM:TO writes EE RAM (and the game's rand() state) at
	// those VBLANK checkpoints, for the logic ranges' derivation (logic_hash.h).
	if (const char* rd = std::getenv("RT_DBG_RAM_DUMP")) {
		const std::string v = rd;
		const size_t a1 = v.find('@'), a2 = a1 == std::string::npos ? a1 : v.find('@', a1 + 1);
		if (a2 != std::string::npos) {
			ram_dump_dir = v.substr(0, a1);
			ram_dump_every = std::strtoull(v.c_str() + a1 + 1, nullptr, 0);
			if (v.compare(a1 + 1, 3, "at@") == 0) {  // a list of VBLANKs
				std::stringstream ss(v.substr(a2 + 1));
				std::string item;
				while (std::getline(ss, item, ',')) ram_dump_at.insert(std::strtoull(item.c_str(), nullptr, 0));
				ram_dump_every = 1;
				ram_dump_to = ram_dump_at.empty() ? 0 : *ram_dump_at.rbegin();
			} else {
			char* e = nullptr;
			ram_dump_from = std::strtoull(v.c_str() + a2 + 1, &e, 0);
			if (e && *e == ':') ram_dump_to = std::strtoull(e + 1, nullptr, 0);
			}
		}
	}
	if (!state_pages_spec.empty() && !page_dump.open(state_pages_spec)) {
		std::fprintf(stderr, "rt-boot: --state-pages: cannot write %s\n", state_pages_spec.c_str());
		return 2;
	}
	std::unique_ptr<rt::boot::UnlockAll> unlocks;
	if (unlock_all) {
		unlocks = std::make_unique<rt::boot::UnlockAll>(h);
		if (!unlocks->install()) {
			std::fprintf(stderr, "rt-boot: --unlock-all: the module lacks an override slot (rc-codegen --override 0x%08x "
			                     "--override 0x%08x)\n", rt::boot::UnlockAll::kUnlockApply, rt::boot::UnlockAll::kUnpackVerify);
			return 2;
		}
	}
	std::unique_ptr<rt::boot::ComboWindow> combo;
	if (combo_window > 255) combo_window = 255;
	if (combo_window > 0 && combo_window != rt::boot::ComboWindow::kGameWindow) {
		combo = std::make_unique<rt::boot::ComboWindow>(h, combo_window);
		if (!combo->install()) {
			std::fprintf(stderr, "rt-boot: --combo-window: the module lacks an override slot (rc-codegen --override 0x%08x)\n",
			             rt::boot::ComboWindow::kCancelWalk);
			return 2;
		}
	}
	std::unique_ptr<rt::boot::FightInputEarly> fearly;
	if (fight_input_early) {
		fearly = std::make_unique<rt::boot::FightInputEarly>(h);
		if (!fearly->install()) {
			std::fprintf(stderr, "rt-boot: --fight-input-early: the module lacks an override slot (rc-codegen --override 0x%08x "
			                     "--override 0x%08x --override 0x%08x)\n",
			             rt::boot::FightInputEarly::kUpdateFrame, rt::boot::FightInputEarly::kUpdateInput,
			             rt::boot::FightInputEarly::kStartNext);
			return 2;
		}
	}
	// The turned view's sidesteps (turn_steps.h): --turn-steps offline, else per online session.
	std::unique_ptr<rt::boot::TurnSteps> tsteps;
	if (turn_steps || net_on) {
		const char* tl = std::getenv("RT_TURN_STEPS_LOG");
		tsteps = std::make_unique<rt::boot::TurnSteps>(h, combo.get(), tl && *tl == '1');
		if (turn_steps && !tsteps->set_ports(uint8_t(turn_steps))) {
			std::fprintf(stderr, "rt-boot: --turn-steps: the module lacks an override slot (rc-codegen --override 0x%08x)\n",
			             rt::boot::TurnSteps::kCancelWalk);
			return 2;
		}
	}
	// --input-poll read: a paced window polls the keyboard again right before the game reads.
#if RT_BOOT_WINDOW
	poll_read = win && (input_poll == "read" || (input_poll.empty() && !unpaced));
#endif
	if (latency_on || poll_read) {
		// scePadRead (libpad): the game's read of the pad buffer.
		const bool bound = h.set_override(0x0040d4c0u, [&](RcEe* c, uint32_t) {
			if (uint32_t(c->gpr[4].lo) != 0) return 1;
			const uint64_t vb = h.time().vblank_count();
#if RT_BOOT_WINDOW
			if (poll_read && poll_window(vb, true)) {
				h.pad().Refresh();
				if (latency_on) lat.on_pad(steady_s(), vb, pad_now);
			}
#endif
			if (latency_on) lat.on_read(steady_s(), vb);
			return 1;  // then the translated function
		});
		lat.read_hook = bound;
		if (!bound) poll_read = false;
	}
	if (latency_on) {
#if RT_BOOT_GS_HW
		lat.frames = metal != nullptr;
#endif
#if RT_BOOT_WINDOW
		if (win) rt::boot::key_events_start();
#endif
		std::fprintf(stderr, "rt-boot: latency: %s; input polled at %s\n",
		             lat.read_hook ? "the game's pad reads are seen (scePadRead 0x0040d4c0)"
		                           : "no override slot for scePadRead (rc-codegen --override 0x40d4c0): the read is "
		                             "taken as the VBLANK of the pad buffer's write",
		             poll_read ? "each VBLANK and each pad read" : "each VBLANK");
	}
	// --make-vs-snapshot: the room's P1 alone (the autopilot), as the lobby's first match.
	if (make_vs) {
		om = std::make_unique<OnlineMatch>();
		om->host = true;
		om->port = 0;
		om->ap = rt::boot::online::Autopilot(rt::boot::vssnap::kCanonDelay);
		om->t0 = rt::net::steady_now();
		std::printf("make-vs-snapshot: the boot and the autopilot to VS select (input delay %d), then %s\n",
		            rt::boot::vssnap::kCanonDelay, make_vs_path.c_str());
		std::fflush(stdout);
	}
	if (net_on && !make_vs) {
		// --net: find the peer and agree on the profile; both simulations start from here (boot sync).
		net = std::make_unique<rt::boot::net::Session>();
		std::string err;
		// After START, the client's socket, the peer's path (or the relay) and the broker's
		// keepalive and BYE go to the session.
		// The room's creator plays the input delay its lobby picked (auto: from the round trip
		// measured to the opponent); the session's HELLO_ACK gives it to the other side.
		[[maybe_unused]] auto lobby_delay = [&](const rt::boot::lobby::Lobby& lob) {
			if (!net_cfg.host) return;
			const int d = lob.session_delay();
			std::printf("net delay %d (%s, rtt_ms %.1f, room %d)\n", d, lob.delay_auto() ? "auto" : "fixed",
			            lob.link_rtt_ms(), net_cfg.delay);
			std::fflush(stdout);
			net_cfg.delay = d;
			// Auto's adjustment travels to the joiner; both then follow the session's own round trip
			net_cfg.delay_adjust = lob.delay_auto() ? lob.delay_adjust() : rt::boot::net::Config::kDelayFixed;
		};
		auto adopt_lobby = [&](rt::net::LobbyClient& lobby, rt::net::UdpSocket& sock, const rt::net::Endpoint& be,
		                       bool borrow = false) {
			const rt::net::StartMsg& st = lobby.start();
			const rt::net::Endpoint peer = lobby.session_peer();
			std::printf("net broker start room %08x session %08x P%d vs %s link %s peer %s delay %d peer_rtt_ms %.1f "
			            "broker_rtt_ms %.1f\n",
			            st.room, st.session, st.your_slot + 1, st.peer_nick.c_str(), rt::net::link_mode_name(st.mode),
			            peer.str().c_str(), int(st.delay), lobby.peer_rtt_ms(), lobby.broker_rtt_ms());
			std::fflush(stdout);
			net_cfg.host = st.your_slot == 0;
			net_cfg.delay = st.delay;
			net_cfg.session_key = st.session;
			const std::string ps = peer.str();
			net_cfg.peer_host = ps.substr(0, ps.rfind(':'));
			net_cfg.peer_port = peer.port;
			net_cfg.relay_prefix = lobby.relay_prefix();
			net_cfg.keepalive = lobby.keepalive_packet();
			const std::string bs = be.str();
			net_cfg.keepalive_host = bs.substr(0, bs.rfind(':'));
			net_cfg.keepalive_port = be.port;
			net_broker_bye = lobby.bye_packet();
			if (borrow) {  // --lobby: the socket stays the lobby's, for the room between matches
				net_cfg.adopt_fd = sock.fd();
				net_cfg.borrow_fd = true;
			} else {
				net_cfg.adopt_fd = sock.release();
			}
		};
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
		// --lobby: the lobby's screens in the window until both players are ready.
		if (lobby_mode) {
			std::string ferr;
			if (!ui_font.load(lobby_font_dir + "/uifont.txt", &ferr)) {
				std::fprintf(stderr, "rt-boot: --lobby: %s (tools/ui_font_atlas.py makes it; --lobby-font DIR)\n", ferr.c_str());
				return 2;
			}
			bool font_ok = false;
			const std::string fpng = lobby_font_dir + "/uifont.png";
			metal->call([t = rtap.get(), fpng, &font_ok, &ferr] { font_ok = t->ren.set_ui_font(fpng, &ferr); });
			metal->sync();
			if (!font_ok) {
				std::fprintf(stderr, "rt-boot: --lobby: %s\n", ferr.c_str());
				return 2;
			}
			win->open_pad();
			rt::boot::lobby::LobbyEnv env;
			env.profile_id = net_cfg.profile_id;
			{
				char v[64];
				std::snprintf(v, sizeof v, "rt-boot %016llx", (unsigned long long)build_id);
				env.version = v;
			}
			env.force_relay = net_force_relay;
#ifdef _WIN32
			env.platform = "Windows";
#else
			env.platform = "Mac";
#endif
			lobby_obj = std::make_unique<rt::boot::lobby::Lobby>(&lobby_ini, env);
			rt::boot::lobby::Lobby& lob = *lobby_obj;
			double now = rt::net::steady_now();
			if (!lobby_auto.empty()) lob.set_auto(lobby_auto, lobby_connect, lobby_connect.empty() ? "" : net_cfg.nickname, now);
			else if (lobby_resume) lob.resume(now);
			else if (!lobby_connect.empty()) lob.connect_now(lobby_connect, net_cfg.nickname, now);
			// --lobby-script: "F:key,..." (the checks' input by the lobby's frame).
			std::vector<std::pair<uint64_t, std::string>> script;
			{
				std::stringstream ss(lobby_script);
				std::string item;
				while (std::getline(ss, item, ',')) {
					const size_t c = item.find(':');
					if (c != std::string::npos) script.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
				}
			}
			uint64_t frame = 0, shot_at = 0;
			int last_dw = 0, last_dh = 0;
			bool text_on = false;
			auto last_screen = rt::boot::lobby::Lobby::Screen(-1);
			if (SDL_IsTextInputActive()) SDL_StopTextInput();
			SDL_SetWindowTitle(win->win, "TTT-Native — online");
			for (;; ++frame) {
				const double tf = rt::net::steady_now();
				wd_stamp.store(mono_ns(), std::memory_order_relaxed);  // (the watchdog: no guest yet, not stuck)
				win->buttons();  // pumps the window's events
				win->input.drop_taps();  // (the lobby's keys and buttons are not the game's)
				if (win->quit) {
					std::fprintf(stderr, "rt-boot: lobby: the window was closed\n");
					return 0;
				}
				rt::boot::lobby::UiInput in = take_ui_input(*win, lob.text_field());
				for (const auto& [f, key] : script) {
					if (f != frame) continue;
					if (key == "up") in.up = true;
					else if (key == "down") in.down = true;
					else if (key == "left") in.left = true;
					else if (key == "right") in.right = true;
					else if (key == "ok") in.ok = true;
					else if (key == "back") in.back = true;
					else if (key == "tab") in.tab = true;
					else if (key == "create") in.create = true;
					else if (key == "refresh") in.refresh = true;
					else if (key == "shot") in.shot = true;
					else if (key == "help") in.help = true;
					else if (key.rfind("text=", 0) == 0) in.text += key.substr(5);
				}
				now = rt::net::steady_now();
				const rt::boot::lobby::Lobby::Result r = lob.step(in, now);
				if (r == rt::boot::lobby::Lobby::Result::Quit) return 0;
				if (r == rt::boot::lobby::Lobby::Result::Original) return 20;
				if (r == rt::boot::lobby::Lobby::Result::Started) break;
				if (lob.text_field() != text_on) {
					text_on = !text_on;
					if (text_on) SDL_StartTextInput();
					else SDL_StopTextInput();
				}
				if (lob.fullscreen_changed()) SDL_SetWindowFullscreen(win->win, lob.fullscreen() ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
				if (win->fs_toggled) {  // the hotkey: the Display setting follows
					win->fs_toggled = false;
					lob.set_fullscreen(win->fullscreen_now());
				}
				int dw = 0, dh = 0;
				win->drawable_size(&dw, &dh);
				if (dw > 0 && dh > 0 && (dw != last_dw || dh != last_dh)) {
					last_dw = dw;
					last_dh = dh;
					float sx = 0, sy = 0;
					if (gs_scale_auto) rt::render::auto_scale(uint32_t(dw), uint32_t(dh), &sx, &sy, !gs_scale_exact);
					metal->call([t = rtap.get(), dw, dh, sx, sy] { t->ren.set_output(uint32_t(dw), uint32_t(dh), sx, sy); });
				}
				rt::boot::lobby::Canvas c(&ui_font, float(dw), float(dh));
				lob.draw(c, now);
				std::shared_ptr<const rt::render::UiList> list = c.take();
				metal->call([t = rtap.get(), list] {
					t->ren.set_ui(list);
					t->ren.present_ui(false);
				});
				metal->sync();
				if (lob.screen() != last_screen) {
					last_screen = lob.screen();
					shot_at = frame + 40;
				}
				static const char* const kScreenName[7] = {"launcher", "settings", "connect", "rooms", "room", "side", "controls"};
				if (frame == shot_at || in.shot) take_shot(std::string("lobby-") + kScreenName[int(lob.screen())], false);
				// About 60 frames a second (the present may already wait for the display).
				const double spent = rt::net::steady_now() - tf;
				if (spent < 1.0 / 60) std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / 60 - spent));
			}
			if (text_on) SDL_StopTextInput();
			metal->call([t = rtap.get()] { t->ren.set_ui(nullptr); });
			rt::net::LobbyClient& lc = *lob.client();
			om = std::make_unique<OnlineMatch>();
			om->wants_left = lob.wants_left();
			om->host = lc.start().your_slot == 0;
			om->port = om->host ? 0 : 1;
			om->me = lob.nick();
			om->peer = lc.start().peer_nick;
			om->room = lob.room_name();
			om->broker = lob.broker_text();
			om->t0 = rt::net::steady_now();
			om->ap = rt::boot::online::Autopilot(lob.session_delay());
			om->cpu_on = online_cpu;
			if (!online_bot.empty()) {
				om->bot_on = true;
				std::stringstream ss(online_bot);
				std::string item;
				while (std::getline(ss, item, ',')) {
					if (item.rfind("matches=", 0) == 0) om->bot.leave_after = std::atoi(item.c_str() + 8);
					if (item.rfind("leaver=", 0) == 0) om->bot.leaver = std::atoi(item.c_str() + 7) - 1;
					if (item == "steps=1") om->bot.steps = true;
				}
			}
			net_cfg.nickname = lob.nick();
			std::printf("lobby start room '%s' P%d vs %s side %s view %s\n", om->room.c_str(), om->port + 1, om->peer.c_str(),
			            om->wants_left ? "left" : "right",
			            rt::boot::online::view_turned(om->wants_left, om->port) ? "turned" : "game");
			std::fflush(stdout);
			adopt_lobby(lc, *lob.socket(), lob.broker(), true);
			lobby_delay(lob);
			net_cfg.rounds = lob.session_rounds();
			// The VS-select file is this side's offer for the first match (else a boot).
			net_cfg.bases.clear();
			if (vs_ok) net_cfg.bases.push_back({vs_hdr.frame, vs_hdr.state_hash});
			// The direct way to VS select (direct_select.h), when the peer offers it too.
			if (online_direct) net_cfg.bases.push_back({rt::boot::online::DirectSelect::kFrame, rt::boot::online::DirectSelect::kTag});
			// The room between matches, in the VBLANK hook (the guest waits meanwhile).
			room_pause = [&, adopt_lobby, lobby_delay](rt::host::Host& h, uint64_t vb, bool at_pause, int why) -> int {
				// This session ends here.
				print_net_end();
				rb_end(vb);
				// The continue point's hash is the logic hash when this session compared it (both O5d): after
				// rollbacks the two games' render state differs, their logic does not (a peer of an older build
				// offers the whole-state hash: no common point, the select or the boot as before).
				uint64_t cont_hash = 0;
				if (at_pause && net->logic_hash_session()) {
					uint32_t ram_size = 0;
					const uint8_t* ram = rt_mem_region(h.mem(), RT_MEM_RAM, &ram_size);
					// (marked: never equal to a whole-state hash of the same point by construction)
					cont_hash = lhash.compute(h.time().now(), h.ctx(), ram, ram_size, simskip.game_rand(h)) ^
					            0x4c6f676963000000ull;
				} else if (at_pause)
					cont_hash = shash.compute(h.time().now(), h.ctx());
				const rt::boot::net::StartPoint cont{vb, cont_hash};
				net->stop();
				net.reset();
				rt::boot::lobby::Lobby& lob = *lobby_obj;
				std::string msg;
				uint32_t col = rt::boot::lobby::kAmber;
				if (why == 1) msg = "You left the match";
				else if (net_end == rt::boot::net::Result::Ok || net_end == rt::boot::net::Result::PeerQuit)
					msg = "The opponent left";
				else if (net_end == rt::boot::net::Result::Desync)
					msg = "Desync: the two games went apart", col = rt::boot::lobby::kRed;
				else msg = "Connection lost", col = rt::boot::lobby::kRed;
				std::printf("lobby pause at vblank %llu %s continue_hash 0x%016llx\n", (unsigned long long)vb,
				            at_pause ? "agreed" : "lost", (unsigned long long)cont.hash);
				std::fflush(stdout);
				lobby_ini.set("resume_room", om->room);
				lobby_ini.set_int("resume_host", om->host ? 1 : 0);
				lobby_ini.set("resume_broker", om->broker);
				lobby_ini.save();
				++room_pauses;
				const int offer = online_offer[std::min<size_t>(size_t(room_pauses - 1), online_offer.size() - 1)];
				for (;;) {
					lob.back_to_room(msg, col, rt::net::steady_now());
					// The room's screens until both are ready again.
					std::vector<std::pair<uint64_t, std::string>> script;
					{
						std::stringstream ss(lobby_script2);
						std::string item;
						while (std::getline(ss, item, ',')) {
							const size_t at = item.find('@');
							if (at != std::string::npos) {
								if (std::atoi(item.c_str()) != room_pauses) continue;
								item = item.substr(at + 1);
							}
							const size_t c = item.find(':');
							if (c != std::string::npos)
								script.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
						}
					}
					int last_dw = 0, last_dh = 0;
					bool text_on = false;
					auto last_screen = rt::boot::lobby::Lobby::Screen(-1);
					uint64_t shot_at = 0;
					for (uint64_t frame = 0;; ++frame) {
						const double tf = rt::net::steady_now();
						wd_stamp.store(mono_ns(), std::memory_order_relaxed);
						win->buttons();
						win->input.drop_taps();  // (not the game's input)
						if (win->quit) return 0;
						rt::boot::lobby::UiInput in = take_ui_input(*win, lob.text_field());
						for (const auto& [f, key] : script) {
							if (f != frame) continue;
							if (key == "up") in.up = true;
							else if (key == "down") in.down = true;
							else if (key == "left") in.left = true;
							else if (key == "right") in.right = true;
							else if (key == "ok") in.ok = true;
							else if (key == "back") in.back = true;
							else if (key == "quit") {
								lobby_exit = 0;
								return 0;
							}
						}
						const double now = rt::net::steady_now();
						const rt::boot::lobby::Lobby::Result r = lob.step(in, now);
						if (r == rt::boot::lobby::Lobby::Result::Quit) {
							lobby_exit = 0;
							return 0;
						}
						if (r == rt::boot::lobby::Lobby::Result::Original) {
							lobby_exit = 20;
							return 0;
						}
						if (r == rt::boot::lobby::Lobby::Result::Started) break;
						if (lob.text_field() != text_on) {
							text_on = !text_on;
							if (text_on) SDL_StartTextInput();
							else SDL_StopTextInput();
						}
						if (lob.fullscreen_changed())
							SDL_SetWindowFullscreen(win->win, lob.fullscreen() ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
						if (win->fs_toggled) {
							win->fs_toggled = false;
							lob.set_fullscreen(win->fullscreen_now());
						}
						int dw = 0, dh = 0;
						win->drawable_size(&dw, &dh);
						if (dw > 0 && dh > 0 && (dw != last_dw || dh != last_dh)) {
							last_dw = dw;
							last_dh = dh;
							float sx = 0, sy = 0;
							if (gs_scale_auto) rt::render::auto_scale(uint32_t(dw), uint32_t(dh), &sx, &sy, !gs_scale_exact);
							metal->call([t = rtap.get(), dw, dh, sx, sy] { t->ren.set_output(uint32_t(dw), uint32_t(dh), sx, sy); });
						}
						rt::boot::lobby::Canvas c(&ui_font, float(dw), float(dh));
						lob.draw(c, now);
						std::shared_ptr<const rt::render::UiList> list = c.take();
						metal->call([t = rtap.get(), list] {
							t->ren.set_ui(list);
							t->ren.present_ui(false);
						});
						metal->sync();
						if (lob.screen() != last_screen) {
							last_screen = lob.screen();
							shot_at = frame + 40;
						}
						if (frame == shot_at) take_shot("room-pause", false);
						const double spent = rt::net::steady_now() - tf;
						if (spent < 1.0 / 60) std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / 60 - spent));
					}
					if (text_on) SDL_StopTextInput();
					metal->call([t = rtap.get()] { t->ren.set_ui(nullptr); });
					// START: the next session, from the latest start point both sides offer.
					rt::net::LobbyClient& lc = *lob.client();
					adopt_lobby(lc, *lob.socket(), lob.broker(), true);
					lobby_delay(lob);
					net_cfg.rounds = lob.session_rounds();
					net_cfg.nickname = lob.nick();
					net_cfg.bases.clear();
					if (at_pause && offer == 0) net_cfg.bases.push_back(cont);
					if (snap_select && offer <= 1) net_cfg.bases.push_back({snap_select->frame, snap_select->hash});
					if (snap_boot) net_cfg.bases.push_back({snap_boot->frame, snap_boot->hash});
					// The direct way again (from the boot snapshot) when there is no common select point.
					if (snap_boot && online_direct && (offer <= 1 || offer == 3))
						net_cfg.bases.push_back({rt::boot::online::DirectSelect::kFrame, rt::boot::online::DirectSelect::kTag});
					net = std::make_unique<rt::boot::net::Session>();
					std::string err;
					auto pump = [&]() -> bool {
						win->buttons();
						win->input.drop_taps();  // (not the game's input)
						return !win->quit;
					};
					// This side's view turns (as below, after the handshake): the session's turned ports.
					net_cfg.view_turned = vflip && net_view_left &&
					                      (view_flip ? vflip->enabled()
					                                 : rt::boot::online::view_turned(lob.wants_left(), net_cfg.host ? 0 : 1));
					net_cfg.rollback = rb_offer();
					net_cfg.rollback_cap = rb_cap();
					if (!net->start(net_cfg, &err) || !net->handshake(pump, 30, &err)) {
						if (win->quit) return 0;
						std::fprintf(stderr, "rt-boot: net: %s\n", err.c_str());
						net->stop();
						net.reset();
						msg = "Could not reach the opponent";
						col = rt::boot::lobby::kRed;
						at_pause = false;
						continue;
					}
					break;
				}
				// The match's state for the new session.
				const uint64_t base = net->base();
				const rt::net::StartMsg& st = lob.client()->start();
				om->wants_left = lob.wants_left();
				om->host = st.your_slot == 0;
				om->port = om->host ? 0 : 1;
				om->me = lob.nick();
				om->peer = st.peer_nick;
				om->room = lob.room_name();
				om->broker = lob.broker_text();
				om->t0 = rt::net::steady_now();
				const bool direct = base == rt::boot::online::DirectSelect::kFrame &&
				                    net->base_hash() == rt::boot::online::DirectSelect::kTag;
				if (base <= 1 || direct) om->ap = rt::boot::online::Autopilot(net->delay());
				om->direct_until = direct ? base : 0;
				om->direct = rt::boot::online::DirectSelect();
				if (om->bot_on) {
					const int la = om->bot.leave_after, lv = om->bot.leaver;
					const bool sp = om->bot.steps;
					om->bot = rt::boot::online::TestBot();
					om->bot.leave_after = la;
					om->bot.leaver = lv;
					om->bot.steps = sp;
				}
				om->prompt = om->leave = om->bot_leave = om->pause_asked = false;
				om->shot_cover = om->shot_fight = om->shot_prompt = false;
				om->fight_seen = 0;
				net_end = rt::boot::net::Result::Ok;
				net_desync_noted = false;
				if (vflip && net_view_left && !view_flip) vflip->set_enabled(rt::boot::online::view_turned(om->wants_left, net->local_port()));
				if (vflip && net_view_left) net_swap_pad = vflip->enabled();
				if (tsteps) tsteps->set_ports(net->turned_mask());  // From the session's first VBLANK
				if (tsteps && net->turned_mask())
					std::printf("net turn_steps ports 0x%x\n", net->turned_mask());
				rb_start(h);
				pad_now = pad2_now = 0xFFFFu;  // both pads handed again at the first exchange
				const char* from = base == vb                                 ? "continue"
				                   : direct                                   ? "direct"
				                   : snap_select && base == snap_select->frame ? "select"
				                                                              : "boot";
				std::printf("lobby start room '%s' P%d vs %s side %s view %s base %llu (%s) hash 0x%016llx cpu 0x%x level %d\n",
				            om->room.c_str(), om->port + 1, om->peer.c_str(), om->wants_left ? "left" : "right",
				            rt::boot::online::view_turned(om->wants_left, om->port) ? "turned" : "game",
				            (unsigned long long)base, from, (unsigned long long)net->base_hash(), net->cpu_mask(),
				            net->cpu_level());
				std::printf("net rounds %d (%s)\n", net->rounds(), net->rounds() ? "rounds to win, both sides" : "the game's own");
				std::fflush(stdout);
				if (base == vb) return 1;
				if (direct) {
					// From the boot snapshot, alone up to the start point; the select's snapshot is taken again.
					snap_select.reset();
					load_next = snap_boot.get();
					if (!load_next) {
						std::fprintf(stderr, "rt-boot: net: no boot snapshot for the direct way\n");
						return 0;
					}
					return 2;
				}
				load_next = snap_select && base == snap_select->frame ? snap_select.get() : snap_boot.get();
				if (!load_next || load_next->frame != base) {
					std::fprintf(stderr, "rt-boot: net: no saved state for start point %llu\n", (unsigned long long)base);
					return 0;
				}
				return 2;
			};
		} else
#endif
		// --net-broker: find the opponent through the broker (rt_net::LobbyClient), then hand
		// the punched socket and the path (or the relay) to the session.
		if (!net_broker.empty()) {
			rt::net::Endpoint be;
			if (!rt::net::resolve(net_broker, rt::net::kDefaultBrokerPort, &be, &err)) {
				std::fprintf(stderr, "rt-boot: --net-broker: %s\n", err.c_str());
				return 2;
			}
			rt::net::UdpSocket sock;
			if (!sock.open(0, &err)) {
				std::fprintf(stderr, "rt-boot: --net-broker: %s\n", err.c_str());
				return 2;
			}
			rt::net::ClientConfig cc;
			cc.broker = be;
			cc.nick = net_cfg.nickname;
			cc.profile_id = net_cfg.profile_id;
			{
				char v[64];
				std::snprintf(v, sizeof v, "rt-boot %016llx", (unsigned long long)build_id);
				cc.version = v;
			}
			cc.force_relay = net_force_relay;
			if (const uint32_t lip = rt::net::local_ip_toward(be)) cc.candidates.push_back(rt::net::Endpoint{lip, sock.port()});
			rt::net::LobbyClient lobby(cc, [&sock](const rt::net::Endpoint& to, const uint8_t* p, size_t n) { sock.send(to, p, n); });
			rt::net::AutoMatch am(net_room, net_cfg.delay, net_cfg.nickname, net_cfg.rounds);
			std::fprintf(stderr, "rt-boot: net: broker %s (profile 0x%016llx)%s\n", be.str().c_str(),
			             (unsigned long long)net_cfg.profile_id, net_force_relay ? " relay forced" : "");
#if RT_BOOT_WINDOW
			if (win) SDL_SetWindowTitle(win->win, "TTT-Native — online: connecting to the broker");
#endif
			const double t_end = rt::net::steady_now() + net_wait_s;
			bool lost_noted = false;
			while (lobby.phase() != rt::net::Phase::Started) {
				rt::net::pump(lobby, sock, 10, 0);
				const std::string line = am.step(lobby, rt::net::steady_now());
				if (!line.empty()) {
					std::printf("%s\n", line.c_str());
					std::fflush(stdout);
#if RT_BOOT_WINDOW
					if (win) SDL_SetWindowTitle(win->win, ("TTT-Native — online: " + line.substr(line.find(' ') + 1)).c_str());
#endif
				}
				if (lobby.broker_lost() != lost_noted) {
					lost_noted = lobby.broker_lost();
					if (lost_noted) std::fprintf(stderr, "rt-boot: net: the broker does not answer (still trying)\n");
				}
#if RT_BOOT_WINDOW
				if (win) {
					win->buttons();
					if (win->quit) {
						lobby.bye();
						return 3;
					}
				}
#endif
				if (rt::net::steady_now() > t_end) {
					std::fprintf(stderr, "rt-boot: net: no opponent within %.0f s\n", net_wait_s);
					lobby.bye();
					return 3;
				}
			}
			adopt_lobby(lobby, sock, be);
		}
		// This side's view turns (as after the handshake below): the session's turned ports.
		net_cfg.view_turned =
		    vflip && net_view_left &&
		    (view_flip ? vflip->enabled()
		               : om ? rt::boot::online::view_turned(om->wants_left, net_cfg.host ? 0 : 1) : !net_cfg.host);
		net_cfg.rollback = rb_offer();
		net_cfg.rollback_cap = rb_cap();
		if (!net->start(net_cfg, &err)) {
			std::fprintf(stderr, "rt-boot: --net: %s\n", err.c_str());
			return 2;
		}
		if (net_cfg.host)
			std::fprintf(stderr, "rt-boot: net: waiting for a peer on UDP port %u (profile 0x%016llx)\n", net->bound_port(),
			             (unsigned long long)net_cfg.profile_id);
		else
			std::fprintf(stderr, "rt-boot: net: joining %s:%u (profile 0x%016llx)\n", net_cfg.peer_host.c_str(),
			             net_cfg.peer_port, (unsigned long long)net_cfg.profile_id);
#if RT_BOOT_WINDOW
		if (win) SDL_SetWindowTitle(win->win, net_cfg.host ? "TTT-Native — waiting for a peer" : "TTT-Native — joining");
#endif
		auto pump = [&]() -> bool {
#if RT_BOOT_WINDOW
			if (win) {
				win->buttons();
				win->input.drop_taps();  // (not the game's input)
				if (win->quit) return false;
			}
#endif
			return true;
		};
		if (!net->handshake(pump, net_wait_s, &err)) {
			std::fprintf(stderr, "rt-boot: net: %s\n", err.c_str());
			const rt::boot::SimProfile theirs = rt::boot::SimProfile::parse(net->peer_profile_text());
			if (!net->peer_profile_text().empty())
				std::fprintf(stderr, "rt-boot: net: profile differences (ours / theirs):\n%s", profile.diff(theirs).c_str());
			return 3;
		}
		// --net-view left: the P2 side turns; --lobby: whoever's side choice differs from his side.
		if (vflip && net_view_left && !view_flip)
			vflip->set_enabled(om ? rt::boot::online::view_turned(om->wants_left, net->local_port()) : net->local_port() == 1);
		if (vflip && net_view_left) net_swap_pad = vflip->enabled();
		if (tsteps) tsteps->set_ports(net->turned_mask());  // From the session's first VBLANK
		const std::string pdiff = profile.diff(rt::boot::SimProfile::parse(net->peer_profile_text()));
		std::printf("net connected as P%d (%s) peer %s delay %d frames hash_every %llu slices %u cpu 0x%x level %d%s\n",
		            net->local_port() + 1, net_cfg.host ? "host" : "join", net->peer_name().c_str(), net->delay(),
		            (unsigned long long)net_hash_every, net_hash_slices, net->cpu_mask(), net->cpu_level(),
		            pdiff.empty() ? "" : " PROFILES DIFFER (--net-ignore-profile)");
		if (!pdiff.empty()) std::printf("%s", pdiff.c_str());
		if (net->turned_mask()) std::printf("net turn_steps ports 0x%x\n", net->turned_mask());
		std::printf("net rounds %d (%s)\n", net->rounds(), net->rounds() ? "rounds to win, both sides" : "the game's own");
		rb_start(h);
		// The profile decides (it fingerprints the simulation); another build with the same
		// profile (another release, the other platform) is expected, so this is a note only.
		if (net->peer_build() != build_id)
			std::printf("net peer build 0x%016llx (ours 0x%016llx): another binary; the profiles decide\n",
			            (unsigned long long)net->peer_build(), (unsigned long long)build_id);
		// Both offered the VS-select file's start point with its hash: no boot, no autopilot.
		if (om) {
			vs_load_pending = vs_ok && net->base() == vs_hdr.frame && net->base_hash() == vs_hdr.state_hash;
			if (vs_load_pending) om->ap.finish();
			// Both offered the direct way: alone and unpaced up to its start point (direct_select.h).
			const bool direct = net->base() == rt::boot::online::DirectSelect::kFrame &&
			                    net->base_hash() == rt::boot::online::DirectSelect::kTag;
			if (direct) om->direct_until = net->base();
			std::printf("vs-snapshot start: %s base %llu\n",
			            vs_load_pending ? "from the file"
			            : direct        ? "direct (the boot alone, unpaced, to VS select)"
			            : vs_ok         ? "boot (the peer has no matching file)"
			                            : "boot (no file here)",
			            (unsigned long long)net->base());
		}
		std::fflush(stdout);
	}
	const rt::host::Stop stop = h.run();
#if RT_BOOT_RENDER && RT_BOOT_WINDOW
	// Why the match ended, shown for a moment over its last picture; then the resume keys
	// (online.ini) so that the next start goes back to the room, and the exit code 21.
	if (om && win && !win->quit && !net) {
		// The room between matches ended the run (quit, the original game): its exit code stands.
	} else if (om && win && !win->quit) {
		std::string msg;
		uint32_t col = rt::boot::lobby::kAmber;
		if (om->leave) msg = "You left the match";
		else if (net_end == rt::boot::net::Result::PeerQuit) msg = "The opponent left";
		else if (net_end == rt::boot::net::Result::Timeout) msg = "Connection lost", col = rt::boot::lobby::kRed;
		else if (net_end == rt::boot::net::Result::Desync) msg = "Desync: the two games went apart", col = rt::boot::lobby::kRed;
		else msg = "The match ended";
		std::printf("lobby end %s net %s\n", om->leave ? "left" : "peer", rt::boot::net::result_name(net_end));
		std::fflush(stdout);
		const double t_end = rt::net::steady_now() + 2.5;
		bool shot = false;
		while (rt::net::steady_now() < t_end && !win->quit) {
			wd_stamp.store(mono_ns(), std::memory_order_relaxed);
			win->buttons();
			win->input.drop_taps();  // (not the game's input)
			win->ui_events.clear();
			int dw = 0, dh = 0;
			win->drawable_size(&dw, &dh);
			rt::boot::lobby::Canvas c(&ui_font, float(dw), float(dh));
			rt::boot::lobby::draw_end_message(c, msg, col);
			std::shared_ptr<const rt::render::UiList> list = c.take();
			metal->call([t = rtap.get(), list] {
				t->ren.set_ui(list);
				t->ren.present_ui(true);
			});
			metal->sync();
			if (!shot) {
				shot = true;
				take_shot("match-end", true);
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}
		lobby_ini.set("resume_room", om->room);
		lobby_ini.set_int("resume_host", om->host ? 1 : 0);
		lobby_ini.set("resume_broker", om->broker);
		lobby_ini.save();
		lobby_exit = 21;
	}
#endif
	if (net) {
		if (net_end == rt::boot::net::Result::Ok) net->quit(rt::boot::net::Session::kLeave);
		for (int i = 0; i < 3; ++i) net->send_aux(net_broker_bye);  // Leave the broker
		print_net_end();
		rb_end(h.time().vblank_count());
		net->stop();
	} else if (rbc.test) {
		rb_end(h.time().vblank_count());
	}
	if (shash_out) std::fclose(shash_out);
	if (logic_out) std::fclose(logic_out);
	rbench.summary();
	if (simskip.model)
		std::printf("render-model %llu over %llu over_max %llu end %llu end_over %llu end_max %llu\n",
		            (unsigned long long)simskip.model, (unsigned long long)simskip.model_over(),
		            (unsigned long long)simskip.model_over_max(), (unsigned long long)simskip.model_end,
		            (unsigned long long)simskip.model_end_over(), (unsigned long long)simskip.model_end_max());
	if (simskip.render_rng)
		std::printf("render-rng windows %llu used %llu\n", (unsigned long long)simskip.rng_windows(),
		            (unsigned long long)simskip.rng_used());
	if (simskip_on)
		std::printf("sim-skip draw %d audio %d from %llu charged_cycles %llu short_frames %llu\n", simskip.draw ? 1 : 0,
		            simskip.audio ? 1 : 0, (unsigned long long)simskip.from, (unsigned long long)simskip.charged(),
		            (unsigned long long)simskip.short_frames());
	spu_dump = nullptr;
	if (latency_on) {
		lat_flush(~uint64_t(0) >> 1);
		std::fputs(lat.summary().c_str(), stdout);
		if (lat_log) {
			std::fputs(lat.summary().c_str(), lat_log);
			std::fclose(lat_log);
		}
	}
	if (fh_out) std::fclose(fh_out);
	if (lat_frames) std::fclose(lat_frames);
	if (record) std::fclose(record);
	if (input_log) std::fclose(input_log);
	record = nullptr;
#if RT_BOOT_WINDOW
	if (win)
		std::printf("input chord_ms %u diagonals_waited %llu button_waits %llu\n", unsigned(win->input.chord_ms),
		            (unsigned long long)win->input.chord_dirs, (unsigned long long)win->input.chord_buttons);
#endif
	const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

	// ---- the report (numbers, our addresses, names the EE sent to the IOP) ----
	const auto& st = h.stats();
	std::printf("stop %s pc 0x%08x\n", rt::host::stop_name(stop), h.ctx().pc & ~uint32_t(RC_PC_UNWIND));
	if (stop == rt::host::Stop::Miss) std::printf("miss target 0x%08x from 0x%08x\n", h.miss_target(), h.miss_from());
	if (stop == rt::host::Stop::Fatal)
		std::printf("fatal pc 0x%08x code 0x%x %s\n", h.fatal_pc(), h.fatal_code(), h.error().c_str());
	if (stop == rt::host::Stop::Smc)
		std::printf("smc address 0x%08x size %u near 0x%08x\n", h.smc().address, h.smc().size, h.smc().near_pc);
	if (stop == rt::host::Stop::Exit) std::printf("exit code %d\n", h.exit_code());
	if (hash_vsyncs)
		std::printf("gs_hash vblanks %llu hash 0x%016llx\n", (unsigned long long)h.time().vblank_count(),
		            (unsigned long long)flips.hash);
	if (nchars) std::fputs(nchars->report().c_str(), stdout);
	if (nstage) std::fputs(nstage->report().c_str(), stdout);
	if (vflip) std::fputs(vflip->report().c_str(), stdout);
	if (nvu1x) std::fputs(nvu1x->report().c_str(), stdout);
	if (nhud) std::fputs(nhud->report().c_str(), stdout);
	if (nmeasure) std::fputs(nmeasure->report(h.time().vblank_count()).c_str(), stdout);
	if (unlocks)
		std::printf("unlock_all apply_calls %llu unpack_calls %llu forced %llu\n",
		            (unsigned long long)h.override_calls(rt::boot::UnlockAll::kUnlockApply),
		            (unsigned long long)h.override_calls(rt::boot::UnlockAll::kUnpackVerify),
		            (unsigned long long)unlocks->forced());
	if (fearly)
		std::printf("fight_input_early moved %llu dropped %llu\n", (unsigned long long)fearly->moved(),
		            (unsigned long long)fearly->dropped());
	if (combo)
		std::printf("combo_window frames %d walks %llu widened %llu\n", combo_window,
		            (unsigned long long)h.override_calls(rt::boot::ComboWindow::kCancelWalk),
		            (unsigned long long)combo->widened());
	if (tsteps && (tsteps->ports() || tsteps->walks()))
		std::printf("turn_steps ports 0x%x walks %llu taken %llu\n", tsteps->ports(), (unsigned long long)tsteps->walks(),
		            (unsigned long long)tsteps->taken());
	std::printf("wall_s %.2f ee_cycles %llu vblanks %llu frames %llu\n", wall, (unsigned long long)h.time().now(),
	            (unsigned long long)h.time().vblank_count(), (unsigned long long)h.time().frame_count());
	std::printf("dispatches %llu nested %llu checkpoints %llu syscalls %llu unknown_syscalls %llu misses %llu "
	            "threads_ended %llu slow_reads %llu slow_writes %llu iop_packets %llu sif_dma %llu "
	            "kernel_patches %llu iop_reinits %llu\n",
	            (unsigned long long)st.dispatches, (unsigned long long)st.nested_dispatches,
	            (unsigned long long)st.checkpoints, (unsigned long long)st.syscalls,
	            (unsigned long long)st.unknown_syscalls, (unsigned long long)st.misses,
	            (unsigned long long)st.threads_ended, (unsigned long long)st.slow_reads,
	            (unsigned long long)st.slow_writes, (unsigned long long)st.iop_packets,
	            (unsigned long long)st.sif_dma, (unsigned long long)st.kernel_patches,
	            (unsigned long long)st.iop_reinits);
	const auto& ks = h.kernel().stats();
	std::printf("kernel switches %llu intc %llu dmac %llu handlers %llu alarms %llu idle %llu threads_current %d\n",
	            (unsigned long long)ks.switches, (unsigned long long)ks.intc_dispatches,
	            (unsigned long long)ks.dmac_dispatches, (unsigned long long)ks.handler_calls,
	            (unsigned long long)ks.alarms_fired, (unsigned long long)ks.idle_steps, h.kernel().current_thread());
	for (const auto& [num, u] : h.unknown_syscalls())
		std::printf("unknown_syscall 0x%02x calls %llu first_pc 0x%08x\n", num, (unsigned long long)u.calls, u.first_pc);
	for (const auto& e : h.learned())
		std::printf("learned 0x%08x via %s from 0x%08x hits %u\n", e.address, xfer_name(e.kind), e.from, e.hits);
	for (const auto& [sid, b] : h.iop().binds())
		std::printf("rpc_bind 0x%08x requests %llu unbound %llu\n", sid, (unsigned long long)b.requests,
		            (unsigned long long)b.unbound);
	for (const auto& [k, n] : h.iop().rpc_calls())
		std::printf("rpc_call 0x%08x fn 0x%x calls %llu\n", uint32_t(k >> 32), uint32_t(k), (unsigned long long)n);
	for (const auto& m : h.iop_hle().loaded_modules()) std::printf("iop_module %s\n", m.c_str());
	for (const auto& m : h.iop_hle().reboot_images()) std::printf("iop_reboot %s\n", m.c_str());
	const auto& ss = spu.stats();
	std::printf("rspu2 inited %d chunks %llu bytes_ee %llu bytes_spu %llu read_errors %llu unknown %llu\n",
	            spu.initialised() ? 1 : 0, (unsigned long long)ss.chunks, (unsigned long long)ss.bytes_ee,
	            (unsigned long long)ss.bytes_spu, (unsigned long long)ss.read_errors, (unsigned long long)ss.unknown);
	std::printf("rspu2 stream starts %llu feeds %llu sectors %llu skipped %llu refused %llu errors %llu\n",
	            (unsigned long long)ss.stream_starts, (unsigned long long)ss.stream_feeds,
	            (unsigned long long)ss.stream_sectors, (unsigned long long)ss.stream_skipped,
	            (unsigned long long)ss.stream_refused, (unsigned long long)ss.stream_errors);
	if (audio) {
		const auto& as = spu2.stats();
		const double secs = double(as.frames) / double(rt::spu2::kRate);
		auto db = [](double r) { return r > 0 ? 20.0 * std::log10(r / 32768.0) : -999.0; };
		std::printf("rspu2 sound keyons %llu keyoffs %llu audio_sectors %llu bgm_starts %llu bgm_sectors %llu "
		            "bgm_loops %llu bgm_unplayed %llu\n",
		            (unsigned long long)ss.voice_keyons, (unsigned long long)ss.voice_keyoffs,
		            (unsigned long long)ss.audio_sectors, (unsigned long long)ss.bgm_starts,
		            (unsigned long long)ss.bgm_sectors, (unsigned long long)ss.bgm_loops,
		            (unsigned long long)ss.bgm_unplayed);
		std::printf("rspu2 bgm resident %llu ee %llu ee_requests %llu ee_answers %llu ee_stray %llu movie_rows %llu "
		            "movie_audio_bytes %llu movie_audio_cut %llu movie_audio_stops %llu\n",
		            (unsigned long long)ss.bgm_resident, (unsigned long long)ss.bgm_ee,
		            (unsigned long long)ss.ee_requests, (unsigned long long)ss.ee_answers,
		            (unsigned long long)ss.ee_stray, (unsigned long long)ss.movie_rows,
		            (unsigned long long)ss.movie_audio_bytes, (unsigned long long)ss.movie_audio_cut,
		            (unsigned long long)ss.movie_audio_stops);
		std::printf("spu2 frames %llu seconds %.2f rms_l %.1f rms_r %.1f dbfs_l %.1f dbfs_r %.1f peak %d clipped %llu "
		            "key_ons %llu voice_attrs %llu stream_bytes %llu stream_frames %llu underruns %llu dropped %llu "
		            "bad_blocks %llu\n",
		            (unsigned long long)as.frames, secs, spu2.rms(0), spu2.rms(1), db(spu2.rms(0)), db(spu2.rms(1)),
		            as.peak, (unsigned long long)as.clipped, (unsigned long long)as.key_ons,
		            (unsigned long long)as.voice_attrs, (unsigned long long)as.stream_bytes,
		            (unsigned long long)as.stream_frames, (unsigned long long)as.stream_underruns,
		            (unsigned long long)as.stream_dropped, (unsigned long long)as.bad_blocks);
		std::printf("spu2 voices polls %llu attrs %llu restarts %llu core1_key_ons", (unsigned long long)ss.voice_polls,
		            (unsigned long long)ss.voice_attrs,
		            (unsigned long long)as.restarts);
		for (uint32_t v = 0; v < rt::spu2::kVoices; ++v) std::printf(" %u", as.key_ons_by_voice[1][v]);
		std::printf("\n");
		if (!wav_path.empty()) std::printf("wav frames %llu written\n", (unsigned long long)wav.frames());
		wav.close();
		if (tvf) std::fclose(tvf);
		if (amix) {
			const rt::boot::AudioMix::Stats ms = amix->stats();
			std::printf("audio_device dropped_frames %llu padded_frames %llu underruns %llu dry_frames %llu pads %llu "
			            "fades_in %llu\n",
			            (unsigned long long)audio_dropped, (unsigned long long)audio_padded, (unsigned long long)ms.underruns,
			            (unsigned long long)ms.underrun_frames, (unsigned long long)ms.pads, (unsigned long long)ms.fades_in);
		}
		dev_stop.f();
		if (bgm) {
			const rt::boot::BgmHost::Stats bh = bgm->stats();
			std::printf("bgm-host mode %s starts %llu stops %llu ends %llu switches %llu sectors %llu loops %llu "
			            "underrun_frames %llu read_errors %llu rendered %llu pending %zu\n",
			            bgm_host_mode.c_str(), (unsigned long long)bh.starts, (unsigned long long)bh.stops,
			            (unsigned long long)bh.ends, (unsigned long long)bh.switches, (unsigned long long)bh.sectors,
			            (unsigned long long)bh.loops, (unsigned long long)bh.underruns, (unsigned long long)bh.read_errors,
			            (unsigned long long)bh.rendered, bgm_pending.size());
		}
		if (!wav_dev_path.empty()) std::printf("wav-device frames %llu written\n", (unsigned long long)wav_dev.frames());
		wav_dev.close();
	}
#if RT_BOOT_WINDOW
	if (win)
		std::printf("pacing %s clock %s waits %llu sleep_s %.2f resyncs %llu lead_ms %.1f\n", unpaced ? "off" : "on",
		            pace_display ? "display" : !adev || pace_mode == "host" ? "host" : (pace_mode == "audio" ? "audio" : "locked"),
		            (unsigned long long)paced_waits, paced_sleep_s,
		            (unsigned long long)(pacer.resyncs() + locked.resyncs()), locked.mean_lead() * 1000.0);
	if (pace_display)
		std::printf("pacing display period %s %.4f ms phase_ms %.2f phase_error_ms %.2f refreshes %d backoffs %llu "
		            "restarts %llu audio_stretched %llu\n",
		            dpacer.measured() ? "presents(measured)" : display_clock ? "refresh" : "presents",
		            dpacer.period() * 1e3, dpacer.target() * 1e3, dpacer.last_error() * 1e3, dpacer.refreshes(),
		            (unsigned long long)dpacer.backoffs(), (unsigned long long)dpacer.resyncs(), (unsigned long long)audio_stretched);
	if (!unpaced && gs_queue > 0)
		std::printf("pacing display_queue %d waits %llu wait_s %.2f\n", gs_queue, (unsigned long long)queue_waits, queue_wait_s);
#endif
#if RT_BOOT_GS_HW
	// --present-log from the frame records (both platforms; Metal's pin hooks also write theirs
	// with --gs metal --render pin): the display times and the intervals between consecutive shown
	// frames against the VBLANK (16.683 ms): median, p5, p95, how many are off by more than 2 ms
	// (uneven presentation: e.g. 2 and 3 refreshes in turn at 144 Hz) or held 1.5 VBLANKs or more.
	if (!present_log_path.empty() && !presented_times.empty()) {
		std::vector<double> iv;
		uint64_t never = 0;
		for (size_t i = 0; i < presented_times.size(); ++i) {
			if (presented_times[i] <= 0) {
				++never;
				continue;
			}
			if (i > 0 && presented_times[i - 1] > 0) iv.push_back((presented_times[i] - presented_times[i - 1]) * 1e3);
		}
		const double vbl = 1001.0 / 60.0;
		uint64_t off = 0, held = 0;
		double dev = 0;
		for (double d : iv) {
			if (std::fabs(d - vbl) > 2.0) ++off;
			if (d >= 1.5 * vbl) ++held;
			dev += std::fabs(d - vbl);
		}
		std::vector<double> sv = iv;
		std::sort(sv.begin(), sv.end());
		auto pct = [&](double q) { return sv.empty() ? 0.0 : sv[std::min(sv.size() - 1, size_t(q * double(sv.size())))]; };
		std::printf("present intervals %zu median_ms %.3f p5_ms %.3f p95_ms %.3f mean_abs_dev_ms %.3f off_2ms %llu held %llu "
		            "never_shown %llu of %zu\n", iv.size(), pct(0.5), pct(0.05), pct(0.95), iv.empty() ? 0.0 : dev / double(iv.size()),
		            (unsigned long long)off, (unsigned long long)held, (unsigned long long)never, presented_times.size());
		// vsync() -> on the display (the GS thread, the presenter, the display's queue).
		std::vector<double> lv = present_lat;
		std::sort(lv.begin(), lv.end());
		if (!lv.empty())
			std::printf("present latency %zu median_ms %.2f p5_ms %.2f p95_ms %.2f\n", lv.size(), lv[lv.size() / 2],
			            lv[lv.size() / 20], lv[std::min(lv.size() - 1, lv.size() * 19 / 20)]);
#if RT_BOOT_D3D11
		if (FILE* f = std::fopen(present_log_path.c_str(), "w")) {
			for (double t : presented_times) std::fprintf(f, "%.6f\n", t);
			std::fclose(f);
		}
#endif
	}
#endif
#if RT_BOOT_WINDOW
	if (!pace_log_path.empty()) {
		if (FILE* f = std::fopen(pace_log_path.c_str(), "w")) {
			for (double t : pace_log) std::fprintf(f, "%.6f\n", t);
			std::fclose(f);
		}
	}
#endif
	const auto& sk = h.sink();
	std::printf("gs writes %llu p1 %llu p2 %llu p3 %llu image_qwords %llu packets %llu priv %llu flips %llu\n",
	            (unsigned long long)sk.writes, (unsigned long long)sk.writes_by_path[1],
	            (unsigned long long)sk.writes_by_path[2], (unsigned long long)sk.writes_by_path[3],
	            (unsigned long long)sk.image_qwords, (unsigned long long)sk.packets, (unsigned long long)sk.priv_writes,
	            (unsigned long long)flips.flips);
	{
		RtIpuStats is{};
		rt_ipu_stats(h.ipu(), &is);
		std::printf("ipu commands %llu macroblocks %llu non_intra %llu starved %llu unsupported %u out_hash 0x%016llx\n",
		            (unsigned long long)is.commands, (unsigned long long)is.macroblocks,
		            (unsigned long long)is.non_intra, (unsigned long long)is.starved, is.unsupported,
		            (unsigned long long)is.out_hash);
	}
	// DMAC channel registers (CHCR/QWC) and D_STAT, IPU CTRL/BP: which channel or unit waits.
	{
		static const struct {
			const char* name;
			uint32_t base;
		} chs[] = {{"vif0", RT_DMAC_CH_VIF0},       {"vif1", RT_DMAC_CH_VIF1},  {"gif", RT_DMAC_CH_GIF},
		           {"ipu_from", RT_DMAC_CH_FROM_IPU}, {"ipu_to", RT_DMAC_CH_TO_IPU}, {"sif0", RT_DMAC_CH_SIF0},
		           {"sif1", RT_DMAC_CH_SIF1},       {"spr_from", RT_DMAC_CH_FROM_SPR}, {"spr_to", RT_DMAC_CH_TO_SPR}};
		std::printf("dmac d_stat 0x%08x", rt_dmac_read32(h.dmac(), RT_DMAC_D_STAT));
		for (const auto& ch : chs)
			std::printf(" %s %08x/%x", ch.name, rt_dmac_read32(h.dmac(), ch.base + RT_DMAC_CHCR),
			            rt_dmac_read32(h.dmac(), ch.base + RT_DMAC_QWC));
		std::printf("\n");
		RtDmacStats ds{};
		rt_dmac_stats(h.dmac(), &ds);
		std::printf("dmac qwords/tags");
		static const char* const ch_names[RT_DMAC_NCH] = {"vif0", "vif1", "gif",  "ipu_from", "ipu_to",
		                                                  "sif0", "sif1", "sif2", "spr_from", "spr_to"};
		for (int i = 0; i < RT_DMAC_NCH; ++i)
			std::printf(" %s %llu/%llu", ch_names[i], (unsigned long long)ds.qwords[i], (unsigned long long)ds.tags[i]);
		std::printf(" mfifo_empty %u stalls %u bus_errors %u\n", ds.mfifo_empty, ds.stalls, ds.bus_errors);
		std::printf("ipu ctrl 0x%08x bp 0x%08x\n", rt_ipu_read32(h.ipu(), RT_IPU_CTRL), rt_ipu_read32(h.ipu(), RT_IPU_BP));
	}
	std::printf("vu1 starts %llu ends %llu xgkicks %llu mpg_bytes %llu unknown %llu vu0_ignored %llu "
	            "vu0_calls %llu vu0_unfinished %llu\n",
	            (unsigned long long)st.vu1_starts, (unsigned long long)st.vu1_ends, (unsigned long long)st.vu1_xgkicks,
	            (unsigned long long)st.vu1_mpg_bytes, (unsigned long long)st.vu1_unknown,
	            (unsigned long long)st.vu0_starts_ignored, (unsigned long long)st.vu0_calls,
	            (unsigned long long)st.vu0_unfinished);
	std::printf("vu tier %s vu1_pairs %llu vu1_decodes %llu\n", vu_tier.c_str(),
	            (unsigned long long)h.vu1().stats().pairs, (unsigned long long)h.vu1().stats().decodes);
	std::printf("vu1-aot runs %llu fallbacks %llu exits %llu verifies %llu\n", (unsigned long long)st.vu1_aot_runs,
	            (unsigned long long)st.vu1_aot_fallbacks, (unsigned long long)st.vu1_aot_exits,
	            (unsigned long long)st.vu1_aot_verifies);
	std::printf("vu0-aot runs %llu fallbacks %llu exits %llu verifies %llu mpgs %llu mpg_bytes %llu code_changes %llu "
	            "direct %llu\n",
	            (unsigned long long)st.vu0_aot_runs, (unsigned long long)st.vu0_aot_fallbacks,
	            (unsigned long long)st.vu0_aot_exits, (unsigned long long)st.vu0_aot_verifies,
	            (unsigned long long)st.vu0_mpgs, (unsigned long long)st.vu0_mpg_bytes,
	            (unsigned long long)st.vu0_code_changes, (unsigned long long)st.vu0_direct_calls);
	if (!vu1_dump_dir.empty()) std::fputs(h.write_vu1_dump().c_str(), stdout);
	if (!vu0_dump_dir.empty()) std::fputs(h.write_vu0_dump().c_str(), stdout);
#if RT_BOOT_GS_HW
	if (metal) {
		const rt::gs::HwStats& m = metal->stats();
		std::printf("gs-%s input %s thread %s ad_qwords %llu image_qwords %llu raw_qwords %llu raw_spans %llu "
		            "transfers %llu vsyncs %llu priv_writes %llu\n",
		            kGsHwMode, metal->raw() ? "raw" : "repack", gs_sync ? "sync" : "gs", (unsigned long long)m.ad_qwords,
		            (unsigned long long)m.image_qwords, (unsigned long long)m.raw_qwords,
		            (unsigned long long)m.raw_spans, (unsigned long long)m.transfers, (unsigned long long)m.vsyncs,
		            (unsigned long long)m.priv_writes);
		if (!gs_sync)
			std::printf("gs-thread commands %llu full_waits %llu vsync_waits %llu syncs %llu\n",
			            (unsigned long long)m.commands, (unsigned long long)m.full_waits,
			            (unsigned long long)m.vsync_waits, (unsigned long long)m.syncs);
		if (gs_hash)
			std::printf("gs-%s input_hash 0x%016llx\n", kGsHwMode, (unsigned long long)metal->input_hash());
#if RT_BOOT_RENDER
		if (rtap) {
			metal->sync();
			rtap->ren.print_stats(stdout);
			rtap->print(stdout);
		}
#endif
		if (metal->native_enabled()) {
			const rt::gs::NativeStats n = metal->native_stats();
			std::printf("gs-native batches %llu markers %llu runs %llu draws %llu triangles %llu missing_batch %llu "
			            "bad_run %llu no_target %llu no_depth %llu no_source %llu palette_source %llu sampled %llu "
			            "models %llu looked_up %llu encode_ms %.1f\n",
			            (unsigned long long)n.batches, (unsigned long long)n.markers, (unsigned long long)n.runs,
			            (unsigned long long)n.draws, (unsigned long long)n.triangles,
			            (unsigned long long)n.missing_batch, (unsigned long long)n.bad_run,
			            (unsigned long long)n.no_target, (unsigned long long)n.no_depth,
			            (unsigned long long)n.no_source, (unsigned long long)n.palette_source,
			            (unsigned long long)n.sampled, (unsigned long long)n.models, (unsigned long long)n.looked_up, n.encode_ms);
		}
		if (metal->hud_enabled()) {
			const rt::gs::HudStats n = metal->hud_stats();
			std::printf("gs-hud font %s pushed %llu markers %llu drawn %llu draws %llu missing %llu repeats %llu glyphs %llu "
			            "font_draws %llu no_target %llu no_source %llu replaced %llu estimated %llu refit %llu encode_ms %.1f\n",
			            n.font.c_str(), (unsigned long long)n.pushed, (unsigned long long)n.markers,
			            (unsigned long long)n.drawn, (unsigned long long)n.draws, (unsigned long long)n.missing,
			            (unsigned long long)n.repeats,
			            (unsigned long long)n.glyphs, (unsigned long long)n.font_draws, (unsigned long long)n.no_target,
			            (unsigned long long)n.no_source, (unsigned long long)n.replaced, (unsigned long long)n.estimated,
			            (unsigned long long)n.refit, n.encode_ms);
		}
		if (metal->stage_enabled()) {
			const rt::gs::StageStats n = metal->stage_stats();
			std::printf("gs-stage streams %llu markers %llu qwords %llu missing %llu waits %llu wait_ms %.1f transfer_ms %.1f\n",
			            (unsigned long long)n.streams, (unsigned long long)n.markers, (unsigned long long)n.qwords,
			            (unsigned long long)n.missing, (unsigned long long)n.waits, n.wait_ms, n.transfer_ms);
			if (n.gpu_streams || n.gpu_failed)
				std::printf("gs-stage-gpu streams %llu passes %llu records %llu runs %llu draws %llu triangles %llu models %llu "
				            "ring_waits %llu ring_overflows %llu no_target %llu no_source %llu failed %llu ms %.1f compute_gpu_ms %.1f passes_begun %llu\n",
				            (unsigned long long)n.gpu_streams, (unsigned long long)n.gpu_passes,
				            (unsigned long long)n.gpu_records, (unsigned long long)n.gpu_runs, (unsigned long long)n.gpu_draws,
				            (unsigned long long)n.gpu_tris, (unsigned long long)n.gpu_models,
				            (unsigned long long)n.gpu_ring_waits, (unsigned long long)n.gpu_ring_overflows,
				            (unsigned long long)n.gpu_no_target, (unsigned long long)n.gpu_no_source,
				            (unsigned long long)n.gpu_failed, n.gpu_ms, n.gpu_compute_ms, (unsigned long long)n.gpu_passes_begun);
		}
		if (gs_scale != 1.0 || gs_scale_auto || !gs_rescale.empty() || !gs_textures.empty() || !gs_dump.empty()) {
			const rt::gs::TextureStats t = metal->texture_stats();
			std::printf("gs-%s scale %.3f replacements %s loaded %u dumped %u\n", kGsHwMode, double(metal->upscale()),
			            t.indexed ? "found" : "none", t.loaded, t.dumped);
		}
		if (!frames_dir.empty())
			std::printf("frames written %llu every %llu vblanks readback_ms_per_frame %.2f\n",
			            (unsigned long long)frames_written, (unsigned long long)frame_every,
			            frames_written ? frame_read_s * 1e3 / double(frames_written) : 0.0);
		if (!png.empty()) {
			rt::gs::Frame f;
			const bool ok = metal->read_frame(&f.width, &f.height, &f.rgba);
			std::printf("frame %ux%u hash 0x%016llx png %s\n", f.width, f.height, (unsigned long long)f.hash(),
			            ok && write_png(png, f) ? "written" : "none");
		}
	}
#endif
	if (gs_mode == "soft") {
		const auto& u = soft.unsupported();
		const auto& ds = soft.stats();
		const uint64_t gf = std::max<uint64_t>(1, h.time().frame_count());
		std::printf("softgs pixels %llu prims %llu textured %llu gouraud %llu blended %llu ztested %llu atested %llu "
		            "fogged %llu clut_loads %llu local_copies %llu draw_s %.2f draw_ms_per_frame %.2f\n",
		            (unsigned long long)soft.pixels_written(), (unsigned long long)ds.prims,
		            (unsigned long long)ds.textured, (unsigned long long)ds.gouraud, (unsigned long long)ds.blended,
		            (unsigned long long)ds.ztested, (unsigned long long)ds.atested, (unsigned long long)ds.fogged,
		            (unsigned long long)ds.clut_loads, (unsigned long long)ds.local_copies, double(ds.draw_ns) * 1e-9,
		            double(ds.draw_ns) * 1e-6 / double(gf));
		std::printf("softgs unsupported lines %llu frame_psm %llu tex_psm %llu transfer_dir %llu transfer_psm %llu "
		            "aa1 %llu\n",
		            (unsigned long long)u.lines, (unsigned long long)u.frame_psm, (unsigned long long)u.tex_psm,
		            (unsigned long long)u.transfer_dir, (unsigned long long)u.transfer_psm, (unsigned long long)u.aa1);
		std::printf("softgs threads %u batches %llu serial_prims %llu\n", soft.threads(),
		            (unsigned long long)soft.batches(), (unsigned long long)soft.serial_prims());
		if (!frames_dir.empty())
			std::printf("frames written %llu every %llu vblanks readback_ms_per_frame %.2f\n",
			            (unsigned long long)frames_written, (unsigned long long)frame_every,
			            frames_written ? frame_read_s * 1e3 / double(frames_written) : 0.0);
		if (!png.empty()) {
			const rt::gs::Frame f = soft.read_frame(true);
			std::printf("frame %ux%u hash 0x%016llx png %s\n", f.width, f.height, (unsigned long long)f.hash(),
			            write_png(png, f) ? "written" : "none");
		}
	}
	if (asset) {
		const auto& a = asset->stats();
		std::printf("asset-log loads %llu bytes %llu transfers %llu moves %llu with_ea %llu in_file %llu verified %llu "
		            "clut_uploads %llu p3_unmatched_qwords %llu\n",
		            (unsigned long long)a.loads, (unsigned long long)a.load_bytes, (unsigned long long)a.uploads,
		            (unsigned long long)a.moves, (unsigned long long)a.with_ea, (unsigned long long)a.in_file,
		            (unsigned long long)a.verified, (unsigned long long)a.clut_uploads,
		            (unsigned long long)a.p3_unmatched_qwords);
		if (asset_log) std::fclose(asset_log);
#if RT_BOOT_GS_HW
		if (metal && metal->asset_enabled()) {
			const rt::gs::AssetStats s = metal->asset_stats();
			std::printf("gs-asset notes %llu entries %llu lookups %llu composed %llu pasted %llu no_asset %llu no_palette %llu "
			            "by_colours %llu no_image %llu stale_cells %llu images %llu load_failed %llu compose_ms %.1f "
			            "decode_ms %.1f gs_ms %.1f frame_max_ms %.1f at_vsync %llu frames_over_8ms %llu queued %llu "
			            "injected %llu inject_failed %llu pending_hits %llu inject_ms %.1f wait_vsyncs %llu max %llu "
			            "composed_now %llu prefetched %llu wait_ms %.1f inject_mb %.1f "
			            "inject_dropped %llu volatile_skipped %llu volatile_queued %llu\n",
			            (unsigned long long)s.notes, (unsigned long long)s.entries, (unsigned long long)s.lookups,
			            (unsigned long long)s.composed, (unsigned long long)s.assets_pasted, (unsigned long long)s.no_asset,
			            (unsigned long long)s.no_palette, (unsigned long long)s.by_colours, (unsigned long long)s.no_image, (unsigned long long)s.stale_cells,
			            (unsigned long long)s.images_loaded, (unsigned long long)s.load_failed, s.compose_ms,
			            s.decode_ms, s.gs_ms, s.frame_max_ms, (unsigned long long)s.frame_max_vsync,
			            (unsigned long long)s.frames_over_8ms, (unsigned long long)s.queued,
			            (unsigned long long)s.injected, (unsigned long long)s.inject_failed,
			            (unsigned long long)s.pending_hits, s.inject_ms, (unsigned long long)s.wait_vsyncs,
			            (unsigned long long)s.wait_vsyncs_max, (unsigned long long)s.composed_now,
			            (unsigned long long)s.prefetched, s.wait_ms, double(s.inject_bytes) / 1048576.0,
			            (unsigned long long)s.inject_dropped,
			            (unsigned long long)s.volatile_skipped, (unsigned long long)s.volatile_queued);
		}
#endif
	}
	if (census)
		std::printf("gs_census scenes %zu %s\n", census->scenes(), census->write_tsv(gs_census_path) ? "written" : "not written");
	if (texlog)
		std::printf("tex_log from %llu prims %llu keys %zu %s\n", (unsigned long long)texlog->from,
		            (unsigned long long)texlog->prims, texlog->keys(),
		            texlog->write_tsv(tex_log_path) ? "written" : "not written");
	for (uint32_t w : watch) std::printf("watch 0x%08x = 0x%08x\n", w, h.read32(w));
	if (!learned_path.empty()) {
		std::ofstream o(learned_path);
		o << "# PS2RC-GENERATED: game-derived, never commit\n" << h.learned_facts();
	}
	if (make_vs) return make_vs_ok ? 0 : 1;  // --make-vs-snapshot
	return lobby_exit;  // 0, or with --lobby 21 (back to the room)
}
