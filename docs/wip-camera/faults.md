# Faults found in camera-first.patch

Two test rounds. `camera-repair.patch` is the unfinished repair; README.md says what it has reached.
Paths like brk/ were scratch files and are gone, except the routes kept in routes/.

## bad

Walking through a real door from a wide room into a small or boss room does not zoom smoothly; the zoom snaps. At x2 the view goes 480x320, 478x318, 474x316, then straight to 240x160 in one frame. For the two or three frames before the snap, 4-8 px of the GBA screen are outside the view. This happened at all three doors I could get through (m2, m3 boss door, m7 boss door). At mmx (tested at the m3 and m7 doors) the same early abort happens, but the size step is only 16x64 px. It breaks 'one smooth change' at exactly the place where a change is wanted. The builder's walks and cameracheck.py missed it: their boss walks did not cross these doors, and cameracheck labels a size step over 60 px as 'cut' and exempts it.

Reproduce: mmz_map, --view x2, VIEWDEBUG=1. m7: `0 warp mmz:m7 a3 v1 cp0 x20900 y250 cx20900 cy240`, then walk and jump right: F1373 'zoom in at chunk 87,1', F1375 474x316, F1377 240x160. m3: `warp mmz:m3 a1 v1 cp0 x16700 y600 cx16700 cy560`, RIGHT with jumps for 600 frames, tap A through the dialogue for 700, RIGHT again: F3196 to F3200 at 69,2. m2: `warp mmz:m2 a0 v2 cp0 x7900 y3960 cx7900 cy3920`, LEFT 200, tap A for 400, LEFT: F2893 to F2897 at 32,24. Logs are d7_x2, d3_x2, door2_x2, door7m_mmx and door3m_mmx under brk/; the driver is b.py in the same folder.

Cause: port/view.c place_frame. The look-ahead loop (line ~2198) breaks at `!pl.valid[q]`, so a room border is never seen as a near part ahead; doors count only in place_dist, for zooming out. The only door trigger is 'Zero is in another room already' (line ~2201), which fires the frame before the game scrolls the camera across the border at about 4 px a frame. The chunk behind the door is not in room[][], so off_map() is non-zero and the 'zoom in as far as it needs, at once' loop (line ~2254) jumps to the end of the ease. onto_map(..., CELL) permits the missing 8 px. Fix: treat the border of another room as near in the look-ahead (the zoom must finish before the scroll starts), or count the room behind the door as map during a door scroll.

## bad

The zoom flip-flops when walking back and forth. Around m1 chunks 32-33,24 the view goes out, in, out, in, out, in, out within 1130 frames: 118 frames between the first two changes, then about 200 each. The same happens at the m8 shaft (out F2710, in F2827, 117 frames apart) and at m9's boss area while no fight is running (in F1702, out F1834, 132 frames apart). mmx does it too (two zoom-ins 400 frames apart in the shorter mmx run). The builder claims no two changes within 120 frames.

Reproduce: x2: `warp mmz:m1 a0 v0 cp1`; from frame 80 RIGHT for 481 frames, stand 20, then alternately LEFT with jumps for 150 and RIGHT with jumps for 200. Changes at F1848 out, 1966 in, 2169 out, 2366 in, 2569 out, 2766 in, 2969 out. m8: `warp mmz:m8 a3 v2 cp1`, LEFT 700, RIGHT 300, LEFT 300, RIGHT 500 (with jumps, enemies on). m9: `warp mmz:m9 a4 v1 cp0 x1900 y600 cx1900 cy560`, LEFT 500, RIGHT 500 (enemies on).

Cause: port/view.c place_frame: HOLD (120 frames) guards only the zoom out; the zoom in has no minimum time. The distance hysteresis is only OUT 240 minus LOOK 96 = 144 px, about 36 frames at the jumping speed. The m9 boss box (kArena) is always near, even when no boss holds the camera there.

## bad

The zoom changes in the middle of the m10 boss cutscene. The scene starts at the full wide view (480x320 or 256x224), stays there for over 400 frames, then becomes 240x160 in one frame while the event flag is still set. The user asked that cutscenes and boss rooms keep the zoom. cameracheck.py does not fail it because it counts as a 'cut'.

