/* The wide view: a native renderer driven by the game's state (docs/renderer.md).
 *
 * The game runs with its own 240x160 camera; the PC picture is any size
 * around it, drawn at V-blank from the game state of this frame only:
 *
 * - The stage layers (gStage.layers, 0x02004FF0) are world-space tilemaps:
 *   layer 0 from the stage's live metatile buffer (patches included),
 *   layers 1/2 from their chunk layouts. A layer's pixel for any output
 *   pixel follows the game's own scroll rule (bg.x/y = pos * scale >> 8 +
 *   offset + shake, the GBA screen's top-left in the layer).
 * - Each chunk is drawn with its own look: its layers' scroll, priority and
 *   blending as its own handlers set them (layerfx.h), and its graphics sets
 *   and palette animations, decoded from the ROM (per area, per set pair); live video memory / palette only where the pair
 *   is the loaded one (so animations play) and for what the sets do not own.
 * - What is drawn is the camera's room: the area's chunks reachable from the
 *   camera's chunk without a level step the camera stops at (sub_080066F8),
 *   and the big pieces next to them (see rooms). It changes only through a
 *   door or by a cut. Past its edges the ground's main colour or a plain sky
 *   goes on, else a short fade to black.
 * - Nothing depends on what was visited or loaded before, or on the view
 *   size; menus and cutscenes fall back to the GBA picture.
 * - The HUD (BG0) goes to the view's edges. Sprites come from sprites.c's
 *   world-space list (every piece the game's draw callbacks make for any
 *   screen-sized cell the view can cover), each placed by its world
 *   position relative to the screen its renderer drew for (= the GBA rect);
 *   composited with the BG layers per priority / window / blend as the PPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lift.h"
#include "pc.h"
#include "ui.h"
#include "debug.h"
#include "settings.h"
#include <SDL.h>
#include "layerfx.h"

#define io ((u8 *)0x04000000)
#define pal ((u8 *)0x05000000)
#define vram ((u8 *)0x06000000)
#define oam ((u8 *)0x07000000)
#define PAL16(i) (*(u16 *)(pal + (i) * 2))
/* the BG tiles and palettes the native layers are drawn from: live video
   memory, or (the frame the game starts loading another set pair) a copy of
   the frame before (see chunk_looks) */
static const u8 *bgv = (const u8 *)0x06000000, *bgp = (const u8 *)0x05000000;
#define BGPAL16(i) (*(const u16 *)(bgp + (i) * 2))

#define STAGE_LAYERS 0x02004FF0u
#define TRANSPARENT 0x8000

int view_w = SCREEN_W, view_h = SCREEN_H;   /* the view size asked for */
/* the screen-sized cells around the GBA screen the view needs sprites from
   (sprites.c), counted from the GBA screen */
int view_cells_left, view_cells_right, view_cells_up, view_cells_down;
int view_active;                            /* the last frame was drawn wide */
u32 *view_frame;                            /* view_w x view_h, 0x00RRGGBB */
static u32 *under;                         /* the level's pixel, also where a sprite, the HUD or a text box is on top */
u8 *view_layers;                            /* view_w x view_h: top | second << 4 (as ppu_layers; 5 backdrop) */

/* the registers each GBA line was drawn with (DISPCNT to BLDY) */
#define REGS 0x56
static u8 lineRegs[SCREEN_H][REGS];
#undef R16   /* (lift.h's: not used here) */
#define R16(line, o) (*(u16 *)(lineRegs[line] + (o)))

void view_record_line(int line) {
	memcpy(lineRegs[line], io, REGS);
}
const unsigned char *view_line_regs(int line) { return line >= 0 && line < SCREEN_H ? lineRegs[line] : NULL; }
extern long frameCount;

static int rom_ptr(u32 a) {
	extern u32 romSize;
	return a >= 0x08000000 && a - 0x08000000 < romSize;
}

/* ------------------------------------------------------------ game state */
#define CHUNK_AREA ((const u8 *)0x082921ECu)   /* [row * 128 + column]: area (low nibble), >= 0xF0 none */
#define AREA_TABLE 0x08293BECu                 /* area -> descriptors by area variant */
#define CUR_AREA (*(u16 *)0x0200520C)
#define AREA_STATES (*(u32 *)0x02005208)
#define GFX_SET_A (*(u16 *)0x02005430)         /* loaded set of slot 0: area << 8 | set */
#define GFX_SET_B (*(u16 *)0x02005432)
#define CAMERA_X (*(s32 *)0x02005200)          /* gStage.camera, global, 24.8, the screen's centre */
#define CAMERA_Y (*(s32 *)0x02005204)
#define MT_STRIDE (*(u16 *)0x0200543C)         /* gStage.metatileStride */
#define MT ((const u16 *)0x02005440)           /* gStage.metatiles: the current area's, area-local, live */
#define BGREGS ((const u16 *)0x02004F30)       /* gBgRegs: dispcnt, -, bgcnt[4], bgofs[4] */
#define GCAMERA ((const u8 *)0x02022C44)       /* gCamera: mode +0x18, left/right/top/bottom +0x5C (24.8) */
#define GAME_MODE (*(u8 *)0x020236E1)          /* 3: playing a stage, 4: Zero defeated; 1 pause, 6 continue */
#define APP_MODE (*(const u8 *)0x02023684)     /* 4: the title and its menus, 5: the game. GAME_MODE keeps its old value over a soft reset (the title would be drawn as a stage) */
#define IN_STAGE (APP_MODE == 5 && (GAME_MODE == 3 || GAME_MODE == 4))
#define EVENT_FLAGS (*(u16 *)0x02022B6E)       /* bit 0: an event script (cutscene) runs */

static const u8 *area_desc(int area) {
	u32 list = *(u32 *)(uintptr_t)(AREA_TABLE + area * 4);
	return (const u8 *)(uintptr_t)*(u32 *)(uintptr_t)(list + ((AREA_STATES >> (area * 2)) & 3) * 4);
}

static inline int floordiv(s32 a, s32 b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

/* the layerMap level (sub_08006B4C) of a global chunk in an area; 15 outside it */
static int chunk_sets(int cx, int cy, int area);
static int chunk_level(int gx, int gy, int area) {
	if (gx < 0 || gy < 0 || gx >= 128 || gy >= 128) return 15;
	u8 a = CHUNK_AREA[gy * 128 + gx];
	if (a > 0xEF || (a & 15) != area) return 15;
	if (chunk_sets(gx, gy, area) < 0) return 15;   /* outside the area's chunk grid (empty cells read as area 0) */
	const u8 *d = area_desc(area);
	s32 left = *(s32 *)(d + 0x6C), top = *(s32 *)(d + 0x70);
	const u8 *map = (const u8 *)(uintptr_t)*(u32 *)(d + 0x7C);
	if (!map) return 0;
	u16 shift = *(const u16 *)map;
	return ((const u16 *)(map + 8))[((gy - top) << shift) + (gx - left)] >> 12;
}
/* the graphics-set byte of a global chunk in its area, or -1 */
static int chunk_sets(int cx, int cy, int area) {
	const u8 *d = area_desc(area);
	s32 left = *(s32 *)(d + 0x6C), top = *(s32 *)(d + 0x70);
	const u8 *g = (const u8 *)(uintptr_t)*(u32 *)(d + 0x74);
	int col = cx - left, row = cy - top;
	if (col < 0 || row < 0 || col >= g[2] || row >= g[3]) return -1;
	return g[4 + (row << g[0]) + col];
}
/* ------------------------------------------------------- graphics sets
 *
 * A stage area's chunks each need two graphics sets (tiles and palettes), but
 * video memory holds one of each kind at a time: the ones around the GBA
 * screen (0x02005430 / 0x02005432, loaded by sub_08006D3C). For chunks that
 * need others, the view makes its own copy of video memory and the palettes
 * with those sets loaded the way the game loads them, and draws from that.
 */
#define GFX_SETS 0x086B0000u   /* per area's graphics table: set descriptors of 0x14 bytes */
static void lz77(const u8 *src, u8 *dst, u32 cap) {
	u32 n = src[1] | src[2] << 8 | src[3] << 16, o = 0;
	src += 4;
	while (o < n) {
		u8 flags = *src++;
		for (int b = 0; b < 8 && o < n; b++, flags <<= 1) {
			if (flags & 0x80) {
				u32 len = (src[0] >> 4) + 3, disp = ((src[0] & 15) << 8 | src[1]) + 1;
				src += 2;
				for (u32 k = 0; k < len && o < n; k++, o++)
					if (o < cap) dst[o] = o >= disp ? dst[o - disp] : 0;
			} else {
				if (o < cap) dst[o] = *src;
				src++;
				o++;
			}
		}
	}
}

static void copy_in(u8 *buf, u32 cap, u32 off, const u8 *src, u32 n) {
	if (off >= cap) return;
	if (n > cap - off) n = cap - off;
	memcpy(buf + off, src, n);
}

/* a set's tiles (sub_080014E8, with the base sub_08006D3C gives) */
static void load_tiles(const u8 *d, u8 *vr, u32 base, u32 cap) {
	u32 size = *(const u32 *)(d + 4) & 0x3FFFFF;
	if (!size) return;
	u16 h6 = *(const u16 *)(d + 6), h8 = *(const u16 *)(d + 8), hA = *(const u16 *)(d + 10);
	u32 dst = base + (hA & 0x7F8) * (h6 >> 6);
	const u8 *src = d + *(const s32 *)d;
	if (hA & 2) {
		if (dst < cap) lz77(src, vr + dst, cap - dst);
	} else if (hA & 1) {
		for (s32 left = size; left > 0 && h8; left -= h8, src += h8, dst += ((hA >> 3) & 0xFF) << 8)
			copy_in(vr, cap, dst, src, h8);
	} else {
		copy_in(vr, cap, dst, src, size);
	}
}
static void load_set_tiles(const u8 *d, u8 *vr) { load_tiles(d, vr, 0x4000, 0x10000); }

/* a set's palettes (sub_0800179C) */
static void load_pal(const u8 *d, u16 *pl, u32 base) {
	u16 size = *(const u16 *)(d + 4);
	if (!size) return;
	u32 off = base + d[7] * 0x20;
	const u8 *src = d + *(const s32 *)d;
	if (!d[6]) copy_in((u8 *)pl, 512, off, src, size);
	else if (off < 512) { static u8 tmp[0x8000]; lz77(src, tmp, sizeof tmp); copy_in((u8 *)pl, 512, off, tmp, 512 - off); }
}
static void load_set_pal(const u8 *d, u16 *pl) { load_pal(d, pl, 0); }

static const u8 *set_desc(int area, int set) {
	const u8 *d = area_desc(area);
	u32 te = GFX_SETS + *(const s32 *)d * 4;
	return (const u8 *)(uintptr_t)(te + *(const s32 *)(uintptr_t)te + set * 0x14);
}
/* the BG's tilemap entry in video memory at a BG pixel */
static u16 vram_entry(int bg, int line, int px, int py) {
	u16 cnt = R16(line, 0x08 + bg * 2);
	int size = cnt >> 14, w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
	int x = px & (w - 1), y = py & (h - 1);
	int block = (x >> 8) + (y >> 8) * (w >> 8);
	u32 ea = ((cnt >> 8) & 0x1F) * 0x800 + block * 0x800 + (((y >> 3) & 31) * 32 + ((x >> 3) & 31)) * 2;
	return *(u16 *)(vram + (ea & 0xFFFF));
}

/* where the GBA line's top-left is in the layer's world (the register can
   differ from the layer's position per line, by up to half the map) */
static s32 wrap_delta(int reg, s32 pos) {
	int d = (reg - (int)(pos & 511)) & 511;
	return d >= 256 ? d - 512 : d;
}

/* ------------------------------------------------------- line effects
 *
 * Some stage layers scroll a BG per GBA line (H-blank DMA, a 160-line table):
 * a slant, a 1-pixel shimmer band, the area 4 water. Replayed line by line
 * they cover only the GBA rows and step at the GBA's lines when scaled up.
 * Instead the effect is recognised by the layer's draw handler and worked out
 * for every row of the view from the same formulas (src/stage_layer_fx.c,
 * src/stage_area_code.c in the decomp): it continues above and below the GBA
 * screen and the water's surface stays where it is in the world. It is used
 * only when the GBA lines show the table the formula predicts (the phase is
 * found from them), so a changed effect falls back to the lines.
 */
#define SINE ((const s16 *)0x080C8E24u)
enum { FX_NONE, FX_SLANT, FX_BAND, FX_WAVE, FX_WATER };
struct Fx {
	int kind;
	int x, y;          /* the BG's offsets without the effect */
	int start;         /* FX_SLANT / FX_BAND: the first line of the band */
	u16 phase;         /* the wave phase the table was made with */
	int surface;       /* FX_WATER: the screen row of the surface */
	int below;         /* FX_WATER: rows the camera is below 0x190 - 160 */
	int delay;         /* line i shows the table's entry i - delay (0 or 1) */
};
static struct Fx fx[4];
int view_line_fx = 1;   /* 0: replay the GBA lines (debug: MMZ_LINE_FX=0) */

static int floor4(int i) { return i >= 0 ? i >> 2 : -((-i + 3) >> 2); }
static int fx_wave(u16 phase, int i) { return SINE[(phase - i * 16) & 0xFF] >> 8; }

/* the BG's offsets for screen row i (0 = the GBA screen's top; any row) */
static void fx_regs(const struct Fx *f, int i, int *h, int *v) {
	/* (some frames show the table a line late: H-blank DMA started a line after the table's first entry) */
	i -= f->delay;
	*h = f->x; *v = f->y;
	switch (f->kind) {
	case FX_SLANT: if (i < f->start) *h = f->x - floor4(i); else *v = f->y + fx_wave(f->phase, i); break;
	case FX_BAND:  if (i >= f->start) *v = f->y + fx_wave(f->phase, i); break;
	case FX_WAVE:  *v = f->y + fx_wave(f->phase, i); break;
	case FX_WATER:
		if (i <= f->surface) {
			int j = f->surface - i, amp = j >> 3;
			if (amp > 8) amp = 8;
			/* (the GBA alternates lines by an eighth of a period, a two-line
			   interlace; the view uses their middle) */
			*h = f->x + ((SINE[(f->phase + i + 0x100 + f->below + 16) & 0xFF] * amp) >> 8);
		}
		break;
	}
}

/* the GBA lines agree with the effect at this phase? (the water: the lines
   it does not move, and the ones at the surface) */
static int fx_matches(const struct Fx *f, int bg) {
	for (int i = 1; i < SCREEN_H; i++) {   /* (line 0: the registers as set in V-blank) */
		int h, v;
		int e = i - f->delay;
		if (f->kind == FX_WATER && e <= f->surface && f->surface - e >= 8) continue;
		fx_regs(f, i, &h, &v);
		if (((R16(i, 0x10 + bg * 4) ^ h) & 0x1FF) || ((R16(i, 0x12 + bg * 4) ^ v) & 0x1FF)) return 0;
	}
	return 1;
}

static int fx_find_phase(struct Fx *f, int bg, u16 p) {
	static const int lag[] = { 0, -3, 3, -6, 6 };
	for (int d = 0; d < 2; d++)
		for (int k = 0; k < 5; k++) {
			f->delay = d;
			f->phase = p + lag[k];
			f->x = R16(1, 0x10 + bg * 4) & 0x1FF;
			if (f->kind == FX_SLANT) f->x += floor4(1 - d);
			if (f->kind == FX_WAVE) f->y = R16(1, 0x12 + bg * 4) - fx_wave(f->phase, 1 - d);
			if (fx_matches(f, bg)) return lag[k];
		}
	return 99;
}

static void find_fx(void) {
	static int envChecked, frame;
	frame++;
	if (!envChecked) { envChecked = 1; if (getenv("MMZ_LINE_FX")) view_line_fx = atoi(getenv("MMZ_LINE_FX")); }
	memset(fx, 0, sizeof fx);
	if (!view_line_fx || (R16(0, 0) & 7) != 0) return;
	for (int k = 0; k < 3; k++) {
		const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + k * 0x70);
		u32 draw = *(u32 *)(s + 0x04) & ~1u;
		u16 p60 = *(u16 *)(s + 0x60), p62 = *(u16 *)(s + 0x62);
		struct Fx f = { 0 };
		int bg = 3;
		if (draw == 0x0800A1D0u) { f.kind = FX_SLANT; f.start = 0x8F; }
		else if (draw == 0x0800A3D8u) { f.kind = FX_BAND; f.start = 0x8E; bg = 2; }
		else if (draw == 0x0800A620u) { f.kind = FX_BAND; f.start = 0x8F; }
		else if (draw == 0x0800C0B4u || draw == 0x0800C134u || draw == 0x0800C360u) f.kind = FX_WAVE;
		else continue;
		f.y = R16(1, 0x12 + bg * 4) & 0x1FF;
		int lag = fx_find_phase(&f, bg, p60);
		if (lag == 99) continue;
		fx[bg] = f;
		if (draw == 0x0800C134u || draw == 0x0800C360u) {
			/* BG2: the water (unk_62 is its phase, made in the same frame as unk_60) */
			struct Fx w = { FX_WATER };
			w.below = *(s32 *)(s + 0x38) - (0x190 - SCREEN_H);
			w.surface = SCREEN_H - w.below;
			w.x = R16(SCREEN_H - 1, 0x10) & 0x1FF;
			w.y = R16(0, 0x12) & 0x1FF;
			w.phase = p62 + lag;
			w.delay = f.delay;
			if (fx_matches(&w, 2)) fx[2] = w;
		}
	}
	if (dbgo.logFx) {
		static int last[4] = { -1, -1, -1, -1 };
		for (int bg = 1; bg < 4; bg++)
			if (fx[bg].kind != last[bg]) {
				last[bg] = fx[bg].kind;
				fprintf(stderr, "fx: frame %d bg%d kind %d x %d y %d phase %d surface %d\n", frame, bg, fx[bg].kind, fx[bg].x, fx[bg].y, fx[bg].phase, fx[bg].surface);
			}
	}
}


/* ------------------------------------------------- graphics set cache
 *
 * A set pair's tiles and palettes decoded from the ROM into their own
 * ranges of a video memory / palette image (Stage_LoadGfxSets' layout). The
 * pair is loaded twice, over 0x00 and over 0xFF: where both agree the sets
 * own the byte (own[]), elsewhere the live video memory is read (common
 * tiles and palettes, the same for every chunk). Cleared when the area or
 * its state changes (the sets its chunks use: area_owned).
 */
#define MAX_CACHE 32
struct GfxCache {
	int key; u8 tv[0x10000]; u8 own[0x10000];   /* own: 1 the pair's, 2 only other sets of the area have it */
	u16 tp[256]; u8 palOwn[256];
};
static struct GfxCache gcache[MAX_CACHE];
static int nCache;

/* what any set used in the area loads: a chunk whose own pair does not load a
   tile or colour that others do shows what was there before (the game never
   shows such a place): blank here */
