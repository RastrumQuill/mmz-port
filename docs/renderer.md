# Native renderer (wide view)

Status: built (port/view.c, port/layerfx.h, port/sprites.c). The PPU emulation (port/ppu.c) stays as the
reference picture and for what the view does not draw (menus, full-screen scenes).
The comments in view.c are the reference; this is the overview.

## 1. Principle

The PC picture is rendered from **game state**, not from hardware registers or video memory history:

    picture = f(game state this frame, output rect)

- game state = camera, area + variant, the three StageLayer structs (positions, scale, offset, shake, handlers),
  the stage's live metatile buffer (patches), graphics-set table, progress flags, object/OAM data.
- output rect = any size / aspect, in world pixels; the GBA's 240x160 is just one camera rect inside it.
- Nothing depends on what was visited, what was in VRAM before, or the output size (size only changes how much
  is visible). Same state + same rect -> same pixels.

## 2. Data flow (per frame, at V-blank; view_render_frame)

```
find_layers      the three stage layers as the game has them now (position, tiles, layout, BG)
find_fx          per-line effects: which formula, which phase
room_update      the room: which chunks are drawn (5)
fit_target       the zoom of this place (6)
view_offset      where the GBA screen sits in the view (6)
chunk_looks      a look per different kind of visible chunk (4)
draw_hud         BG0 split into its elements, moved to the view's edges
render_rows      rows in parallel: per pixel, chunk -> look -> layers -> tiles -> priority / window / blend
edges_fill       what is outside the room (5)
```

Results: view_frame (0x00RRGGBB) and view_layers, a byte per pixel: top layer | second << 4 (0-3 BG, 4 sprite,
5 backdrop); 0x66 the GBA picture (on the GBA screen outside the room), 0x77 nothing drawn, 0x88 past the room's
edge (bit 3).

## 3. What the game state provides (MMZ1 addresses; see docs/wideview-research.md)

| Item | Source |
|---|---|
| area, variants | gStage.area 0x0200520C, gStage.areaVariants 0x02005208 |
| area descriptor | sAreaTable 0x08293BEC [area][variant]: left/top chunk, gfxMap, layerMap (levels) |
| layer state | gStage.layers[3] 0x02004FF0 (0x70 each): bg.x/y +0x14 (= pos*scale>>8 + offset, area px), metatiles +0x20, chunkTiles +0x24, layout +0x28, viewOffset +0x2C (shake, 24.8), pos +0x34, scale +0x44, offset +0x4C, bgId +0x54 |
| layer 0 metatiles (with live patches) | gStage.metatileStride 0x0200543C, gStage.metatiles 0x02005440 (area-local, row stride) |
| layers 1/2 | their layout (chunk map) + chunkTiles from ROM |
| BG enable / priority | gBgRegs 0x02004F30 (the game's shadow DISPCNT/BGCNT), not the IO registers |
| graphics sets | gfxMap per chunk (hi = slot 0, lo = slot 1; 14 = right chunk, 15 = chunk below); sStageGfxSets 0x086B0000 |
| loaded sets | gStage.gfxSlots 0x02005430 (which pair is in video memory, see 4) |
| layer handlers | layerMap cell (bits 0-11: a handler number per layer), handler table at the descriptor's +0x78 |
| palette animations | 0x02004DA0 (running), table 0x087F0000 |
| camera | gStage.camera 0x02005200 (centre, 24.8); gCamera 0x02022C44 limits/mode |

## 4. Chunks and their looks

The GBA has one set of layers, graphics and colours at a time: those of the chunk under its screen's top-left.
The wide view shows many chunks at once, so each is drawn with its own **look** (struct Look), the way the game
would show it with its camera there:

- **Label** (labels_build): from the level data, once per area and progress flags. A chunk's layer map cell (a
  handler per layer) and its graphics set pair (14 / 15: the right / lower chunk's). A level-15 chunk, or one with
  no cell or pair, takes its nearest neighbour's (`neighbour`); one with none is `empty` and not drawn.
  `MMZ_LABELS_TSV=path` appends the table (docs/wideview-labels.tsv via port/tools/labels_tsv.py).
- **Layers** (look_layer): where the chunk's handler is the one running, the layer is the game's own (position,
  line effects). Elsewhere it is worked out from the area's setup and **port/layerfx.h**, the table of what each
  update / draw handler does: scroll speed and offset, position, priority, blending, hidden or shown by a progress
  flag. Handlers not in the table change nothing. A handler that fills its BG with an effect instead of the
  level (LF_HIDE) is shown from video memory over the whole view while it runs.
- **Graphics** (cache_get): the set pair decoded from the ROM. Where the pair is the loaded one, video memory and
  the live palette are used, so animations play; bytes no set owns (common tiles) are always live; what only other
  sets own is blank. The frame the game loads another pair is drawn from a copy of the frame before.
- **Colours** (look_pal): the palette animations the chunk's handlers play (kLayerPal in layerfx.h), at the game's
  frame if they run, else at the frame they would be on; fades apply (bright).

Chunks with the same cell and pair share a look. `MMZ_INNER=gba` draws the GBA screen's part as the GBA does, not
with each chunk's own look.

A layer pixel (native_entry): layer 0 from the live metatile buffer (doors, blocks; cells not built yet come from
the layout), layers 1 / 2 from layout -> chunk -> metatile. A backdrop (scroll speed not 1:1) follows the view's
centre, not the GBA screen's; past its painting its edge pixels go on, and it repeats sideways only when it spans
its layout.

## 5. Rooms

- **Piece** (pieces_build): chunks of the area joined by a level step of at most 1, not level 15: where the game's
  camera scrolls freely (sub_080066F8).
- **Room** (room_add): the camera's piece. A piece of 3 chunks or more (MERGE_MIN) takes the pieces of that size
  that touch it, and so on; a smaller one (a boss's, a door's room, a shaft) is a room alone.
  port/tools/regionaudit.py `--rooms-json` works out the same rooms.
- The level-15 chunks next to the room (walls the GBA screen shows at its edge) are drawn with it, unless empty.
- The room changes only when the camera's chunk is in another one. Without a cut (a door) the room left stays
  drawn until the GBA screen is out of it and the framing is still.
- **Past the edges** (edges_fill): no level is made up. The ground's main colour goes on below (when one colour is
  35% or more of the ground along the edge), a sky of one colour above; the room's last pixels fade into it over
  40 px. Elsewhere the edge fades to black. On the GBA screen itself the GBA picture shows.

