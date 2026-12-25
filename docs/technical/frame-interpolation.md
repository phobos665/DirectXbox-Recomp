# Frame interpolation

Frames shown between a title's own, so motion looks smoother than 60 while
the title itself still runs at 60. Written 1 October 2026 for xboxrecomp
developers. The code is `src/hle/hle_d3d8_interp.c`; its header comment is the
reference, and this note is the overview and the measurements.

## Why this, and not a higher frame rate

Games of this era step their simulation once a frame. TimeSplitters 2
uncapped runs its physics and timers fast (`resolution-and-framerate.md`), and
making each title's logic time-based is months of work per title that helps
no other. So the title stays at 60, and the toolkit draws the extra frames:
it keeps each frame's host calls and draws the newest frame again with the
matrices in its vertex constants blended part of the way back toward the
frame before. The title never learns these frames exist.

## Switching it on

| Setting | Values |
| --- | --- |
| `RECOMP_FRAME_INTERP` / `frame_interp` | `1` off (the default), `2`-`4` frames shown for each one the title draws. The launcher's "Frame interpolation" row |
| `RECOMP_INTERP_PROJECTION` / `interp_projection` | the first of the 4 projection registers, or `none`. Default: what the title said, else the Hor+ register |
| `RECOMP_INTERP_AFFINE` / `interp_affine` | `64-75`: a run of 4-register affine matrices (model-view, bones), or `none` |

A title project says which registers are which with
`xbox_D3D8SetInterpRegisters(projection, affine_first, affine_count)` (in
`d3d8_xbox.h`); the settings override it. TimeSplitters 2 calls it with
`(60, 64, 12)` at its first present (`src/recomp_manual.c` in split2-recomp).
Without it nothing but the projection is blended, which is right for no
title's moving objects: find the registers first (below).

