/* What each stage layer handler does to its layer (view.c, chunk_look).
 *
 * Every chunk of a stage names, in its layer map cell, an update and a draw
 * handler per layer. They set the layer's scroll speed and offset, its BG
 * priority, its blending and the palette animations that run with it. The
 * GBA only runs the handlers of the chunk under the screen's top-left; the
 * wide view draws every chunk with its own, from this table (worked out from
 * the decompiled handlers: src/stage_layer_fx.c, src/stage_area_code.c).
 * Addresses and settings only. Handlers not listed change nothing. */
enum {
	LF_SCALE = 1,     /* sx, sy, ox, oy replace the area's */
	LF_SCALEX = 2,    /* sx only (with LF_OX / LF_OY: ox / oy too) */
	LF_OX = 256, LF_OY = 512,
	LF_POSADD = 4,    /* the layer's position is moved by px, py */
	LF_POSFIX = 8,    /* the layer does not scroll: its position is px, py */
	LF_HIDE = 16,     /* shows no level tiles (a still screen, tiles only, an effect) */
	LF_BLEND = 32,    /* bldcnt, bldalpha */
	LF_FLAGOFF = 64,  /* hidden unless progress byte fb has bit(s) fm */
	LF_TOP128 = 1024, /* blended in the top 128 lines of its chunks only (the game's window) */
	LF_LOOPX = 2048,  /* the game keeps the layer's x in [px, px + py) (its own scrolling): the art repeats every py pixels */
	LF_FADE = 128,    /* blended away once progress byte fb has bit(s) fm (else as bldalpha) */
};
struct LayerFx {
	u32 addr;
	u16 flags;
	signed char prio;            /* -1: the area's */
	s16 sx, sy, ox, oy;
	s32 px, py;
	u16 bldcnt, bldalpha;
	u8 fb, fm;
	u32 live; signed char liveSh;   /* the layer moves: its y goes on by the s32 at live, >> liveSh (-1: back by it) */
};
/* the moving layers of area 5 (gStage.scratch.area5: lift, bobA, bobB) */
#define AREA5_LIFT 0x02022664u
#define AREA5_BOB_A 0x0202266Cu
#define AREA5_BOB_B 0x02022670u
static const struct LayerFx kUpdateFx[] = {
	{ 0x08009FD0, LF_HIDE, -1 },
	{ 0x0800A0A8, LF_BLEND | LF_TOP128, -1, .bldcnt = 0x3F48, .bldalpha = 0x1010 },
	{ 0x0800A2AC, LF_BLEND, -1, .bldcnt = 0x3F48, .bldalpha = 0x1003 },
	{ 0x0800A474, LF_HIDE, -1 },
	{ 0x0800A50C, LF_SCALEX | LF_OX, -1, .sx = 0x180, .ox = -0x168 },
	{ 0x0800A554, LF_SCALE, 3, 0xE0, 0xE0, 0xA0, 0xA },
	{ 0x0800A7A8, LF_HIDE, -1 },
	{ 0x0800A870, LF_HIDE, -1 },
	{ 0x0800A9C8, LF_SCALE, -1, 0xD0, 0x100, 0x380, 0 },
	{ 0x0800A9E8, LF_SCALE, 0, 0x100, 0x100, 0, 0 },
	{ 0x0800AA28, LF_SCALE, -1, 0x100, 0x100, 0, 0 },
	{ 0x0800AFCC, LF_SCALE | LF_LOOPX, -1, 0x80, 0x80, 0, 0xD8, .px = 0x1860, .py = 240 },
	{ 0x0800B058, 0, 3 },
	{ 0x0800B338, 0, 3 },
	{ 0x0800B36C, LF_SCALEX | LF_POSADD, -1, .sx = 0x20, .px = 0xC300 },
	{ 0x0800B7F8, 0, 3 },
	{ 0x0800B82C, LF_SCALE, -1, 0xD0, 0xD0, 0, 0x38 },
	{ 0x0800B848, LF_FLAGOFF, 2, .fb = 0x06, .fm = 0x10 },
	{ 0x0800BF0C, 0, 3 },
	{ 0x0800BF90, 0, 3 },
	{ 0x0800BFC4, 0, 2 },
	{ 0x0800BFF8, 0, 3 },
	{ 0x0800C078, LF_SCALE, 3, 0x80, 0x100, 0xF0, 0 },
	{ 0x0800C81C, 0, -1, .live = AREA5_BOB_A, .liveSh = -1 },
	{ 0x0800C834, 0, 2, .live = AREA5_BOB_B, .liveSh = -1 },
	{ 0x0800C944, 0, 0 },
	{ 0x0800C990, 0, -1, .live = AREA5_LIFT, .liveSh = 8 },
	{ 0x0800CA58, 0, 2 },
	{ 0x0800CA8C, LF_SCALEX | LF_OX, -1, .sx = 0xC0, .ox = 0x3C0 },
	{ 0x0800CE94, 0, 0 },
	{ 0x0800CEC8, LF_SCALE, 3, 0x80, 0x100, 0, 0 },
	{ 0x0800D3D8, LF_POSFIX, -1 },
	{ 0x0800D3E0, 0, 3 },
	{ 0x0800D414, LF_POSFIX, -1, .py = 0x10 },
	{ 0x0800D878, 0, 2 },
	{ 0x0800DA94, LF_SCALEX | LF_OX | LF_OY, -1, .sx = 0xC0, .ox = 0x14A, .oy = -0xD0 },
	{ 0x0800DAB0, LF_SCALEX | LF_OX | LF_OY, -1, .sx = 0xC0, .ox = 0x1C, .oy = -0x50 },
	{ 0x0800DACC, 0, 3 },
	{ 0x0800DB00, LF_SCALEX | LF_OX | LF_OY, -1, .sx = 0xE0, .ox = 0x78, .oy = 0 },
};
static const struct LayerFx kDrawFx[] = {
	{ 0x0800A068, LF_HIDE, -1 },
	{ 0x0800AA44, LF_HIDE, -1 },
	{ 0x0800AC90, LF_HIDE, -1 },
	{ 0x0800C134, LF_BLEND | LF_FADE, -1, .bldcnt = 0x3F44, .bldalpha = 0x100C, .fb = 0x14, .fm = 0x08 },
	{ 0x0800C360, LF_BLEND | LF_FADE, -1, .bldcnt = 0x3F44, .bldalpha = 0x100C, .fb = 0x14, .fm = 0x10 },
	{ 0x0800CAA4, LF_BLEND, -1, .bldcnt = 0x3F44, .bldalpha = 0x0C08 },
	{ 0x0800CAFC, LF_BLEND, -1, .bldcnt = 0x3F44, .bldalpha = 0x0C08 },
	{ 0x0800CB8C, LF_BLEND, -1, .bldcnt = 0x3F44, .bldalpha = 0x100C },
	{ 0x0800D988, LF_BLEND, -1, .bldcnt = 0x3F44, .bldalpha = 0x0C08 },
	{ 0x0800DA34, LF_BLEND, -1, .bldcnt = 0x3F44, .bldalpha = 0x0C08 },
};
/* the palette animations a handler plays (0xFFFF ends the list): those that
   run while progress byte fb has bits fm (inv: has not); bank: the 16-colour
   palette they go to instead of their own (0: their own); step: one of 8 by
   the layer's x, from x0 on, one per `per` pixels; cam: none before x0. m3's sky
   goes dark this way as the camera goes through one chunk: the chunks before and
   after it have the same steps (0xB is the last), or the sky ends at a line */
