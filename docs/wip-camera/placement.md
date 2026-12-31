# Placement and zoom rule for the wide view (simulation; nothing in port/view.c changed)

Everything here comes from `place_sim.py` (same folder):
`map`, `rules`, `path`, `trace`, each with `W H`. 8 px lattice. Way points of the paths are the checkpoints, the
script teleports and the camera boxes of docs/wideview-regions.tsv. `trace` replays 154 logged camera tracks
(about 211,000 frames of real play and cutscenes, all areas).

## Result
- Two zooms only: the size asked for ("wide") and the GBA's screen ("near"). No in-between heights: every narrow part
  is one chunk high or one wide, and there a 3:2 view fits only at 240x160. In-between sizes gain nothing:
  the same places are narrow at 288x192 as at 480x320.
- 22 zoom changes one way over all 16 missions and the base. m1: 2, base: 1 each way. Never two within 1500 px on a path.
- At rest: 0 off-map px on every logged frame (at x2 and 256x224), and at every camera position in the sweep.
- The view moves at most 2 px per px of game camera, and not at all while the game camera stands still.
- No zoom change begins in a cutscene (0 of 53 in the logs).

## What counts as map
1. The room's chunks (piece groups as room_add builds them: level step <= 1, big pieces that touch joined).
2. Only where 1 gives no place: level-15 chunks of the area whose layer-0 layout chunk is not the area's fill chunk
   (`layout->unk_01[0]`). They are real chunks the camera never centres in. Used at m7/m8 chunk 82,2.
3. Only in a dip: the layout's chunks next to the map (outside the area grid, layout chunk not the fill chunk), only
   beside the GBA screen's own rows. The case that matters is m9/m10's sand pit, chunk 16,5: the GBA screen goes 69 px
   below the map there and shows that same sand itself. The alternative is a zoom in the middle of the desert.

"Off-map" below means outside 1-3. Rule 3 alone is in use on 660 of 211,309 logged frames at x2 (212 at 256x224).

## The rule
```c
/* ---- on area / progress change or a new asked size: per room, on an 8 px lattice of GBA camera positions p.
   valid(p): room chunk, and the 4 points half a screen away differ by <= 1 level (sub_080066F8)            */
ok(l, t)    = no off-map cell in the W x H view at (l, t), the GBA screen's own part not counted   /* summed-area table */
fits[p]     = some view that holds the GBA screen at p is ok
/* place: top edge FIRST, then left edge (the other order leaves jumps in the base and m14) */
T(p)        = { t : ok(l, t) for some l, the GBA screen inside }          run of T nearest to centred = [t0, t1]
top[p]      = clamp(gba_top - (H-160)/2, soften_lo(t0), soften_hi(t1));   snap to a t in T(p)
L(p)        = { l : ok(l, top[p]) }                                       run nearest to centred = [l0, l1]
left[p]     = clamp(gba_left - (W-240)/2, soften_lo(l0), soften_hi(l1));  snap to L(p)
soften_lo(v)(p) = max over q of v(q) - SLOPE * travel(p, q)     /* travel: camera distance through fits[] positions, 4-neighbour */
soften_hi(v)(p) = min over q of v(q) + SLOPE * travel(p, q)     /* if lo > hi: their mean, kept inside the hard limits */
   => a plain centred camera stopped at the map's edge; before a corner it slides there at up to SLOPE x the camera's
      speed instead of jumping at the corner.
/* zoom classes */
wide[p] = fits[p]
  && !arena[p]      /* boss boxes of the scripts (table below); a whole room of <= BOSSROOM chunks that holds one */
  && !mouth[p]      /* the hall chunk at the end of a shaft (1 wide, >= 2 high): zoomed before the drop, not in it */
  && the place does not jump here   /* only area 2 var 2 around 57,10 and area 8 around 41-43,17-20 */
dist[p] = travel to the nearest valid !wide position (a border to another room counts as one)
a connected wide part whose largest dist < ISLAND: wide = 0 there; then dist again
cellNarrow[chunk] = less than half of its valid positions are wide

/* ---- each frame. State: zoomed (wide/near), ease t, frames since the last change */
if (cut) zoomed = wide[p], no ease;                          /* cut: as view_offset has it */
else if (zoomed == WIDE) {
    go = valid[p] && !wide[p];                               /* the only reason allowed in a cutscene */
    if (!go && !event) {
        d = main direction of the camera over the last 8 frames;
        if (d is vertical && !cellNarrow[chunk of Zero]) d = 0;      /* walking or jumping over a pit is not entering it */
        go = some !wide position within LOOK of p along d;
        go |= Zero's chunk is in another room than the camera's;     /* a door */
    }
    if (go) start(NEAR);
} else if (valid[p] && !event && since >= HOLD && wide[p] && dist[p] > OUT) start(WIDE);

/* the picture */
V = left/top at the camera's exact position, bilinear between the 4 lattice nodes with fits[];
if (V not ok at zoom WIDE) move V by the fewest px (<= 8) that make it ok; it may cut <= 4 px of the GBA screen;
if (no node fits) V = the nearest fitting node's view;
k = smoothstep(t / EASE), 1 = near;
view = V + (GBA screen - V) * k;       /* each edge: both lie on the map, one in the other, so all between do too */
if (!valid[p] and the GBA screen itself is off the map) view = GBA screen;     /* scripted shots in the sky */

SLOPE 2   LOOK 96 px   OUT 240 px   ISLAND 720 px   HOLD 120 frames   EASE 24 frames   BOSSROOM 12 chunks
```
Cost: for y, "some l is ok" is one row prefix sum per t, so a node takes about 21 + 31 look-ups at x2; the largest area
has 62,000 nodes. That should be some tens of ms at an area change (estimated, not timed in C).

