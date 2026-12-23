# Tony Hawk's Pro Skater 2X

Bring-up notes, December 2026, for xboxrecomp developers. Title 41560001, XDK
3947 (D3D8, not LTCG), DirectSound 3925, `.text` 1.5 MB. The project is
`titles/thps2x`; its overrides, each with its reason, are in
`src/recomp_manual.c`.

## State

Start-up movies, menus, career mode in the Hangar (play, pause, statistics,
retry) and the title screen's recorded demos (three levels) run at 60 fps with
no unresolved call and no crash. Widescreen and frame interpolation work.

Not checked: sound by ear, saving and loading a career, two players, the park
editor, creating a skater, the other levels, the credits, Vulkan and macOS.

## Lifting, building, running

    py -3 -m tools.xdk_symbols "games/Tony Hawk's Pro Skater 2X/default.xbe"
    py -3 scripts/recompile.py "games/Tony Hawk's Pro Skater 2X/default.xbe" \
        --work-dir games/_pipeline/thps2x/out --project titles/thps2x
    cmake -S titles/thps2x -B titles/thps2x/build
    cmake --build titles/thps2x/build --config Release --parallel 6
    py -3 scripts/run_title.py thps2x --seconds 60 --dump 240 \
        --seq "4000:start,8000:a,12000:a,16000:a,20000:a,24000:a,28000:a" \
        -- RECOMP_SKIP_VIDEO=atvision,treyarch,nevrsoft,intro RECOMP_FPS=5

That sequence is in the Hangar about 16 seconds after the title screen. The pads
are not read until the start-up movies are over, and the sequence's clock starts
with the first read. With no input at all the title screen plays a recorded demo
after 40 seconds, then the next, which is the cheapest way to see other levels.

`RECOMP_SKIP_VIDEO=1` is not usable here: the main menu preloads
`movies\pose0..6.bik`, and the menu's destructor faults on the ones that are
missing. Name the start-up movies, as above.

## What it needed from the toolkit

| Found as | Cause |
| --- | --- |
| Hang or crash at the second movie | The APU path. One physical address can mean low RAM or the contiguous window, and Bink's buffer at 0x0114A000 stood in for a voice at 0x8114A000; a voice trap raised more than one interrupt, and its handle changed before the ISR read it |
| Start and A ignored, though `RECOMP_INPUT_LOG=1` showed the title reading them | It opens its pad without automatic polling and calls `XInputPoll`, which was not replaced and answered "not connected" |
| The Hangar's helicopter and jet, the S-K-A-T-E letters, pick-ups, rails and wires missing | They are fixed-function draws through a vertex declaration with no program. Its layout was read from the shader object as XDK 4627 and later lay it out; on 3947 that gave no position, and about a fifth of a level's draws were skipped. The log said so (`skipped ... 168740 declaration shader`); `run_title.py` now does too |
| Crash leaving the main menu | `RECOMP_SKIP_VIDEO=1`, above: the switch, not the title |

## Widescreen

The game has no 16:9 mode: it creates its device at 640x480 and never reads the
video settings. `sub_00193020` works out an x and a y scale for a viewport
(0x0030458C, 0x00304588; 0x1000 is 1) and `sub_00190FB0` builds the projection,
the view matrix the CPU culls with and the culling field of view from them, so
scaling x is the one change all three follow.

Only a level's camera is widened (`sub_00190FB0` called from `sub_00159C30`).
The menus are panels drawn in perspective, so "drew something in 3D" does not
tell a level from a menu: the title says which it is, and a few frames without a
level's camera go back to 4:3 between bars. The project says `CENTRE_2D` because
the game batches its text, and a batch holding a glyph parked off the right of
the screen measures as wide as a backdrop.

## Above 60

The game steps once a frame and paces itself, so above 60 is frame
interpolation (`frame-interpolation.md`). Levels are drawn in world space:
view times projection at c117, a skater's two bones a draw at c96 and c99 in 3
registers each. The camera moves up to about 130 units a frame; over 400 is a
cut. Objects (the helicopter, the letters, rails) are fixed-function draws
through the same view times projection, exactly, with a world matrix each; the
interpolation blends both, so they stay with the level.

Measured in the Hangar in widescreen on a 24-core desktop with D3D11: the game
held 60, and in each five seconds of play 293-300 of 300 in-between frames were
shown at 2x, 564-596 of 600 at 3x and 857-894 of 900 at 4x, for 0.2-0.8 ms a
redraw. The rest were late or either side of a camera cut.

## Vertex programs

`shaders/*.xvu` are plain NV2A microcode. The registers they share: world
matrix or first bone c96-c98, second bone c99-c101, view c102-c104, texture
matrix c105, projection c113-c116, view times projection c117-c120, an object's
offset c187 (its w is the detail texture's scale).