Reproduce: x2 or mmx, enemies on: `warp mmz:m10 a4 v2 cp0 x1900 y600 cx1900 cy560`, then LEFT with jumps for 500 frames or more. Event 1 starts by F2892 with view 480x320 at 1200,448 (GBA screen 1220,528). At F3354 the GBA camera is moved from 1220,527 to 1088,480 and the view becomes 240x160, event still 1. Logs b10_x2 and b10p_mmx.

Cause: The script moves the camera 132 px in one frame into the boss box, so `cut` is set and the settle branch in place_frame (line ~2175) takes the new place's zoom at once, without looking at `event`. The scene is also triggered about 20 px before the kArena box, where the view is still wide. A fix is to make the kArena box cover the place where the scene starts, so the view is already near when it begins.

## minor

The view lurches sideways at ordinary jumps near map corners. In the m9 desert the view moves 8-10 px a frame for about 20 frames while the camera moves 2 px a frame: 147 px of view against 40 px of camera between F2655 and F2675. At m1 F1904 the view moves 12 px on a frame where the camera moves 4 px. It also shows in m2, m10, m12, m13 and m14 at x2. It was not seen in the mmx runs of m1, m9 and m14. The game camera is not followed 1:1 there.

Reproduce: x2: `warp mmz:m9 a0 v0 cp0`, LEFT 400, RIGHT 300, LEFT 900 (all with jumps); look at F2650-2690 in dd9_x2/log (Zero near x 5380, chunk 22-23,3-4). m1: the flip-flop route above, F1903-1905.

Cause: place_axis softens the limits with SLOPE 2 per step of camera travel, counted in x plus y. A diagonal move of 2,3 px therefore allows 10 px sideways, and the vertical part of a jump alone moves the view sideways. My dump of the placement tables shows 'x moves when only y changes' bands in every area with a wide view: about 105 lattice steps per corner in areas 1-5 and 9, a single step in area 0. cameracheck.py allows this because its limit is twice the summed camera movement plus 4 px.

## minor

The proof tool hides the main faults, so its green lines cannot be used as evidence for smooth zooms or scene changes.

Reproduce: Read check() in port/tools/cameracheck.py: `how = 'cut' if cut or size and max(...) > 60`. By that rule the door snap is not tested for 'scene' or 'close', and nothing checks that the GBA screen lies inside the view.

Cause: A size step larger than 60 px without any camera cut should be reported as an error, not treated as a cut. A cut in a scene that changes the zoom should also be listed as a failure or at least shown.

## cosmetic

Working out a room's places takes one long frame. The logs show 53 ms for m3 and about 45 ms for m14 at x2, and 200-394 ms at x4. The m14 one recurs in play when leaving the start room. docs/renderer.md says some 40 ms at most.

Reproduce: grep '^place:' in d3_x2/log and d14_x2/log (F896; F1157 and F3651) and in zm9cp0_x4/log (394 ms).

Cause: place_build runs on the game's thread at the room change, and several times over for sizes above 320 (place_update's steps).

Not covered by this round: I did not reach these: the m11 boss door (its dialogue blocked my route, so the snap there is expected but unproven), the m13 boss room door, the m8 boss room, the m6 boss walk-in with enemies on (Zero fell at the start point and the mission restarted), and most of m4, m15 and m16 beyond their starts. Lifts and elevators were only met by chance, and ladders were not climbed deliberately. The door fault was seen at three doors out of three crossed; doors out of a near room into a wide one were not crossed. I did not compare with the old binary mmz_n, so I cannot say which of these faults are new. No windowed run, no full playthrough, no check of the HUD. Spawning was checked in only two short runs. The random teleports in m12 also produced many zoom switches, but there the camera moved more than 20 px a frame, which I did not see in normal play, so I left them out. I changed nothing in /home/user/mmz-port; the patch is still not applied, committed or pushed there, so the user's request to push remains open. My logs, scripts and a debug copy of the source are in brk/.