edges_fill, FIT_COVER and the per-area height search are then unused at the two shipping sizes.
`area_zoom_N` can stay as a smaller asked size.

## Placement rules compared
Every 8 px camera move between fitting positions, all rooms of 3 chunks or more, before the zoom classes.
All rules: 0 off-map cells (they only choose among places on the map).

| rule | 480x320 largest move | moves > 24 px | 256x224 largest | > 24 px |
|---|---|---|---|---|
| A: on-map place nearest to centred | 240 px | 5326 | 72 px | 953 |
| B: hard limits, x then y | 240 | 4803 | 72 | 1039 |
| B: hard limits, y then x | 240 | 4473 | 72 | 953 |
| C: softened limits, x then y | 240 | 223 | 72 | 14 |
| **C: softened limits, y then x** | 16 (240 in two rooms) | 73 | 16 (72 in two rooms) | 14 |

- The rest of C(y,x) is in two rooms only: area 2 var 2, 49 chunks (the station; not on m6's path) and area 8's
  16-chunk room. Two wide parts meet there with no common view, so no rule can be continuous; those positions are made
  near. Everywhere else the largest step is 16 px per 8 px, so 2 px/frame of walking moves the view at most 4.
- (Measured before the dip case was added:) SLOPE 1 is not enough: contradicting limits and jumps of 120 px in areas 1, 2, 3, 4, 5, 6 and 9. SLOPE 2 has none
  outside the two rooms. SLOPE 3 gains nothing.

Between the shipping sizes (rule C y,x; paths with the full zoom rule):

| size | rule A: largest move, moves > 24 px | rule C y,x: the same | zoom changes one way |
|---|---|---|---|
| 480x320 | 240 px, 5326 | 240 px, 73 | 22 |
| 432x288 | 192 px, 4482 | 192 px, 80 | 22 |
| 384x256 | 144 px, 3636 | 144 px, 69 | 22 |
| 360x240 | 120 px, 3495 | 120 px, 68 | 22 |
| 336x224 | 96 px, 3445 | 96 px, 50 | 22 |
| 288x192 | 48 px, 62 | 48 px, 16 | 22 |
| 256x224 | 72 px, 953 | 72 px, 14 | 22 |
| 240x208 | 48 px, 3 | 48 px, 3 | 23 |

In every row the moves over 24 px of rule C are in the same two rooms; elsewhere its largest step is 16 px
(24 px at 240x208, area 1 var 2).

## Every zoom change that remains (480x320; 256x224 is the same within one chunk)
Chunk = where the game camera's centre is. "near at start": the checkpoint is in a narrow part or boss box.

| level | start | changes, in walking order | kind |
|---|---|---|---|
| base | near (45,9, one-chunk room) | out 43,10 | leaving the room |
| base, way down | wide | in 38,11 | the lower rooms 38,12-13 (also m13's boss box) |
| m1 | near (corridor 29-32,24) | out 33,24; in 45,24 | corridor end; before the shaft at 45,25-29. Done before the drop cutscene |
| m2 | near (48,29) | out 44,24; in 31,24 | up from the shaft; the corridor and boss box 29-30,24 |
| m3 | wide | in 70,2 | the rooms 71-73,2-3 |
| m4 | near (72,3) | out 68,3; in 34,4 | out of those rooms; the last corridor 33,4 |
| m5 station | wide | none | |
| m5 train | near (70,9, one-high) | out 72,9; in 80,9 | onto the train; the boss's room 81-83 |
| m6 | wide | in 90,9 | boss box 90-91,8-9 |
| m7 | near (74,3) | out 76,3; in 88,1 | away from the shaft; rooms 88-90,1 |
| m8 | near | out 76,3 (in 75,3 on the way back) | shaft, and boss box 75,2-3 |
| m9, m10 | wide | in 5,3 | boss box 4-5,2-3 |
| m11 | wide | in 8,8 | the door chunk 8,8 and rooms 6-7,7-8 |
| m12 | wide | in 15,12 | boss box 15-16,12-14 |
| m13 | wide | in 38,11 | boss box 38-39,12 |
| m14 | near (16,41) | out 14,41; in 9,45 | out of the first rooms; boss boxes 8-9,42-46 |
| m15 | near | none | the tower is one chunk wide, its top rooms one chunk each |
| m16 | near | none | corridors, shafts and parts too small to zoom out for (ISLAND) |

Off the main paths, also near: the shafts 38,5 and 55,5 (area 1), 74,4-5 (area 3), 1-2,5 and 30,5 (area 4),
23,9-10 and 6,15 (area 5), 38,6 (base).

Walking back gives the same places the other way. To see a second change after "in" the camera must first travel
OUT (240 px) from the narrow part, and "in" comes at 96 px, so pacing in a doorway changes nothing.

## On the logged tracks (real camera, falls and cutscenes included)
| | 480x320 | 256x224 |
|---|---|---|
| frames with the camera at a resting place | 211,309 | 214,596 |
| off-map frames, zoom at rest | 0 | 0 |
| off-map frames during a zoom change | 17, at most 20 px of area | 14, at most 8 px of area |
| GBA screen cut by more than 4 px | 9 frames, at most 7 px | 19 frames, at most 7 px |
| view moves while the camera stands still, zoom at rest | 0 | 0 |
| largest view move in a frame | 29 px (camera moved 16) | 23 px (camera moved 23) |
| zoom changes / in a cutscene / shortest gap | 53 / 0 / 360 frames | 53 / 0 / 360 frames |

19,368 more frames have the camera off its resting places (scripted scenes over the sky, area changes, the snap at a
corner). They are in no number above; there the rule keeps its state and the last clause of "the picture" applies.

## To decide or check in the game
1. m16 and m15 stay near all the time, at both sizes. m16's largest wide part reaches 416 px from a narrow one. ISLAND can be
   anything from about 420 to 720 with the same result; below that m16 gets four or more changes, some about 500 px apart.
2. 240x210 (8:7) in place of 256x224 fits every one-chunk-wide shaft: m15's tower would be wide for 81% of its path, for
   one more change (23). Simulated as 240x208. The picture is 6% smaller than 256x224.
3. The boss boxes come from the scripts' limits (table ARENA in place_sim.py). m3, m4, m7, m15 and m16 set none; their
   boss rooms are near because they are small. m4's place was not confirmed by playing.
4. What rule 3 shows was looked at only in m9's sand pit. It also comes up in dips at area 9 (38-39,8-10; 41-44,3-8), area 1
   (38,4; 43-44,4), area 6 (13,43) and area 0 (46,25): check these for black.
5. Doors between rooms are modelled only by "Zero's chunk is in another room". The game's door waits about 28 frames before
   the camera moves (docs/wideview-research.md), enough for the 24-frame zoom if it starts when the door opens.
6. Larger than x2: at 720x480 the rule gives 19 changes one way, but the base, m1, m2, m5's station and m13 are never wide
   (no part three chunks high), and m11 and m14 get changes about 500 px apart. Better: per area, the largest size up to the
   asked one whose main room is wide as much as at 480x320.
7. The user asked for no camera change in the first level. m1 cannot be wide and on the map without its two: chunks 29-32,24
   and 45,26-29 are one chunk high or wide. Zero changes there means keeping m1 near throughout.
8. Nothing was built or watched in the game with this rule yet.