## 6. Zoom and place

- **Zoom** (fit_target, settings.fitRooms): one per area for all its big rooms: the tallest view, up to the size
  asked for, that they fill to 80% on average (FIT_COVER) over everywhere the camera can be. A small room is shown
  as big as fits; a room of one chunk as the GBA picture. So it changes only through a door.
  The player can set a level's zoom in the settings (`area_zoom_N`, settings.areaZoom).
- **Place** (view_offset, place_axis): the GBA screen centred, the view stopped at the room's box. It moves as the
  game's camera moves.
- When the room or the zoom changes without a cut, both go to their new values together over 24 frames (EASE); a
  cut changes them at once.

## 7. Sprites (stage 2) and effects (stage 3)

### Sprites (stage 2, port/sprites.c + draw_sprite_row in port/view.c)

The game state for sprites is the SpriteRenderer lists (struct Sprite: frame pieces, world position 24.8, attrs,
flips, angle/scale) that the objects queue every frame, drawn by SpriteRenderer_Draw (sub_0800338C) through each
sprite's draw callback with a DrawContext (the screen's top-left in the world). The callbacks are the only code
that knows each sprite kind's layout (pieces, flips, quarter turns, affine pieces), so the port runs them for the
world instead of re-implementing them:

- Every frame the game draws, the renderer is run once for the GBA screen (its OAM, as on the GBA) and again for
  every screen-sized cell (240x160, anchored on the GBA screen) that a view of the current size can cover for
  **any** placement of the GBA rect in it (ox 0..w-240, oy 0..h-160, plus the callbacks' -128/-64 reach). So the
  set of cells depends on the view size only, never on this frame's placement, the room fit or whether the last
  frame was drawn wide; a sprite that is in the view is in the list at every size.
- Each extra pass runs on a copy of the game's RAM (restored after it: no side effect survives) with the context
  moved by whole screens and **the whole OAM buffer free**: a callback draws a sprite only if all its pieces fit,
  and the old path started the extra passes after the GBA pass's entries, so with many sprites on screen the far
  ones were dropped, more of them the more cells ran (size-dependent, and a sprite crossing the GBA edge could
  lose its outer pieces).
- Pieces are listed once: the GBA pass keeps all it makes, in OAM order (the PPU's order, so same-priority
  overlaps inside the GBA rect resolve as on the GBA); an extra pass drops what the GBA pass also makes (GBA-
  relative -128..239 x -64..159) and otherwise keeps a piece in the cell holding its top-left (the outermost cells
  keep everything outwards).
- Each piece has its world position (ExtSprite.wx/wy = context top-left + screen position). It is drawn at that
  world position relative to the screen its renderer drew for; that screen is the GBA rect (shake included),
  which is what makes the GBA rect pixel-identical to the PPU (checked with `MMZ_VIEWCHECK_SPRITES=1`, see 9).
- The list is swapped when the game DMAs its OAM buffer (hw.c), so it always belongs to the frame on screen.
- Compositing is the PPU's: per output pixel the top two of {sprite, BG0-3, backdrop} by priority (sprites first
  at equal priority, lowest list index first among sprites), affine (matrices from OAM), flips, 1D/2D mapping,
  4/8 bpp, OBJ window (mode 2), semi-transparent (mode 1) blending with the second target, windows/blend
  registers of the GBA line (rows outside the GBA rect use the nearest GBA line's registers).
- HUD/menus/cutscenes: unchanged. A HUD renderer's context is fixed, so its extra passes produce nothing
  (moved a screen away its pieces are outside the callbacks' range); HUD sprites stay where the GBA screen has
  them. Frames that fall back to the PPU picture draw OAM as before.

What the game itself culls (game logic, not changed; the view only draws what exists):

- Enemy spawning / despawning (spawn manager sub_0800E02C): objects are created only within a range of the
  camera and removed beyond another. The port already widens both ranges with the view (port_imm_SPAWN_RANGE_*,
  port_imm_CULL_* in view.c set_ranges, existing before stage 2), so at the view's edge enemies still appear /
  disappear, about one GBA margin outside the view; and their number depends on the view size (motioncheck's
  `xsprite` cross-size check reports this; it is game state, not rendering).
- Objects that stop updating / are removed by their own code when off the GBA screen (shots leaving the screen
  are deleted by their update when out of the camera's range): they vanish at that distance from the GBA rect.
  motioncheck lists these as `sprite` flags with their distance from the GBA rect (`far`).
- Blinking (invincibility, items about to vanish): the object skips drawing on alternate frames; motioncheck
  explains it (`blinks`).

### Effects (stage 3)

- Blending: a chunk whose handlers blend uses their registers (4), others the frame's; a fade of the whole picture
  goes first and applies everywhere. Windows over the full GBA width/height extend over the output; small
  windows (dialogs) stay in the GBA rect.
- Line effects (H-blank tables) are functions of the output row relative to the GBA rect (slant, wave bands, the
  area 4 water surface at its world y): fx_regs(row) is sampled per output row at any resolution, so no
  160-entry table is stretched (find_fx recognises them by the layer's draw handler; `MMZ_LINE_FX=0` replays the lines).

## 8. Fallback

The native picture is used during stage play (game mode 3/4 with layer 0 set up), a stage's own events included
(`MMZ_EVENTS_GBA=1`: not those). Menus, full-screen scenes and one-chunk rooms: the PPU picture, scaled to the
window. A few frames the view cannot draw (up to 8) hold the last wide picture.

## 9. Testing

- Match: headless `MMZ_VIEWCHECK=0` / route `viewcheck` render the native picture and compare its GBA rect with
  the PPU frame (pixel-identical expected; differences reported with counts). The HUD is excluded (moved).
- Temporal: port/tools/motioncheck.py (scenarios in port/tools/motion_scenarios.txt) at x2, x3, 1120x480,
  900x520: zero unexplained pop/block events outside the GBA rect except at cuts (area/room change, teleport).
- Static (per picture, motioncheck `static`): share of the view outside the GBA rect that is unfilled (layer map
  id 7), the GBA rect pushed off-centre with a mostly unfilled band on the far side, and drawn content outside the
  GBA rect from another room than the GBA screen's (config `regions` / `regionkey`: regionaudit.py --rooms-json;
  what goes on past the edges and a room just left do not count).
  Limits in the scenario file (`static black_mean 0.08 black_max 0.30 foreign_max 0.01 events_bg 0`); any
  unexplained BG event (pop/block/layer) also fails the run. Headless runs use the window's fit (`fit_rooms`; env MMZ_HEADLESS_NOFIT turns it off).
- Cross-size: motioncheck's cross-view check: the same world pixel at two view sizes must be equal.
- Sprites: `MMZ_VIEWCHECK=0 MMZ_VIEWCHECK_SPRITES=1` compares sprite pixels in the GBA rect too. motioncheck's
  `sprite` flag: a sprite appearing / vanishing outside the GBA rect with no sprite near it in the other picture
  (moved by every motion, within --sprite-reach) and away from the view's leading edge; `gba_edge` when within
  --edge px (default 2: touching) of the GBA rect (a renderer cut at the old screen edge: must be 0), else `far` (game spawn/removal).
  `xsprite`: sprite pixels drawn at one view size and not at the other.

Stage 2 results (x3, all scenarios): BG events 18 (= stage 1), sprite `gba_edge` 0. Control:
`MMZ_SPRITES_GBA_ONLY=1` (sprites cut at the GBA edge) gives `gba_edge` in m1spr (3 at x2 and x3) and m7spr (1).
Remaining `far` sprite flags are objects ending (shots, dust) at varying distances; the cross-size `xsprite`
differences (m1spr x2|x3: 20/80 frames, also before stage 2) come from the size-scaled spawn/cull ranges.
