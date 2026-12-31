# Camera work in progress

Not in the build. Both patches apply to 26aed5ef; use one, not both.

- `camera-first.patch`: complete, tested, 0 px off the map in every run, but zooms snap at doors and on the base lift,
  flip when walking to and fro, and jumps move the view sideways. See `faults.md`.
- `camera-repair.patch`: the repair of those faults, stopped half way. Builds without warnings. **Start here.**
- `placement.md`, `realmap.md`: the design and the list of what counts as map. `place_sim.py`: the simulation.
- `routes/`, `check.sh`: `ROM=... docs/wip-camera/check.sh build_port/mmz x2 docs/wip-camera/routes/m1d.txt`
  (needs a build with the patch: it brings a new `cameracheck.py`).

## Where the repair stands (four routes, x2 only)

| route | first | repair |
|---|---|---|
| m1d, Mission 1 to and fro at 32-33,24 | 19 changes | 2, both smooth |
| m1g, Mission 1 to and fro at 40-44 | 9 changes | 8, three of them snaps at 40,24 |
| b5map, base lift | two snaps each way | no snap, but out and in again within 35 frames at 43,4 |
| b7, inside the base | wide | GBA zoom the whole time: too much is counted as near |

The last edit added 42,6 and 42,12 to `kWalls` in view.c. Doors, the m10 boss scene, sideways moves on jumps and
256x224 have not been checked on the repair.

## Must hold before it is merged

1. 0 px off the map at x2 and 256x224.
2. No zoom change in a cutscene; boss rooms, one-screen rooms and corridors at the GBA zoom.
3. Every change smooth, none undone by turning round; Mission 1 at most 2.
4. The view follows the camera 1:1; a jump on the spot does not move it sideways.
5. The base stays wide inside; one change at most over the lift.
6. Seen in a real window (`--ui-test`), not only headless.
7. `cameracheck.py` reports snaps and flips; the first version let them pass.

## After the camera

- Base borders (surface west x=7920 to the desert; ladder y=960): in the current build the view jumps about 241 px and
  shows black for about 100 frames. The repair zooms in before a border; check whether that is enough.
- Pop-ins just outside the GBA screen: m8 boss, m10 enemies (kind 3 type 01).
- Smaller: m5 sky band near chunk 80-81,7; heat shimmer stops at a chunk border; m16 black gauge shape in the GBA picture;
  m1 cp1 0.06% unexplained; m3 and m14 straight edges in the sky.
- m2 white discs in the shaft: check without the `noenemies` cheat.
- 256x224 has been tested much less than x2.
- RELEASE_NOTES.md lines 8-14 describe the old camera and a removed option. `gbaOnly` in draw_vram_row is dead code.
- Issues #3-#8, #10-#12 stay open until the user has tried a build.