struct LayerPal { u32 addr; u16 ids[6]; u8 n, fb, fm, inv, bank; s16 x0, per; u8 cam; };
static const struct LayerPal kLayerPal[] = {
	{ 0x0800A068, { 0x1C, 0x1E }, 2 },
	{ 0x0800A1D0, { 0x68 }, 1 },
	{ 0x0800A2D0, { 0x1B, 0x23 }, 2 },
	{ 0x0800A2FC, { 0x1C, 0x1D, 0x1E }, 3 },
	{ 0x0800A378, { 0x1A }, 1 },
	{ 0x0800A528, { 0x6B, 0x6C, 0x6D, 0x6E }, 4 },
	{ 0x0800A590, { 0x69, 0x6A }, 2 },
	{ 0x0800A5AC, { 0x66, 0x67 }, 2 },
	{ 0x0800A620, { 0x68 }, 1 },
	{ 0x0800AB78, { 3 }, 1 },
	{ 0x0800AB8C, { 4 }, 1, .x0 = 0x10E0, .per = 30, .cam = 1 },
	{ 0x0800AB8C, { 0x6F }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800ABE0, { 4 }, 1, .x0 = 0x10E0, .per = 30, .cam = 1 },
	{ 0x0800ABE0, { 0x6F }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800AC68, { 0x48 }, 1 },
	{ 0x0800AC68, { 4 }, 1, .x0 = 0x10E0, .per = 30, .cam = 1 },
	{ 0x0800AC7C, { 0x49 }, 1 },
	{ 0x0800AD4C, { 0x6F }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800AD98, { 0x70 }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800B4E8, { 0x61, 0x65 }, 2 },
	{ 0x0800B504, { 0x61, 0x64 }, 2 },
	{ 0x0800B520, { 0x61 }, 1 },
	{ 0x0800B534, { 0x62 }, 1 },
	{ 0x0800B548, { 0x64 }, 1 },
	{ 0x0800B55C, { 0x63 }, 1 },
	{ 0x0800B950, { 0x43 }, 1 },
	{ 0x0800B964, { 0x13 }, 1 },
	{ 0x0800C134, { 0xC }, 1, .bank = 2 },
	{ 0x0800C360, { 0xC }, 1, .bank = 2 },
	{ 0x0800C2F4, { 0xD }, 1, .fb = 0x12, .fm = 1, .inv = 1 },
	{ 0x0800C318, { 0xE }, 1, .fb = 0x12, .fm = 2, .inv = 1 },
	{ 0x0800C33C, { 0xF }, 1, .fb = 0x12, .fm = 4, .inv = 1 },
	{ 0x0800CAA4, { 2 }, 1 },
	{ 0x0800CACC, { 0x27 }, 1 },
	{ 0x0800CAE0, { 0, 1 }, 2 },
	{ 0x0800CAFC, { 0x5C, 0x5D, 0x5E }, 3 },
	{ 0x0800CB48, { 0x21, 0x22 }, 2 },
	{ 0x0800CB64, { 0x26 }, 1 },
	{ 0x0800CB78, { 0x2C }, 1 },
	{ 0x0800CBAC, { 0x44, 0x45 }, 2, .fb = 0x0B, .fm = 0xFC, .inv = 1 },
	{ 0x0800CBAC, { 0x3B, 0x46, 0x47 }, 3, .fb = 0x0B, .fm = 0xFC },
	{ 0x0800CBF0, { 0x60 }, 1 },
	{ 0x0800CC04, { 0x20 }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800CC50, { 0x25 }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800D0E8, { 0x4B, 0x4C, 0x53 }, 3 },
	{ 0x0800D1A0, { 0x54 }, 1, .x0 = 0x690, .per = 60 },
	{ 0x0800D1E4, { 0x4B, 0x4C, 0x53 }, 3 },
	{ 0x0800D208, { 0x4B, 0x4C, 0x53 }, 3 },
	{ 0x0800D208, { 0x4A }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800D540, { 0x3A, 0x42 }, 2 },
	{ 0x0800D55C, { 0x71 }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800D8C8, { 0x12, 0x14 }, 2 },
	{ 0x0800D8E4, { 0x15 }, 1 },
	{ 0x0800D8F8, { 0x3F, 0x40 }, 2 },
	{ 0x0800D914, { 0x41 }, 1 },
	{ 0x0800D928, { 0x72 }, 1, .fb = 0x0F, .fm = 0x40 },
	{ 0x0800DB1C, { 0x31, 0x32, 0x33, 0x34, 0x35, 0x36 }, 6 },
	{ 0x0800DB58, { 0x37, 0x38, 0x39 }, 3 },
};
/* chunks of a layer's layout (first..last, by the layout's address) whose art
   is made for another graphics set pair than some of the places they show at
   have: the GBA never shows them there, in the wide view they are garbage. They
   are drawn with the pair they are made for; pair -1: not drawn. top: their
   pixel rows above it are not drawn (garbage with every pair). entry: only that
   tile of the layout (0: all) */