static u8 areaOwn[0x10000], areaPalOwn[256];
static void area_owned(int area) {
	static u32 done = ~0u;
	const u8 *d = area_desc(area), *g = (const u8 *)(uintptr_t)*(u32 *)(d + 0x74);
	if (done == (u32)(uintptr_t)d) return;
	done = (u32)(uintptr_t)d;
	static u8 a[0x10000], b[0x10000];
	static u16 pa[256], pb[256];
	u32 used = 0;
	for (int r = 0; r < g[3]; r++) for (int c = 0; c < g[2]; c++) { int v = g[4 + (r << g[0]) + c]; used |= 1u << (v >> 4) | 1u << (v & 15); }
	memset(areaOwn, 0, sizeof areaOwn); memset(areaPalOwn, 0, sizeof areaPalOwn);
	for (int set = 0; set < 14; set++) {
		if (!(used >> set & 1)) continue;
		const u8 *sd = set_desc(area, set);
		memset(a, 0, sizeof a); memset(b, 0xFF, sizeof b);
		memset(pa, 0, sizeof pa); memset(pb, 0xFF, sizeof pb);
		load_set_tiles(sd, a); load_set_tiles(sd, b);
		load_set_pal(sd + 0xC, pa); load_set_pal(sd + 0xC, pb);
		for (int i = 0; i < 0x10000; i++) areaOwn[i] |= a[i] == b[i];
		for (int i = 0; i < 256; i++) areaPalOwn[i] |= pa[i] == pb[i];
	}
}
static int cache_get(int area, int pair) {
	int key = pair;
	for (int i = 0; i < nCache; i++)
		if (gcache[i].key == key) return i;
	if (nCache == MAX_CACHE) return -1;
	struct GfxCache *c = &gcache[nCache];
	static u8 b[0x10000];
	static u16 pb[256];
	memset(c->tv, 0, sizeof c->tv); memset(b, 0xFF, sizeof b);
	for (int i = 0; i < 256; i++) { c->tp[i] = 0; pb[i] = 0xFFFF; }
	const u8 *dh = set_desc(pair >> 12, pair >> 4 & 15), *dl = set_desc(pair >> 8 & 15, pair & 15);
	load_set_tiles(dh, c->tv); load_set_tiles(dl, c->tv);
	load_set_tiles(dh, b); load_set_tiles(dl, b);
	load_set_pal(dh + 0xC, c->tp); load_set_pal(dl + 0xC, c->tp);
	load_set_pal(dh + 0xC, pb); load_set_pal(dl + 0xC, pb);
	for (int i = 0; i < 0x10000; i++) c->own[i] = c->tv[i] == b[i];
	for (int i = 0; i < 256; i++) c->palOwn[i] = c->tp[i] == pb[i];
	area_owned(area);
	for (int i = 0; i < 0x10000; i++) if (!c->own[i] && areaOwn[i]) { c->own[i] = 2; c->tv[i] = 0; }
	for (int i = 0; i < 256; i++) if (!c->palOwn[i] && areaPalOwn[i]) { c->palOwn[i] = 2; c->tp[i] = 0; }
	c->key = key;
	return nCache++;
}

/* the area of a global chunk, or -1 */
static int chunk_area(int cx, int cy) {
	int a = cx >= 0 && cy >= 0 && cx < 128 && cy < 128 ? CHUNK_AREA[cy * 128 + cx] : 0xFF;
	return a > 0xEF || (a & 15) > 11 ? -1 : a & 15;
}
/* a chunk's own set pair, or -1. A set of 14 is the right chunk's, 15 the one
   below's; that chunk can be another area's, whose set it then is
   (Stage_LoadGfxSets). Low byte: the two sets; above it: the area of each */
static int chunk_pair(int cx, int cy, int area) {
	int b = chunk_sets(cx, cy, area), pair = 0;
	if (b < 0) return -1;
	for (int sh = 4; sh >= 0; sh -= 4) {
		int set = b >> sh & 15, a = area;
		if (set >= 14) {
			int nx = cx + (set == 14), ny = cy + (set == 15), n;
			a = chunk_area(nx, ny);
			n = a >= 0 ? chunk_sets(nx, ny, a) : -1;
			set = n >= 0 ? n >> sh & 15 : 15;
		}
		if (set >= 14) return -1;
		pair |= set << sh | a << (sh + 8);
	}
	return pair;
}

/* ------------------------------------------------------------ layers */
struct Layer {
	int on;                       /* drawn natively this frame */
	int idx, bg;                  /* stage layer 0-2, the BG it is on */
	s32 x, y;                     /* the GBA screen's top-left in the layer (bg.x / bg.y) */
	const u16 *tiles;             /* metatile -> 4 tilemap entries */
	const u16 *chunks;            /* chunk -> 150 metatiles */
	const u8 *map;                /* layout: stride, null, w, h, chunks */
	int stride, null, w, h;
	int backdrop;                 /* parallax (scale != 1:1): repeats sideways, top/bottom rows go on */
	int live;                     /* layer 0: the stage's metatile buffer */
	int mtCols, mtRows;
	u32 charBase;
	int gbaOn;                    /* its BG is on for the GBA screen (else: only where the chunk's handler has it) */
	int prio;                     /* BG priority while its BG is off on the GBA (the area's setting) */
	s32 ax0, ay0, ax1, ay1;       /* backdrop: the painting under the GBA screen (its chunks), layer px; past it the edge repeats */
	int wrapX;                    /* backdrop: the painting spans the layout's width (it repeats sideways, as on the GBA) */
	int scx, scy;                 /* the layer's scroll speed (0x100: the stage's) */
	int loopX, loopW;             /* LF_LOOPX: its x repeats in [loopX, loopX + loopW) */
	int art;                      /* its layout has chunks in kLayerArt */
	s32 pdx, pdy;                 /* backdrop: its shift for the view's own camera (the view's centre, not the GBA screen's) */
};
static struct Layer layers[4];    /* by BG: as the GBA has them */
static int stageBg[4];            /* BGs a stage layer is on (drawn natively or not) */
static int vramRepeat[4];         /* a BG not drawn natively: its tilemap repeats over the view */
int view_stage_mask;

static const struct LayerFx *layer_fx(const struct LayerFx *t, int n, u32 addr) {
	addr &= ~1u;
	for (int i = 0; i < n; i++) if (t[i].addr == addr) return &t[i];
	return NULL;
}
/* layers whose draw handler does not keep the BG's tilemap as the level
   (effects that fill it with something else): the GBA's BG, repeated */
static int handler_native(u32 draw, u32 update) {
	draw &= ~1u; update &= ~1u;
	if (!draw) return 0;
	const struct LayerFx *u = layer_fx(kUpdateFx, sizeof kUpdateFx / sizeof *kUpdateFx, update);
	const struct LayerFx *d = layer_fx(kDrawFx, sizeof kDrawFx / sizeof *kDrawFx, draw);
	if ((u && u->flags & LF_HIDE) || (d && d->flags & LF_HIDE)) return 0;
	return 1;
}

static int layer_has_art(const u8 *map) {
	for (unsigned i = 0; i < sizeof kLayerArt / sizeof *kLayerArt; i++) if (kLayerArt[i].map == (u32)(uintptr_t)map) return 1;
	return 0;
}
/* the kLayerArt entry of a layer pixel's chunk, or NULL */
static const struct LayerArt *layer_art(const struct Layer *L, s32 lx, s32 ly, u16 e) {
	if (lx < 0 || ly < 0 || lx >= L->w * 240 || ly >= L->h * 160) return NULL;
	int cid = L->map[4 + (ly / 160) * L->stride + lx / 240];
	for (unsigned i = 0; i < sizeof kLayerArt / sizeof *kLayerArt; i++) {
		const struct LayerArt *a = &kLayerArt[i];
		if (a->map == (u32)(uintptr_t)L->map && cid >= a->first && cid <= a->last && (!a->entry || a->entry == e)) return a;
	}
	return NULL;
}

static int areaCur;
static s32 areaPxL, areaPxT;      /* the area's top-left, global pixels */
static int areaW, areaH;          /* chunks */


/* a backdrop layer's painting: the chunks of its layout connected to the one
   at layer pixel (sx, sy), the centre of a GBA screen (or the nearest drawn one) */
static int backdrop_painting(struct Layer *L, s32 sx, s32 sy) {
	static u8 seen[64 * 64];
	int w = L->w, h = L->h;
	if (w > 64 || h > 64) return 0;
	#define BCH(x, y) (L->map[4 + (y) * L->stride + (x)] != L->null)
	int cx = floordiv(sx, 240) % w, cy = floordiv(sy, 160);
	if (cx < 0) cx += w;
	cy = cy < 0 ? 0 : cy >= h ? h - 1 : cy;
	if (!BCH(cx, cy)) {
		int best = 1 << 30, bx = -1, by = -1;
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++)
				if (BCH(x, y)) {
					int dx = abs(x - cx); if (w - dx < dx) dx = w - dx;
					int d = dx + abs(y - cy);
					if (d < best) { best = d; bx = x; by = y; }
				}
		if (bx < 0) return 0;
		cx = bx; cy = by;
	}
	memset(seen, 0, sizeof seen);
	static int q[64 * 64];
	int n = 0, hd = 0, x0 = cx, x1 = cx, y0 = cy, y1 = cy;
	seen[cy * 64 + cx] = 1; q[n++] = cy * 64 + cx;
	while (hd < n) {
		int x = q[hd] & 63, y = q[hd++] >> 6;
		if (x < x0) x0 = x;
		if (x > x1) x1 = x;
		if (y < y0) y0 = y;
		if (y > y1) y1 = y;
		static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
		for (int k = 0; k < 4; k++) {
			int nx = x + dx[k], ny = y + dy[k];
			if (nx < 0 || ny < 0 || nx >= w || ny >= h || seen[ny * 64 + nx] || !BCH(nx, ny)) continue;
			seen[ny * 64 + nx] = 1; q[n++] = ny * 64 + nx;
		}
	}
	#undef BCH
	L->wrapX = x0 == 0 && x1 == w - 1;
	L->ax0 = x0 * 240; L->ax1 = (x1 + 1) * 240; L->ay0 = y0 * 160; L->ay1 = (y1 + 1) * 160;
	return 1;
}

static s32 shakeX, shakeY;        /* the screen shake in this frame's GBA picture, px (every layer is moved by it) */
static int L_nonnative;           /* BGs whose handler shows an effect, not the level: drawn from video memory over the whole view */
static int L_left;                /* those with no handler: only on the GBA screen */
static int find_layers(void) {
	memset(layers, 0, sizeof layers);
	memset(stageBg, 0, sizeof stageBg);
	memset(vramRepeat, 0, sizeof vramRepeat);
	view_stage_mask = 0; L_nonnative = L_left = 0;
	u16 dispcnt = BGREGS[0];
	if ((dispcnt & 7) != 0) return 0;
	areaCur = CUR_AREA & 0x7F;
	if (areaCur > 11) return 0;
	const u8 *d = area_desc(areaCur);
	const u8 *g = (const u8 *)(uintptr_t)*(u32 *)(d + 0x74);
	if (!rom_ptr((u32)(uintptr_t)d) || !rom_ptr((u32)(uintptr_t)g)) return 0;
	areaPxL = *(s32 *)(d + 0x6C) * 240; areaPxT = *(s32 *)(d + 0x70) * 160;
	areaW = g[2]; areaH = g[3];
	int ok0 = 0;
	for (int k = 0; k < 3; k++) {
		const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + k * 0x70);
		u32 td = *(u32 *)(s + 0x20), ch = *(u32 *)(s + 0x24), mp = *(u32 *)(s + 0x28);
		int bg = (*(u32 *)(s + 0x54) >> 4) & 0xF;
		if (bg < 1 || bg > 3 || s[0x0D] != areaCur) continue;
		stageBg[bg] = 1; view_stage_mask |= 1 << bg;
		vramRepeat[bg] = 1;
		/* a layer whose BG is off on the GBA screen (the handler of the layer map
		   cell under the screen's top-left has none) is still drawn where the
		   chunks' own handlers have it (Stage_UpdateLayer): a cave's background
		   shows in the wide view before the GBA screen reaches it */
		/* on: the game has it on and so had this frame's GBA picture (the frame
		   the game turns a BG on, its tiles are loaded after the picture: its
		   registers and tiles are the next frame's) */
		int gbaOn = (dispcnt & (0x100 << bg)) && (R16(0, 0) & (0x100 << bg));
		if (!gbaOn) continue;   /* (what other chunks have there: chunk_look) */
		if (!rom_ptr(td) || !rom_ptr(ch) || !rom_ptr(mp)) continue;
		if (!handler_native(*(u32 *)(s + 4), *(u32 *)s)) {
			L_nonnative |= 1 << bg;
			/* no handler at all: nothing draws the layer; its tilemap holds what another
			   place left there, which only the GBA screen's part is kept clear of */
			if (!*(u32 *)s && !*(u32 *)(s + 4)) L_left |= 1 << bg;
			continue;
		}
		struct Layer L = { 0 };
		L.gbaOn = gbaOn;
		/* the label: BGCNT as the layer's setup writes it (s+0x58 | s+0x5C | 0x6044, sub_08007850) */
		u16 cnt = (u16)(*(u32 *)(s + 0x58) | *(u32 *)(s + 0x5C) | 0x6044);
		/* priority: the game's register once it has the BG on. Before that the
		   area's setup value (cnt) is not what the layer's handler ends up
		   with (m1 cave BG3: setup 1, handler 3), so a layer not on yet goes
		   behind everything (3) */
		L.prio = (dispcnt & (0x100 << bg)) ? BGREGS[2 + bg] & 3 : 3;
		L.idx = k; L.bg = bg;
		L.backdrop = *(s32 *)(s + 0x44) != 0x100 || *(s32 *)(s + 0x48) != 0x100;
		L.scx = *(s32 *)(s + 0x44); L.scy = *(s32 *)(s + 0x48);
		{ const struct LayerFx *u = layer_fx(kUpdateFx, sizeof kUpdateFx / sizeof *kUpdateFx, *(u32 *)s);
		  if (u && u->flags & LF_POSFIX) { L.scx = L.scy = 0; L.backdrop = 1; }
		  if (u && u->flags & LF_LOOPX) { L.loopX = u->px; L.loopW = u->py; } }
		/* the position the GBA picture was drawn with (the registers latched for
		   this picture; the struct may already hold the next frame's) */
		L.x = *(s32 *)(s + 0x14); L.y = *(s32 *)(s + 0x18);
		L.x += wrap_delta(R16(0, 0x10 + bg * 4) & 0x1FF, L.x);
		L.y += wrap_delta(R16(0, 0x12 + bg * 4) & 0x1FF, L.y);
		if (k == 0) {
			static s32 next[2];   /* (the struct ahead of the picture: the shake it had the frame before) */
			int ahead = L.x != *(s32 *)(s + 0x14) || L.y != *(s32 *)(s + 0x18);
			s32 now[2] = { *(s32 *)(s + 0x2C) >> 8, *(s32 *)(s + 0x30) >> 8 };
			shakeX = ahead ? next[0] : now[0]; shakeY = ahead ? next[1] : now[1];
			next[0] = now[0]; next[1] = now[1];
		}
		L.tiles = (const u16 *)(uintptr_t)td;
		L.chunks = (const u16 *)(uintptr_t)ch;
		L.map = (const u8 *)(uintptr_t)mp;
		L.stride = L.map[0]; L.null = L.map[1]; L.w = L.backdrop ? L.map[2] : L.map[0]; L.h = L.map[3];
		if (!L.w || !L.h || L.w > L.stride) continue;
		L.live = k == 0 && !L.backdrop;
		L.art = layer_has_art(L.map);
		if (L.backdrop && !backdrop_painting(&L, L.x + SCREEN_W / 2, L.y + SCREEN_H / 2)) continue;
		L.mtCols = MT_STRIDE; L.mtRows = areaH * 10;
		/* (the game's own stride: an area up to the layout's 64 chunks wide, such as m3's 42) */
		if (L.live && (L.mtCols <= 0 || L.mtCols > 64 * 15 || (long)L.mtCols * L.mtRows > 0x10000)) continue;
		L.charBase = gbaOn ? ((BGREGS[2 + bg] >> 2) & 3) * 0x4000 : ((cnt >> 2) & 3) * 0x4000;   /* (BGCNT 0x6044 | prio | base when the handler turns it on) */
		L.on = 1;
		layers[bg] = L;
		vramRepeat[bg] = 0;
		if (!gbaOn) continue;
		if (k == 0) ok0 = 1;
	}
	return ok0;
}

static const struct Layer *layer0(void) {
	for (int b = 1; b < 4; b++) if (layers[b].on && layers[b].idx == 0) return &layers[b];
	return NULL;
}

/* a layer that never scrolls is a picture of the GBA screen's size (area 7:
   space above, a cloudy sky below). Sideways and below it goes on mirrored (its
   edge pixels continued made stripes of the clouds), above with its last row */
static s32 mirror(s32 v, s32 a, s32 b) { s32 n = b - a, m = (v - a) % (2 * n); if (m < 0) m += 2 * n; return a + (m < n ? m : 2 * n - 1 - m); }

/* the tilemap entry of a layer at a layer pixel (0: nothing there) */
static int native_entry(const struct Layer *L, s32 lx, s32 ly, u16 *out, int *fy) {
	u16 mt;
	if (L->live) {
		if (lx < 0 || ly < 0) return 0;
		int col = lx >> 4, row = ly >> 4;
		if (col >= L->mtCols || row >= L->mtRows) return 0;
		mt = MT[row * L->mtCols + col];
		/* labels: a part of the area the game has not built into its buffer
		   yet (0) is the level data's (the area's own layout) */
		if (!mt && L->w) {
			s32 W = L->w * 240, H = L->h * 160;
			if (lx < W && ly < H) {
				int cid = L->map[4 + (ly / 160) * L->stride + lx / 240];
				if (cid != L->null) mt = L->chunks[cid * 150 + ((ly % 160) >> 4) * 15 + ((lx % 240) >> 4)];
			}
		}
	} else {
		s32 W = L->w * 240, H = L->h * 160;
		if (L->backdrop) {
			/* past the painting's edge: its edge pixels, continued (no stretching) */
			if (L->wrapX) { lx %= W; if (lx < 0) lx += W; }
			else if (lx < L->ax0) lx = L->ax0; else if (lx >= L->ax1) lx = L->ax1 - 1;
			if (ly < L->ay0) ly = L->ay0; else if (ly >= L->ay1) ly = L->ay1 - 1;
		} else if (lx < 0 || ly < 0 || lx >= W || ly >= H) return 0;
		int cid = L->map[4 + (ly / 160) * L->stride + lx / 240];
		if (cid == L->null) return 0;
		mt = L->chunks[cid * 150 + ((ly % 160) >> 4) * 15 + ((lx % 240) >> 4)];
	}
	*fy = ly & 7;
	*out = L->tiles[mt * 4 + ((ly >> 3) & 1) * 2 + ((lx >> 3) & 1)];
	return 1;
}

/* ------------------------------------------------------------ rooms
 *
 * The camera's room: chunks of the current area reachable from the camera's
 * chunk without crossing a level step > 1 or a level-15 chunk (where the
 * camera stops, sub_080066F8 / sub_080066AC). Worked out when the area or
 * variant changes or the camera's chunk leaves the room (a cut).
 */
static u8 room[128][128];
static int chunk_in_area(int cx, int cy);
static void labels_build(void);
static int chunk_backdrops(int cx, int cy);
static u32 roomKey = ~0u;
static int roomX0, roomY0, roomX1 = -1, roomY1 = -1;   /* bounding box, chunks, inclusive */
static s32 extL, extT, extR, extB;                     /* drawn region: room box clipped by camera limits, global px */
static s32 gbaGX, gbaGY;                               /* the GBA screen's top-left, global px */
static int steadyOx, steadyOy;                         /* where it would be in the view without the screen shake (view_offset) */

/* The area's pieces: chunks joined by a level step of at most 1 (where the
   game's camera moves freely). A room is a piece of MERGE_MIN chunks or more
   with the pieces of that size next to it (a corridor and the hall it leads
   to), or a smaller piece alone: a boss's room, a door's room, a shaft, which
   the game's camera only enters and leaves through a door. The room changes
   only when the camera's chunk is in another one; while it does, the room left
   stays drawn until the GBA screen is out of it. */