## bad

Base lift to and from the surface: the zoom snaps in single frames, twice in about 75 frames each way. Going up: F2422 is 480x320, F2424 is 240x160 in one step, then F2500 zooms out again. Going down: F2741 is 480x320, F2742 is 240x160 in one step (logged as 'in, off the map'), then F2817 is back to 480x320 in one step. All of it happens with event 0, in plain sight, while Zero stands on the lift. The background doubles in size and shrinks back. This breaks 'one smooth change, never two close together'. The user names this exact transition (above/below ground). The size sequence is the same at 256x224.

Reproduce: On mmz_map: brk/b5map.txt (warp mmz:base, left to the lift, UP 200 frames, wait, DOWN). It logs: 2424 cut, 2500 out, 2681 'in, off the map', 2756 cut. Pictures of the slower run b5.txt (F2422, 2425, 2741, 2743, 2814, 2818) are in brk/lift_sheet.png. cameracheck.py lists the changes but prints no BAD line for them.

Cause: The shaft chunk 43,6 (base, area 9) and chunk 43,5 (surface, area 1) are separate rooms. The surface room ends at y 960, so a wide view does not fit while the camera is at its bottom. place_frame then takes the 'off the map: zoom in as far as it needs, at once' branch going down, and the 'cut' branch at the area change. Joining the two rooms at the lift, or starting a smooth zoom well before the border and holding it through the area change, would give one change.

## bad

Mission 1 still flips its zoom in and out when the player walks back and forth, at both of its zoom borders. At chunks 32/33 I got 19 zoom changes in one walk: out F11782, in 12275, out 12395, in 12575, out 12695, and so on, with gaps of 180 and 120 frames. At chunks 43/44: in F13876, out 14079, in 14372, out 14492, in 14770, out 14890, in 15170, out 15290, in 15570. The camera moves only about 240 px at the first border. This breaks 'no flip-flop when walking back and forth' and 'don't really need any for the initial level'.

Reproduce: brk/m1d.txt (R700 L300, then R150 L150 repeated, from mmz:m1 a0 v0 cp0) and brk/m1g.txt (L250 R200 L200 ... at chunk 44). cameracheck.py prints no BAD line for m1d: its limit is 'under 120 frames' and the changes come exactly 120 frames apart.

Cause: Hysteresis is only HOLD = 120 frames and OUT = 240 px of camera travel, while zooming in looks ahead LOOK = 96 px. A short turn-round crosses both. The two borders need much more travel before zooming out again, or a part once entered should keep its zoom until the player is well inside the next one.

## bad

Jumping moves the view sideways in many places. In the base basement at chunk 46,12, Zero jumps against the wall at x 11108: the game camera's x stays at 10988, but the view's x swings between about 10876 and 10912, some 36 px left and right on every jump, at up to 4 px a frame. From the placement tables at x2, 7.0% of the wide steps in the base couple height to sideways position, 4.5% in the m5 station and 2.0% on the surface (m3/m4). m1 and m2 are clean. At the worst places the table gives up to 120 px sideways for a 64 px jump.