struct LayerArt { u32 map; u8 first, last; s16 pair; u8 top; u16 entry; };
static const struct LayerArt kLayerArt[] = {
	/* m5: the building over the platform the train leaves from. The layer
	   goes away with the station; the roof (stage layer) would stay in the sky */
	{ 0x082968A4, 0x2C, 0x2E, 0x06, 80 },
	{ 0x082968A4, 0x86, 0x88, 0x06 },
	{ 0x0829659C, 0x28, 0x28, -1 },
	/* m5: the sea behind the train, also behind the last cars (other sets) */
	{ 0x08296BAC, 0x74, 0x76, 0x01 },
	/* m11, m12 (area 5): solid rock right of the hangar, made for the floor
	   above; with the cave's own colours it is a bright orange block */
	{ 0x08298998, 0x4A, 0x4A, 0x43, .entry = 0x2001 },
	{ 0x08298834, 0x4A, 0x4A, 0x43, .entry = 0x2001 },
	/* area 4 (the desert, m7, m9-m12): the western half's sky and dunes behind the
	   ruins, and the chunks between the halves behind the pits east of them (other
	   sets): brown columns of bricks in the sky */
	{ 0x082983C4, 0x59, 0x5B, 0x09 },
	{ 0x082983C4, 0x38, 0x3B, 0x01 },
	{ 0x082983C4, 0x44, 0x44, 0x01 },
	{ 0x082983C4, 0x4D, 0x4D, 0x01 },
};