#define MERGE_MIN 3
static short piece[128][128];
static int pieceSize[4096], nPieces;
static u8 roomOld[128][128];        /* the room being left */
static int roomLeaving;
/* which rooms are drawn (1: room, 2: roomOld). A room coming in or going away
   does so over MIX_FRAMES: the picture with the rooms of mixFrom fades into the new one */
#define MIX_FRAMES 16
static int roomMask = 1, mixFrom, mixLeft;
#define ROOM(x, y) ((x) >= 0 && (y) >= 0 && (x) < 128 && (y) < 128 && ((roomMask & 1 && room[y][x]) || (roomMask & 2 && roomOld[y][x])))
static void pieces_build(void) {
	static int qx[128 * 128], qy[128 * 128];
	memset(piece, 0, sizeof piece);
	nPieces = 0;
	for (int y = 0; y < 128; y++)
		for (int x = 0; x < 128; x++) {
			if (piece[y][x] || chunk_level(x, y, areaCur) == 15 || nPieces >= 4095) continue;
			int id = ++nPieces, n = 0, h = 0;
			piece[y][x] = id; qx[n] = x; qy[n++] = y;
			while (h < n) {
				int cx = qx[h], cy = qy[h++], lv = chunk_level(cx, cy, areaCur);
				static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
				for (int k = 0; k < 4; k++) {
					int nx = cx + dx[k], ny = cy + dy[k];
					if (nx < 0 || ny < 0 || nx >= 128 || ny >= 128 || piece[ny][nx]) continue;
					int l2 = chunk_level(nx, ny, areaCur);
					if (l2 == 15 || l2 > lv + 1 || l2 < lv - 1) continue;
					piece[ny][nx] = id; qx[n] = nx; qy[n++] = ny;
				}
			}
			pieceSize[id] = n;
		}
}
/* an edge chunk with nothing in it: not part of the room. No tile with a pixel on any layer that moves with the
   level; where a backdrop shows (the sky goes on there), no tile at all */
static int chunk_blank(int cx, int cy) {
	int any = 0, p = chunk_pair(cx, cy, areaCur), c = p >= 0 ? cache_get(areaCur, p) : -1;
	const struct GfxCache *g = c >= 0 ? &gcache[c] : NULL;
	int open = chunk_backdrops(cx, cy) & 1;
	for (int b = 1; b < 4; b++) {
		const struct Layer *L = &layers[b];
		if (!L->on || L->backdrop) continue;
		any = 1;
		for (int y = 4; y < 160; y += 8) for (int x = 4; x < 240; x += 8) {
			u16 e; int ty;
			if (!native_entry(L, cx * 240 - areaPxL + x, cy * 160 - areaPxT + y, &e, &ty) || !e) continue;
			if (open) return 0;
			if (!(e & 0x3FF)) continue;
			u32 a = L->charBase + (e & 0x3FF) * 32;
			for (int i = 0; i < 32; i++) if (!g || a + i >= 0x10000 || g->own[a + i] != 1 || g->tv[a + i]) return 0;
		}
	}
	return any;
}
/* one and the same tile all over and no other layer there (the inside of a wall) */
static int chunk_flat(int cx, int cy) {
	const struct Layer *L = layer0();
	u16 e, first = 0; int ty;
	if (!L) return 0;
	for (int y = 4; y < 160; y += 8) for (int x = 4; x < 240; x += 8) {
		s32 lx = cx * 240 - areaPxL + x, ly = cy * 160 - areaPxT + y;
		if (!native_entry(L, lx, ly, &e, &ty)) return 0;
		if (x == 4 && y == 4) first = e;
		if (e != first) return 0;
		for (int b = 1; b < 4; b++)
			if (&layers[b] != L && layers[b].on && !layers[b].backdrop && native_entry(&layers[b], lx, ly, &e, &ty) && e) return 0;
	}
	return 1;
}
/* a flat chunk whose tile has a pattern the area's own set loads: the level maker's placeholder (m16, "XO" around the halls under the corridor) */
static int chunk_placeholder(int cx, int cy) {
	const struct Layer *L = layer0();
	int p = chunk_pair(cx, cy, areaCur), c = p >= 0 ? cache_get(areaCur, p) : -1, ty;
	u16 e;
	if (c < 0 || !chunk_flat(cx, cy) || !native_entry(L, cx * 240 - areaPxL, cy * 160 - areaPxT, &e, &ty)) return 0;
	const struct GfxCache *g = &gcache[c];
	u32 a = L->charBase + (e & 0x3FF) * 32;
	if (a + 32 > 0x10000) return 0;
	int differs = 0;
	for (int i = 0; i < 32; i++) { if (g->own[a + i] != 1) return 0; differs |= g->tv[a + i] != (g->tv[a] & 15) * 0x11; }
	return differs;
}
/* add the room the camera is in at chunk (sx, sy): its piece and the big pieces next to it */
static void room_add(int sx, int sy) {
	static int qx[128 * 128], qy[128 * 128];
	if (sx < 0 || sy < 0 || sx >= 128 || sy >= 128 || !piece[sy][sx] || room[sy][sx] == 1) return;
	int n = 0, h = 0;
	labels_build();
	room[sy][sx] = 1; qx[n] = sx; qy[n++] = sy;
	while (h < n) {
		int x = qx[h], y = qy[h++], p = piece[y][x];
		static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
		for (int k = 0; k < 4; k++) {
			int nx = x + dx[k], ny = y + dy[k];
			if (nx < 0 || ny < 0 || nx >= 128 || ny >= 128 || room[ny][nx] == 1) continue;
			int q = piece[ny][nx];
			if (!q || (q != p && (pieceSize[p] < MERGE_MIN || pieceSize[q] < MERGE_MIN))) continue;
			room[ny][nx] = 1; qx[n] = nx; qy[n++] = ny;
		}
	}
	/* the box, and the level-15 chunks of the area next to the room (the
	   camera never centres there, but they hold the walls / ground the GBA
	   screen shows at the room's edge): drawn, not walked through, not in the box */
	roomX0 = roomY0 = 1 << 30; roomX1 = roomY1 = -1;
	for (int y = 0; y < 128; y++)
		for (int x = 0; x < 128; x++) {
			if (room[y][x] == 2) room[y][x] = 0;
			if (room[y][x] != 1) continue;
			if (x < roomX0) roomX0 = x;
			if (x > roomX1) roomX1 = x;
			if (y < roomY0) roomY0 = y;
			if (y > roomY1) roomY1 = y;
		}
	for (int y = 0; y < 128; y++)
		for (int x = 0; x < 128; x++) {
			if (room[y][x] != 1) continue;
			for (int k = 0; k < 8; k++) {
				static const int ex[8] = { 1, -1, 0, 0, 1, 1, -1, -1 }, ey[8] = { 0, 0, 1, -1, 1, -1, 1, -1 };
				int nx = x + ex[k], ny = y + ey[k];
				if (nx < 0 || ny < 0 || nx >= 128 || ny >= 128 || room[ny][nx]) continue;
				u8 a = CHUNK_AREA[ny * 128 + nx];
				if (a > 0xEF || (a & 15) != areaCur || chunk_level(nx, ny, areaCur) != 15) continue;
				/* (below, a flat one is left to edges_fill: the ground's colour goes on, not a block of another) */
				if (ey[k] == 1 && chunk_flat(nx, ny)) continue;
				if (!chunk_blank(nx, ny) && !chunk_placeholder(nx, ny)) room[ny][nx] = 2;
			}
		}
}

static int room_update(void) {
	static long lastF = -10;
	static s32 lastGX, lastGY;
	u32 key = (u32)areaCur << 8 ^ ((AREA_STATES >> (areaCur * 2)) & 3);
	int camX = CAMERA_X >> 8, camY = CAMERA_Y >> 8;
	/* the camera has jumped but the picture has not yet: the room changes with the picture, as one cut */
	if (abs(camX - gbaGX - SCREEN_W / 2) > 24 || abs(camY - gbaGY - SCREEN_H / 2) > 24) { camX = gbaGX + SCREEN_W / 2; camY = gbaGY + SCREEN_H / 2; }
	int cx = floordiv(camX, 240), cy = floordiv(camY, 160);
	int cut = key != roomKey || frameCount != lastF + 1 || gbaGX - lastGX > 24 || lastGX - gbaGX > 24 || gbaGY - lastGY > 24 || lastGY - gbaGY > 24;
	lastF = frameCount; lastGX = gbaGX; lastGY = gbaGY;
	int changed = 0;
	if (key != roomKey) { pieces_build(); memset(room, 0, sizeof room); roomX1 = roomY1 = -1; }
	if (cut) roomLeaving = mixLeft = 0;
	#define PIECE(x, y) ((x) >= 0 && (y) >= 0 && (x) < 128 && (y) < 128 ? piece[y][x] : 0)
	int in = cx >= 0 && cy >= 0 && cx < 128 && cy < 128 && room[cy][cx] == 1;
	if (key != roomKey || (!in && (PIECE(cx, cy) || roomX1 < 0))) {
		/* from the camera's chunk, else a chunk under the GBA screen */
		int pts[5][2] = { { cx, cy }, { floordiv(gbaGX, 240), floordiv(gbaGY, 160) }, { floordiv(gbaGX + 239, 240), floordiv(gbaGY, 160) },
		                  { floordiv(gbaGX, 240), floordiv(gbaGY + 159, 160) }, { floordiv(gbaGX + 239, 240), floordiv(gbaGY + 159, 160) } };
		int k = 0;
		while (k < 5 && !PIECE(pts[k][0], pts[k][1])) k++;
		if (key != roomKey) nCache = 0;
		if (k < 5) {
			roomLeaving = !cut && roomX1 >= 0;
			if (roomLeaving) { memcpy(roomOld, room, sizeof room); mixFrom = 2; mixLeft = MIX_FRAMES; }
			memset(room, 0, sizeof room); roomX1 = roomY1 = -1;
			room_add(pts[k][0], pts[k][1]);
			changed = 1;
			fprintf(stderr, "room: frame %ld area %d %s camera chunk %d,%d box %d..%d x %d..%d\n", frameCount, areaCur, cut ? "cut" : "door", cx, cy, roomX0, roomX1, roomY0, roomY1);
		}
		roomKey = key;
	}
	if (roomX1 < 0) { extL = gbaGX; extT = gbaGY; extR = gbaGX + SCREEN_W; extB = gbaGY + SCREEN_H; return changed; }
	extL = roomX0 * 240; extT = roomY0 * 160; extR = (roomX1 + 1) * 240; extB = (roomY1 + 1) * 160;
	/* (camera limits, modes 4/5, hold the GBA screen in a part of the room: the view does not follow them) */
	return changed;
}

static inline int in_extent(s32 gx, s32 gy) {
	if (gx < 0 || gy < 0) return 0;
	int cx = gx / 240, cy = gy / 160;
	return ROOM(cx, cy);
}

/* the stage layers a chunk's layer map cell has handlers for (bit k: layer k),
   as Stage_UpdateLayer would set them up with the screen's top-left there */
static int chunk_layers(int gx, int gy, int area) {
	const u8 *d = area_desc(area);
	s32 left = *(s32 *)(d + 0x6C), top = *(s32 *)(d + 0x70);
	const u8 *map = (const u8 *)(uintptr_t)*(u32 *)(d + 0x7C);
	const u8 *hs = (const u8 *)(uintptr_t)*(u32 *)(d + 0x78);
	const u8 *g = (const u8 *)(uintptr_t)*(u32 *)(d + 0x74);
	if (!map || !rom_ptr((u32)(uintptr_t)hs)) return 7;
	int col = gx - left, row = gy - top;
	if (col < 0 || row < 0 || col >= g[2] || row >= g[3]) return 7;
	u16 cell = ((const u16 *)(map + 8))[(row << *(const u16 *)map) + col];
	int m = 0;
	for (int k = 0; k < 3; k++) {
		const u32 *h = (const u32 *)(hs + 12 * ((cell >> ((2 - k) * 4)) & 15));
		if ((h[0] || h[1]) && handler_native(h[1], h[0])) m |= 1 << k;
	}
	return m;
}
/* a chunk's layer map cell without its level: a handler number per layer */
static int chunk_cell(int gx, int gy, int area) {
	const u8 *d = area_desc(area);
	s32 left = *(s32 *)(d + 0x6C), top = *(s32 *)(d + 0x70);
	const u8 *map = (const u8 *)(uintptr_t)*(u32 *)(d + 0x7C);
	if (!map || chunk_sets(gx, gy, area) < 0) return 0;
	return ((const u16 *)(map + 8))[((gy - top) << *(const u16 *)map) + gx - left] & 0xFFF;
}

/* ------------------------------------------------------------ labels
 *
 * Every chunk of the area is labelled once (per area and progress flags)
 * with the background it belongs to: the stage layers its layer map cell
 * has handlers for and its graphics set pair, both from the level data.
 * A chunk with no layers or no pair of its own (an edge or door chunk)
 * takes its nearest labelled neighbour's in the same row/column; one with
 * none is flagged empty. The layers' BG, priority, char base and scroll
 * rule come from the layer setup (find_layers). The renderer draws a
 * chunk's labelled background outside the GBA screen whatever video memory
 * holds or the game has on. Written to MMZ_LABELS_TSV (names/ids only).
 */
#define PROGRESS ((const u8 *)0x02022AD0)
struct Label { u8 layers; int pair; u8 how; u16 cell; };   /* how: 0 own, 1 neighbour, 2 empty */
static struct Label labels[128][128];
static u32 labelKey = ~0u;
static int chunk_in_area(int cx, int cy) { u8 a = CHUNK_AREA[cy * 128 + cx]; return a <= 0xEF && (a & 15) == areaCur && chunk_sets(cx, cy, areaCur) >= 0; }
static u32 progress_key(void) {
	u32 h = 2166136261u;
	for (int i = 0; i < 0x1C; i++) h = (h ^ PROGRESS[i]) * 16777619u;
	h = (h ^ AREA_STATES) * 16777619u;   /* (every area's: a chunk's set can be the next area's, chunk_pair) */
	h = (h ^ (u32)(uintptr_t)area_desc(areaCur)) * 16777619u;   /* (the mission: area numbers repeat across missions) */   /* the area's state (above/below ground etc.: which area descriptor) */
	return h;
}
static void labels_build(void) {
	u32 key = (u32)(CUR_AREA & 0xFF) << 24 ^ progress_key();
	if (key == labelKey) return;
	if (labelKey != ~0u && (labelKey >> 24) == (key >> 24))
		fprintf(stderr, "labels: frame %ld area %d progress/area-state flags changed (%08X -> %08X): relabelled\n", frameCount, areaCur, labelKey, key);
	labelKey = key;
	for (int cy = 0; cy < 128; cy++)
		for (int cx = 0; cx < 128; cx++) {
			struct Label *L = &labels[cy][cx];
			int inArea = chunk_in_area(cx, cy);
			L->layers = inArea ? chunk_layers(cx, cy, areaCur) & 7 : 0;
			L->pair = inArea ? chunk_pair(cx, cy, areaCur) : -1;
			if (L->layers == 7 && !inArea) L->layers = 0;
			L->how = 0;
			L->cell = inArea ? chunk_cell(cx, cy, areaCur) : 0;
		}
	static struct Label tmp[128][128];
	memcpy(tmp, labels, sizeof tmp);
	int nOwn = 0, nNb = 0, nEmpty = 0;
	for (int cy = 0; cy < 128; cy++)
		for (int cx = 0; cx < 128; cx++) {
			struct Label *L = &labels[cy][cx];
			if (!chunk_in_area(cx, cy)) continue;
			/* a level-15 chunk (the camera never stands there: a room's edge) has
			   no handler cell of its own that the game uses; it is shown with the
			   camera in the chunk next to it */
			int edge = chunk_level(cx, cy, areaCur) == 15;
			if (L->layers && L->pair >= 0 && !edge) { nOwn++; continue; }
			static const int d[4][2] = { { 0, -1 }, { 0, 1 }, { -1, 0 }, { 1, 0 } };
			int got = 0;
			for (int r = 1; r < 4 && !got; r++)
				for (int k = 0; k < 4 && !got; k++) {
					int nx = cx + d[k][0] * r, ny = cy + d[k][1] * r;
					if (nx < 0 || ny < 0 || nx >= 128 || ny >= 128) continue;
					const struct Label *n = &tmp[ny][nx];
					if (n->layers && n->pair >= 0 && chunk_level(nx, ny, areaCur) != 15) {
						L->layers = n->layers; L->cell = n->cell;
						if (L->pair < 0) L->pair = n->pair;
						L->how = 1; got = 1;
					}
				}
			if (got) nNb++; else { L->how = 2; nEmpty++; }
		}
	fprintf(stderr, "labels: frame %ld area %d key %08X own %d neighbour %d empty %d\n", frameCount, areaCur, key, nOwn, nNb, nEmpty);
	const char *path = getenv("MMZ_LABELS_TSV");
	if (path) {
		FILE *f = fopen(path, "a");
		if (f) {
			for (int cy = 0; cy < 128; cy++)
				for (int cx = 0; cx < 128; cx++) {
					if (!chunk_in_area(cx, cy)) continue;
					const struct Label *L = &labels[cy][cx];
					static const char *how[3] = { "own", "neighbour", "empty" };
					fprintf(f, "%d\t%08X:%06X\t%d\t%d\t%d\t", areaCur, (u32)(uintptr_t)area_desc(areaCur), key & 0xFFFFFF, cx, cy, L->layers);
					fprintf(f, L->pair >= 0 ? "%X%X\t" : "-\t", L->pair >> 4 & 15, L->pair & 15);
					fprintf(f, "%s", how[L->how]);
					for (int b = 1; b < 4; b++)
						if (layers[b].on) fprintf(f, "\tL%d:bg%d:p%d:c%X:s%d", layers[b].idx, b, layers[b].prio, (unsigned)layers[b].charBase >> 14, layers[b].backdrop);
					fputc('\n', f);
				}
			fclose(f);
		}
	}
}

static const u32 *cell_handler(int cell, int k);
/* the backdrops a chunk's handlers show: 1 one behind the level, 2 one in front of it (m2's forest) */
static int chunk_backdrops(int cx, int cy) {
	const u8 *d = area_desc(areaCur);
	int prio0 = 0, r = 0;
	for (int k = 0; k < 3; k++) {
		const u32 *h = cell_handler(labels[cy][cx].cell, k);
		const struct LayerFx *u = layer_fx(kUpdateFx, sizeof kUpdateFx / sizeof *kUpdateFx, h[0]);
		int prio = u && u->prio >= 0 ? u->prio : *(const u32 *)(d + 0x24 + k * 4) & 3;
		s32 sx = u && u->flags & (LF_SCALE | LF_SCALEX) ? u->sx : *(const s32 *)(d + 0x3C + k * 8);
		if (k == 0) prio0 = prio;
		else if ((h[0] || h[1]) && handler_native(h[1], h[0]) && !(u && u->flags & LF_FLAGOFF) && (sx != 0x100 || (u && u->flags & LF_POSFIX))) r |= prio < prio0 ? 2 : 1;
	}
	return r;
}