A title that draws in world space, with view and projection multiplied
together in one register run, calls `xbox_D3D8SetInterpWorldSpace(
view_projection, affine_first, affine_count, affine_rows, jump)` instead. The
affine matrices (a world matrix, a skinned mesh's bones) can take 3 registers
each, and `jump` is how far the camera or a matrix can move in one frame, in
the title's units, before it is a cut: the matrices hold world positions, so
"half its distance" says nothing about them. The five-second report's "the
camera moved up to N units in a frame" is what to choose it from. Tony Hawk's
Pro Skater 2X calls it with `(117, 96, 6, 3, 400)`: its camera moves up to
about 130 units a frame.

A title whose programs do not agree on where their matrices are calls
`xbox_D3D8SetInterpAuto(bones_first, bones_count, jump)`. The projection and the
model-view are then read off each vertex program (`nv2a_vsh_projection_register`,
the same reading `REGISTER AUTO` uses for widescreen), and fixed-function draws are
blended by their WORLD, VIEW and PROJECTION transforms. Only bones that a program
indexes have to be named: 4 registers each, counted as the hardware does (the D3D
constant plus 96). Jet Set Radio Future calls it with `(107, 84, 50)`.

Best with variable refresh (`vrr`, fullscreen), where each frame is shown the
moment it is presented. Windowed, the compositor shows the newest frame at
each refresh of the display, which is still smoother than 60 but uneven.

## How it works

**Where the time comes from.** The flip gate (`xbox_memory_layout.c`) holds a
finished frame until its vblank. TimeSplitters 2 finishes a frame in 2-5 ms
and then waits 11-14. The gate lends that wait to the module
(`xbox_Nv2aFlipGateSetIdle`): frame N is complete before the moment halfway
between N-1 and N, so the in-between frame is drawn from N-1 and N, and N is
still shown at its vblank as it always was. **At 2x this adds no latency.**
Nothing is extrapolated.

**What is kept** (`hle_d3d8_record.c`, while `hle_d3d8_interp_rec` is set):
every host call that changes state or draws, as an op in the deferred queue's
format, from the frame's start. The frame starts with a snapshot of the state
set before it (`hle_d3d8_interp_snapshot`, `capture_snapshot`'s list as ops),
so running the list draws the frame again. Vertex constants are kept as
src/hle gave them, before Hor+ scales its register, because they go through
the same setter again. Each draw is kept with a key (a hash of its vertex and
index bytes, its program, shape, textures and target) and the values of the
registers that are blended. Texture releases and program deletes wait until
no kept list can name them. Screen copies are wrapped
(`host_CopyBackBufferToTexture`) so an in-between frame copies its own screen.

**Drawing it.** `xbox_D3D8InterpBegin` points "the back buffer" at a second
image the size of the scene: the scene target still holds frame N, about to be
shown. The kept list runs through the same `host_*` wrappers with keeping off;
before each draw, its blended registers are set. Then the F9 overlay, the
present (`xbox_D3D8InterpPresent`, which does not count a frame), and
`xbox_D3D8InterpEnd`.

**Matching** frame N's draws to N-1's, in three tiers:

1. the same bytes, program, shape and target; of several copies of one mesh,
   the one nearest in translation;
2. the same program, shape, textures and target (a mesh the CPU rewrites);
3. the same program, stride, primitive type and target (a batch the CPU
   builds, whose count and textures change every frame: particles).

Unmatched draws are drawn as N drew them.

**Blending.** The projection term by term, when both frames have the same kind
(perspective or not). Each affine matrix is split by polar decomposition into
rotation and the rest; the rotation is blended as a quaternion, the rest and
the translation linearly, so a turning object keeps its size. Only what the
draw's program reads is blended (`d3d8_vsh_bound_reads`): a register the
program never reads holds whatever was last put there. Only draws whose
program goes through the projection are blended, so screen-space draws (HUD,
menus) are N's to the pixel and do not shimmer. A matrix that turned more than
45 degrees, or moved by more than half its distance, in one frame is a cut,
and drawn as N has it.

A view-projection is blended term by term too, which is a camera moving in a
straight line and turning a little off its arc: over 3 degrees in a frame, out
by 0.03% in size, and the same for every draw, so nothing comes apart. A camera
that turned over 45 degrees or moved past the title's `jump` is a cut.

When a title keeps the camera in every object's own matrix, the translation of a
far object sweeps a long way as the camera turns, and blending it linearly would
pull near geometry off its arc. In the automatic mode the camera's position as the
object sees it is blended instead, when that moved less than the translation. Level
pieces that found no match borrow the blend of a matched draw that has the same
world matrix, so the pieces of one level stay together.

In world space the camera is all that moves a piece of the level, so those draws
are not matched at all: each camera of a frame is paired with the nearest one of
the frame before on the same target, and every draw takes its camera's. A level
clipped on the CPU sends different vertices every frame, and matched draw by draw
its near pieces were drawn through the new camera among neighbours drawn through
a blended one. Only the draws with affine matrices (skinned meshes) need a match.
Fixed-function draws in perspective are blended as well: the view and projection
they were given term by term, from the draw through the paired camera, and the
world matrix as an affine one, from the matched draw.

**Held frames.** A frame is not interpolated, and the display keeps N-1 until
N as at 60, when it has no 3D, when less than 60% of its 3D primitives
matched, when more than half were cut, when a movie went over it, while a
capture is being written, or when the redraw would not finish before the
vblank.

**Pacing.** In-between frame k of n is due k/n of the way from the last frame
shown to the vblank that shows this one. It is started early by what a redraw
has been costing (measured up to its present; a Vulkan present can then block
on the next image), and given up if it would not be done before the vblank.
Its blend is for the moment it is shown.

## Results: TimeSplitters 2, Siberia

Offline first (week 1). `RECOMP_D3D8_CAPTURE_EVERY=1` records consecutive
frames and `d3d8_replay --const-patch` redraws a capture with constants
replaced per draw. From three consecutive gameplay frames N-1, N, N+1 (walking
and turning), N-1 and N+1 blended at 0.5 were compared with the real N:

| | |
| --- | --- |
| 3D primitives matched | 94-100% |
| Blend closer to the real frame than repeating N-1 | 8 of 8 triples: 38.3-40.9 dB against 27.4-27.8 dB |

Live, 2x, D3D11, the same walk (five-second windows):

| | |
| --- | --- |
| Game frames | 60.0 a second, unchanged |
| In-between frames shown | 296-300 for each 300 frames in play |
| 3D primitives matched | 98-100% |
| Redraw | 0.2-0.9 ms average, under 2.7 ms worst |
| Shown from its moment | 0.15-0.37 ms average, about 1 ms worst |
| Blend | 0.51-0.52 average (0.5 is on time) |
| Held | menus with no 3D, the cut from the level's intro to play, empty frames at loads |

Vulkan submits more slowly than D3D11 (its own frames take about 1.5 ms
longer): at 2x the redraw is 1.3-3.4 ms and pacing is as good; at 3x most
slots fit and some are late, and are skipped.

## Results: Tony Hawk's Pro Skater 2X

2x, D3D11, widescreen, the title's recorded demos in five-second windows:
293-298 in-between frames shown for each 300, a redraw 0.2-0.4 ms on average, the
game at 60.0 throughout. What is held is the demos' own camera cuts.

## Results: Jet Set Radio Future

2x, D3D11, mission 0220, skating with scripted input: 292-300 in-between frames
shown for each 300 once play has settled, 99-100% of the 3D matched, a redraw
0.2-1.1 ms on average. Mission 0230 at 3x in widescreen: 594-600 for each 300 frames.

Choosing `jump`: the report says how many matched matrices moved further than it, and
`RECOMP_INTERP_DEBUG=1` how the moves are spread. Motion tapers off below 50 here, and
at the camera cut 98 of 107 matrices moved 50 to 100. Only a mesh's first bone is
counted: the slots past the bones it has hold another mesh's.

## Diagnostics

- The five-second report: `[INTERP] 2x: 300 frames, 300 in-between shown, 0
  late; held ...; matched 100% of 3D primitives; redraw ... ms; shown ... ms
  from its moment; blend ...`. Frames that are neither shown nor held ran past
  their vblank, so there was no wait to use.
- `RECOMP_INTERP_DUMP=<prefix>` with `RECOMP_INTERP_DUMP_FROM=<swap>` writes
  in-between frames as BMPs, and prints the blend each was drawn at: writing the
  files makes frames late, so expect more than 0.5. Beside `RECOMP_HLE_D3D8_DUMP_EVERY=1` from the same
  swap, they sit between the frames either side.
- `RECOMP_INTERP_DEBUG=1` prints the draws behind a frame held as a cut.
- F9's overlay shows the game's frame rate and, with interpolation, what is
  shown.

**Finding a title's registers.** Capture two consecutive frames
(`RECOMP_D3D8_CAPTURE_EVERY=1`) and look at the constants of a few draws:
a projection is `(sx,0,0,0) (0,sy,0,0) (0,0,a,b) (0,0,±1,0)` and set once or
twice a frame; a model-view changes from draw to draw, with `(0,0,0,1)` in its
fourth register.

## Limits and next steps

- **Particles the CPU positions stay at 60** (TS2's snow). Blending their
  vertex positions for tier-2 matches would fix it.
- **Fixed-refresh displays at a rate that is not a multiple of 60** (144 Hz)
  need VRR, or a render thread that shows the state at a fixed small delay
  (the design's "model B", 3-4 weeks).
- **Fixed-function draws** are blended in the world-space and automatic modes only.
- **Push-buffer draws** (Burnout 2 in two places, XGRA, Breakdown) never reach
  the host as draws and cannot be redrawn.
- **Deferred frames** (`RECOMP_HLE_D3D8_DEFER`) are not combined with this.
- A title that does not clear its depth buffer each frame is not handled: the
  in-between frame shares the device depth buffer.
