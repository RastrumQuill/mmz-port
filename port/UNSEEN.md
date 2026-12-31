# What the GBA camera never showed

The wide view shows more of each stage than the GBA's 240x160 screen did. The level data covers most of it
(`view.c` draws stage layers from it, not from video memory), but some places have nothing: the game never
needed them. This is how the port handles them, and what is still open.

## 1. Rooms smaller than the view: zoom (`fit_rooms`)

An area whose rooms are smaller than the view is shown zoomed in, with one zoom for the whole area, so the
picture changes size only through a door. A small room (a boss's, a door's) is shown as big as fits. See
docs/renderer.md, 6. Off: always the size asked for.

## 2. Past a room's edges: the ground and the sky go on

No level is made up. Below the room its ground's main colour goes on (worked out from the level's graphics),
above it a sky of one colour; the last pixels fade into it. Where there is no such colour, and sideways, the
edge ends in a short fade to black (`edges_fill` in view.c; layer map bit 3).

(Tried before and removed: repeating each column's lowest metatile, extending every edge, and wave function
collapse over the area's tiles, worked out offline into `fills.bin`. They put blocks where they do not belong:
stacks of wall blocks, a lamp's top up into the sky, seams.)

## 3. Per-line scroll effects: worked out per layer (built, `MMZ_LINE_FX=0` turns it off)

Five stage layer draw handlers scroll a BG line by line with a 160-line H-blank DMA table (the decomp's
`src/stage_layer_fx.c` and `src/stage_area_code.c`): a slant (one pixel every 4 lines) with a shimmer band
below it, shimmer bands at the bottom of the screen, a shimmer on every line, and area 4's water (lines from
the surface up sway sideways, more the farther from the surface, up to 8 px). Replaying the table covers
only the GBA rows. Instead, the port recognises the handler (the layer's draw address), finds the table's
phase (and whether it starts a line late) from the lines the game wrote, and works the offset out for every
row of the view from the same formula: the slant continues above the GBA screen, the bands below it, and
the water's surface stays at its place in the world (layer row 400). Only the waved BG moves; sprites and
the other layers are untouched. If the lines do not match the formula (the game is not running the table
that frame, or it changed), the lines are used as they are.

The water's original alternates neighbouring lines by an eighth of a period (an interlace that only reads
right at the GBA's size); the view uses the middle of the two.

Still to do: drawing at the display's resolution (sub-pixel offsets), so the 1-pixel shimmer and the sway
are smooth when scaled up.

## 4. Still open

- **Rooms with graphics that are not stage layers** (some full-screen scenes): the GBA picture is shown.
- **Effects sized for the GBA screen**: windows that span the whole GBA screen now span the view (the rain
  that showed as a small box). Per-line scroll effects: see 3.
- **Area 2's train** wraps its far layer every 240 px (one chunk); a wider view may show the wrap.