/* ------------------------------------------------------- chunk looks
 *
 * How a chunk is drawn: its layers as its own handlers set them up (scroll,
 * priority, blending), its graphics set pair and its colours with its palette
 * animations. The GBA only has the look of the chunk under the screen's
 * top-left; the view draws each chunk with its own, so nothing changes when
 * the GBA screen gets there. Where a chunk's handler is the one running, the
 * layer is the game's (its effects, its position); elsewhere it is worked out
 * from layerfx.h. One look per different cell + pair, made every frame.
 */
struct Look {
	int key, src;              /* src: 0 the loaded pair (video memory), 1 + n cache n */
	struct Layer lay[4];       /* by BG */
	u8 fxOn[4];                /* its handler runs: the line effects are its */
	int blend, top128;         /* its own blending: bldcnt, bldalpha (top128: in the chunk's top 128 lines only) */
	u16 bldcnt, bldalpha;
	u16 noBlend;               /* BG bits the running handler blends but this chunk's does not */
	u16 colr[256];
};
#define MAX_LOOKS 48
static struct Look looks[MAX_LOOKS], gbaLook;
static struct Look artLooks[sizeof kLayerArt / sizeof *kLayerArt];   /* by kLayerArt entry: its pair's tiles and colours */
static int nLooks;
static signed char chunkLook[128][128];   /* the look, or -1: not drawn */
int view_inner_gba = 0;   /* (testing) MMZ_INNER=gba: the GBA screen's part as the GBA shows it, not each chunk's own look */

#define PAL_ANIMS 0x02004DA0u    /* the running palette animations (struct PalAnims) */
#define PAL_ANIM_TABLE 0x087F0000u
#define PAL_BRIGHT ((const u8 *)0x03001BA0)   /* gPaletteBuffer.brightness: 32 is normal */

static u8 brightShown[3] = { 32, 32, 32 };    /* the brightness of this frame's picture (the buffer already has the next one's) */

/* a colour of the palette buffer as UploadPalettes shows it (fades) */
static u16 bright(u16 c) {
	const u8 *b = brightShown;
	if (b[0] == 32 && b[1] == 32) return c;
	int v[3] = { c & 31, c >> 5 & 31, c >> 10 & 31 };
	for (int i = 0; i < 3; i++) {
		int l = b[0] == b[1] ? b[0] : b[i];
		v[i] = l <= 32 ? v[i] * l >> 5 : (v[i] * (64 - l) >> 5) + l - 33;
		if (v[i] > 31) v[i] = 31;
	}
	return v[0] | v[1] << 5 | v[2] << 10;
}
/* palette animation id now: the game's frame of it if it runs, else the one
   it would be on had it always run */
static int pal_anim_frame(int id, int *running) {
	const u8 *pa = (const u8 *)(uintptr_t)PAL_ANIMS;
	u32 e = PAL_ANIM_TABLE + id * 8, data = e + *(const s32 *)(uintptr_t)e, fr = e + 12 + *(const s32 *)(uintptr_t)(e + 4);
	const u8 *f = (const u8 *)(uintptr_t)fr;
	int slot = pa[4 + 16 * 16 + id] & 15;
	*running = 0;
	if ((*(const u16 *)pa >> slot & 1) && *(const u32 *)(pa + 4 + slot * 16) == data) {
		*running = 1;
		return f[*(const s8 *)(pa + 4 + slot * 16 + 13) * 4];
	}
	int total = 0, loop = 0, n = 0, end = -1;
	for (; n < 128; n++) {
		int d = (s8)f[n * 4 + 1];
		if (d < 0) { end = d; loop = d == -2 ? f[n * 4] : n - 1; break; }
		total += d;
	}
	if (n < 1) return 0;
	if (end == -1 || total <= 0) return f[(n - 1) * 4];
	int pre = 0;
	for (int i = 0; i < loop && i < n; i++) pre += (s8)f[i * 4 + 1];
	int t = (int)(frameCount % 100000), len = total - pre;
	if (t >= pre && len > 0) t = pre + (t - pre) % len;
	for (int i = 0; i < n; i++) { t -= (s8)f[i * 4 + 1]; if (t < 0) return f[i * 4]; }
	return f[(n - 1) * 4];
}
static void look_pal(struct Look *k, u32 handler, s32 areaX) {
	handler &= ~1u;
	for (unsigned i = 0; i < sizeof kLayerPal / sizeof *kLayerPal; i++) {
		const struct LayerPal *p = &kLayerPal[i];
		if (p->addr != handler) continue;
		if (p->fm && ((PROGRESS[p->fb] & p->fm) == p->fm) == p->inv) continue;
		for (int j = 0; j < p->n; j++) {
			int id = p->ids[j], run;
			if (p->cam && areaX < p->x0) continue;
			if (p->per) { int st = (areaX - p->x0) / p->per; id += st < 0 ? 0 : st > 7 ? 7 : st; }
			int fr = pal_anim_frame(id, &run);
			if (run && k->src == 0) continue;   /* (it is in palette memory) */
			u32 e = PAL_ANIM_TABLE + id * 8;
			const u8 *d = (const u8 *)(uintptr_t)(e + *(const s32 *)(uintptr_t)e);
			int first = d[1], n = d[2] - first + 1, to = p->bank ? p->bank * 16 + (first & 15) : first;
			const u16 *c = (const u16 *)(d + 4) + fr * n;
			for (int m = 0; m < n; m++) if (to + m < 256) k->colr[to + m] = bright(c[m]);
		}
	}
}
/* how far a layer of speed sc is moved for a view centred d off the GBA screen's
   centre, at p: rounded once, as if the game's camera were there (rounding the
   game's part and the view's apart, a backdrop shook by a pixel while the view
   stood still and the game's camera moved, as in a jump) */
static s32 layer_shift(s32 p, s32 d, s32 sc) { return ((p + d) * sc >> 8) - (p * sc >> 8) - d; }
/* layer k of a chunk as handler pair h (update, draw) sets it up; (chX, chY): the chunk, area pixels */
static void look_layer(struct Look *K, int k, const u32 *h, s32 areaX, s32 areaY, s32 dx, s32 dy, s32 chX, s32 chY) {
	const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + k * 0x70), *d = area_desc(areaCur);
	int bg = (*(u32 *)(s + 0x54) >> 4) & 0xF;
	if (bg < 1 || bg > 3 || s[0x0D] != areaCur) return;
	if ((!h[0] && !h[1]) || !handler_native(h[1], h[0])) return;
	const struct LayerFx *u = layer_fx(kUpdateFx, sizeof kUpdateFx / sizeof *kUpdateFx, h[0]);
	const struct LayerFx *w = layer_fx(kDrawFx, sizeof kDrawFx / sizeof *kDrawFx, h[1]);
	if (u && (u->flags & LF_FLAGOFF) && !(PROGRESS[u->fb] & u->fm)) return;
	const struct LayerFx *bl = u && u->flags & LF_BLEND ? u : w && w->flags & LF_BLEND ? w : NULL;
	if (bl) K->top128 = (bl->flags & LF_TOP128) != 0;
	if (*(u32 *)s == h[0] && *(u32 *)(s + 4) == h[1] && layers[bg].on) {   /* running */
		K->lay[bg] = layers[bg];
		K->fxOn[bg] = 1;
		if (bl) { K->blend = 1; K->bldcnt = R16(80, 0x50); K->bldalpha = R16(80, 0x52); }
		return;
	}
	u32 td = *(u32 *)(s + 0x20), ch = *(u32 *)(s + 0x24), mp = *(u32 *)(s + 0x28);
	if (!rom_ptr(td) || !rom_ptr(ch) || !rom_ptr(mp)) return;
	struct Layer L = { 0 };
	L.idx = k; L.bg = bg;
	L.prio = u && u->prio >= 0 ? u->prio : *(const u32 *)(d + 0x24 + k * 4) & 3;
	s32 sx = *(const s32 *)(d + 0x3C + k * 8), sy = *(const s32 *)(d + 0x40 + k * 8);
	s32 ofx = *(const s32 *)(d + 0x54 + k * 8), ofy = *(const s32 *)(d + 0x58 + k * 8);
	s32 px = areaX, py = areaY;
	if (u) {
		if (u->flags & LF_SCALE) { sx = u->sx; sy = u->sy; ofx = u->ox; ofy = u->oy; }
		if (u->flags & LF_SCALEX) sx = u->sx;
		if (u->flags & LF_OX) ofx = u->ox;
		if (u->flags & LF_OY) ofy = u->oy;
		if (u->flags & LF_POSADD) { px += u->px; py += u->py; }
		if (u->flags & LF_POSFIX) { px = u->px; py = u->py; }
		if (u->live) py += u->liveSh < 0 ? -*(s32 *)(uintptr_t)u->live : *(s32 *)(uintptr_t)u->live >> u->liveSh;
	}
	L.x = (px * sx >> 8) + ofx + shakeX; L.y = (py * sy >> 8) + ofy + shakeY;
	if (u && u->flags & LF_POSFIX) sx = sy = 0;
	if (u && u->flags & LF_LOOPX) { L.loopX = u->px; L.loopW = u->py; }
	L.scx = sx; L.scy = sy;
	L.backdrop = sx != 0x100 || sy != 0x100;
	L.tiles = (const u16 *)(uintptr_t)td; L.chunks = (const u16 *)(uintptr_t)ch; L.map = (const u8 *)(uintptr_t)mp;
	L.stride = L.map[0]; L.null = L.map[1]; L.w = L.backdrop ? L.map[2] : L.map[0]; L.h = L.map[3];
	if (!L.w || !L.h || L.w > L.stride) return;
	/* the same backdrop at the same speed as the game's now: goes on where the game has it. (The
	   desert's dunes are a frame late behind its whirlwinds: a cut in them while the camera rose or fell) */
	const struct Layer *R = &layers[bg];
	if (L.backdrop && R->on && R->map == L.map && R->scx == sx && R->scy == sy && R->x == L.x && abs(R->y - L.y) <= 8) L.y = R->y;
	L.live = k == 0 && !L.backdrop;
	L.art = layer_has_art(L.map);
	L.mtCols = MT_STRIDE; L.mtRows = areaH * 10;
	if (L.live && (L.mtCols <= 0 || L.mtCols > 64 * 15 || (long)L.mtCols * L.mtRows > 0x10000)) return;
	/* the painting behind this chunk, not the one behind the GBA screen: a cave's
	   far below a corridor's was the corridor's last tile, repeated */
	if (L.backdrop && !backdrop_painting(&L, L.x + SCREEN_W / 2 + ((chX - areaX) * sx >> 8), L.y + SCREEN_H / 2 + ((chY - areaY) * sy >> 8))) return;
	L.charBase = 0x4000;   /* (every handler's BGCNT has it) */
	L.pdx = layer_shift(px, dx, sx);
	L.pdy = layer_shift(py, dy, sy);
	L.on = 1;
	K->lay[bg] = L;
	if (bl) {
		K->blend = 1; K->bldcnt = bl->bldcnt; K->bldalpha = bl->bldalpha;
		if ((bl->flags & LF_FADE) && (PROGRESS[bl->fb] & bl->fm)) K->bldalpha = 0x1000;
	}
}
static const u32 *cell_handler(int cell, int k) {
	const u8 *hs = (const u8 *)(uintptr_t)*(u32 *)(area_desc(areaCur) + 0x78);
	static const u32 none[3];
	return rom_ptr((u32)(uintptr_t)hs) ? (const u32 *)(hs + 12 * ((cell >> ((2 - k) * 4)) & 15)) : none;
}
/* each visible chunk's look; (dx, dy): the view's centre off the GBA screen's (both without the shake) */
static void chunk_looks(s32 vl, s32 vt, int w, int h, s32 dx, s32 dy) {
	/* the loaded pair (0x02005430) names the new sets the frame the game
	   loads them, after this frame's GBA picture was drawn: video memory is
	   half old, half new. That frame is drawn from a copy of the frame
	   before's video memory and palettes, with the pair it had (else one
	   frame of the whole view shows the wrong tiles: m1's corridor) */
	static u8 snapV[0x10000], snapP[0x200];
	static u32 lastSets = ~0u;
	static long lastF = -10;   /* the frame the copy is of */
	{ static int init; if (!init) { init = 1; const char *e = getenv("MMZ_INNER"); if (e) view_inner_gba = !strcmp(e, "gba"); } }
	u32 sets = (u32)GFX_SET_A << 16 | GFX_SET_B;
	int loading = frameCount == lastF + 1 && sets != lastSets;   /* (an older copy, from before a menu or another stage, is not the frame before) */
	lastF = frameCount;
	u16 setA = loading ? lastSets >> 16 : GFX_SET_A, setB = loading ? lastSets & 0xFFFF : GFX_SET_B;
	bgv = loading ? snapV : (const u8 *)0x06000000;
	bgp = loading ? snapP : (const u8 *)0x05000000;
	if (!loading) { memcpy(snapV, vram, sizeof snapV); memcpy(snapP, pal, sizeof snapP); }
	lastSets = sets;
	labels_build();
	nLooks = 0;
	s32 ax = gbaGX - shakeX - areaPxL, ay = gbaGY - shakeY - areaPxT;
	memset(&gbaLook, 0, sizeof gbaLook);
	memcpy(gbaLook.lay, layers, sizeof layers);
	for (int b = 0; b < 4; b++) gbaLook.fxOn[b] = 1;
	for (int i = 0; i < 256; i++) gbaLook.colr[i] = BGPAL16(i) & 0x7FFF;
	for (unsigned i = 0; i < sizeof kLayerArt / sizeof *kLayerArt; i++) {
		int p = kLayerArt[i].pair, c = -1;
		for (int k = 0; k < 3; k++) if (*(u32 *)(uintptr_t)(STAGE_LAYERS + k * 0x70 + 0x28) == kLayerArt[i].map && p >= 0) c = cache_get(areaCur, areaCur << 12 | areaCur << 8 | p);
		artLooks[i].src = 1 + c;
		if (c >= 0) for (int j = 0; j < 256; j++) artLooks[i].colr[j] = gcache[c].palOwn[j] ? bright(gcache[c].tp[j]) : BGPAL16(j) & 0x7FFF;
	}
	u16 runBlend = 0;   /* the BGs the running handlers blend */
	for (int k = 0; k < 3; k++) {
		const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + k * 0x70);
		const struct LayerFx *u = layer_fx(kUpdateFx, sizeof kUpdateFx / sizeof *kUpdateFx, *(u32 *)s);
		const struct LayerFx *d = layer_fx(kDrawFx, sizeof kDrawFx / sizeof *kDrawFx, *(u32 *)(s + 4));
		if ((u && u->flags & LF_BLEND) || (d && d->flags & LF_BLEND)) runBlend |= *(u32 *)(s + 0x54) & 0xE;
	}
	for (int cy = floordiv(vt, 160); cy <= floordiv(vt + h - 1, 160); cy++)
		for (int cx = floordiv(vl, 240); cx <= floordiv(vl + w - 1, 240); cx++) {
			if (cx < 0 || cy < 0 || cx >= 128 || cy >= 128) continue;
			chunkLook[cy][cx] = -1;
			if (!ROOM(cx, cy)) continue;
			const struct Label *l = &labels[cy][cx];
			if (l->pair < 0 || l->how == 2) continue;
			int key = l->cell << 16 | l->pair, n = 0;
			while (n < nLooks && looks[n].key != key) n++;
			if (n == nLooks) {
				if (nLooks == MAX_LOOKS) continue;
				struct Look *K = &looks[n];
				memset(K, 0, sizeof *K);
				K->key = key;
				if (setA == ((l->pair >> 12) << 8 | (l->pair >> 4 & 15)) && setB == ((l->pair >> 8 & 15) << 8 | (l->pair & 15))) {
					K->src = 0;
					for (int i = 0; i < 256; i++) K->colr[i] = BGPAL16(i) & 0x7FFF;
				} else {
					int c = cache_get(areaCur, l->pair);
					if (c < 0) continue;
					K->src = 1 + c;
					for (int i = 0; i < 256; i++) K->colr[i] = gcache[c].palOwn[i] ? bright(gcache[c].tp[i]) : BGPAL16(i) & 0x7FFF;
				}
				for (int k = 0; k < 3; k++) {
					const u32 *hd = cell_handler(l->cell, k);
					look_layer(K, k, hd, ax, ay, dx, dy, cx * 240 - areaPxL, cy * 160 - areaPxT);
					look_pal(K, hd[0], ax); look_pal(K, hd[1], ax);
				}
				if (!K->blend) K->noBlend = runBlend;
				nLooks++;
			}
			chunkLook[cy][cx] = n;
		}
}
static inline const struct Look *look_at(int cx, int cy) {
	int n = cx >= 0 && cy >= 0 && cx < 128 && cy < 128 ? chunkLook[cy][cx] : -1;
	return n < 0 ? NULL : &looks[n];
}
/* -------------------------------------------------------------------- HUD
 *
 * The HUD layer (BG0) is split into its separate elements (tiles that touch
 * each other), and each is moved towards the view's edges by where it is on
 * the GBA screen: in the left (right) half to the left (right) edge, in the
 * top (bottom) half to the top (bottom) edge. Elements across the middle,
 * such as text boxes (which go with portrait sprites), stay where they are.
 */
int view_hud_edges = 1;
static u16 *hudBuf;
static inline u16 tile_pixel(u16 e, u32 charBase, int fx, int fy);              /* BG0 in view coordinates, view_w x view_h */

static int tile_empty(u16 e, u32 charBase) {
	u32 a = charBase + (e & 0x3FF) * 32;
	if (a + 32 > 0x10000) return 1;
	for (int i = 0; i < 32; i++)
		if (vram[a + i]) return 0;
	return 1;
}

