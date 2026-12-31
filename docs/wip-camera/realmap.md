# What is real map

Checked by drawing every chunk of every area variant offline from the ROM (rm/rend.py: each chunk with its own
handlers, set pair, palettes, layerfx.h and kLayerArt) and looking at them: realmap_sheet.png (yellow frame: accepted
edge, red cross: not map). The drawing was compared by eye with a few game pictures only. No sprites; live patches
(opened doors, broken blocks) and progress-flag layers are not in it.

## Rule

A chunk (x, y) may be shown when the camera is in room R if

1. it is in the area: areaGrid < 0xF0, low nibble = area, inside the gfxMap (chunk_in_area), and
2. a. its level (layer map cell bits 12-15) is not 15, it is in room R (room[y][x] == 1), and it is not in HOLE; or
   b. its level is 15, it is in EDGE, and one of its 8 neighbours is in R.

Nothing else is map: other rooms, other areas, level 15 not in EDGE, outside the grid.
Always whole chunks: no "lower 80 px" case is needed.

Why it works: level 15 is the game's own mark for "the camera never comes here", and that is where the filler is
(dot patterns, empty chunks, other rooms' leftovers). Level < 15 is finished art everywhere except the few HOLE chunks.
Flat sky, sand, rock and wall below level 15 are the level's own art and join on: keep them.

## The lists (global chunk x,y; key: the area descriptor's address, so shared variants need one entry)

`EDGE` (level 15 but natural):

    082946b8 08294740 082947c8 (area 0)   32,25 44,26 46,28
    082962d4 0829635c 082963e4 (area 1)   64,4
    08297854 (area 2, m6)                 75,7 93,7 93,8 57,10 65,10 66,10
    082977cc (area 2, m5)                 70,7 80,7 84,7 70,8 80,8 84,8 84,9 65,10 66,10
    08297f44 08297ebc (area 3)            91,1 82,2
    082985d4 (area 4)                     4,4
    082996a4 (area 5, m12)                9,7 15,7 22,9 13,10 6,16
    0829961c (area 5, m11)                9,7 15,7 17,7 22,9 13,10 6,16
    0829a3d0 0829a458 (area 6)            15,44 8,50 9,50 12,50
    0829af64 (area 8)                     53,17 38,19
    0829b370 (area 9)                     39,6 40,12 46,13

`HOLE` (level < 15 but not map):

    082962d4 0829635c                     73,2
    082963e4                              73,1 73,2
    082977cc                              74,6
    082996a4                              18,7 19,7 20,7 21,7 18,8 21,8 18,9 19,9 20,9 21,9
    0829961c                              x 18-21, y 7-9

(082996a4: 19,8 and 20,8 are mostly filled; for simplicity use x 18-21, y 7-9 for both. No 2-chunk-high view fits there.)

## Where the lists come from (rm/rule.py; only needed again for another ROM)

- unfilled = share of pixels where no layer has a colour, or the tile/palette is owned by neither set of the pair.
- HOLE: level < 15 and unfilled > 20%.
- EDGE: level 15, a neighbour within 3 chunks gives it a look (labels_build), unfilled <= 1%, and along at least one side
  shared with a level < 15 chunk 85% of the edge pixels match (shift of 1 px allowed).
- Two special cases, both m5: 74,6 (a roof piece on its own over the sky, no edge matches) is a HOLE; row 10 from x 71 on
  is never EDGE. It looks right standing still, but layer 1 there is the moving train's layer (handler 0800B058), which
  during the ride is looped at about chunks 82-84, where row 10 holds filler. (From the handler notes and layout; the
  ride itself was not run.)

Do it as tables in C, not as pixel tests at run time: the result is fixed and the test needs all sets decoded.

## What it gives (map_mask.txt, VIEW grids; 480x320, camera steps of 40 px, whole view on the map)

- Every camera chunk is either "480x320 fits" or "only the GBA's 240x160 fits". 360x240 never helped at any position
  tested. So two zooms are enough: wide, and 1:1 for corridors, shafts and single rooms.
  Where 480x320 fits, 256x224 fits too (it can lie inside it).
- Same room only is part of the rule: with it no neighbour room behind a door is shown.
- `*` chunks change inside the chunk (area:variant, chunks): 0:0 32,24 45,26 45,28 46,29; 0:1 32,24 45,26 45,28 46,29; 0:2 45,26 45,28 46,29; 1:0 69,2 34,4 38,4 55,4; 1:1 34,4 38,4 55,4; 1:2 69,2 34,4 38,4 55,4; 2:0 50,7 55,7 74,7; 2:1 50,7 55,7 74,7; 3:0 74,3; 3:1 74,3; 4:0 16,4 31,4; 5:0 23,9 23,11 6,14; 5:1 23,9 23,11 6,14; 8:0 50,17 30,18 46,18 47,18 48,18 39,19 41,19 41,20; 9:0 46,7.
  These are the shaft and corridor
  mouths: change the zoom once there, not back and forth.
- m1 is 1:1 for 28-31,24, wide from inside 32,24 to inside 45,26, and 1:1 down the shaft (it would fit again in part of
  45,28 and at 45,29: better to stay 1:1 there).

## The reported places

- m1 under the gate: 31,25 is empty (level 15), rejected. 32,25 beside it is real ground.
- m1 cp1 right side: 48,24 and 48,25 are real (plain rock, level 2). 49,24 is empty. The view must stop at x = 49 * 240.
- m5 station roof: 70-72,8 and the sky above are fine as HEAD draws them (kLayerArt, checked in a game picture);
  69,7 and 74,6 are garbage, rejected.
- m11 / m12 16,11: real and needed (level 0, camera goes there). The block is rock; with the kLayerArt entry it has the
  colour of the rock above. Keep that entry. Nothing to mask.
- m13: 44,13 plain wall that joins nothing, rejected. m14: 14,44 brown block, rejected. m15: 24,19 and 22,41 dots, rejected.
  m16: 49,19 49,20 52,19 52,20 dots, 35,19 54,19 55,19 empty, rejected.
- m7 / m8: 84,4 85,5 86,5 94,5 95,5 empty, rejected.

## Left over, not a matter of the mask

Sky colour is per chunk, so real neighbours can have a straight edge in the sky: m3 between 51 and 52 (rows 1-4), m14 between
8, 9 and 10 (rows 41-43). In the offline picture; the renderer's palette for the chunks would have to blend it.
