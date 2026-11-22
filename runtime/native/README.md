<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_native: TTT's characters drawn natively

Hand-written, game-specific code that draws TTT's characters and stage natively instead of
through the emulated VU programs and GS packets. Game-specific by design: the addresses are TTT's
(SCPS-560.02).

| Target | Platforms | What |
|---|---|---|
| `rt_native` | all | `include/rt_native/chars.h`: EE memory view, the model walk of `skin_mesh_draw` 0x343bd0 (bone lists into a VU0 palette, group and strip records), the three skinning programs (0x0000 diffuse, 0x0250 diffuse + specular, 0x0c30 environment map; `src/skin_programs.cpp`, a clean-room implementation of their functional specification, with `include/rt_native/skin_msl.h` the same steps as Metal shader text for the GPU paths), the GIF packet the EE would send, a minimal PACKED decoder, a draw collector (GS writes to triangles with their state) and a vertex comparison |
| `rt_native` GPU form | all | `include/rt_native/chars_gpu.h`: a mesh list read once into static arrays for GPU skinning (vertex records with their influences resolved from palette slots to bone ids, strips with their program, triangles, runs of equal GS state), its marker stream (the state writes as A+D qwords and one marker write per run, which replaces the list's packets with `--gs metal`), the pass constants, and `skin_gpu_vertex`, the C++ form of the vertex shader of `runtime/limbs/gs-pin/src/native_draw_metal.mm` (test `gpu_list_matches_walk`: every vertex as the record walk skins it) |
| `rt_native` stage form | all | `include/rt_native/stage_gpu.h`: a VU1 mesh of 0x0280 (`vu1_mesh_send` 0x341f18) as a static form from one reference run of its VIF1 stream (every start's input image, every record with its vertex loop, the kernel's threads one per vertex, the strips' triangles as output qwords, runs of equal GS state with their state writes, each run's vertex alpha range); `src/stage_vertex.inc`, the stage vertex program (a clean-room implementation of the functional specification of 0x0280's records) in the subset C and MSL share, one function per record or per vertex (the full sequential result either way); `src/stage_vertex_cpu.c`, the same on the CPU (`stage_cpu_run`, the twin of the GPU kernel of `runtime/limbs/gs-pin/src/native_draw_metal.mm`; rt-boot builds a mesh's form only when the twin reproduces the reference run's packets) (tests `stage_static_form`, `stage_cpu_form`, `stage_vectors`) |
| `rt_native_metal` | Apple | `include/rt_native/chars_metal.h`: an offscreen Metal renderer of a draw list: the GS pixel pipeline in one hand-written shader (STQ texturing with the GS wrap modes and bilinear filter, TFX, alpha test with its fail actions as two passes, depth test, the ALPHA equation and FBMSK through programmable blending) |
| `rt-n12a-chars` | all (Metal parts on Apple) | the offline check on an `rt-boot --gs soft --n12a-capture DIR@V` capture: native skinning from the captured EE memory, vertex comparison with the emulation's GS writes, SoftGs replays (characters only, emulation and native; full frame with native characters), the Metal picture, per-pixel comparisons and PNGs |
| `rt_native_tests` | all | ctest `rt_native.*`: the skinning programs against values computed by hand and, with the stage program, against the specification's vectors (`tests/vectors/`, `stage_vectors`, `skin_vectors`; synthetic), the walk on a model built in the test, the decoder and the collector (synthetic data only) |

```sh
# $WORK: a work folder outside the checkout (the capture is game-derived)
rt-boot ... --gs soft --vsyncs 3502 --n12a-capture $WORK/n12a/cap@3500   # a capture in a fight
rt-n12a-chars $WORK/n12a/cap $WORK/n12a/out --scale 3
```

The pass constants (VU0 data 0x000-0x0bf and 0xfc0-0xfff, VF8-VF11) come from the capture's VU0
calls in the offline tool; in the game, `rt-boot --native-chars` (`runtime/host/tools/native_chars.h`)
reads them from VU0 data memory and the EE's VU0 registers after
`render_player_pass` 0x343578 wrote them, and calls `skin_mesh_entry` once per mesh-list entry.
VU0 holds one of two overlays: the fight's, whose 0x0250 is the diffuse + specular program, and
the character select's, whose 0x0250 is a copy of the diffuse program 0x0000 (two micro images of
`--vu0-dump`). `spec_is_diffuse_overlay` tells them apart from micro memory (the pair at 0x0250
equals the one at 0x0000) and `SkinRegs::spec_is_diffuse` / `GpuPass::mode` skin a specular
group's strips as diffuse ones then (test `specular_group_with_diffuse_overlay`); rt-boot reads
VU0 micro memory at every call, the offline tool the capture's `micro.bin`.

Debugging aids of the tool: `RT_N12A_PROBE=x,y` (the triangles over a pixel and their state),
`RT_N12A_DUMP_TEX=1` (the first decoded textures as PNG), `RT_N12A_SKIP_ABE=1` (no blended strips).
Every file the tool writes is game-derived: keep it in the work folder.