static void draw_hud(int w, int h, int ox, int oy) {
	hudBuf = realloc(hudBuf, (size_t)w * h * 2);
	for (size_t i = 0; i < (size_t)w * h; i++) hudBuf[i] = TRANSPARENT;
	u16 cnt = R16(0, 0x08);
	u32 charBase = ((cnt >> 2) & 3) * 0x4000;
	int hofs = R16(0, 0x10) & 0x1FF, vofs = R16(0, 0x12) & 0x1FF;
	/* the visible tiles (31x21 with the scroll's fraction) */
	enum { TW = 31, TH = 21 };
	u16 ent[TH][TW];
	signed char comp[TH][TW];
	int fx = hofs & 7, fy = vofs & 7;
	for (int ty = 0; ty < TH; ty++)
		for (int tx = 0; tx < TW; tx++) {
			ent[ty][tx] = vram_entry(0, 0, (hofs & ~7) + tx * 8, (vofs & ~7) + ty * 8);
			comp[ty][tx] = tile_empty(ent[ty][tx], charBase) ? -1 : 0;
		}
	/* elements: 4-connected groups of tiles, with their bounds */
	int bl[64], br[64], bt[64], bb[64], n = 0;
	static int stackX[TW * TH], stackY[TW * TH];
	for (int ty = 0; ty < TH; ty++)
		for (int tx = 0; tx < TW; tx++) {
			if (comp[ty][tx] != 0 || n == 63) continue;
			int id = ++n, sp = 0, x0 = tx, x1 = tx, y0 = ty, y1 = ty;
			comp[ty][tx] = id;
			stackX[sp] = tx; stackY[sp++] = ty;
			while (sp) {
				int x = stackX[--sp], y = stackY[sp];
				if (x < x0) x0 = x;
				if (x > x1) x1 = x;
				if (y < y0) y0 = y;
				if (y > y1) y1 = y;
				static const int nx[4] = { 1, -1, 0, 0 }, ny[4] = { 0, 0, 1, -1 };
				for (int k = 0; k < 4; k++) {
					int ax = x + nx[k], ay = y + ny[k];
					if (ax < 0 || ay < 0 || ax >= TW || ay >= TH || comp[ay][ax] != 0) continue;
					comp[ay][ax] = id;
					stackX[sp] = ax; stackY[sp++] = ay;
				}
			}
			bl[id] = x0 * 8 - fx; br[id] = (x1 + 1) * 8 - fx; bt[id] = y0 * 8 - fy; bb[id] = (y1 + 1) * 8 - fy;
		}
	/* boxes that keep what is in them in place: wide elements (text boxes)
	   and the windows (dialogs) */
	int boxL[66], boxR[66], boxT[66], boxB[66], boxOnly[66] = { 0 }, nb = 0;
	for (int id = 1; id <= n; id++)
		if (br[id] - bl[id] >= SCREEN_W / 2) { boxL[nb] = bl[id]; boxR[nb] = br[id]; boxT[nb] = bt[id]; boxB[nb++] = bb[id]; }
	u16 dispcnt = R16(80, 0);
	for (int k = 0; k < 2; k++)
		if (dispcnt & (0x2000 << k)) {
			u16 wh = R16(80, 0x40 + k * 2), wv = R16(80, 0x44 + k * 2);
			boxL[nb] = wh >> 8; boxR[nb] = wh & 0xFF; boxT[nb] = wv >> 8; boxB[nb] = wv & 0xFF;
			/* a text box (narrow while it opens and closes), not most of the
			   screen (the game also puts windows over the whole field) */
			int bw = boxR[nb] - boxL[nb], bh = boxB[nb] - boxT[nb];
			/* BG0 shows in this window and not outside: a dialog or a menu */
			boxOnly[nb] = (R16(80, 0x48) >> (k * 8) & 1) && !(R16(80, 0x4A) & 1);
			if (bw > 0 && bh > 0 && bw * bh < SCREEN_W * SCREEN_H * 3 / 4) nb++;
		}
	int dx[64], dy[64];
	for (int id = 1; id <= n; id++) {
		int sx = 0, sy = 0, held = 0, inBox = 0;
		for (int k = 0; k < nb; k++)
			if (bl[id] < boxR[k] && br[id] > boxL[k] && bt[id] < boxB[k] && bb[id] > boxT[k]) { held = 1; inBox |= boxOnly[k]; }
		/* narrow elements in the upper part (the life gauge and its icons)
		   always go to the edges: windows some stages use for effects would
		   hold them (lower down it is a text box opening). Not in a dialog
		   or a menu: there it is the cursor, an arrow, a short word */
		if (!inBox && br[id] - bl[id] < 24 && (bt[id] + bb[id]) / 2 < 110) held = 0;
		/* nor words in the middle of the screen (GAME OVER, letter by letter) */
		if (bl[id] >= 40 && br[id] <= SCREEN_W - 40 && bt[id] >= 40 && bb[id] <= SCREEN_H - 40) held = 1;
		if (view_hud_edges && !held) {
			/* by the element's centre (the life gauge is tall) */
			int mx = (bl[id] + br[id]) / 2, my = (bt[id] + bb[id]) / 2;
			int wide = br[id] - bl[id] >= SCREEN_W / 2;   /* across the screen: stays left-right */
			if (!wide && mx < SCREEN_W / 2) sx = -ox;
			else if (!wide) sx = w - SCREEN_W - ox;
			if (my < SCREEN_H / 2) sy = -oy;
			else sy = h - SCREEN_H - oy;
		}
		dx[id] = sx;
		dy[id] = sy;
	}
	/* draw the tiles, inside the GBA screen's area, moved */
	for (int ty = 0; ty < TH; ty++)
		for (int tx = 0; tx < TW; tx++) {
			int id = comp[ty][tx];
			if (id <= 0) continue;
			for (int y = 0; y < 8; y++) {
				int gy = ty * 8 - fy + y;
				if (gy < 0 || gy >= SCREEN_H) continue;
				int vy = gy + oy + dy[id];
				if (vy < 0 || vy >= h) continue;
				for (int x = 0; x < 8; x++) {
					int gx = tx * 8 - fx + x;
					if (gx < 0 || gx >= SCREEN_W) continue;
					int vx = gx + ox + dx[id];
					if (vx < 0 || vx >= w) continue;
					hudBuf[(size_t)vy * w + vx] = tile_pixel(ent[ty][tx], charBase, x, y);
				}
			}
		}
}

/* 1 if the HUD (BG0) has a pixel at this GBA screen position */
static int hud_pixel(int x, int y) {
	if (!(R16(y, 0) & 0x100)) return 0;
	u16 cnt = R16(y, 0x08);
	int px = x + (R16(y, 0x10) & 0x1FF), py = y + (R16(y, 0x12) & 0x1FF);
	return !(tile_pixel(vram_entry(0, y, px, py), ((cnt >> 2) & 3) * 0x4000, px & 7, py & 7) & TRANSPARENT);
}


/* ---------------------------------------------------------------- drawing */

static void render_row(int vy);
/* row buffers: one set per drawing thread */
static __thread u16 *bgRow[4];
static __thread u16 *objColor;
static __thread u8 *objPrio, *objSemi, *objWin;
static __thread int rowCap;

static void ensure_buffers(int w) {
	if (w <= rowCap) return;
	for (int i = 0; i < 4; i++) bgRow[i] = realloc(bgRow[i], w * 2);
	objColor = realloc(objColor, w * 2);
	objPrio = realloc(objPrio, w);
	objSemi = realloc(objSemi, w);
	objWin = realloc(objWin, w);
	rowCap = w;
}

static inline u16 tile_pixel(u16 e, u32 charBase, int fx, int fy) {
	if (e & 0x400) fx = 7 - fx;
	if (e & 0x800) fy = 7 - fy;
	u32 a = charBase + (e & 0x3FF) * 32 + fy * 4 + (fx >> 1);
	if (a >= 0x10000) return TRANSPARENT;
	u8 idx = (bgv[a] >> ((fx & 1) * 4)) & 15;
	return idx ? BGPAL16((e >> 12) * 16 + idx) & 0x7FFF : TRANSPARENT;
}

/* a pixel in a look's graphics */
static inline u16 look_pixel(const struct Look *K, u16 e, u32 charBase, int fx, int fy) {
	if (e & 0x400) fx = 7 - fx;
	if (e & 0x800) fy = 7 - fy;
	u32 a = charBase + (e & 0x3FF) * 32 + fy * 4 + (fx >> 1);
	if (a >= 0x10000) return TRANSPARENT;
	const struct GfxCache *c = K->src > 0 ? &gcache[K->src - 1] : NULL;
	u8 idx = ((c && c->own[a] ? c->tv[a] : bgv[a]) >> ((fx & 1) * 4)) & 15;
	return idx ? K->colr[(e >> 12) * 16 + idx] & 0x7FFF : TRANSPARENT;
}

/* the look of a view pixel: the GBA's on the GBA screen, the chunk's elsewhere */
static inline const struct Look *view_look(int cx, int cy, int onGba) {
	const struct Look *K = look_at(cx, cy);
	return onGba && view_inner_gba && K ? &gbaLook : K;
}

/* a stage layer's view row: each pixel where its chunk's look puts it */
static void draw_native_row(int bg, int vy, int ox, int oy, u16 *out, int w) {
	int l = vy - oy;
	int hh = 0, vv = 0;
	if (fx[bg].kind) fx_regs(&fx[bg], l, &hh, &vv);
	int cy = floordiv(gbaGY + l, 160);
	int inGbaRow = l >= 0 && l < SCREEN_H;
	for (int vx = 0; vx < w;) {
		s32 gx = gbaGX + (vx - ox);
		int cx = floordiv(gx, 240);
		int end = vx + (cx + 1) * 240 - gx;   /* the chunk's end, cut at the GBA screen's edges */
		if (inGbaRow && vx < ox && end > ox) end = ox;
		if (inGbaRow && vx < ox + SCREEN_W && end > ox + SCREEN_W) end = ox + SCREEN_W;
		if (end > w) end = w;
		const struct Look *K = view_look(cx, cy, inGbaRow && vx >= ox && vx < ox + SCREEN_W);
		const struct Layer *L = K ? &K->lay[bg] : NULL;
		if (!L || !L->on) { while (vx < end) out[vx++] = TRANSPARENT; continue; }
		s32 lx0 = L->x - ox + L->pdx, ly = L->y + l + L->pdy;
		if (fx[bg].kind && K->fxOn[bg]) { ly += wrap_delta(vv & 0x1FF, L->y); lx0 += wrap_delta(hh & 0x1FF, L->x); }
		int still = L->backdrop && !L->scx && !L->scy;
		if (still && ly >= L->ay1) ly = mirror(ly, L->ay0, L->ay1);
		while (vx < end) {
			s32 lx = still ? mirror(lx0 + vx, L->ax0, L->ax1) : lx0 + vx;
			int run = still ? 1 : 8 - (lx & 7), fxp = lx & 7;
			if (run > end - vx) run = end - vx;
			if (L->loopW) lx -= floordiv(lx - L->loopX, L->loopW) * L->loopW;
			u16 e; int ty;
			if (!native_entry(L, lx, ly, &e, &ty)) { for (int k = 0; k < run; k++) out[vx++] = TRANSPARENT; continue; }
			const struct Look *C = K;
			if (L->art) {
				const struct LayerArt *a = layer_art(L, lx, ly, e);
				if (a && a->pair != (K->key & 0xFF)) C = &artLooks[a - kLayerArt];
				if ((C != K && C->src == 0) || (a && ly % 160 < a->top)) { for (int k = 0; k < run; k++) out[vx++] = TRANSPARENT; continue; }
			}
			for (int k = 0; k < run; k++) out[vx++] = look_pixel(C, e, L->charBase, fxp++, ty);
		}
	}
}
/* a text BG's row from video memory (backgrounds behind the stage): its
   tilemap repeats, as the GBA's does when it scrolls, so it covers the view;
   rows outside the GBA screen use the nearest GBA line's scroll */
static void draw_vram_row(int bg, int line, int vy, int oy, int ox, u16 *out, int w) {
	int l = vy - oy;
	int gbaOnly = L_left >> bg & 1;
	if (gbaOnly && (l < 0 || l >= SCREEN_H)) { for (int x = 0; x < w; x++) out[x] = TRANSPARENT; return; }
	u16 cnt = R16(line, 0x08 + bg * 2);
	if (cnt & 0x80) { for (int x = 0; x < w; x++) out[x] = TRANSPARENT; return; }   /* (256-colour layers: not in stages) */
	u32 charBase = ((cnt >> 2) & 3) * 0x4000;
	if (bg == 2 && view_machine.on) {   /* mission 4's machine: once, where the object is (the BG would repeat, and has it
		   beside the GBA screen when the game hides it). Its graphics are those of the area's sets with set 8 */
		int my = l - view_machine.y, dx = view_machine.x;
		int show = my >= 0 && my < 72 && (GFX_SET_A == (areaCur << 8 | 8) || (dx > -128 && dx < SCREEN_W));
		for (int vx = 0; vx < w; vx++) {
			int mx = vx - ox - dx;
			out[vx] = show && mx >= 0 && mx < 128 ? tile_pixel(vram_entry(bg, line, mx, my), charBase, mx & 7, my & 7) : TRANSPARENT;
		}
		return;
	}
	int hofs = R16(line, 0x10 + bg * 4) & 0x1FF, vofs = R16(line, 0x12 + bg * 4) & 0x1FF;
	/* rows beyond the GBA screen repeat its first or last line (games scroll
	   such layers line by line for gradients) */
	int py = (l < 0 ? 0 : l >= SCREEN_H ? SCREEN_H - 1 : l) + vofs;
	if (vramRepeat[bg]) py = l + vofs;   /* (it repeats up and down too) */
	if (fx[bg].kind) { fx_regs(&fx[bg], l, &hofs, &vofs); py = l + vofs; }
	for (int vx = 0; vx < w; vx++) {
		if (gbaOnly && (vx < ox || vx >= ox + SCREEN_W)) { out[vx] = TRANSPARENT; continue; }
		int px = vx - ox + hofs;
		u16 e = vram_entry(bg, line, px, py);
		out[vx] = tile_pixel(e, charBase, px & 7, py & 7);
	}
}