Reproduce: On mmz_map: brk/rj.txt (warp mmz:base, teleport 10980 1950, walk right with jumps). F2420-2439 is 38 px, F2451-2462 is 36 px, F2471-2488 is 34 px, all with no sideways game movement. Longer run: brk/b7.txt, F2593-3673. Table analysis: python3 brk/places.py brk/pl/*.pl. Base chunks: 39,7 47,10 39,11 44,12 46,12 42,7 42,11 46,11 43,9. m5: 55,7 52,8 54,8 56,9 58,10 63,10. Surface: 55,4 63,2 68,3 42,3 43,3 45,3 46,3. cameracheck.py passes this route: it allows a view movement of twice the game's movement on either axis plus 4 px.

Cause: place_axis chooses the left edge for each camera height separately, and spread() spreads the limits over both directions with SLOPE 2. Near an inner corner of the map, a change in height therefore changes the allowed x range. One axis should not depend on the other during a jump. For example, use the x limits that hold for the whole height range of the chunk.

## bad

The view slides up or down while Zero walks on flat ground, and at places it runs 3 to 6 times as fast as the game's camera or against it. Examples: m3 at 46,4 slides 42 px in 11 frames with the game camera level (F4172-4182) and 64 px in all; at F2095 of the same walk the view moved 12 px sideways for 2 px. m5 station at 52,8 moved 8-10 px a frame for 2 px (F2291-2300). m5 at 58,9 moved down 8 px a frame while the game camera moved up (F3798-3802). The base corridor beside the lift (43,8) shifts 17 px on every passage. The command room (42,11) shifts 24 px, F5275-5286. m1 at 33,24 moves 12 px for 4 px (F12456). This is neither 1:1 following nor stopping at an edge.

Reproduce: brk/m3a.txt (mmz:m3 cp0, R2900), brk/m5d.txt, brk/b4.txt, brk/b6.txt, brk/m1c.txt; read the results with python3 brk/an.py brk/logs/NAME.log. m5d and b6 use teleports to reach the place; the quoted frames are after Zero walks normally again.

Cause: SLOPE 2 adds up to twice the camera's speed on top of 1:1, on either axis, and CATCH_UP adds 4 px a frame more. The slides are made to keep the view centred and on the map near corners. A view that stays put until an edge forces it, or a slope well under 1, would look calmer.

## minor

Walking from the surface into the desert zooms in at the border and out again soon after, on open ground: in at 34,4, out at 30,4. Going back, the desert part between 31,4 and 33,4 is at the GBA zoom and the view zooms out at 35,4. That is a pair of changes within about 4 chunks where nothing in the place explains it to the player. The area border itself is a reasonable place for one change.

Reproduce: brk/m4e.txt: in F5873, out F6135 (the camera was moving 4 px a frame after a teleport, so a walk takes about twice as long). brk/b8.txt: base lift, then left on foot: in F3685 at 34,4; turned back at 31,4; out F5438 at 35,4.

Cause: Chunk 33,4 is a one-chunk-high link between two areas (areas 1 and 4), each with its own room, so no wide view fits there. Treating the two areas as one map at this border would avoid both changes.

## minor

port/tools/cameracheck.py does not catch the four bad faults above, so the delivered proof (few BAD lines, no close changes) says less than it seems. It printed no BAD line for the lift snaps, the repeated m1 changes, or the sideways swing on jumps.

Reproduce: python3 wm_reb/port/tools/cameracheck.py --log brk/logs/rj.log --log brk/logs/b7.log --log brk/logs/b5map.log --log brk/logs/m1d.log: no BAD lines.

Cause: 'close' tests under 120 frames and the code waits exactly 120. Cuts are left out of 'close' and 'zoom'. An off-map snap is counted as a cut. 'camera' compares the view's movement with the sum of both axes, so sideways movement caused by a jump passes.

Not covered by this round: Not played: the boss fights and what follows them; the m3 inner rooms and boss (70,2 and 69,2), because Zero stayed in that one room from cp1; m4's left end on foot (its last stretch was only crossed by a teleport chase); the m5 train beyond 77,9 (the designed changes at 72,9 and 80,9 were not seen); m5 cp2 and cp3 (the warp did not finish in about 110 s); missions 6 and up; x3 and x4; the window build; real doors opened by hand, other than the base's first one. Many places were reached with teleports. I used the game's own teleport or a test copy of the build with an unchecked teleport (brk/mmz_tp; its view code is unchanged except for a table dump). Zoom snaps seen only while the camera was chasing a teleport (m4 at 63,4 and 48,4, m3 at 45,5, m1 at 35,25) are left out as likely artefacts; a real fall into the surface pits was not tested. The lift and jump faults were confirmed on the delivered mmz_map itself; the others were run on the test copy. The percentages of affected places come from the placement tables, not from play. All my routes, logs and scripts are in brk. I changed nothing in /home/user/mmz-port, and committed or pushed nothing. One command of mine was refused by the safety check (it ended with a needless delete of a file I would have made myself); I ran the measurements without it, and nothing needs deleting.