static const u8 sObjSize[3][4][2] = {
	{ { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
	{ { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
	{ { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
};

/* The objects' graphics, by camera section.
 *
 * An area's object kinds share OBJ video memory: the spawn manager loads the
 * graphics of the part of the area (section) the camera is in
 * (SpawnManager_LoadGfx, sub_0800E9A8). In the wide view an object of the
 * next section shows before its graphics are loaded, or after others took
 * their place: blank, in part, or with another object's tiles. Those are
 * drawn from a copy of OBJ memory with their own section's graphics, loaded
 * from the ROM the way the game loads them. */
#define SPAWN_MGR 0x020228A0u
#define SPAWN_AREA (*(const u8 *)(uintptr_t)(SPAWN_MGR + 0x214))
#define SPAWN_SECTION (*(const u8 *)(uintptr_t)(SPAWN_MGR + 0x215))
#define SPAWN_GFX 0x0829B4D8u   /* per area, variant: lists of { u16 kind; u8 subtype, sectionMask; u16 tileBase, palette; } */
static struct ObjGfx {
	const u8 *list; int section;
	u8 tv[0x8000], own[0x8000];
	u16 tp[256]; u8 palOwn[256];
} objGfx[24];   /* the last ones used (an area has 6 sections at most) */

static const u8 *obj_gfx_list(void) {
	int area = SPAWN_AREA, variant = *(const u32 *)(uintptr_t)(SPAWN_MGR + 0x210) >> (area * 2) & 3;
	return area > 9 || variant > 2 ? NULL : (const u8 *)(uintptr_t)*(const u32 *)(uintptr_t)(*(const u32 *)(uintptr_t)(SPAWN_GFX + area * 4) + variant * 4);
}
static const struct ObjGfx *obj_gfx_section(const u8 *list, int section) {
	static const u32 base[] = { 0x084B8000, 0x084E0000, 0x08500000, 0x08510000, 0x084FC000 };   /* kinds 3-7: a GfxDesc and a PalDesc per subtype */
	static int next;
	for (unsigned i = 0; i < sizeof objGfx / sizeof *objGfx; i++) if (objGfx[i].list == list && objGfx[i].section == section) return &objGfx[i];
	struct ObjGfx *o = &objGfx[next++ % (sizeof objGfx / sizeof *objGfx)];
	static u8 b[0x8000];
	static u16 pb[256];
	memset(o->tv, 0, sizeof o->tv); memset(b, 0xFF, sizeof b);
	memset(o->tp, 0, sizeof o->tp); memset(pb, 0xFF, sizeof pb);
	for (const u8 *g = list; g[2] != 0xFF; g += 8) {
		int kind = *(const u16 *)g;
		if (!(g[3] >> section & 1) || kind < 3 || kind > 7) continue;
		const u8 *d = (const u8 *)(uintptr_t)(base[kind - 3] + g[2] * 20);
		u32 to = (*(const u16 *)(g + 4) - (*(const u16 *)(d + 6) >> 6)) * 32, pto = (g[6] - d[12 + 7]) * 32;
		load_tiles(d, o->tv, to, sizeof b); load_tiles(d, b, to, sizeof b);
		load_pal(d + 12, o->tp, pto); load_pal(d + 12, pb, pto);
	}
	for (int i = 0; i < 0x8000; i++) o->own[i] = o->tv[i] == b[i];
	for (int i = 0; i < 256; i++) o->palOwn[i] = o->tp[i] == pb[i];
	o->list = list; o->section = section;
	return o;
}

/* the sections (a mask) whose graphics the object a draw task (its sprite) is in needs; 0: always in video memory */
int view_obj_sections(u32 node) {
	static const u32 pools[] = { 0x02022E98, 0x02022F74, 0x0202300C, 0x02023118, 0x020231FC };   /* gEntityPool3-7 */
	const u8 *g = obj_gfx_list();
	if (!g) return 0;
	for (int k = 0; k < 5; k++) {
		u32 p = *(const u32 *)(uintptr_t)pools[k];
		if (p >> 24 != 2 && p >> 24 != 3) continue;   /* (not set up yet) */
		u32 buf = *(const u32 *)(uintptr_t)p, size = *(const u16 *)(uintptr_t)(p + 6), n = *(const u16 *)(uintptr_t)(p + 8);
		if (node < buf || node >= buf + size * n) continue;
		const u8 *e = (const u8 *)(uintptr_t)(buf + (node - buf) / size * size);   /* struct Entity */
		int mask = 0;
		for (; g[2] != 0xFF; g += 8)
			if (*(const u16 *)g == k + 3 && g[2] == e[9] && *(const u16 *)(g + 4) == *(const u16 *)(e + 0x1C) && g[6] == e[0x1E]) mask |= g[3];
		return mask;   /* (0: not listed, or loaded once and kept) */
	}
	return 0;
}
/* the graphics a sprite is drawn from when they are not in video memory, else NULL */
static const struct ObjGfx *spriteGfx[8];   /* this frame's, by section */
static void obj_gfx_frame(void) {
	const u8 *g = obj_gfx_list();
	int need = 0;
	for (int i = 0; i < view_sprite_count; i++) need |= view_sprites[i].sections;
	for (int s = 0; s < 8; s++) spriteGfx[s] = g && need >> s & 1 && s != SPAWN_SECTION ? obj_gfx_section(g, s) : NULL;
}
static const struct ObjGfx *obj_gfx_missing(int sections) {
	int now = SPAWN_SECTION;
	if (!sections || now > 7 || sections >> now & 1) return NULL;
	return spriteGfx[__builtin_ctz(sections)];
}

/* the sprites on a view row; OAM positions are relative to the GBA screen */
static void draw_sprite_row(int line, int vy, int ox, int oy, int w) {
	u16 dispcnt = R16(line, 0);
	int oneD = dispcnt & 0x40;
	for (int x = 0; x < w; x++) { objColor[x] = TRANSPARENT; objPrio[x] = 4; objSemi[x] = 0; objWin[x] = 0; }
	int ry = vy - oy;   /* the row in GBA screen coordinates */
	/* the extended list (sprites.c) when there is one, else OAM */
	int count = view_sprite_count >= 0 ? view_sprite_count : 128;
	for (int i = 0; i < count; i++) {
		u16 a0, a1, a2;
		int sx, sy;
		const struct ObjGfx *G = NULL;   /* its own graphics (NULL: video memory's) */
		if (view_sprite_count >= 0) {
			const struct ExtSprite *e = &view_sprites[i];
			a0 = e->a0; a1 = e->a1; a2 = e->a2;
			sx = e->x; sy = e->y;
			G = obj_gfx_missing(e->sections);
		} else {
			a0 = *(u16 *)(oam + i * 8); a1 = *(u16 *)(oam + i * 8 + 2); a2 = *(u16 *)(oam + i * 8 + 4);
			sy = a0 & 0xFF;
			if (sy >= 160 + 32) sy -= 256;       /* above the screen */
			sx = a1 & 0x1FF;
			if (sx >= 240 + 64) sx -= 512;       /* left of the screen */
		}
		int affine = a0 & 0x100;
		if (!affine && (a0 & 0x200)) continue;
		int mode = (a0 >> 10) & 3, shape = a0 >> 14;
		if (mode == 3 || shape == 3) continue;
		int sw = sObjSize[shape][a1 >> 14][0], sh = sObjSize[shape][a1 >> 14][1];
		int bw = sw, bh = sh;
		if (affine && (a0 & 0x200)) { bw *= 2; bh *= 2; }
		int iy = ry - sy;
		if (iy < 0 || iy >= bh) continue;
		int bpp8 = a0 & 0x2000;
		u32 tileBase = a2 & 0x3FF;
		int prio = (a2 >> 10) & 3, palBank = a2 >> 12;
		s32 pa = 256, pb = 0, pc = 0, pd = 256;
		if (affine) {
			int m = (a1 >> 9) & 31;
			pa = *(s16 *)(oam + m * 32 + 6); pb = *(s16 *)(oam + m * 32 + 14);
			pc = *(s16 *)(oam + m * 32 + 22); pd = *(s16 *)(oam + m * 32 + 30);
		}
		for (int bx = 0; bx < bw; bx++) {
			int px = sx + bx + ox;
			if (px < 0 || px >= w) continue;
			int tx, ty;
			if (affine) {
				int dx = bx - bw / 2, dy = iy - bh / 2;
				tx = ((pa * dx + pb * dy) >> 8) + sw / 2;
				ty = ((pc * dx + pd * dy) >> 8) + sh / 2;
				if (tx < 0 || ty < 0 || tx >= sw || ty >= sh) continue;
			} else {
				tx = (a1 & 0x1000) ? sw - 1 - bx : bx;
				ty = (a1 & 0x2000) ? sh - 1 - iy : iy;
			}
			u32 tileNum = oneD ? tileBase + ((ty >> 3) * (sw >> 3) + (tx >> 3)) * (bpp8 ? 2 : 1)
			                   : tileBase + (ty >> 3) * 32 + (tx >> 3) * (bpp8 ? 2 : 1);
			tileNum &= 0x3FF;
			u16 c;
			if (bpp8) {
				u32 a = (tileNum * 32 + (ty & 7) * 8 + (tx & 7)) & 0x7FFF;
				u8 idx = G && G->own[a] ? G->tv[a] : vram[0x10000 + a];
				if (!idx) continue;
				c = G && G->palOwn[idx] ? bright(G->tp[idx] & 0x7FFF) : PAL16(256 + idx) & 0x7FFF;
			} else {
				u32 a = tileNum * 32 + (ty & 7) * 4 + ((tx & 7) >> 1);
				u8 idx = ((G && G->own[a] ? G->tv[a] : vram[0x10000 + a]) >> ((tx & 1) * 4)) & 15;
				if (!idx) continue;
				int pi = palBank * 16 + idx;
				c = G && G->palOwn[pi] ? bright(G->tp[pi] & 0x7FFF) : PAL16(256 + pi) & 0x7FFF;
			}
			if (mode == 2) { objWin[px] = 1; continue; }
			if ((objColor[px] & TRANSPARENT) || prio < objPrio[px]) {
				objColor[px] = c; objPrio[px] = prio; objSemi[px] = mode == 1;
			}
		}
	}
}

static u16 blend(u16 a, u16 b, int eva, int evb) {
	int r = ((a & 31) * eva + (b & 31) * evb) >> 4;
	int g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
	int bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
	return (r > 31 ? 31 : r) | (g > 31 ? 31 : g) << 5 | (bl > 31 ? 31 : bl) << 10;
}
static u16 brighten(u16 a, int evy) {
	int r = a & 31, g = (a >> 5) & 31, b = (a >> 10) & 31;
	r += ((31 - r) * evy) >> 4; g += ((31 - g) * evy) >> 4; b += ((31 - b) * evy) >> 4;
	return r | g << 5 | b << 10;
}
static u16 darken(u16 a, int evy) {
	int r = a & 31, g = (a >> 5) & 31, b = (a >> 10) & 31;
	r -= (r * evy) >> 4; g -= (g * evy) >> 4; b -= (b * evy) >> 4;
	return r | g << 5 | b << 10;
}
static u32 to_rgb(u16 c) {
	u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
	return ((r << 3) | (r >> 2)) << 16 | ((g << 3) | (g >> 2)) << 8 | ((b << 3) | (b >> 2));
}
static int in_range(int v, int a, int b, int max) {
	if (b > max || a > b) b = max;
	return v >= a && v < b;
}

/* Is view pixel (x, vy) inside window k (0/1) as the game set it on GBA line
   `line`? A window over the GBA screen's whole width (or height) covers the
   whole view that way: stages open one over the full screen for effects (rain,
   fog, light) and would otherwise show them in a 240x160 box. Smaller windows
   (dialogs, the HP bar) stay where the game put them. */
static int win_hit(int k, int line, int x, int vy, int ox, int oy) {
	u16 wh = R16(line, 0x40 + k * 2), wv = R16(line, 0x44 + k * 2);
	int l = wh >> 8, r = wh & 0xFF, t = wv >> 8, b = wv & 0xFF;
	int fullX = l == 0 && r >= SCREEN_W, fullY = t == 0 && b >= SCREEN_H;
	int sx = x - ox, ly = vy - oy;
	int inX = fullX || (sx >= 0 && sx < SCREEN_W && in_range(sx, l, r, SCREEN_W));
	int inY = fullY || (ly >= 0 && ly < SCREEN_H && in_range(ly, t, b, SCREEN_H));
	return inX && inY;
}

/* Draws the view; 0 if this frame is not a stage (the GBA picture is shown). */
static int cells(int pixels, int cell) { return pixels > 0 ? (pixels + cell - 1) / cell : 0; }

/* Enemy spawning and culling (the spawn manager, sub_0800E02C) reach as far
   beyond the view as they reach beyond the GBA screen in the original. The
   view is off the GBA screen's centre where the room ends: each side at least
   as far as a centred view, and as far as the view goes. */
int port_imm_SPAWN_RANGE_X = 12, port_imm_SPAWN_RANGE_X_RIGHT = 12, port_imm_SPAWN_RANGE_Y = 10, port_imm_SPAWN_WINDOW_Y = 19;
int port_imm_CULL_RANGE_X = 0xD0, port_imm_CULL_WINDOW_X = 0x19FFF, port_imm_CULL_RANGE_Y = 0xC0, port_imm_CULL_WINDOW_Y = 0x17FFF;
/* Fliers that come in from the left (kind 3, subtypes 8 and 17: m6, m10) start just left of the GBA
   screen, which was out of an empty sky in the view: just left of the view. Subtype 8 flies 3 px a frame
   for a set time: as much longer, so that it stops where it did. */
int port_imm_FLYIN8_X = -0xA000, port_imm_FLYIN8_TIME = 0x50, port_imm_FLYIN17_X = -0x9800;

static void set_ranges(int w, int h) {
	static int ext[4];   /* left, right, up, down: the last wide frame's (kept while the GBA picture is shown) */
	int e[4];
	if (view_ext_left + view_ext_right + view_ext_up + view_ext_down) { ext[0] = view_ext_left; ext[1] = view_ext_right; ext[2] = view_ext_up; ext[3] = view_ext_down; }
	for (int i = 0; i < 4; i++) {
		int m = i < 2 ? w - SCREEN_W : h - SCREEN_H;
		if (m < 0) m = 0;
		e[i] = ext[i] < m / 2 ? m / 2 : ext[i] > m ? m : ext[i];
	}
	port_imm_SPAWN_RANGE_X = 12 + (e[0] + 15) / 16;
	port_imm_SPAWN_RANGE_X_RIGHT = 12 + (e[1] + 15) / 16;
	port_imm_SPAWN_RANGE_Y = 10 + (e[2] + 15) / 16;
	port_imm_SPAWN_WINDOW_Y = port_imm_SPAWN_RANGE_Y + 10 + (e[3] + 15) / 16 - 1;
	port_imm_CULL_RANGE_X = 0xD0 + e[0];
	port_imm_CULL_WINDOW_X = (0xD0 * 2 + e[0] + e[1]) * 256 - 1;
	port_imm_CULL_RANGE_Y = 0xC0 + e[2];
	port_imm_CULL_WINDOW_Y = (0xC0 * 2 + e[2] + e[3]) * 256 - 1;
	int k = (e[0] + 2) / 3; if (k > 0xAF) k = 0xAF;   /* (its timer is a byte) */
	port_imm_FLYIN8_X = -(0xA0 + 3 * k) * 256;
	port_imm_FLYIN8_TIME = 0x50 + k;
	port_imm_FLYIN17_X = -(0x98 + e[0]) * 256;
}

/* ------------------------------------------------------------ threads
 *
 * The view's rows are drawn by several threads (each row only reads the
 * frame's state). */
static int rw, rh, rox, roy;   /* the frame being drawn */
int view_level_only;   /* the GBA screen's part from the level data too (viewcheck) */
int view_gba_pasted;   /* the last frame has the GBA picture pasted in (not drawable) */

#define MAX_THREADS 8
static int nThreads;               /* workers besides the game's thread */
static SDL_sem *startSem, *doneSem;
static SDL_atomic_t nextRow;

static void render_some(void) {
	for (int vy; (vy = SDL_AtomicAdd(&nextRow, 1)) < rh;) render_row(vy);
}

static int worker(void *arg) {
	(void)arg;
	for (;;) {
		SDL_SemWait(startSem);
		render_some();
		SDL_SemPost(doneSem);
	}
	return 0;
}

static void render_rows(int w, int h, int ox, int oy) {
	static int started;
	if (!started) {
		started = 1;
		int cpus = SDL_GetCPUCount();
		nThreads = cpus > 1 ? (cpus - 1 < MAX_THREADS ? cpus - 1 : MAX_THREADS) : 0;
		if (getenv("MMZ_THREADS")) nThreads = atoi(getenv("MMZ_THREADS"));
		startSem = SDL_CreateSemaphore(0);
		doneSem = SDL_CreateSemaphore(0);
		for (int i = 0; i < nThreads; i++) SDL_DetachThread(SDL_CreateThread(worker, "view", NULL));
	}
	rw = w; rh = h; rox = ox; roy = oy;
	SDL_AtomicSet(&nextRow, 0);
	for (int i = 0; i < nThreads; i++) SDL_SemPost(startSem);
	render_some();
	for (int i = 0; i < nThreads; i++) SDL_SemWait(doneSem);
}


static int hud_pixel(int x, int y);
int view_native_only;   /* (debug) the GBA screen's part outside the room from the model too, not the GBA picture */

static void render_row(int vy) {
	int w = rw, ox = rox, oy = roy;
	ensure_buffers(w);
	int line = vy - oy;
	int inRow = line >= 0 && line < SCREEN_H;
	if (line < 0) line = 0;
	if (line >= SCREEN_H) line = SCREEN_H - 1;
	u32 *dst = view_frame + (size_t)vy * w;
	u8 *lay = view_layers + (size_t)vy * w;
	u16 dispcnt = R16(line, 0);
	if (dispcnt & 0x80) { for (int x = 0; x < w; x++) { dst[x] = 0xFFFFFF; lay[x] = 0x55; } return; }
	int bgOn[4];
	for (int bg = 0; bg < 4; bg++) {
		int on = dispcnt & (0x100 << bg), native = bg && stageBg[bg] && !(on && L_nonnative >> bg & 1);
		bgOn[bg] = (on || native) && (debug.layerMask & (1 << bg));
		if (!bgOn[bg]) continue;
		if (native) draw_native_row(bg, vy, ox, oy, bgRow[bg], w);
		else if (bg == 0) memcpy(bgRow[0], hudBuf + (size_t)vy * w, w * 2);
		else draw_vram_row(bg, line, vy, oy, ox, bgRow[bg], w);
	}
	int objOn = (dispcnt & 0x1000) && (debug.layerMask & 0x10);
	if (objOn || (dispcnt & 0x8000)) draw_sprite_row(line, vy, ox, oy, w);
	int windows = dispcnt & 0xE000;
	u16 winin = R16(line, 0x48), winout = R16(line, 0x4A);
	u16 bldcnt = R16(line, 0x50), bldalpha = R16(line, 0x52);
	int effect = (bldcnt >> 6) & 3;
	int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31, evy = R16(line, 0x54) & 31;
	if (eva > 16) eva = 16;
	if (evb > 16) evb = 16;
	if (evy > 16) evy = 16;
	int gbaPrio[4], bgPrio[4];
	for (int bg = 0; bg < 4; bg++) gbaPrio[bg] = bgPrio[bg] = R16(line, 0x08 + bg * 2) & 3;
	int cyR = floordiv(gbaGY + (vy - oy), 160), segEnd = 0, forceBlend = 0;
	const u16 bldcnt0 = bldcnt; const int eva0 = eva, evb0 = evb, effect0 = effect;
	u16 backdrop = PAL16(0) & 0x7FFF;
	s32 gy = gbaGY + (vy - oy);
	for (int x = 0; x < w; x++) {
		int inGba = inRow && x >= ox && x < ox + SCREEN_W;
		s32 gx = gbaGX + (x - ox);
		if (x >= segEnd) {   /* another chunk, or an edge of the GBA screen: its look's priorities and blending */
			int cx = floordiv(gx, 240);
			segEnd = x + (cx + 1) * 240 - gx;
			if (inRow && x < ox && segEnd > ox) segEnd = ox;
			if (inRow && x < ox + SCREEN_W && segEnd > ox + SCREEN_W) segEnd = ox + SCREEN_W;
			const struct Look *K = view_look(cx, cyR, inGba);
			bldcnt = bldcnt0; eva = eva0; evb = evb0; effect = effect0; forceBlend = 0;
			for (int bg = 1; bg < 4; bg++) bgPrio[bg] = K && K->lay[bg].on && K != &gbaLook ? K->lay[bg].prio : gbaPrio[bg];
			if (K && K->blend && (effect0 < 2 || !evy)) {   /* (a fade of the whole picture goes first) */
				bldcnt = K->bldcnt; eva = K->bldalpha & 31; evb = K->bldalpha >> 8 & 31;
				if (eva > 16) eva = 16;
				if (evb > 16) evb = 16;
				effect = bldcnt >> 6 & 3; forceBlend = 0x20;
				if (K->top128 && gbaGY + (vy - oy) - cyR * 160 >= 128) { effect = 0; forceBlend = 0; bldcnt = 0; }
			} else if (K) bldcnt &= ~K->noBlend;
		}
		if (!in_extent(gx, gy)) {
			/* outside the room: black; on the GBA screen (the next area's
			   edge the game draws, a door's far side) the GBA picture. Not
			   a sliver of it: the camera, a few pixels over the edge (a
			   fall, a lift), showed a line across the fill */
			int over = gbaGY - floordiv(gbaGY, 160) * 160;   /* the GBA screen's rows in its lower chunk */
			int sliver = floordiv(gy, 160) == floordiv(gbaGY, 160) ? over >= 160 - 8 : over <= 8;
			if (inGba && !sliver && !view_native_only && !hud_pixel(x - ox, vy - oy)) { dst[x] = ppu_frame[(vy - oy) * SCREEN_W + x - ox]; lay[x] = 0x66; }
			else if (bgOn[0] && !(bgRow[0][x] & TRANSPARENT)) { dst[x] = to_rgb(bgRow[0][x]); lay[x] = 0x50; }   /* the HUD is at the view's edges, room or not */
			else { dst[x] = 0; lay[x] = 0x77; }
			continue;
		}
		int ctl = 0x3F;
		if (windows) {
			if ((dispcnt & 0x2000) && win_hit(0, line, x, vy, ox, oy)) ctl = winin & 0x3F;
			else if ((dispcnt & 0x4000) && win_hit(1, line, x, vy, ox, oy)) ctl = (winin >> 8) & 0x3F;
			else if ((dispcnt & 0x8000) && objWin[x]) ctl = (winout >> 8) & 0x3F;
			else ctl = winout & 0x3F;
		}
		ctl |= forceBlend;
		int layer[2] = { 5, 5 };
		u16 color[2] = { backdrop, backdrop };
		int n = 0;
		for (int p = 0; p < 4 && n < 2; p++) {
			if (objOn && (ctl & 0x10) && !(objColor[x] & TRANSPARENT) && objPrio[x] == p) { layer[n] = 4; color[n] = objColor[x]; n++; }
			for (int bg = 0; bg < 4 && n < 2; bg++)
				if (bgOn[bg] && bgPrio[bg] == p && (ctl & (1 << bg)) && !(bgRow[bg][x] & TRANSPARENT)) { layer[n] = bg; color[n] = bgRow[bg][x]; n++; }
		}
		u16 c = color[0];
		if (ctl & 0x20) {
			int secondTarget = bldcnt & (0x100 << layer[1]);
			if (layer[0] == 4 && objSemi[x] && secondTarget) c = blend(color[0], color[1], eva, evb);
			else if (bldcnt & (1 << layer[0])) {
				if (effect == 1 && secondTarget) c = blend(color[0], color[1], eva, evb);
				else if (effect == 2) c = brighten(color[0], evy);
				else if (effect == 3) c = darken(color[0], evy);
			}
		}
		dst[x] = to_rgb(c);
		lay[x] = layer[0] | layer[1] << 4;
		if (layer[0] == 0 || layer[0] >= 4) {   /* under the HUD, a sprite or a text window: the level's own pixel (edges_fill) */
			u16 u = backdrop;
			for (int p = 3; p >= 0; p--) for (int bg = 3; bg > 0; bg--)
				if (bgOn[bg] && bgPrio[bg] == p && !(bgRow[bg][x] & TRANSPARENT)) u = bgRow[bg][x];
			under[(size_t)vy * w + x] = to_rgb(u);
		}
	}
}

/* ------------------------------------------------------------ zoom and place
 *
 * The zoom belongs to the place, not to the camera. All the big rooms of an
 * area share one: the tallest view up to the size asked for that the area's
 * rooms still fill (FIT_COVER of it on average, over everywhere the camera can
 * be), so walking through a level never changes it. A small room (a boss's, a
 * door's) is shown as big as the window lets it. So the framing changes when
 * you go through a door and at no other time.
 *
 * The view is centred on the game's camera and stopped at the room's edges,
 * like any 2D camera: it moves exactly as the game's camera does and stands
 * still where the room ends. When the room, its limits or the zoom change
 * without a cut, both go to their new values together in EASE frames.
 */
#define FIT_COVER 0.80
#define EASE 24
int view_asked_w, view_asked_h;
int view_fit_w, view_fit_h;   /* the zoom wanted here; 0: the size asked for */
int view_zoom_area = -1, view_zoom_auto;   /* the level whose zoom is shown (-1: a small room, or none), its automatic height */
int view_fit_gba;             /* a room of one GBA screen: the GBA picture */
static int fitNow, fitCut;    /* the view's height now; the next change is a cut */

/* the left edge of a view w wide: the GBA screen centred, kept in [lo, hi) where that is wider */
static float place_axis(float g, int screen, int w, float lo, float hi) {
	float a = g - (w - screen) / 2.0f;
	if (hi - lo >= w) { if (a < lo) a = lo; if (a > hi - w) a = hi - w; }
	else a = lo + (hi - lo - w) / 2;
	if (a > g) a = g;
	if (a + w < g + screen) a = g + screen - w;
	return a;
}

/* where the GBA screen (at g) is in that view */
static int place_off(s32 g, int screen, int w, float lo, float hi) {
	int o = (int)(g - place_axis(g, screen, w, lo, hi) + 0.5f);
	return o < 0 ? 0 : o > w - screen ? w - screen : o;
}

/* how much of a w x h view the current area's big rooms fill, on average */
static double fit_cover(int w, int h) {
	double sum = 0; int n = 0;
	int x0 = 128, x1 = -1, y0 = 128, y1 = -1;
	for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++)
		if (piece[y][x] && pieceSize[piece[y][x]] >= MERGE_MIN) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
	for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
		if (!piece[y][x] || pieceSize[piece[y][x]] < MERGE_MIN) continue;
		int l = (int)place_axis(x * 240, SCREEN_W, w, x0 * 240, (x1 + 1) * 240), t = (int)place_axis(y * 160, SCREEN_H, h, y0 * 160, (y1 + 1) * 160);
		long in = 0;
		for (int cy = floordiv(t, 160); cy <= floordiv(t + h - 1, 160); cy++)
			for (int cx = floordiv(l, 240); cx <= floordiv(l + w - 1, 240); cx++) {
				if (cx < 0 || cy < 0 || cx >= 128 || cy >= 128 || !chunk_in_area(cx, cy)) continue;
				int a = l > cx * 240 ? l : cx * 240, b = l + w < (cx + 1) * 240 ? l + w : (cx + 1) * 240;
				int c = t > cy * 160 ? t : cy * 160, d = t + h < (cy + 1) * 160 ? t + h : (cy + 1) * 160;
				in += (long)(b - a) * (d - c);
			}
		sum += (double)in / ((double)w * h); n++;
	}
	return n ? sum / n : 1;
}

static void fit_target(void) {
	static u32 key = ~0u; static int kw, kh, areaH_;
	view_fit_w = view_fit_h = view_fit_gba = 0; view_zoom_area = -1;
	int aw = view_asked_w, ah = view_asked_h;
	if (roomX1 < 0 || !aw || !settings.fitRooms) return;
	int cells = 0;
	for (int y = roomY0; y <= roomY1; y++) for (int x = roomX0; x <= roomX1; x++) cells += room[y][x] == 1;
	int H;
	if (cells < MERGE_MIN) {
		int bw = (roomX1 - roomX0 + 1) * 240, bh = (roomY1 - roomY0 + 1) * 160;
		H = ah < bh ? ah : bh;
		if ((long)bw * ah / aw < H) H = (int)((long)bw * ah / aw);
		view_fit_gba = cells == 1;
	} else {
		if (key != roomKey || kw != aw || kh != ah) {
			key = roomKey; kw = aw; kh = ah;
			static const int steps[] = { 960, 800, 640, 560, 480, 400, 320, 280, 240, 200, 160 };
			double c = fit_cover(aw, ah);
			areaH_ = ah;
			for (unsigned i = 0; i < sizeof steps / sizeof *steps && c < FIT_COVER; i++)
				if (steps[i] < areaH_) { areaH_ = steps[i]; c = fit_cover(areaH_ * aw / ah, areaH_); }
			fprintf(stderr, "fit: frame %ld area %d: view height %d of %d (%.0f%% filled)\n", frameCount, areaCur, areaH_, ah, c * 100);
		}
		H = areaH_;
		view_zoom_area = areaCur & 15; view_zoom_auto = H;
		if (settings.areaZoom[view_zoom_area]) H = settings.areaZoom[view_zoom_area];   /* the player's own choice for this level */
		if (H > ah) H = ah;
	}
	if (H < SCREEN_H) H = SCREEN_H;
	view_fit_h = H; view_fit_w = H * aw / ah;
}

/* the size of the next frame's view (from the size asked for) */
static float easeFrom[4], easeH0;    /* the box and height eased from */
static int easeT = EASE;
static float ease_k(void) { float t = easeT >= EASE ? 1 : (float)easeT / EASE; return t * t * (3 - 2 * t); }
void view_fit_apply(int *w, int *h) {
	static int lw, lh;
	view_asked_w = *w; view_asked_h = *h;
	if (view_fit_h && view_fit_h < *h) {
		float k = ease_k(), f = easeH0 + (view_fit_h - easeH0) * k;
		int hh = (int)(f + 0.5f) & ~1;
		if (fitCut || !easeH0) hh = view_fit_h & ~1;
		if (hh > *h) hh = *h;
		*w = (int)((long)hh * *w / *h) & ~1; *h = hh;
	} else if (view_fit_h && !fitCut && easeT < EASE && easeH0) {
		int hh = (int)(easeH0 + (*h - easeH0) * ease_k() + 0.5f) & ~1;
		*w = (int)((long)hh * *w / *h) & ~1; *h = hh;
	}
	if (*w < SCREEN_W) *w = SCREEN_W;
	if (*h < SCREEN_H) *h = SCREEN_H;
	fitNow = *h; fitCut = 0;
	if (*w != lw || *h != lh) { if (easeT >= EASE || !lw) fprintf(stderr, "fit: frame %ld view size -> %dx%d\n", frameCount, *w, *h); lw = *w; lh = *h; }
}

/* where the GBA screen is in the view */
static void view_offset(int w, int h, int *pox, int *poy) {
	static long lastFrame = -10;
	static int lastArea = -1, lastFit;
	static s32 lastG[2], lastBox[4];
	static float cur[4];
	s32 g[2] = { gbaGX, gbaGY }, box[4] = { extL, extT, extR, extB };
	int cut = frameCount != lastFrame + 1 || areaCur != lastArea ||
	          g[0] - lastG[0] > 24 || lastG[0] - g[0] > 24 || g[1] - lastG[1] > 24 || lastG[1] - g[1] > 24;
	int moved = memcmp(box, lastBox, sizeof box) || view_fit_h != lastFit;
	if (cut) { easeT = EASE; fitCut = view_fit_h != lastFit; easeH0 = view_fit_h ? view_fit_h : h; }
	else if (moved) {
		/* from what the view shows now: far edges count as no further than two views away */
		for (int i = 0; i < 4; i++) {
			float v = cur[i], c = g[i & 1], r = 2.0f * (i & 1 ? h : w);
			easeFrom[i] = v < c - r ? c - r : v > c + r ? c + r : v;
		}
		easeH0 = fitNow ? fitNow : h; easeT = 0;
	}
	if (easeT < EASE) easeT++;
	float k = ease_k();
	for (int i = 0; i < 4; i++) {
		float c = g[i & 1], r = 2.0f * (i & 1 ? h : w), v = box[i];
		if (easeT < EASE) { v = v < c - r ? c - r : v > c + r ? c + r : v; v = easeFrom[i] + (v - easeFrom[i]) * k; }
		cur[i] = v;
	}
	/* the room left: gone once the GBA screen is out of it and the framing is still */
	if (roomLeaving && easeT >= EASE) {
		int inside = 1;
		for (int y = floordiv(gbaGY, 160); y <= floordiv(gbaGY + SCREEN_H - 1, 160); y++)
			for (int x = floordiv(gbaGX, 240); x <= floordiv(gbaGX + SCREEN_W - 1, 240); x++)
				if (x >= 0 && y >= 0 && x < 128 && y < 128 && !room[y][x] && roomOld[y][x]) inside = 0;
		if (inside) { roomLeaving = 0; mixFrom = 3; mixLeft = MIX_FRAMES; }
	}
	*pox = place_off(g[0], SCREEN_W, w, cur[0], cur[2]);
	*poy = place_off(g[1], SCREEN_H, h, cur[1], cur[3]);
	steadyOx = place_off(g[0] - shakeX, SCREEN_W, w, cur[0], cur[2]);
	steadyOy = place_off(g[1] - shakeY, SCREEN_H, h, cur[1], cur[3]);
	memcpy(lastBox, box, sizeof box); lastFit = view_fit_h;
	lastFrame = frameCount; lastArea = areaCur; lastG[0] = g[0]; lastG[1] = g[1];
}

/* ------------------------------------------------------------ past the edges
 *
 * What is outside the room is not in the game: no level is made up there. The
 * ground's main colour goes on below it (the lawn stays green, the desert
 * sand), and a plain sky above; the last row fades into it. Where there is no
 * main colour, and sideways, the edge ends in a short fade to black. Two such
 * colours next to each other run into one another the same way; a colour next to
 * black runs out in the black.
 */
#define FADE 40
#define MAX_COLS 64
#define REACH 8   /* how many chunks below (above) the room its colour goes on */
/* add the level's colours in 7 rows of a chunk from `row` on (from the ROM's graphics) to col[] / cnt[]; the pixels looked at */
static int ground_colours(int cx, int cy, int row, u16 *col, int *cnt, int *n) {
	const struct Layer *L = NULL;
	for (int b = 1; b < 4; b++) if (layers[b].on && layers[b].idx == 0) L = &layers[b];
	int p = labels[cy][cx].pair, c = p >= 0 ? cache_get(areaCur, p) : -1;
	if (!L || L->backdrop || c < 0 || (row && chunk_backdrops(cx, cy) & 2)) return 0;   /* (ground hidden behind a layer in front of it) */
	const struct GfxCache *g = &gcache[c];
	s32 x0 = cx * 240 - areaPxL, y0 = cy * 160 - areaPxT;
	int all = 0;
	for (int y = row; y < row + 7; y += 3)
		for (int x = 0; x < 240; x += 2, all++) {
			u16 e; int ty;
			if (!native_entry(L, x0 + x, y0 + y, &e, &ty)) continue;
			int fx = (x0 + x) & 7;
			if (e & 0x400) fx = 7 - fx;
			if (e & 0x800) ty = 7 - ty;
			u32 a = L->charBase + (e & 0x3FF) * 32 + ty * 4 + (fx >> 1);
			if (a >= 0x10000) continue;
			u8 i = ((g->own[a] ? g->tv[a] : bgv[a]) >> ((fx & 1) * 4)) & 15;
			if (!i) continue;
			int pi = (e >> 12) * 16 + i, k = 0;
			u16 v = (g->palOwn[pi] ? g->tp[pi] : BGPAL16(pi)) & 0x7FFF;
			while (k < *n && col[k] != v) k++;
			if (k == *n) { if (*n == MAX_COLS) continue; col[k] = v; cnt[k] = 0; ++*n; }
			cnt[k]++;
		}
	return all;
}
/* the main colour of the ground along the room's edge above chunk (cx, cy), or -1: of the whole run of such
   chunks; where the run has several, the one the room's ground has most of (the lawn stays green to the end) */
static int ground_main(int cx, int cy) {
	static int memo[128][128], roomN, roomCnt[MAX_COLS]; static u16 roomCol[MAX_COLS]; static u32 key;
	u32 k = labelKey ^ (u32)(roomX0 << 24 | roomX1 << 16 | roomY0 << 8 | roomY1) ^ (u32)roomMask << 30;
	if (key != k) {
		key = k; memset(memo, 0xFF, sizeof memo);   /* -1: not worked out, -2: none */
		roomN = 0;
		for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) if (ROOM(x, y) && !ROOM(x, y + 1)) ground_colours(x, y, 153, roomCol, roomCnt, &roomN);
	}
	if (memo[cy][cx] != -1) return memo[cy][cx] < 0 ? -1 : memo[cy][cx];
	int a = cx, b = cx, n = 0, cnt[MAX_COLS], all = 0, best = 0;
	u16 col[MAX_COLS];
	int in = room[cy - 1][cx] != 0;   /* (a room being left is a run of its own) */
	while (!ROOM(a - 1, cy) && ROOM(a - 1, cy - 1) && (room[cy - 1][a - 1] != 0) == in) a--;
	while (!ROOM(b + 1, cy) && ROOM(b + 1, cy - 1) && (room[cy - 1][b + 1] != 0) == in) b++;
	for (int x = a; x <= b; x++) all += ground_colours(x, cy - 1, 153, col, cnt, &n);
	for (int i = 1; i < n; i++) if (cnt[i] > cnt[best]) best = i;
	int r = n && all && cnt[best] * 100 >= all * 35 ? col[best] : -2, most = 0;
	for (int i = 0; i < n && r >= 0; i++) if (cnt[i] * 100 >= all * 12)
		for (int j = 0; j < roomN; j++) if (roomCol[j] == col[i] && roomCnt[j] > most) { most = roomCnt[j]; r = col[i]; }
	for (int x = a; x <= b; x++) memo[cy][x] = r;
	return r < 0 ? -1 : r;
}
/* the sky over the room's edge below chunk (cx, cy): the main colour of the picture's row along the whole run of
   such chunks, where half of it is open or of one colour in the level, or all of it in the picture; -1: none */
static s32 sky_main(int cx, int cy, int w, int h, s32 left, s32 top) {
	static signed char memo[128][128]; static u32 key;   /* by the row below; 0: not worked out, 1: open, -1: not */
	u32 k = labelKey ^ (u32)(roomX0 << 24 | roomX1 << 16 | roomY0 << 8 | roomY1) ^ (u32)roomMask << 30;
	if (key != k) { key = k; memset(memo, 0, sizeof memo); }
	int a = cx, b = cx, y = (cy + 1) * 160 - top;
	if (y < 0 || y >= h) return -1;
	int in = room[cy + 1][cx] != 0;   /* (a room being left is a run of its own) */
	while (!ROOM(a - 1, cy) && ROOM(a - 1, cy + 1) && (room[cy + 1][a - 1] != 0) == in) a--;
	while (!ROOM(b + 1, cy) && ROOM(b + 1, cy + 1) && (room[cy + 1][b + 1] != 0) == in) b++;
	if (!memo[cy + 1][cx]) {
		u16 col[MAX_COLS]; int cnt[MAX_COLS], n = 0, all = 0, full = 0, most = 0;
		for (int x = a; x <= b; x++) all += ground_colours(x, cy + 1, 0, col, cnt, &n);
		for (int i = 0; i < n; i++) { full += cnt[i]; if (cnt[i] > most) most = cnt[i]; }
		for (int x = a; x <= b; x++) memo[cy + 1][x] = all && (full * 2 <= all || most * 2 >= all) ? 1 : -1;
	}
	int x0 = a * 240 - left, x1 = (b + 1) * 240 - left, n = 0, all = 0, best = 0, cnt[MAX_COLS];
	u32 col[MAX_COLS];
	for (int x = x0 < 0 ? 0 : x0; x < x1 && x < w; x++) {
		size_t i = (size_t)y * w + x; int l = view_layers[i] & 7, j = 0;
		if (view_layers[i] >= 0x66) continue;
		u32 v = l == 0 || l >= 4 ? under[i] : view_frame[i];
		all++;
		while (j < n && col[j] != v) j++;
		if (j == n) { if (n == MAX_COLS) continue; col[n] = v; cnt[n++] = 0; }
		if (++cnt[j] > cnt[best]) best = j;
	}
	return all > 8 && (memo[cy + 1][cx] > 0 || cnt[best] == all) ? (s32)col[best] : -1;
}
/* the level's pixel at a place just outside the view (the room's last one, which the fade starts from) */
static u32 edge_pixel(s32 gx, s32 gy) {
	const struct Look *K = look_at(floordiv(gx, 240), floordiv(gy, 160));
	for (int p = 0; K && p < 4; p++) for (int bg = 1; bg < 4; bg++) {
		const struct Layer *L = &K->lay[bg];
		if (!L->on || L->prio != p) continue;
		s32 lx = L->x + L->pdx + gx - gbaGX, ly = L->y + L->pdy + gy - gbaGY;
		int fxp = lx & 7, ty; u16 e;
		if (L->loopW) lx -= floordiv(lx - L->loopX, L->loopW) * L->loopW;
		if (!native_entry(L, lx, ly, &e, &ty)) continue;
		u16 v = look_pixel(K, e, L->charBase, fxp, ty);
		if (!(v & TRANSPARENT)) return to_rgb(v);
	}
	return to_rgb(PAL16(0) & 0x7FFF);
}
/* the colour chunk (cx, cy) outside the room has, -1: black */
static s32 edge_to(int cx, int cy, int w, int h, s32 left, s32 top) {
	/* ground: from the nearest room chunk above */
	for (int d = 1; d <= REACH; d++) if (ROOM(cx, cy - d)) {
		int c = ground_main(cx, cy - d + 1);
		if (c >= 0) return to_rgb(bright(c));
		break;
	}
	if (ROOM(cx, cy - 1)) return -1;
	/* sky: over the nearest room chunk below */
	for (int d = 1; d <= REACH; d++) if (ROOM(cx, cy + d)) return sky_main(cx, cy + d - 1, w, h, left, top);
	return -1;
}
static inline u32 mix_rgb(u32 a, u32 b, int f) {   /* f of 256 of b */
	u32 rb = (a & 0xFF00FF) * (256 - f) + (b & 0xFF00FF) * f, g = (a & 0xFF00) * (256 - f) + (b & 0xFF00) * f;
	return (rb >> 8 & 0xFF00FF) | (g >> 8 & 0xFF00);
}
static void edges_fill(int w, int h, s32 left, s32 top) {
	for (int cy = floordiv(top, 160); cy <= floordiv(top + h - 1, 160); cy++)
		for (int cx = floordiv(left, 240); cx <= floordiv(left + w - 1, 240); cx++) {
			if (ROOM(cx, cy)) continue;
			int X0 = cx * 240 - left, Y0 = cy * 160 - top, any = 0;
			/* the colours and the room chunks here and around, [1 + dy][1 + dx] */
			s32 to[3][3]; int nb[3][3];
			for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) {
				nb[j][i] = ROOM(cx + i - 1, cy + j - 1);
				to[j][i] = nb[j][i] ? -2 : edge_to(cx + i - 1, cy + j - 1, w, h, left, top);
				if (nb[j][i] || to[j][i] >= 0) any = 1;
			}
			if (!any) continue;
			for (int y = Y0 < 0 ? 0 : Y0; y < Y0 + 160 && y < h; y++)
				for (int x = X0 < 0 ? 0 : X0; x < X0 + 240 && x < w; x++) {
					size_t i = (size_t)y * w + x;
					if (view_layers[i] != 0x77) continue;
					int cxp = x - X0, cyp = y - Y0;
					/* the nearest sides: its pixels away from the room, and how much of the next chunk's colour is in it */
					int sx = cxp < 120 ? 0 : 2, sy = cyp < 80 ? 0 : 2, dx = sx ? 239 - cxp : cxp, dy = sy ? 159 - cyp : cyp;
					int fx = dx < FADE ? (FADE - dx) * 128 / FADE : 0, fy = dy < FADE ? (FADE - dy) * 128 / FADE : 0;
					s32 own = to[1][1], hz = to[1][sx] == -2 ? own : to[1][sx], vt = to[sy][1] == -2 ? own : to[sy][1];
					s32 dg = to[sy][sx] == -2 ? (to[1][sx] == -2 ? vt : hz) : to[sy][sx];
					/* black next to a colour: the colour runs out in the black chunk (it does not darken before) */
					int wt[4] = { (256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy }, sum = 0, r = 0, g = 0, b = 0;
					s32 of[4] = { own, hz, vt, dg };
					for (int k = 0; k < 4; k++) if (of[k] >= 0) {
						int t = wt[k] >> 8;
						sum += t; r += (of[k] >> 16 & 255) * t; g += (of[k] >> 8 & 255) * t; b += (of[k] & 255) * t;
					}
					u32 c = 0;
					if (sum) {
						c = (u32)(r / sum) << 16 | (u32)(g / sum) << 8 | (u32)(b / sum);
						int away = own >= 0 ? 0 : FADE;
						if (hz >= 0 && dx < away) away = dx;
						if (vt >= 0 && dy < away) away = dy;
						if (dg >= 0 && dx < away && dy < away) for (away = dx > dy ? dx : dy; away < FADE && away * away < dx * dx + dy * dy; away++) ;
						c = mix_rgb(0, c, (FADE - away) * 256 / FADE);
					}
					/* the room beside, above / below, or across the corner: its last pixel goes on (not its last rows:
					   they would show as a repeated pattern) */
					int best = FADE, px = 0, py = 0;
					if (nb[1][sx] && dx < best) { best = dx; px = sx ? X0 + 240 : X0 - 1; py = y; }
					if (nb[sy][1] && dy < best) { best = dy; px = x; py = sy ? Y0 + 160 : Y0 - 1; }
					if (nb[sy][sx] && !nb[1][sx] && !nb[sy][1] && dx * dx + dy * dy < FADE * FADE) {
						for (best = dx > dy ? dx : dy; best * best < dx * dx + dy * dy; best++) ;
						px = sx ? X0 + 240 : X0 - 1; py = sy ? Y0 + 160 : Y0 - 1;
					}
					if (best < FADE) {
						int in = px >= 0 && py >= 0 && px < w && py < h;
						size_t k = in ? (size_t)py * w + px : 0;
						int sl = in ? view_layers[k] : 0;
						if (sl < 0x66) c = mix_rgb(c, !in ? edge_pixel(left + px, top + py) : (sl & 7) == 0 || (sl & 7) >= 4 ? under[k] : view_frame[k], (FADE - best) * 240 / FADE);
					}
					view_frame[i] = c;
					view_layers[i] = 0x88;
				}
		}
}

/* ------------------------------------------------------------ frame */
static int lastOx, lastOy;
static s32 lastGbaX, lastGbaY;
int view_ext_left, view_ext_right, view_ext_up, view_ext_down;
int view_gameplay;   /* this frame is a stage with no cutscene running */
int view_gba_pasted;
int view_level_only;

void view_gba_origin(int *ox, int *oy) { *ox = lastOx; *oy = lastOy; }
void view_gba_global(int *x, int *y) { *x = lastGbaX; *y = lastGbaY; }

static int view_render_frame(void);
static void pix_debug(int x, int y, s32 left, s32 top) {
	int cx = floordiv(left + x, 240), cy = floordiv(top + y, 160);
	const struct Look *K = look_at(cx, cy);
	fprintf(stderr, "pix: frame %ld %d,%d world %d,%d chunk %d,%d room %d lay %02X look %d src %d pair %02X cell %03X label %d level %d\n", frameCount, x, y, left + x, top + y, cx, cy, room[cy][cx],
	        view_layers[(size_t)y * view_w + x], chunkLook[cy][cx], K ? K->src : -1, labels[cy][cx].pair & 0xFF, labels[cy][cx].cell, labels[cy][cx].how, chunk_level(cx, cy, areaCur));
	for (int b = 1; K && b < 4; b++) {
		const struct Layer *L = &K->lay[b];
		if (!L->on) { fprintf(stderr, "pix:  bg%d off\n", b); continue; }
		int l = y - lastOy; s32 lx = L->x - lastOx + L->pdx + x, ly = L->y + l + L->pdy;
		u16 e = 0; int ty = 0, ok = native_entry(L, lx, ly, &e, &ty), fxp = lx & 7;
		if (e & 0x400) fxp = 7 - fxp;
		if (e & 0x800) ty = 7 - ty;
		u32 a = L->charBase + (e & 0x3FF) * 32 + ty * 4 + (fxp >> 1);
		const struct GfxCache *c = K->src > 0 ? &gcache[K->src - 1] : NULL;
		int i = a < 0x10000 ? ((c && c->own[a] ? c->tv[a] : bgv[a]) >> ((fxp & 1) * 4)) & 15 : 0, pi = (e >> 12) * 16 + i;
		fprintf(stderr, "pix:  bg%d L%d prio %d scale %X,%X at %d,%d running %d entry %04X (%d) tile own %d slot %d own %d colour %04X live %04X\n", b, L->idx, L->prio, L->scx, L->scy, lx, ly, K->fxOn[b], e, ok,
		        c && a < 0x10000 ? c->own[a] : -1, pi, c ? c->palOwn[pi] : -1, K->colr[pi], BGPAL16(pi));
	}
}
/* the wide view on / off, logged with why (each switch is a jump between the
   wide view and the GBA picture zoomed to the window) */
int view_render(void) {
	static int was = -1, held;
	static int lastW, lastH;
	int r = view_render_frame();
	memcpy(brightShown, PAL_BRIGHT, sizeof brightShown);
	/* a few frames the wide view cannot draw in a stage (a fade's frames with
	   every BG off): the last wide frame is held, not the GBA picture flashed */
	if (view_active) { held = 0; lastW = view_w; lastH = view_h; }
	else if (was == 1 && held < 8 && view_frame && view_w == lastW && view_h == lastH && IN_STAGE) { held++; view_active = 1; r = 1; }
	if (view_active != was) {
		const char *why = view_active ? "wide" : !IN_STAGE ? "not in a stage" : view_fit_gba ? "one-screen room" : "gba picture";
		fprintf(stderr, "view: frame %ld %s (area %d event %d mode %d dispcnt %04X)\n", frameCount, why, areaCur, EVENT_FLAGS & 1, GAME_MODE, BGREGS[0]);
		was = view_active;
	}
	return r;
}
static int view_render_frame(void) {
	effects_frame();
	set_ranges(view_asked_w ? view_asked_w : view_w, view_asked_h ? view_asked_h : view_h);   /* (not the zoom: what is awake does not depend on it) */
	view_active = 0;
	view_gba_pasted = 0;
	/* the cells sprites are listed from (sprites.c): every place the GBA
	   rect can take in a view of this size (ox 0..w-240, oy 0..h-160), so
	   the list depends on the view size only, not on this frame's placement,
	   and stays ready through frames drawn from the GBA picture */
	{
		int wide = view_w > SCREEN_W || view_h > SCREEN_H;
		int ex = view_w > SCREEN_W ? view_w - SCREEN_W : 0, ey = view_h > SCREEN_H ? view_h - SCREEN_H : 0;
		view_cells_left = wide ? cells(ex + 64, 240) : 0;
		view_cells_right = cells(ex, 240);
		view_cells_up = wide ? cells(ey + 64, 160) : 0;
		view_cells_down = cells(ey, 160);
		/* (testing) MMZ_SPRITES_GBA_ONLY: sprites only from the GBA screen, cut at its edge (motioncheck must flag it) */
		static int gbaOnly = -1;
		if (gbaOnly < 0) gbaOnly = getenv("MMZ_SPRITES_GBA_ONLY") != NULL;
		if (gbaOnly) view_cells_left = view_cells_right = view_cells_up = view_cells_down = 0;
	}
	view_ext_left = view_ext_right = view_ext_up = view_ext_down = 0;
	int ok = find_layers();
	find_fx();
	if (dbgo.logView && !ok && frameCount % 60 == 0) {   /* why the level is not drawn (the GBA picture is shown) */
		u16 dc = BGREGS[0];
		fprintf(stderr, "F%ld no layers: dispcnt %04X area %d", frameCount, dc, CUR_AREA & 0x7F);
		for (int k = 0; k < 3; k++) {
			const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + k * 0x70);
			fprintf(stderr, " | L%d bg %d area %d update %08X draw %08X td %08X ch %08X mp %08X", k, (*(u32 *)(s + 0x54) >> 4) & 0xF, s[0x0D], *(u32 *)s, *(u32 *)(s + 4), *(u32 *)(s + 0x20), *(u32 *)(s + 0x24), *(u32 *)(s + 0x28));
		}
		fprintf(stderr, "\n");
	}
	view_gameplay = ok && !(EVENT_FLAGS & 1) && IN_STAGE;
	/* menus, full-screen cutscenes, area loads: the GBA picture. A stage's own
	   events (dialogs, scripted scenes in the level) stay in the wide view
	   (MMZ_EVENTS_GBA=1: the GBA picture there too, as before) */
	static int eventsGba = -1;
	if (eventsGba < 0) eventsGba = getenv("MMZ_EVENTS_GBA") != NULL;
	if (!ok || !IN_STAGE || (eventsGba && !view_gameplay)) return 0;
	const struct Layer *L0 = layer0();
	gbaGX = areaPxL + L0->x; gbaGY = areaPxT + L0->y;
	{ static long dumpAt = -2; if (dumpAt == -2) dumpAt = getenv("ROOMDUMP") ? atol(getenv("ROOMDUMP")) : -1;
	  if (frameCount == dumpAt) {   /* (debug) the area's pieces and the room each is in */
		for (int id = 1; id <= nPieces; id++) {
			int x0 = 128, x1 = -1, y0 = 128, y1 = -1, fx = 0, fy = 0;
			for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) if (piece[y][x] == id) { if (x1 < 0) { fx = x; fy = y; } if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
			fprintf(stderr, "roomdump: area %d piece %d chunks %d box %d..%d x %d..%d in-room %d\n", areaCur, id, pieceSize[id], x0, x1, y0, y1, x1 >= 0 && room[fy][fx] == 1);
		}
	  } }
	{ static long lvAt = -2; static const char *lvPath;   /* (debug) LEVELDUMP=FRAME:FILE for dtk level.graph */
	  if (lvAt == -2) { const char *e = getenv("LEVELDUMP"); lvAt = -1; if (e && strchr(e, ':')) { lvAt = atol(e); lvPath = strchr(e, ':') + 1; } }
	  if (frameCount == lvAt) {   /* 128x128 walkable (1/0), then 128x128 step levels; ROM-derived: keep local */
		FILE *f = fopen(lvPath, "wb");
		if (f) {
			for (int pass = 0; pass < 2; pass++) for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
				int lv = chunk_level(x, y, areaCur);
				fputc(pass == 0 ? lv != 15 : lv, f);
			}
			fclose(f);
			fprintf(stderr, "leveldump: frame %ld area %d -> %s\n", frameCount, areaCur, lvPath);
		}
	  } }
	room_update();
	{	/* walked into another area: this frame's picture still has the scroll of the
		   area left, so the GBA screen is in no room: the last picture stays (it
		   was a black view with the GBA picture in it) */
		static int area = -1;
		int entered = areaCur != area;
		area = areaCur;
		if (entered && roomX1 < 0) return 0;
	}
	fit_target();   /* (also while the fit has the view at the GBA's size: it grows again from here) */
	/* the GBA picture for a one-screen room, but only once the zoom into it is
	   done; the framing is followed there too, so that leaving zooms out from it */
	int w = view_w, h = view_h, ox, oy;
	view_offset(w, h, &ox, &oy);
	int mix = mixLeft;
	if (mixLeft) mixLeft--;
	roomMask = roomLeaving ? 3 : 1;
	if (w == SCREEN_W && h == SCREEN_H) return 0;
	if (view_fit_gba && easeT >= EASE) return 0;
	view_frame = realloc(view_frame, (size_t)w * h * 4);
	view_layers = realloc(view_layers, (size_t)w * h);
	under = realloc(under, (size_t)w * h * 4);
	/* the GBA screen centred, the view kept inside the room where it is bigger:
	   sideways in the room's box, then up/down in the room's rows under that
	   span (not its bounding box: a corridor's room may hold a shaft far off),
	   then sideways again in the room's columns over the rows shown */
	s32 left = gbaGX - ox, top = gbaGY - oy;
	/* backdrops scroll with the view's camera: the view's centre moved off the
	   GBA screen's centre by (dx, dy) moves a layer of speed sc by d * sc / 0x100
	   (layer_shift). The screen shake is no camera movement: a view held still at a
	   room's edge does not shake, and neither may its backdrop */
	s32 dx = (w - SCREEN_W) / 2 - steadyOx, dy = (h - SCREEN_H) / 2 - steadyOy;
	for (int b = 1; b < 4; b++) {
		struct Layer *L = &layers[b];
		if (!L->on || !L->backdrop) continue;
		L->pdx = layer_shift(gbaGX - shakeX - areaPxL, dx, L->scx);
		L->pdy = layer_shift(gbaGY - shakeY - areaPxT, dy, L->scy);
	}
	if (dbgo.logView) fprintf(stderr, "F%ld area %d gba %d,%d ext %d..%d x %d..%d ox %d oy %d layers %d%d%d\n", frameCount, areaCur, gbaGX, gbaGY,
	                          extL, extR, extT, extB, ox, oy, layers[1].on, layers[2].on, layers[3].on);
	if (dbgo.logView) for (int b = 1; b < 4; b++) if (layers[b].on) fprintf(stderr, "  L%d bg%d gbaOn %d prio %d cb %X live-cnt %04X td %p\n", layers[b].idx, b, layers[b].gbaOn, layers[b].prio, (unsigned)layers[b].charBase, BGREGS[2 + b], (const void *)layers[b].tiles);
	view_ext_left = ox; view_ext_right = w - ox - SCREEN_W;
	view_ext_up = oy; view_ext_down = h - oy - SCREEN_H;
	lastOx = ox; lastOy = oy;
	lastGbaX = gbaGX; lastGbaY = gbaGY;
	int mask = roomMask;
	if (mix) roomMask |= mixFrom;
	chunk_looks(left - 1, top - 1, w + 2, h + 2, dx, dy);   /* (a pixel more: edge_pixel) */
	if (dbgo.logView) {   /* the camera, one line a frame, then each look's backdrops: their speed and what of them is at the view's top-left (port/tools/cameracheck.py) */
		struct Location z;
		loc_now(&z);
		fprintf(stderr, "cam: F%ld area %d event %d view %dx%d at %d,%d gba %d,%d asked %d room %d..%d x %d..%d leaving %d zero %d,%d\n", frameCount, areaCur, EVENT_FLAGS & 1, w, h, left, top, gbaGX, gbaGY,
		        view_fit_h, roomX0, roomX1, roomY0, roomY1, roomLeaving, z.x, z.y);
		for (int n = 0; n < nLooks; n++) for (int b = 1; b < 4; b++) {
			const struct Layer *L = &looks[n].lay[b];
			if (L->on && L->backdrop) fprintf(stderr, "bg: F%ld look %X bg%d speed %d,%d at %d,%d wave %d\n", frameCount, looks[n].key, b, L->scx, L->scy, L->x - ox + L->pdx, L->y - oy + L->pdy, looks[n].fxOn[b] && fx[b].kind);
		}
	}
	draw_hud(w, h, ox, oy);
	obj_gfx_frame();
	static u32 *from;
	if (mix) {
		roomMask = mixFrom;
		render_rows(w, h, ox, oy);
		edges_fill(w, h, left, top);
		from = realloc(from, (size_t)w * h * 4);
		memcpy(from, view_frame, (size_t)w * h * 4);
		roomMask = mask;
	}
	render_rows(w, h, ox, oy);
	edges_fill(w, h, left, top);
	if (mix) for (size_t i = 0; i < (size_t)w * h; i++) {
		u32 a = from[i], b = view_frame[i];
		if (a == b) continue;
		#define MIX(s) (((a >> s & 255) * mix + (b >> s & 255) * (MIX_FRAMES - mix)) / MIX_FRAMES << s)
		view_frame[i] = MIX(16) | MIX(8) | MIX(0);
		#undef MIX
	}
	{ static int px = -1, py; static long pf;   /* (debug) PIXDEBUG=FRAME:X:Y: what a view pixel is drawn from */
	  if (px == -1) { const char *e = getenv("PIXDEBUG"); px = -2; if (e) sscanf(e, "%ld:%d:%d", &pf, &px, &py); }
	  if (px >= 0 && frameCount == pf) pix_debug(px, py, left, top); }
	view_active = 1;
	return 1;
}

/* viewchunks: the chunks the last frame covers and where each is drawn from */
void view_chunk_report(void) {
	extern char dbg_check_result[400];
	if (!view_active) { snprintf(dbg_check_result, 400, "viewchunks: frame %ld: no wide view", frameCount); fprintf(stderr, "%s\n", dbg_check_result); return; }
	int n[3] = { 0 };
	s32 vl = lastGbaX - lastOx, vt = lastGbaY - lastOy;
	for (int cy = floordiv(vt, 160); cy <= floordiv(vt + view_h - 1, 160); cy++)
		for (int cx = floordiv(vl, 240); cx <= floordiv(vl + view_w - 1, 240); cx++) {
			if (cx < 0 || cy < 0 || cx >= 128 || cy >= 128) continue;
			const struct Look *K = look_at(cx, cy);
			int s = K ? K->src : -1;
			n[s < 0 ? 0 : s == 0 ? 1 : 2]++;
			fprintf(stderr, "viewchunks: chunk %d,%d room %d src %d sets %02X pair %02X level %d layers %d\n", cx, cy, room[cy][cx], s,
			        chunk_sets(cx, cy, areaCur) & 0xFF, chunk_pair(cx, cy, areaCur) & 0xFF, chunk_level(cx, cy, areaCur), labels[cy][cx].layers);
		}
	snprintf(dbg_check_result, 400, "viewchunks: frame %ld area %d room %d..%d x %d..%d loaded %04X %04X: %d not drawn, %d live, %d decoded (%d set pairs cached)",
	         frameCount, areaCur, roomX0, roomX1, roomY0, roomY1, GFX_SET_A, GFX_SET_B, n[0], n[1], n[2], nCache);
	fprintf(stderr, "%s\n", dbg_check_result);
}

/* viewprobe: where the game's camera would settle for a wanted centre */
int view_camera_settle(int *x, int *y) { return chunk_level(floordiv(*x, 240), floordiv(*y, 160), areaCur) != 15; }
/* viewprobe / teleport: is a global pixel in the drawn room */
int view_shown_at(int gx, int gy) { return in_extent(gx, gy); }
/* overlays (ui.cpp): 1 in the room, -1 unknown */
int view_cell(int gx, int gy) { return roomX1 < 0 ? -1 : in_extent(gx, gy); }
int view_chunk_src(int cx, int cy) {
	if (cx < 0 || cy < 0 || cx >= 128 || cy >= 128) return -2;
	const struct Look *K = look_at(cx, cy);
	return K ? K->src : -1;
}
int view_crop_rect(float *l, float *t, float *r, float *b) {
	if (!view_active || roomX1 < 0) return 0;
	*l = extL; *t = extT; *r = extR; *b = extB;
	return 1;
}

/* (debug) a parallax layer's whole art as the game has it now (its tiles and
   palette in video memory), 0xFF00FF where transparent, and its scroll
   numbers: MMZ_DUMP_BG with the shots route command */
int view_dump_bg(int bg, u32 **out, int *w, int *h, char *info, unsigned long n) {
	if (bg < 1 || bg > 3 || !layers[bg].on || !layers[bg].backdrop) return 0;
	const struct Layer *L = &layers[bg];
	int W = L->w * 240, H = L->h * 160;
	u32 *b = malloc((size_t)W * H * 4);
	if (!b) return 0;
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			u16 e; int fy;
			u32 c = 0xFF00FF;
			if (native_entry(L, x, y, &e, &fy)) {
				u16 p = tile_pixel(e, L->charBase, x & 7, fy);
				if (p != TRANSPARENT) c = (u32)(p & 31) << 19 | (u32)((p >> 5) & 31) << 11 | (u32)((p >> 10) & 31) << 3;
			}
			b[y * W + x] = c;
		}
	const u8 *s = (const u8 *)(uintptr_t)(STAGE_LAYERS + L->idx * 0x70);
	const s32 *pos = (const s32 *)(s + 0x34), *sc = (const s32 *)(s + 0x44), *of = (const s32 *)(s + 0x4C);
	snprintf(info, n, "bg=%d idx=%d W=%d H=%d Lx=%d Ly=%d pos=%d,%d scale=%d,%d off=%d,%d prio=%d gbaOn=%d gba=%d,%d ext=%d,%d,%d,%d area=%d,%d\n",
		bg, L->idx, W, H, (int)L->x, (int)L->y, (int)pos[0], (int)pos[1], (int)sc[0], (int)sc[1], (int)of[0], (int)of[1],
		L->prio, L->gbaOn, (int)gbaGX, (int)gbaGY, (int)extL, (int)extT, (int)extR, (int)extB, (int)areaPxL, (int)areaPxT);
	*out = b; *w = W; *h = H;
	return 1;
}
