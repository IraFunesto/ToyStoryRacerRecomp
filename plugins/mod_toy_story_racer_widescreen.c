#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu_state.h"
#include "mod_plugins.h"
#include "mod_memory.h"

/* Toy Story Racer widescreen: one opt-in feature with an "aspect" choice.
 * Fit starts from 16:9 and follows the window shape with no upper limit.
 * Fixed views use the same native-wide renderer. */
#define PKG "toystoryracer.widescreen"
#define FEATURE "widescreen"

/* The runtime only lets the driver vsync when the monitor refresh equals the
 * guest rate (within 2%); on a 120/144/165 Hz panel it presents unsynced and
 * fast motion tears. Keep the swap synced anyway: the runtime's wall-clock
 * pacer still holds the game speed and every frame waits for the next panel
 * refresh. OpenGL only (a no-op without a GL context). Not part of the mod
 * API, but this trusted plugin is linked into the same executable and VBlank
 * callbacks run on the thread that owns the GL context. */
extern void gl_renderer_set_swap_interval(int interval);
#define VSYNC_REASSERT_VBLANKS 60u
static int s_force_vsync = 0;
static uint32_t s_vblank;

/* CPU overclock (psx_cycles.c, percent). The wider view makes the game build
 * more geometry per frame; in two-player races the stock CPU time no longer
 * fits a frame and the game drops below 25 fps. Devices keep real time, so
 * game speed and music are unchanged; only the CPU gets more time per frame. */
extern uint32_t g_psx_cpu_overclock_pct;
extern uint32_t g_psx_cpu_overclock_override;   /* debug server, 0 = none */
/* Only races need it. Menus wait in tight loops, so an overclock there only
 * costs host time (at 400% the menus slowed down). A race draws its progress
 * bar every frame (also before the start and in split screen); the overclock
 * follows that and drops back to 100% within a second of leaving it.
 * Two-player Andy's House behind the sofa needs about 600% for 25 fps
 * (300%: 17, 500%: 24, 700%: 25); the recompiled code keeps up with that. */
#define OVERCLOCK_HOLD_VBLANKS 50u
static uint32_t s_overclock_pct = 100u;
static uint32_t s_last_race_vblank;
static int s_race_seen = 0;

/* Music changes. When the race music switches (countdown, laps) the game
 * pauses the CD and its main loop waits for the drive's "paused" reply, which
 * on hardware takes about two video frames: the game drops one frame each
 * time (the small hitch about two seconds into a race). cdrom.c lets a mod
 * cap that wait; 5000 cycles is what the drive answers when already paused.
 * Measured in 2P races: 2-3 hitches per 25 s with the hardware wait, 0 with
 * the cap. */
extern int g_psx_cd_pause_cycles_cap;

/* Native scenery renderer (tsr_native_scene.c), hooked at the section draw. */
#define SECTION_DRAW_FN 0x80043538u
void tsr_native_scene_section_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_scene_builder_entry(struct CPUState *cpu, uint32_t address);
void tsr_native_scene_debug_vblank(void);
unsigned tsr_native_scene_debug_byte(unsigned off);
void tsr_native_model_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_sprite_list_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_sprite_queue(struct CPUState *cpu, uint32_t address);
void tsr_native_particles_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_shadows_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_camera_update(struct CPUState *cpu, uint32_t address);
void tsr_native_path_point(struct CPUState *cpu, uint32_t address);
int tsr_native_sky_draw(struct CPUState *cpu);
void tsr_native_crates_draw(struct CPUState *cpu, uint32_t address);
void tsr_native_antennas_draw(struct CPUState *cpu, uint32_t address);
#define SECTION_LIST_FN 0x80011568u   /* per-view visible-section builder (races) */
#define SECTION_LIST_FN2 0x80010000u  /* the same, levels without areas */
void tsr_native_scene_activate(int enabled, int draw_distance);
int g_tsr_racing;   /* read by the native scenery renderer */
/* Files loaded by name so far (the loader 0x80064D18 counts them; the game
 * never reads it): 5 and more once the power-on logos are over. */
#define INTRO_STAGE 0x800A96B8u
#define PREVIEW_PATH 0x800CCEF4u   /* the track preview's camera path, 0 otherwise */

/* Frame rate: game.toml makes the main loop's wait threshold (VBlanks per
 * frame, 2 = 25 fps on PAL) the first mod-memory word + 3; the game is
 * delta-timed, so 1 VBlank per frame (50 fps PAL, 60 NTSC) keeps the game
 * speed. The word is (re)written every VBlank: -2, everywhere and with any
 * number of players (it was an option; now always on). A frame that needs
 * longer simply takes two VBlanks, as before. */
#define FPS_WORD_ADDR 0x9F000000u
static uint32_t s_fps_word;
static int s_fps50, s_fps50_2p;   /* 50 fps; also in two-player races */
#define CD_PAUSE_FAST_CYCLES 5000

/* ---- race progress bar (HUD) size ---------------------------------------- */

/* The only in-race HUD is the progress bar at the bottom centre: a rope of
 * SPRTs and the racers' faces, flag and position label above it.
 *   0x80038364  draws the faces/flag/label (POLY_FT4 quads, built inline)
 *   0x80039E30  draws the rope: eight segments and two end caps, each through
 *               DrawSprite 0x8004DE64(x, y, u, v, w, h, r, g, b, tpage index,
 *               clut offset, mode, ot) -- a DR_TPAGE plus a 1:1 SPRT.
 * The master HUD routine calls the first and then the second, so the packets
 * written between their entries are the faces. A SPRT cannot be scaled, so a
 * rope segment is drawn here as a POLY_FT4 and the game's own call is left to
 * emit its DR_TPAGE and a zero-size (invisible) SPRT. Everything shrinks
 * about the bar's centre (x 256) and its base line (the rope function's
 * "addiu s3,zero,base" immediate, 207 or 215 with the lower-bar patch). */
#define HUD_FACES_FN    0x80038364u
#define HUD_ROPE_FN     0x80039E30u
#define HUD_ROPE_END    0x8003A048u
#define HUD_ROPE_BASE   0x80039E40u   /* addiu s3,zero,base */
#define HUD_FACES_BASE  0x80037F68u   /* addiu t1,zero,base: the faces' */
#define HUD_ROPE_BASE2  0x80039E68u   /* addiu s3,zero,base of two-player races
                                       * (the bar between the views) */
#define DRAW_SPRITE_FN  0x8004DE64u
#define PRIM_CURSOR     0x800A9F4Cu   /* next free primitive */
#define PRIM_LIMIT      0x800A9DF8u   /* end of the current primitive buffer */
#define SPLIT_SCREEN    0x800A9D34u   /* byte, nonzero in two-player races */
#define TPAGE_TABLE     0x800DB070u   /* 16-byte entries: tpage, clut */
#define HUD_CENTRE_X    256

static int s_hud_percent = 100;
/* The bar's place (option minimap_position). The program is built with the
 * lower one, BAR_LOWER lines under the disc's; the disc's is a shift of the
 * drawn bar. (It was two words written into the program: their page then ran
 * interpreted, a few thousand cycles a frame other than on a PC without them,
 * and online a file that took several frames to unpack was ready a frame
 * earlier on one PC: the games parted.) */
#define BAR_LOWER 8
static int s_bar_lower = 1;
static uint32_t s_faces_start;        /* prim cursor at HUD_FACES_FN entry */

static int ram_address(uint32_t a) {
    a &= 0x1FFFFFFFu;
    return a >= 0x10000u && a < 0x200000u;
}

int tsr_online_local_view(void);
/* three players on one PC: the bar into the free quarter (tsr_online.c) */
int tsr_quad_bar_offset(int* dx, int* dy, int* from_left);
static int hud_active(void) {
    return s_hud_percent < 100 || tsr_online_local_view() >= 0 || tsr_quad_bar_offset(NULL, NULL, NULL) ||
           (!s_bar_lower && psx_mod_read_byte(SPLIT_SCREEN) == 0u);
}

/* the bar's base line: the bottom of the screen, or between the two views
 * (shrunk about that line it stays between them). Online each PC shows only
 * its own player's view full screen: the bar moves down to the one-player
 * line (s_hud_shift). */
static int32_t s_hud_shift, s_hud_dx;
static int32_t scale_round(int32_t v);
#define HUD_SLIDE_X 0x800A9B78u   /* halfword: the bar sliding in from the right at the start (512 -> 0) */
/* the two-player base as the program runs it, when a recompiler patch
 * changed it (PAL 60 Hz: 128 -> 120; the RAM still holds the disc's word) */
int32_t g_tsr_rope_base2;
int32_t g_tsr_rope_base1;   /* the same for one player's (the lower one) */
static int32_t hud_base_y(void) {
    const int split = psx_mod_read_byte(SPLIT_SCREEN) != 0u;
    const int32_t low = g_tsr_rope_base1 ? g_tsr_rope_base1 : (int16_t)psx_mod_read_half(HUD_ROPE_BASE) + BAR_LOWER, disc = low - BAR_LOWER;
    const int32_t two = g_tsr_rope_base2 ? g_tsr_rope_base2 : (int16_t)psx_mod_read_half(HUD_ROPE_BASE2);
    s_hud_shift = split ? (tsr_online_local_view() >= 0 ? disc + (s_bar_lower ? scale_round(BAR_LOWER) : 0) - two : 0)
                        : s_bar_lower ? 0 : -BAR_LOWER;
    int dx = 0, dy = 0, from_left = 0;
    if (tsr_quad_bar_offset(&dx, &dy, &from_left)) s_hud_shift += dy;
    /* in a quarter on the left the bar slides in from the left edge */
    if (from_left) dx -= scale_round(2 * (int16_t)psx_mod_read_half(HUD_SLIDE_X));
    s_hud_dx = dx;
    return split ? two : s_bar_lower ? disc : low;
}

static int32_t scale_round(int32_t v) {
    int32_t q = v * s_hud_percent;
    return q >= 0 ? (q + 50) / 100 : -((-q + 50) / 100);
}

/* Edges, not lengths, are scaled so pieces that share an edge stay flush. */
static int32_t scale_x(int32_t x) { return HUD_CENTRE_X + scale_round(x - HUD_CENTRE_X) + s_hud_dx; }
static int32_t scale_y(int32_t y, int32_t base) { return base + scale_round(y - base) + s_hud_shift; }

/* libgpu AddPrim: link packet p in front of the OT slot. */
static void add_prim(uint32_t ot, uint32_t p) {
    uint32_t pt = psx_mod_read_word(p), ott = psx_mod_read_word(ot);
    psx_mod_write_word(p, (pt & 0xFF000000u) | (ott & 0x00FFFFFFu));
    psx_mod_write_word(ot, (ott & 0xFF000000u) | (p & 0x00FFFFFFu));
}

static void tsr_faces_entry(struct CPUState* cpu, uint32_t address) {
    (void)cpu; (void)address;
    s_last_race_vblank = s_vblank;
    s_race_seen = 1;
    s_faces_start = hud_active() ? psx_mod_read_word(PRIM_CURSOR) : 0u;
}

static void scale_xy_word(uint32_t a, int32_t base) {
    uint32_t w = psx_mod_read_word(a);
    int32_t x = (int16_t)(w & 0xFFFFu), y = (int16_t)(w >> 16);
    x = scale_x(x);
    y = scale_y(y, base);
    psx_mod_write_word(a, ((uint32_t)y << 16) | ((uint32_t)x & 0xFFFFu));
}

/* Scale every 2D packet the faces routine wrote. Only packets around the bar
 * move: the routine may also draw labels elsewhere on screen. */
static void scale_faces(uint32_t start, uint32_t end) {
    int32_t base = hud_base_y();
    uint32_t a = start;
    for (int guard = 0; a < end && guard < 512; ++guard) {
        uint32_t len = psx_mod_read_byte(a + 3u);
        uint32_t next = a + 4u + 4u * len;
        if (len == 0u || len > 16u || next > end) { a = next; if (len > 16u) break; continue; }
        uint32_t cmd = psx_mod_read_byte(a + 7u);
        uint32_t offs[4];
        int n = 0, tile = 0;
        switch (cmd & 0xFCu) {
        case 0x20: offs[0] = 8; offs[1] = 12; offs[2] = 16; n = 3; break;
        case 0x24: offs[0] = 8; offs[1] = 16; offs[2] = 24; n = 3; break;
        case 0x28: offs[0] = 8; offs[1] = 12; offs[2] = 16; offs[3] = 20; n = 4; break;
        case 0x2C: offs[0] = 8; offs[1] = 16; offs[2] = 24; offs[3] = 32; n = 4; break;
        case 0x30: offs[0] = 8; offs[1] = 16; offs[2] = 24; n = 3; break;
        case 0x34: offs[0] = 8; offs[1] = 20; offs[2] = 32; n = 3; break;
        case 0x38: offs[0] = 8; offs[1] = 16; offs[2] = 24; offs[3] = 32; n = 4; break;
        case 0x3C: offs[0] = 8; offs[1] = 20; offs[2] = 32; offs[3] = 44; n = 4; break;
        case 0x60: offs[0] = 8; n = 1; tile = 1; break;
        default: break;
        }
        if (n && 4u + 4u * len >= offs[n - 1] + 4u) {
            int32_t ymin = 0x7FFF, ymax = -0x8000;
            for (int i = 0; i < n; ++i) {
                int32_t y = (int16_t)psx_mod_read_half(a + offs[i] + 2u);
                if (y < ymin) ymin = y;
                if (y > ymax) ymax = y;
            }
            int32_t cy = (ymin + ymax) / 2;
            if (cy >= base - 48 && cy <= base + 24) {
                if (tile) {
                    int32_t x = (int16_t)psx_mod_read_half(a + 8u);
                    int32_t y = (int16_t)psx_mod_read_half(a + 10u);
                    int32_t w = psx_mod_read_half(a + 12u), h = psx_mod_read_half(a + 14u);
                    int32_t x0 = scale_x(x), x1 = scale_x(x + w);
                    int32_t y0 = scale_y(y, base), y1 = scale_y(y + h, base);
                    psx_mod_write_half(a + 8u, (uint16_t)x0);
                    psx_mod_write_half(a + 10u, (uint16_t)y0);
                    psx_mod_write_half(a + 12u, (uint16_t)(x1 - x0));
                    psx_mod_write_half(a + 14u, (uint16_t)(y1 - y0));
                } else {
                    for (int i = 0; i < n; ++i) scale_xy_word(a + offs[i], base);
                }
            }
        }
        a = next;
    }
}

static void tsr_rope_entry(struct CPUState* cpu, uint32_t address) {
    (void)cpu; (void)address;
    uint32_t start = s_faces_start;
    s_faces_start = 0u;
    if (!start || !hud_active()) return;
    uint32_t end = psx_mod_read_word(PRIM_CURSOR);
    if (!ram_address(start) || !ram_address(end) || end <= start ||
        end - start > 0x2000u)
        return;
    scale_faces(start, end);
}

/* Rope segment: draw it as a scaled POLY_FT4 and turn the game's SPRT into a
 * zero-size one. The game's DR_TPAGE still runs first (it is linked in front
 * of both), so the texture page and blending are the stock ones. */
/* ---- menu prompts: anchor to the screen edges -----------------------------
 * The menus' button prompts (BACK / CONTINUE / character / track names around
 * the pad buttons, one per player) are drawn by the menu UI 0x80034E0C through
 * the generic text/icon drawer 0x80033A84. Each element drawn from the menu UI
 * is tagged as HUD anchored to the side of the screen it sits on (centre within
 * +-8% left alone), so the native-wide compositor moves it out with the
 * widescreen reveal, keeping the 4:3 layout's distance from the edge. */
#define UI_TEXT_FN   0x80033A84u
#define UI_MENU_FN   0x80034E0Cu
#define UI_MENU_END  0x800366CCu
/* The collectibles counter (army man + "0/200" + timer, bottom right, sliding
 * in from off screen) of 0x8003A048: always anchored right. */
#define UI_COUNTER_FN   0x8003A048u
#define UI_COUNTER_END  0x8003A420u
#define UI_ICON_FN      0x8004E28Cu
#define UI_CLOCK_RA     0x8003F288u
#define UI_PAUSE_RA     0x8003BB94u   /* "PAUSA" (text drawer caller) */
#define UI_FLAG_RA1     0x8003E850u   /* track preview flags (icon drawer callers) */
#define UI_FLAG_RA2     0x8003E9D4u
#define UI_GLOVE_RA1    0x8003E8D4u   /* battle preview gloves (text drawer callers) */
#define UI_GLOVE_RA2    0x8003EA5Cu
#define UI_SOLDIER_RA   0x8003D634u   /* winner screen army man (icon drawer caller) */
static uint32_t s_ui_start;
static int s_ui_pending, s_ui_edge;   /* edge: 0 = by position, else forced */
static uint32_t s_ui_str;   /* string of the pending menu element */
static uint32_t s_ui_maxlen;
static int s_ui_pause;   /* the pending element is "PAUSA" */
static int s_ui_num;     /* the pending element is a prompt's player number */
static int s_ui_legal;   /* the start screen's legal text / PREMI START */
static int s_ui_right;   /* level select's collectibles counter: anchored right */
static uint32_t s_sky_vb = 0x80000000u;   /* VBlank of the last cloud sky (title, level select) */
static int sky_recent(void) { return s_vblank - s_sky_vb < 30u; }
/* Front-end screens (title, menus, character and level select): not a race,
 * not the track preview (its camera flies a path). */
static int menu_screen(void) {
    return !g_tsr_racing && psx_mod_read_word(PREVIEW_PATH) == 0u;
}
static uint32_t s_levels_vb = 0x80000000u;   /* VBlank of the last levels-available line */
#define UI_NUMBER_RA 0x80036188u
static int s_ui_scale_mid;   /* an unanchored element that still shrinks */
static uint32_t s_ui_res_ra; /* ... its caller (text or icon) */
static int s_ui_results;     /* ... about the screen's centre (results screens) */
#define RESULTS_CENTRE_Y 128   /* icon elements: bytes to take at most */
/* Button clusters of this frame's prompts (the pad glyphs 'x' 't' 'o' 's'
 * are drawn first): the texts around a cluster take its side, so a whole
 * prompt moves together even when an animated label crosses the middle. */
static int32_t s_cl_x[4];
static int s_cl_edge[4], s_ncl;
static int32_t s_cl_y[4];   /* cluster centre y (its glyphs) */
static int32_t s_rz[8][4];   /* right-anchored zones of the frame: x0 x1 y0 y1 */
static int s_rz_n;
static int32_t s_rz_ay;   /* the counter's vertical anchor this frame */
static uint32_t s_rz_ot;
static uint32_t s_cl_frame_buf;

/* The frame's anchored packets, re-tagged every VBlank: the compositor drops
 * a tag after a few frames, and while the game saves or loads (memory card)
 * it shows the same frame for longer, which then slid back to 4:3. The list
 * restarts at each DrawOTag. */
static uint32_t s_tagged[256];
static int8_t s_tagged_edge[256];
static int s_ntagged;
static void ui_tag(uint32_t p, int edge) {
    psx_mod_tag_hud_primitive(p, edge);
    if (edge && s_ntagged < 256) { s_tagged[s_ntagged] = p; s_tagged_edge[s_ntagged] = (int8_t)edge; s_ntagged++; }
}
static void ui_tags_refresh(void) {
    for (int i = 0; i < s_ntagged; i++) psx_mod_tag_hud_primitive(s_tagged[i], s_tagged_edge[i]);
}
/* Untag the last frame's elements: once they are gone (a screen
 * transition), other packets (the transition's star) take their addresses. */
static uint32_t s_ui_done_fb;   /* frame buffer of the last processed (or cleared) frame */
static void ui_tags_clear(void) {
    for (int i = 0; i < s_ntagged; i++) psx_mod_tag_hud_primitive(s_tagged[i], 0);
    s_ntagged = 0;
}

static int prim_x_range(uint32_t p, int32_t *lo, int32_t *hi) {
    uint32_t cmd = psx_mod_read_word(p + 4u) >> 24;
    static const uint8_t off_ft[] = { 8, 16, 24, 32 }, off_gt[] = { 8, 20, 32, 44 },
                         off_f[] = { 8, 12, 16, 20 };
    const uint8_t *o; int n;
    if (cmd >= 0x20u && cmd < 0x40u) {
        int quad = (cmd & 0x08u) != 0, tex = (cmd & 0x04u) != 0, gour = (cmd & 0x10u) != 0;
        n = quad ? 4 : 3;
        o = gour ? (tex ? off_gt : off_ft) : (tex ? off_ft : off_f);
        if (gour && !tex) o = off_ft;   /* G3/G4: colour, xy pairs */
    } else if (cmd >= 0x60u && cmd < 0x80u) {
        n = 1; o = off_ft;
    } else {
        return 0;
    }
    for (int k = 0; k < n; k++) {
        int32_t x = (int16_t)psx_mod_read_half(p + o[k]);
        if (x < *lo) *lo = x;
        if (x > *hi) *hi = x;
    }
    return 1;
}

/* A drawing primitive's bounding box (0 for packets without vertices). */
static int prim_box(uint32_t p, int32_t *x0, int32_t *x1, int32_t *y0, int32_t *y1) {
    uint32_t cmd = psx_mod_read_word(p + 4u) >> 24;
    static const uint8_t off_ft[] = { 8, 16, 24, 32 }, off_gt[] = { 8, 20, 32, 44 },
                         off_f[] = { 8, 12, 16, 20 };
    const uint8_t *o; int n;
    if (cmd >= 0x20u && cmd < 0x40u) {
        int quad = (cmd & 0x08u) != 0, tex = (cmd & 0x04u) != 0, gour = (cmd & 0x10u) != 0;
        n = quad ? 4 : 3;
        o = gour ? (tex ? off_gt : off_ft) : (tex ? off_ft : off_f);
    } else if (cmd >= 0x60u && cmd < 0x80u) {
        n = 1; o = off_ft;
    } else {
        return 0;
    }
    *x0 = *y0 = 0x7FFF; *x1 = *y1 = -0x7FFF;
    for (int k = 0; k < n; k++) {
        int32_t x = (int16_t)psx_mod_read_half(p + o[k]);
        int32_t y = (int16_t)psx_mod_read_half(p + o[k] + 2u);
        if (x < *x0) *x0 = x; if (x > *x1) *x1 = x;
        if (y < *y0) *y0 = y; if (y > *y1) *y1 = y;
    }
    return 1;
}

/* HUD size option for the edge-anchored menu elements: shrink each packet
 * toward the screen corner it is anchored to (x toward its edge, y toward
 * the nearer of top/bottom), as the race HUD shrinks toward its corner. */
/* Menu elements: 85% of the race HUD size (they are bigger than the HUD). */
#define MENU_HUD_PERCENT (s_hud_percent * 85 / 100)
static void scale_packet_at(uint32_t p, int32_t ax, int32_t ay);
/* Packets the menu element code scaled this frame (the level select's scene
 * pass leaves them alone): open addressing, emptied per processed frame. */
#define TOUCH_SLOTS 1024u
static uint32_t s_touch[TOUCH_SLOTS];
static void touch_clear(void) { memset(s_touch, 0, sizeof s_touch); }
static void touch_add(uint32_t p) {
    for (uint32_t i = (p >> 2) & (TOUCH_SLOTS - 1u), n = 0; n < TOUCH_SLOTS; n++, i = (i + 1u) & (TOUCH_SLOTS - 1u)) {
        if (s_touch[i] == p) return;
        if (!s_touch[i]) { s_touch[i] = p; return; }
    }
}
static int touched(uint32_t p) {
    for (uint32_t i = (p >> 2) & (TOUCH_SLOTS - 1u), n = 0; n < TOUCH_SLOTS; n++, i = (i + 1u) & (TOUCH_SLOTS - 1u)) {
        if (s_touch[i] == p) return 1;
        if (!s_touch[i]) return 0;
    }
    return 0;
}
static void scale_packet(uint32_t p, int edge, int32_t ay) {
    int32_t w = (int32_t)psx_mod_display_width();
    if (w <= 0) w = 512;
    scale_packet_at(p, edge < 0 ? 0 : w, ay);
}
static void scale_packet_at(uint32_t p, int32_t ax, int32_t ay) {
    touch_add(p);
    uint32_t cmd = psx_mod_read_word(p + 4u) >> 24;
    static const uint8_t off_ft[] = { 8, 16, 24, 32 }, off_gt[] = { 8, 20, 32, 44 },
                         off_f[] = { 8, 12, 16, 20 };
    const uint8_t *o; int n;
    if (cmd >= 0x20u && cmd < 0x40u) {
        int quad = (cmd & 0x08u) != 0, tex = (cmd & 0x04u) != 0, gour = (cmd & 0x10u) != 0;
        n = quad ? 4 : 3;
        o = gour ? (tex ? off_gt : off_ft) : (tex ? off_ft : off_f);
    } else if (cmd >= 0x40u && cmd < 0x60u && !(cmd & 0x08u)) {
        n = 2; o = (cmd & 0x10u) ? off_ft : off_f;
    } else {
        return;   /* sprites: their size cannot follow */
    }
    for (int k = 0; k < n; k++) {
        int32_t x = (int16_t)psx_mod_read_half(p + o[k]);
        int32_t y = (int16_t)psx_mod_read_half(p + o[k] + 2u);
        x = ax + (x - ax) * MENU_HUD_PERCENT / 100;
        y = ay + (y - ay) * MENU_HUD_PERCENT / 100;
        psx_mod_write_half(p + o[k], (uint16_t)x);
        psx_mod_write_half(p + o[k] + 2u, (uint16_t)y);
    }
}

static int32_t anchor_y(int32_t cy) {
    int32_t h = (int32_t)psx_mod_display_height();
    if (h <= 0 || h > 256) h = 256;   /* the menus draw in a 256-line frame */
    return cy < h / 2 ? 0 : h;
}

/* Find the packets an element wrote between start and end. Their sizes vary
 * and the game links them later, so recognise packet starts: a plausible
 * word count, a GPU primitive or draw-mode command, and a link pointing into
 * the frame's OT (base at 0x800A9B10) or into the element itself. */
#define UI_OT_ENTRIES 2200u
static int ui_collect(uint32_t start, uint32_t end, uint32_t *pk, int max) {
    uint32_t ot = psx_mod_read_word(0x800A9B10u) & 0x00FFFFFFu;
    int n = 0;
    for (uint32_t a = start; a + 8u <= end && n < max; ) {
        uint32_t tag = psx_mod_read_word(a), words = tag >> 24, nxt = tag & 0x00FFFFFFu;
        uint32_t cmd = psx_mod_read_word(a + 4u) >> 24;
        int okcmd = (cmd >= 0x20u && cmd < 0x80u) || (cmd >= 0xE1u && cmd <= 0xE6u);
        /* the link: an OT entry, or any packet of this frame's buffer
         * (an element links to whatever its OT entry held before) */
        uint32_t buf = psx_mod_read_word(0x800A9E34u) & 0x00FFFFFFu;
        uint32_t lim = psx_mod_read_word(PRIM_LIMIT) & 0x00FFFFFFu;
        int oklink = (nxt >= ot && nxt < ot + UI_OT_ENTRIES * 4u) ||
                     (nxt >= buf && nxt < lim && (nxt & 3u) == 0u);
        if (words >= 1u && words <= 16u && okcmd && (oklink || nxt == 0u || a == start) &&
            a + (words + 1u) * 4u <= end) {
            pk[n++] = a;
            a += (words + 1u) * 4u;
        } else {
            a += 4u;
        }
    }
    return n;
}

/* ---- deferred menu element processing ------------------------------------
 * Every element drawn by the hooked UI calls is recorded while the frame is
 * built and processed when the frame is complete (DrawOTag, or the next
 * frame starting in the other buffer), so which screen it is (character
 * select or not) is decided from the whole frame, never from draw order or
 * the previous frame. Menu prompt parts carry their prompt's own centre
 * (from the drawer's arguments): each prompt moves and shrinks as one. */
typedef struct {
    uint32_t start, end, ot, ra;
    int8_t edge;
    uint8_t num, pause, mid, right, has_c, res;
    int16_t res_dy;   /* results screens: moved this much more (results_travel) */
    int16_t pcx, pcy;
    int8_t rdx, rdy;   /* the part's offset direction from its prompt's centre */
} UiEl;
static UiEl s_el[192];
static int s_nel, s_f_num, s_f_levels, s_f_lvsel;
static uint32_t s_el_fb;
static int s_ui_has_c, s_ui_lvsel;
static uint32_t s_ui_ra;   /* the pending element's caller */   /* the pending element: level select only */
static int16_t s_ui_pcx, s_ui_pcy;
static int8_t s_ui_rdx, s_ui_rdy;
static void ui_process_frame(void);
static int particle_at(uint32_t p);
static void particle_touch(void);

/* The level select's stack (blocks, star) above the 4:3 screen: the icon
 * drawer culls an icon wholly above line 0, but the shrunk scene shows more
 * of the stack above. Such a call is drawn lower by s_ui_yshift lines (past
 * the cull) and its packet moved back up as soon as it is made. */
#define LVSEL_FN_LO 0x8003EF24u   /* the level select's drawing (stack, star, cards) */
#define LVSEL_FN_HI 0x8003FE80u
static int32_t s_ui_yshift;
static void move_packet(uint32_t p, int32_t dx, int32_t dy);
/* The results screens' heads (0x80038364, with their labels) come in from
 * (256, 300), below the screen, and leave to it, in a straight line: standings
 * mode 0x800A9CF2 = 1 and 5, timer 0x800A97A0, 60 ticks (50 at 50 Hz). The
 * game stops drawing a head once it is past the screen's bottom; the screen
 * shrunk about its centre showed that well inside it: the heads appeared and
 * vanished in full view. The whole way is made longer by what the shrink took
 * off its far end (nothing at rest), so they pass the bottom where the game
 * thinks they do. */
#define RESULTS_AWAY_Y 300
static int32_t results_travel(uint32_t ra) {
    if (ra < 0x80038364u || ra >= 0x80039D04u) return 0;
    const int mode = (int16_t)psx_mod_read_half(0x800A9CF2u);
    if (mode != 1 && mode != 5) return 0;
    const uint32_t h = psx_mod_display_height();
    const int32_t ticks = h && h <= 240u ? 60 : 50;
    int32_t t = (int32_t)psx_mod_read_word(0x800A97A0u);
    t = t < 0 ? 0 : t > ticks ? ticks : t;
    if (mode == 1) t = ticks - t;
    return (RESULTS_AWAY_Y - RESULTS_CENTRE_Y) * (100 - MENU_HUD_PERCENT) / 100 * t / ticks;
}
static void ui_flush(void) {
    /* a new frame without particles must not keep its buffer's old ones */
    particle_touch();
    if (!s_ui_pending) return;
    s_ui_pending = 0;
    uint32_t start = s_ui_start, end = psx_mod_read_word(PRIM_CURSOR);
    if (s_ui_yshift) {
        uint32_t pk[8];
        const uint32_t e2 = end > start + 64u ? start + 64u : end;
        const int n = ram_address(start) && ram_address(e2) && e2 > start ? ui_collect(start, e2, pk, 8) : 0;
        /* the icon's own quad only (the star's rope, drawn next by other
         * code, follows it in the buffer) */
        for (int k = 0; k < n; k++)
            if (((psx_mod_read_word(pk[k] + 4u) >> 24) & 0xFCu) == 0x2Cu) { move_packet(pk[k], 0, -s_ui_yshift); break; }
        s_ui_yshift = 0;
    }
    /* an icon is one packet (+ its draw mode): do not take in whatever other
     * code draws next (the preview's letter-by-letter titles) */
    if (s_ui_maxlen && end > start + s_ui_maxlen) end = start + s_ui_maxlen;
    s_ui_maxlen = 0;
    UiEl e;
    e.res_dy = (int16_t)(s_ui_results ? results_travel(s_ui_res_ra) : 0);
    e.ra = s_ui_ra; e.start = start; e.end = end; e.ot = psx_mod_read_word(0x800A9B10u);
    e.edge = (int8_t)s_ui_edge; e.num = (uint8_t)s_ui_num; e.pause = (uint8_t)s_ui_pause;
    e.mid = (uint8_t)s_ui_scale_mid; e.right = (uint8_t)s_ui_right;
    e.has_c = (uint8_t)s_ui_has_c; e.pcx = s_ui_pcx; e.pcy = s_ui_pcy;
    e.rdx = s_ui_rdx; e.rdy = s_ui_rdy; e.res = (uint8_t)s_ui_results;
    s_ui_num = 0; s_ui_pause = 0; s_ui_scale_mid = 0; s_ui_right = 0; s_ui_has_c = 0;
    s_ui_results = 0;
    /* a new frame in the other buffer: the recorded one is complete */
    uint32_t fb = psx_mod_read_word(0x800A9E34u);
    if (s_nel && fb != s_el_fb) ui_process_frame();
    /* the same buffer drawn again from its start: the game threw the frame
     * it was building away and builds it again over the same addresses (the
     * end-of-race camera cuts). The earlier records now point at the new
     * packets and would be processed twice (smaller, shifted prompts). */
    else if (s_nel && start < s_el[s_nel - 1].start) {
        s_nel = 0; s_f_num = 0; s_f_levels = 0; s_f_lvsel = 0;
        s_rz_n = 0;
    }
    s_el_fb = fb;
    if (e.num) s_f_num = 1;
    if (s_ui_lvsel) s_f_lvsel = 1;
    s_ui_lvsel = 0;
    if (s_nel < 192) s_el[s_nel++] = e;
}

#define PROMPT_SPREAD 20   /* percent */
static void move_packet(uint32_t p, int32_t dx, int32_t dy) {
    uint32_t cmd = psx_mod_read_word(p + 4u) >> 24;
    static const uint8_t off_ft[] = { 8, 16, 24, 32 }, off_gt[] = { 8, 20, 32, 44 },
                         off_f[] = { 8, 12, 16, 20 };
    const uint8_t *o; int n;
    if (cmd >= 0x20u && cmd < 0x40u) {
        int quad = (cmd & 0x08u) != 0, tex = (cmd & 0x04u) != 0, gour = (cmd & 0x10u) != 0;
        n = quad ? 4 : 3;
        o = gour ? (tex ? off_gt : off_ft) : (tex ? off_ft : off_f);
    } else if (cmd >= 0x40u && cmd < 0x60u && !(cmd & 0x08u)) {
        n = 2; o = (cmd & 0x10u) ? off_ft : off_f;
    } else if (cmd >= 0x60u && cmd < 0x80u) {
        n = 1; o = off_f;   /* sprites/rectangles: the top-left corner */
    } else {
        return;
    }
    for (int k = 0; k < n; k++) {
        psx_mod_write_half(p + o[k], (uint16_t)((int16_t)psx_mod_read_half(p + o[k]) + dx));
        psx_mod_write_half(p + o[k] + 2u, (uint16_t)((int16_t)psx_mod_read_half(p + o[k] + 2u) + dy));
    }
}

static int s_scene;   /* this frame is the level select's (its dresser is drawn) */
static void ui_process(const UiEl *el, int charsel) {
    uint32_t start = el->start, end = el->end;
    if (!ram_address(start) || !ram_address(end) || end <= start || end - start > 0x2000u) return;
    uint32_t pk[128];
    int n = ui_collect(start, end, pk, 128);
    if (n <= 0) return;
    /* the falling stars and snow are drawn while a prompt is still being
     * recorded (the race-end "CONTINUA" prompt): never part of an element,
     * or those near it shrank and moved with it */
    {
        int m = 0;
        for (int k = 0; k < n; k++) {
            if (!particle_at(pk[k])) pk[m++] = pk[k];
        }
        n = m;
        if (n <= 0) return;
    }
    if (el->has_c) {
        /* a prompt part is a few small glyphs around its prompt's centre:
         * whatever the game draws next (the screen transition's star) is
         * not taken in with it */
        int m = 0, last = -1;
        for (int k = 0; k < n; k++) {
            int32_t x0, x1, y0, y1;
            if (!prim_box(pk[k], &x0, &x1, &y0, &y1)) { pk[m++] = pk[k]; continue; }
            int32_t dx = (x0 + x1) / 2 - el->pcx, dy = (y0 + y1) / 2 - el->pcy;
            /* labels as wide as the screen (long level names), side labels
             * further out on their own side */
            int32_t dxl = el->rdx < 0 ? -360 : -260, dxh = el->rdx > 0 ? 360 : 260;
            if (dx < dxl || dx > dxh || dy < -50 || dy > 50 || x1 - x0 > 72 || y1 - y0 > 72) continue;
            pk[m++] = pk[k]; last = m;
        }
        n = last;   /* draw modes after the last glyph are not its own */
        if (n <= 0) return;
    }
    int32_t lo = 0x7FFF, hi = -0x7FFF;
    int any = 0;
    for (int k = 0; k < n; k++) any |= prim_x_range(pk[k], &lo, &hi);
    if (!any) return;
    int32_t w = (int32_t)psx_mod_display_width();
    if (w <= 0) w = 512;
    /* y range of the drawing primitives only (a draw-mode packet has no
     * vertex: its +10 is not a y) */
    int32_t ylo2 = 0x7FFF, yhi2 = -0x7FFF;
    for (int k = 0; k < n; k++) {
        int32_t xl = 0x7FFF, xh = -0x7FFF;
        if (!prim_x_range(pk[k], &xl, &xh)) continue;
        int32_t y = (int16_t)psx_mod_read_half(pk[k] + 10u);
        if (y < ylo2) ylo2 = y; if (y > yhi2) yhi2 = y;
    }
    int32_t cy = (ylo2 + yhi2) / 2;
    int32_t c = (lo + hi) / 2;
    int unanch = el->edge == 2;   /* an element that is never anchored */
    /* a wide centre band: the preview's bouncing title letters stay put */
    int edge = c < w * 35 / 100 ? -1 : c > w * 65 / 100 ? 1 : 0;
    int32_t sx = w / 2, sy = cy;   /* centre of an unanchored shrink */
    int32_t ayc = cy;              /* y deciding the vertical anchor */
    if (el->edge == 1 || el->edge == -1) {
        edge = el->edge;
    } else if (el->edge == 2) {
        /* anchored only when it is the level select's collectibles counter
         * (army man, "0/200") */
        edge = el->right ? 1 : 0;
        if (edge) unanch = 0;
    } else if (el->has_c) {
        /* a menu prompt part: its prompt's centre decides for all its parts.
         * On the character select the prompt follows the character's head:
         * never anchored, shrunk about the prompt's centre */
        int32_t pcx = el->pcx;
        edge = charsel ? 0 : pcx < w * 35 / 100 ? -1 : pcx > w * 65 / 100 ? 1 : 0;
        sx = pcx; sy = el->pcy; ayc = el->pcy;
    }
    if (el->res) sy = RESULTS_CENTRE_Y;   /* the whole screen shrinks as one */
    if (!edge || unanch) {
        /* not anchored: clear any tag left at these addresses by an earlier
         * frame's packet (tags are kept per address for a few frames) */
        for (int k = 0; k < n; k++) psx_mod_tag_hud_primitive(pk[k], 0);
        /* menu and preview texts in the middle shrink like the anchored
         * ones (prompts about their centre, others about the screen's
         * centre line at their own height) */
        /* (the level select's scenery and titles: shrunk by the scene pass,
         * all about one point) */
        if ((el->edge != 2 || el->mid) && !(s_scene && el->edge == 2))
            for (int k = 0; k < n; k++) {
                scale_packet_at(pk[k], sx, sy);
                if (el->res_dy) move_packet(pk[k], 0, el->res_dy);
            }
        /* prompts left in the middle (language, new game, character
         * select): spread a little, to the spacing of the menu's corner
         * prompts */
        if (el->has_c && (el->rdx || el->rdy)) {
            int32_t ox = el->rdx * 40 * PROMPT_SPREAD / 100 * MENU_HUD_PERCENT / 100;
            int32_t oy = el->rdy * 25 * PROMPT_SPREAD / 100 * MENU_HUD_PERCENT / 100;
            for (int k = 0; k < n; k++) move_packet(pk[k], ox, oy);
        }
        return;
    }
    int pause = el->pause;
    int counter = el->edge == 1 && !pause;
    int32_t ay = counter && s_rz_n ? s_rz_ay : anchor_y(ayc);
    if (counter && !s_rz_n) s_rz_ay = ay;   /* the counter keeps one anchor */
    if (pause) {
        /* PAUSA: moved down to the bottom-right corner (38 lines above the
         * frame's bottom: 256 PAL, 240 NTSC) */
        const int32_t fh = anchor_y(0x7FFF);
        int32_t dy = fh - 38 - yhi2;
        static const uint8_t off[4] = { 8, 16, 24, 32 };
        for (int k = 0; k < n; k++) {
            uint32_t cmd = psx_mod_read_word(pk[k] + 4u) >> 24;
            if ((cmd & 0xFCu) != 0x2Cu && (cmd & 0xFCu) != 0x3Cu) continue;
            for (int v = 0; v < 4; v++) {
                uint32_t o = (cmd & 0xFCu) == 0x3Cu ? 8u + (uint32_t)v * 12u : off[v];
                psx_mod_write_half(pk[k] + o + 2u, (uint16_t)((int16_t)psx_mod_read_half(pk[k] + o + 2u) + dy));
            }
        }
        ay = fh;
    }
    for (int k = 0; k < n; k++) {
        ui_tag(pk[k], edge);
        scale_packet(pk[k], edge, ay);
    }
    if (edge > 0 && counter) {   /* the counter's zone (for its alarm clock) */
        s_rz_ot = el->ot;   /* the OT this frame builds */
        /* one union box per frame */
        if (!s_rz_n) { s_rz[0][0] = lo; s_rz[0][1] = hi; s_rz[0][2] = ylo2; s_rz[0][3] = yhi2; s_rz_n = 1; }
        else {
            if (lo < s_rz[0][0]) s_rz[0][0] = lo;
            if (hi > s_rz[0][1]) s_rz[0][1] = hi;
            if (ylo2 < s_rz[0][2]) s_rz[0][2] = ylo2;
            if (yhi2 > s_rz[0][3]) s_rz[0][3] = yhi2;
        }
    }
}

/* the recorded frame's elements */
static void ui_process_frame(void) {
    /* character select: its prompts follow the characters' heads. Two
     * players show a number in each prompt, one player the "N levels
     * available" line; the level select (2 players: numbers too) draws its
     * own collectibles counter, or level names in its prompts */
    int charsel = menu_screen() && !s_f_lvsel && (s_f_num || s_f_levels);
    ui_tags_clear();
    touch_clear();
    s_ui_done_fb = psx_mod_read_word(0x800A9E34u);
    for (int i = 0; i < s_nel; i++) ui_process(&s_el[i], charsel);
    s_nel = 0; s_f_num = 0; s_f_levels = 0; s_f_lvsel = 0;
}

/* At the start of a frame (the previous one complete): UI packets drawn by
 * other code next to a right-anchored element (the alarm clock beside the
 * counter's timer) join it. Walks the front OT entry's chain. */
static void ui_zone_pass(void) {
    if (!s_rz_n) return;
    uint32_t ot = s_rz_ot;   /* the OT being drawn */
    if (!ram_address(ot)) { s_rz_n = 0; return; }
    uint32_t p = psx_mod_read_word(ot + 2080u * 4u) & 0x00FFFFFFu;
    for (int guard = 0; guard < 600 && p && p != 0x00FFFFFFu; guard++) {
        uint32_t a = 0x80000000u | p;
        if (!ram_address(a)) break;
        int32_t lo = 0x7FFF, hi = -0x7FFF;
        if (prim_x_range(a, &lo, &hi)) {
            int32_t cx = (lo + hi) / 2, cy = (int16_t)psx_mod_read_half(a + 10u);
            for (int z = 0; z < s_rz_n; z++)
                if (cx >= s_rz[z][0] - 24 && cx <= s_rz[z][1] + 24 &&
                    cy >= s_rz[z][2] - 24 && cy <= s_rz[z][3] + 24) {
                    ui_tag(a, 1);
                    scale_packet(a, 1, s_rz_ay);
                    break;
                }
        }
        p = psx_mod_read_word(a) & 0x00FFFFFFu;
    }
    s_rz_n = 0;
}

/* ---- track preview camera control -------------------------------------------
 * Before a race the camera flies along the track by itself. Its place on the
 * flight path is word +0x5C of each view's camera (array at 0x800C2F20, 0x88
 * bytes a view, view count byte 0x800A97E4); 0x8006CE2C adds speed * VBlank
 * delta to it every frame (subtracts it when byte +0x7C is set) and wraps it
 * to 15 bits, only while the flight path 0x800CCEF4 is set. During the flight
 * Select holds the camera where it is; while held, L1/R1 move it back and
 * forth at the flight's own pace, L2/R2 four times as fast. The game does not
 * use these buttons in the preview. The position is written back at the start
 * of every frame, before the game's own step. */
#define FLY_CAMS       0x800C2F20u
#define FLY_CAM_SIZE   0x88u
#define FLY_VIEWS      0x800A97E4u
#define FLY_PATH       0x800CCEF4u
#define FLY_PAD        0x800AC80Au   /* port 1 buttons, active low */
#define FLY_VBL_DELTA  0x800A9B94u
#define FLY_SPEED      0x800A9DE8u   /* gp+0xF98: path units per VBlank, set by that step */
static int s_fly_hold;
static uint32_t s_fly_pos[2];
static uint16_t s_fly_prev_pad;
static uint32_t s_fly_vb;          /* s_vblank at the last move */
static void fly_camera_control(void) {
    if (psx_mod_read_word(FLY_PATH) == 0u) { s_fly_hold = 0; s_fly_prev_pad = 0; return; }
    uint16_t pad = (uint16_t)~psx_mod_read_half(FLY_PAD);
    uint16_t pressed = pad & (uint16_t)~s_fly_prev_pad;
    s_fly_prev_pad = pad;
    int views = (int8_t)psx_mod_read_byte(FLY_VIEWS);
    if (views < 1) views = 1;
    if (views > 2) views = 2;
    if (pressed & 0x0001u) {   /* Select */
        s_fly_hold = !s_fly_hold;
        for (int i = 0; i < views; i++)
            s_fly_pos[i] = psx_mod_read_word(FLY_CAMS + (uint32_t)i * FLY_CAM_SIZE + 0x5Cu) & 0x7FFFu;
    }
    if (!s_fly_hold) return;
    int32_t vbl = (int32_t)psx_mod_read_word(FLY_VBL_DELTA);
    if (vbl < 1 || vbl > 8) vbl = 1;
    int32_t pace = (int32_t)psx_mod_read_word(FLY_SPEED);   /* last frame's step */
    if (pace < 1 || pace > 1024) pace = 24;
    /* moves follow the VBlanks that passed (this hook can run more than
     * once a frame), so R1 goes exactly as fast as the flight itself */
    int32_t dv = (int32_t)(s_vblank - s_fly_vb);
    s_fly_vb = s_vblank;
    if (dv < 0 || dv > 8) dv = 0;
    int32_t step = 0;
    if (pad & 0x0400u) step -= pace * dv;       /* L1 */
    if (pad & 0x0800u) step += pace * dv;       /* R1 */
    if (pad & 0x0100u) step -= 4 * pace * dv;   /* L2 */
    if (pad & 0x0200u) step += 4 * pace * dv;   /* R2 */
    for (int i = 0; i < views; i++) {
        uint32_t cam = FLY_CAMS + (uint32_t)i * FLY_CAM_SIZE;
        /* the game steps backwards when +0x7C is set: so does R1 */
        int32_t s = psx_mod_read_byte(cam + 0x7Cu) ? -step : step;
        s_fly_pos[i] = (uint32_t)((int32_t)s_fly_pos[i] + s) & 0x7FFFu;
        /* undo the step the game is about to add, so the view stays put */
        int32_t own = psx_mod_read_byte(cam + 0x7Cu) ? -pace * vbl : pace * vbl;
        psx_mod_write_word(cam + 0x5Cu, (uint32_t)((int32_t)s_fly_pos[i] - own) & 0x7FFFu);
    }
}

/* Main loop, once per frame right after the VBlank wait: the previous frame's
 * packets are complete (a VBlank can arrive in the middle of an element). */
#define FRAME_START_FN 0x800723A0u
static void sky_split_flush(void);
uint32_t g_tsr_game_frames;   /* game frames started (frame rate measurement, debug block +56) */
static void tsr_frame_start_entry(struct CPUState* cpu, uint32_t address) {
    (void)cpu; (void)address;
    g_tsr_game_frames++;
    sky_split_flush();
    ui_flush();
    fly_camera_control();
}

/* Never fall back to a pillarboxed 4:3 picture after the boot logos: every
 * screen of this game is a 3D scene or a full-screen backdrop (FMV keeps its
 * own 4:3 rule). */
static int tsr_world_scene(void) {
    return psx_mod_read_byte(INTRO_STAGE) >= 5u;
}

/* ---- star wipe -------------------------------------------------------------
 * Scene changes close and open a star-shaped hole over the cloud sky
 * (0x8004B448, after its cloud loop, while its progress gp+0x788 < 0x80):
 * ten flat quads between the star's outline and a ring of radius 546 x 341
 * around the screen centre (256, 128). Quad vertices: star i, ring i, star
 * i + 1, ring i + 1; star point i lies on the line from the centre to ring
 * point i, at t (outer points) or 0.5625 t (inner points) of the ring's
 * radius, t = (0x80 - progress) / 0x80.
 * The ring is sized for 4:3 (it still covers 21:9); in wider views the sides
 * stayed uncovered: the star and its ring are enlarged about the centre just
 * enough for the ring to cover the wide view (the GPU's 1023 x 511 polygon
 * limit allows up to about 1.45).
 * Fully open (t = 1) the inner points are still inside the ring: the corners
 * between the star's points stayed sky blue until the wipe ended and vanished
 * at once (a sliver in 4:3, most of the sides at 32:9). The star grows a
 * little faster as it opens, h = 1 + (1/0.5625 - 1) t^2, each point stopping
 * at the ring: fully open it is the ring and covers nothing.
 * Usually the star's quads are the frame's last packets; entering a race other
 * packets follow them: look back from the cursor. */
#define STAR_QUADS 10
static uint32_t s_wipe_done_a, s_wipe_done_w;   /* DrawOTag can run twice */

static int star_wipe_at(uint32_t first) {
    for (int i = 0; i < STAR_QUADS; i++) {
        const uint32_t p = first + (uint32_t)i * 24u;
        if ((psx_mod_read_word(p) >> 24) != 5u || (psx_mod_read_word(p + 4u) >> 24) != 0x28u) return 0;
        /* star/ring i + 1 of this quad are star/ring i of the next one */
        const uint32_t q = i + 1 < STAR_QUADS ? p + 24u : first;
        if (psx_mod_read_word(p + 16u) != psx_mod_read_word(q + 8u) ||
            psx_mod_read_word(p + 20u) != psx_mod_read_word(q + 12u)) return 0;
    }
    return 1;
}

static void star_wipe_widen(void) {
    int32_t m = psx_mod_widescreen_x_margin();
    if (m <= 0) return;
    /* the ring must reach the view's corners, (256 + m, 128) from the
     * centre; a decagon's apothem is cos 18 = 0.951 of its radius */
    float ex = (256.0f + (float)m) / 546.0f, ey = 128.0f / 341.0f;
    float g = 1.03f * sqrtf(ex * ex + ey * ey) / 0.951f;
    if (g < 1.0f) g = 1.0f;
    if (g > 1.45f) g = 1.45f;
    const uint32_t cur = psx_mod_read_word(PRIM_CURSOR);
    uint32_t first = 0;
    for (uint32_t a = cur - STAR_QUADS * 24u; a + 0x4000u >= cur; a -= 4u) {
        if (!ram_address(a) || !ram_address(a + STAR_QUADS * 24u)) return;
        if ((psx_mod_read_word(a + 4u) >> 24) == 0x28u && star_wipe_at(a)) { first = a; break; }
    }
    if (!first) return;
    if (first == s_wipe_done_a && psx_mod_read_word(first + 8u) == s_wipe_done_w) return;
    /* t: the outer points' share of the ring's radius */
    float t = 0.0f, r[STAR_QUADS];
    for (int i = 0; i < STAR_QUADS; i++) {
        const uint32_t p = first + (uint32_t)i * 24u;
        const float sx = (float)((int16_t)psx_mod_read_half(p + 8u) - 256), sy = (float)((int16_t)psx_mod_read_half(p + 10u) - 128);
        const float rx = (float)((int16_t)psx_mod_read_half(p + 12u) - 256), ry = (float)((int16_t)psx_mod_read_half(p + 14u) - 128);
        const float rl = sqrtf(rx * rx + ry * ry);
        r[i] = rl > 1.0f ? sqrtf(sx * sx + sy * sy) / rl : 0.0f;
        if (r[i] > t) t = r[i];
    }
    if (t > 1.0f) t = 1.0f;
    const float h = 1.0f + (1.0f / 0.5625f - 1.0f) * t * t;
    for (int i = 0; i < STAR_QUADS; i++) {
        const uint32_t p = first + (uint32_t)i * 24u;
        const float rx = (float)((int16_t)psx_mod_read_half(p + 12u) - 256), ry = (float)((int16_t)psx_mod_read_half(p + 14u) - 128);
        const float sx = (float)((int16_t)psx_mod_read_half(p + 8u) - 256), sy = (float)((int16_t)psx_mod_read_half(p + 10u) - 128);
        float k = h;   /* the star point, stopping at its ring point */
        if (r[i] * k > 1.0f) k = r[i] > 0.0f ? 1.0f / r[i] : 1.0f;
        const float px[2] = { 256.0f + sx * k * g, 256.0f + rx * g };
        const float py[2] = { 128.0f + sy * k * g, 128.0f + ry * g };
        for (int v = 0; v < 2; v++) {
            float x = px[v], y = py[v];
            /* the GPU's coordinate range; only reached outside the view */
            if (x < -1024.0f) x = -1024.0f; if (x > 1023.0f) x = 1023.0f;
            if (y < -1024.0f) y = -1024.0f; if (y > 1023.0f) y = 1023.0f;
            const uint32_t o = p + 8u + (uint32_t)v * 4u;
            psx_mod_write_half(o, (uint16_t)(int16_t)floorf(x + 0.5f));
            psx_mod_write_half(o + 2u, (uint16_t)(int16_t)floorf(y + 0.5f));
        }
    }
    /* vertices 3 and 4 of each quad are the next quad's 1 and 2 */
    for (int i = 0; i < STAR_QUADS; i++) {
        const uint32_t p = first + (uint32_t)i * 24u;
        const uint32_t q = i + 1 < STAR_QUADS ? p + 24u : first;
        psx_mod_write_word(p + 16u, psx_mod_read_word(q + 8u));
        psx_mod_write_word(p + 20u, psx_mod_read_word(q + 12u));
    }
    s_wipe_done_a = first;
    s_wipe_done_w = psx_mod_read_word(first + 8u);
}

/* ---- snow ------------------------------------------------------------------
 * The snowy track's flakes are screen-space POLY_FT4s (semi-transparent,
 * tpage 0x29, CLUT 0x3E7E, 16x16 texels at u 0x80 v 0xC0) placed over x
 * -32..544 around the 4:3 view: in wider views the snow stopped at the 4:3
 * edges. The game's particles (0x80077A.., snow or the stars that fall over
 * the winner at the end of a race: tpage 0x29-0x2B by track, CLUT 0x3E7F,
 * 32x32 texels at u 0xE0 v 0xE0, any colour, turning) wrap from one side of
 * that band to the other, 576 = view width + 64 apart: each one is copied
 * that far to the left and to the right where the copy lands in the view,
 * keeping the density (spreading them instead left them sparse) and the
 * wrap seamless (copies 512 apart made a particle vanish and reappear at the
 * wide view's sides when it wrapped).
 * Each particle is one sprite of the icon routine 0x8004E28C called from
 * PARTICLE_RA: its packet starts at the prim cursor of that call, recorded
 * by tsr_ui_icon_entry (their texture, CLUT and page differ by track).
 * The game builds frames in two packet buffers in turn, and a frame's menu
 * prompts can be settled while the next frame is being built: one record per
 * buffer, emptied when a new frame starts in that buffer (its DrawOTag closed
 * the last one), so neither a frame's own particles are forgotten nor an
 * older frame's addresses taken for particles. */
#define PARTICLE_RA   0x80077F98u
#define MAX_PARTICLES 96
typedef struct {
    uint32_t fb, a[MAX_PARTICLES];
    int n, done, closed;
} ParticleSet;
static ParticleSet s_ps[2];
static uint32_t s_last_dot_fb;   /* buffer of the last DrawOTag */

/* the record of the frame being built in buffer fb: a closed one starts
 * afresh once the other buffer has been drawn since (a second DrawOTag of
 * the same frame keeps it) */
static ParticleSet *particle_set(uint32_t fb) {
    ParticleSet *s = s_ps[0].fb == fb ? &s_ps[0] : s_ps[1].fb == fb ? &s_ps[1] : NULL;
    if (!s) {   /* a buffer not seen yet: a free slot, else not the last drawn one */
        s = s_ps[0].fb == 0u ? &s_ps[0] : s_ps[1].fb == 0u ? &s_ps[1]
          : s_ps[0].fb == s_last_dot_fb ? &s_ps[1] : &s_ps[0];
        s->fb = fb; s->n = s->done = 0; s->closed = 0;
        return s;
    }
    if (s->closed && s_last_dot_fb != fb) { s->n = s->done = 0; s->closed = 0; }
    return s;
}

static void particle_touch(void) { (void)particle_set(psx_mod_read_word(0x800A9E34u)); }

static void particle_record(void) {
    ParticleSet *s = particle_set(psx_mod_read_word(0x800A9E34u));
    if (s->n < MAX_PARTICLES) s->a[s->n++] = psx_mod_read_word(PRIM_CURSOR);
}

/* DrawOTag of the frame in buffer fb: the next one there starts afresh */
static void particle_close(uint32_t fb) {
    for (int i = 0; i < 2; i++) if (s_ps[i].fb == fb) s_ps[i].closed = 1;
    s_last_dot_fb = fb;
}

/* A particle's own packet: a POLY_FT4 with the flakes' or the stars' CLUT
 * (0x3E7E / 0x3E7F) on a page 0x20-0x3F. A particle off screen writes
 * nothing at its recorded start, and the packets drawn next (a menu prompt's
 * letters) took its place: taken for particles, they were left out of their
 * prompt (the first letters stayed in the 4:3 place) or copied aside. */
static int particle_packet_ok(uint32_t a) {
    if ((psx_mod_read_word(a) >> 24) != 9u || ((psx_mod_read_word(a + 4u) >> 24) & 0xFCu) != 0x2Cu) return 0;
    const uint32_t clut = psx_mod_read_word(a + 12u) >> 16, tp = psx_mod_read_word(a + 20u) >> 16;
    /* CLUT x 992 / 1008 on row 249 (European discs: 0x3E7E / 0x3E7F) or
     * row 250 (American disc: 0x3EBE / 0x3EBF): the VRAM layout is not the
     * same on every disc */
    const uint32_t row = clut >> 6;
    return (clut & 0x3Eu) == 0x3Eu && row >= 248u && row <= 251u && (tp & 0x1E0u) == 0x20u;
}

/* the particle's POLY_FT4 at or just after its recorded start, else 0 */
static uint32_t particle_packet(uint32_t start, uint32_t cur) {
    for (uint32_t a = start & ~3u; a + 40u <= cur && a < start + 64u; a += 4u)
        if (particle_packet_ok(a))
            return a;
    return 0u;
}

/* a packet a particle wrote in its buffer's current or last frame (a
 * closed record still holds that frame until the next one there starts) */
static int particle_at(uint32_t p) {
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < s_ps[k].n; i++)
            if (p >= s_ps[k].a[i] && p < s_ps[k].a[i] + 64u) return particle_packet_ok(p);
    return 0;
}

/* copies of the particle packet a where they land in the wide view; 0 when
 * the frame's packet buffer is full */
static int particle_widen(uint32_t a, int32_t m, int32_t w);
static void particle_place(uint32_t a);


/* Local 3-4 players (tsr_online.c's quarters): a view's particles are
 * spread by the game over its view's rectangle, there the quarter's whole
 * visible span: no copies at the 4:3 width's sides. */
int tsr_quad_span(uint32_t a, int *lo, int *hi);
static int particle_quarter(uint32_t a, int32_t w) {
    (void)w;
    int lo, hi;
    if (!tsr_quad_span(a, &lo, &hi)) return 0;
    psx_mod_tag_hud_primitive(a, 0);   /* already spread over its quarter (its view's rectangle) */
    return 1;
}

int tsr_quad_span(uint32_t a, int *lo, int *hi);
static void snow_widen(void) {
    int32_t m = psx_mod_widescreen_x_margin();
    if (m <= 0) return;
    uint32_t fb = psx_mod_read_word(0x800A9E34u), cur = psx_mod_read_word(PRIM_CURSOR);
    if (!ram_address(fb) || !ram_address(cur) || cur <= fb || cur - fb > 0x40000u) return;
    ParticleSet *s = particle_set(fb);
    int32_t w = (int32_t)psx_mod_display_width();
    if (w <= 0) w = 512;
    /* DrawOTag can run more than once per frame: each particle once */
    for (; s->done < s->n; s->done++) {
        uint32_t a = particle_packet(s->a[s->done], cur);
        if (!a) continue;
        if (particle_quarter(a, w)) continue;
        particle_place(a);   /* once: a full buffer still moves on */
        if (!particle_widen(a, m, w)) { s->done++; break; }
    }
}

/* Online each PC shows its own view of the split screen full screen
 * (tsr_online_list_hook: the view's rows moved, not stretched), and the
 * particles stay in the band of the view's height: the winner's stars began
 * below the top prompts and were gone before the bottom. Each one is moved
 * away from the view's centre line by the screen's height over the view's
 * (its shape kept), so they cover the screen as on one player's. The view's
 * packets are relative to its own top row. */
int tsr_online_view_band(int *top, int *bottom, int *screen_bottom, int *cy);
/* A frame's particles can be gone through twice (a second DrawOTag of the
 * buffer starts its record afresh): a packet already moved (its first
 * vertex still the word written here) is left as it is. */
#define PLACED_MAX 256
static uint32_t s_placed_a[PLACED_MAX], s_placed_w[PLACED_MAX];
static unsigned s_placed_next;
static void particle_place(uint32_t a) {
    int top, bottom, sb, cy;
    if (tsr_online_view_band(&top, &bottom, &sb, &cy) < 0) return;
    for (unsigned i = 0; i < PLACED_MAX; i++)
        if (s_placed_a[i] == a && s_placed_w[i] == psx_mod_read_word(a + 8u)) return;
    const int32_t vh = bottom - top + 1, sh = sb + 1;
    if (vh <= 0 || vh >= sh) return;
    int32_t sum = 0;
    for (int v = 0; v < 4; v++) sum += (int16_t)psx_mod_read_half(a + 10u + (uint32_t)v * 8u);
    const int32_t d = sum / 4 - (cy - top);
    const int32_t dy = d * (sh - vh) / vh;
    for (int v = 0; v < 4; v++) {
        const uint32_t o = a + 10u + (uint32_t)v * 8u;
        psx_mod_write_half(o, (uint16_t)(int16_t)((int16_t)psx_mod_read_half(o) + dy));
    }
    s_placed_a[s_placed_next % PLACED_MAX] = a;
    s_placed_w[s_placed_next % PLACED_MAX] = psx_mod_read_word(a + 8u);
    s_placed_next++;
}

static int particle_widen(uint32_t a, int32_t m, int32_t w) {
    /* a HUD tag left at this address by a menu prompt's packet of an
     * earlier frame would move the particle with the HUD */
    psx_mod_tag_hud_primitive(a, 0);
    int32_t lo = 0x7FFF, hi = -0x7FFF;
    for (int v = 0; v < 4; v++) {
        int32_t x = (int16_t)psx_mod_read_half(a + 8u + (uint32_t)v * 8u);
        if (x < lo) lo = x; if (x > hi) hi = x;
    }
    for (int dir = -1; dir <= 1; dir += 2) {
        int32_t dx = dir * (w + 64);
        if (hi + dx < -m || lo + dx > w + m) continue;
        uint32_t q = psx_mod_read_word(PRIM_CURSOR);
        if (!ram_address(q) || q + 40u >= psx_mod_read_word(PRIM_LIMIT)) return 0;
        for (uint32_t k = 4u; k < 40u; k += 4u) psx_mod_write_word(q + k, psx_mod_read_word(a + k));
        for (int v = 0; v < 4; v++) {
            uint32_t o = q + 8u + (uint32_t)v * 8u;
            psx_mod_write_half(o, (uint16_t)(int16_t)((int16_t)psx_mod_read_half(o) + dx));
        }
        /* linked right after the original in its OT chain */
        uint32_t t = psx_mod_read_word(a);
        psx_mod_write_word(q, (9u << 24) | (t & 0x00FFFFFFu));
        psx_mod_write_word(a, (t & 0xFF000000u) | (q & 0x00FFFFFFu));
        psx_mod_write_word(PRIM_CURSOR, q + 40u);
        psx_mod_tag_hud_primitive(q, 0);
    }
    return 1;
}

/* ---- level select scene ------------------------------------------------------
 * The level select's dresser (it slides in from the right with the blocks) is
 * one textured quad: a whole 256x256 texture page (tpage 0xE7, 8-bit, CLUT
 * 0x3FB0) drawn 409x192, matched on every field (command, CLUT, tpage, the
 * four corner texels, the rectangle's size). A frame that draws it is the
 * level select's, and there, widescreen only:
 * - the scene (dresser, blocks, level card, titles: the textured polygons
 *   chained after the dresser that the menu element code did not take, i.e.
 *   not the prompts nor the army men) shrinks like the other menus,
 *   all about one point, the bottom of the screen's centre line, so its
 *   parts keep together and the dresser stays on the bottom edge. Packets
 *   wholly below the screen (hidden icons) are left where they are.
 * - the dresser's picture stops at the texture's right edge, past the 4:3
 *   screen's; in widescreen that cut shows. A mirrored copy is drawn right
 *   after it (same OT chain, so the blocks stay in front): u reversed, which
 *   completes the dresser. */
static int dresser_quad(uint32_t a) {
    if ((psx_mod_read_word(a) >> 24) != 9u || ((psx_mod_read_word(a + 4u) >> 24) & 0xFCu) != 0x2Cu) return 0;
    if ((psx_mod_read_word(a + 12u) >> 16) != 0x3FB0u || ((psx_mod_read_word(a + 20u) >> 16) & 0x1FFu) != 0xE7u) return 0;
    static const uint16_t uv[4] = { 0x0000u, 0x00FFu, 0xFF00u, 0xFFFFu };
    for (int k = 0; k < 4; k++)
        if (psx_mod_read_half(a + 12u + 8u * (uint32_t)k) != uv[k]) return 0;
    int32_t x[4], y[4];
    for (int k = 0; k < 4; k++) {
        x[k] = (int16_t)psx_mod_read_half(a + 8u + 8u * (uint32_t)k);
        y[k] = (int16_t)psx_mod_read_half(a + 10u + 8u * (uint32_t)k);
    }
    if (x[0] != x[2] || x[1] != x[3] || y[0] != y[1] || y[2] != y[3]) return 0;
    const int32_t w = x[1] - x[0], h = y[2] - y[0];
    return w >= 400 && w <= 420 && h >= 186 && h <= 198;
}

/* The cloud sky's packets of the frame being built (with their copies). */
#define SCENE_MAX_CR 64
static uint32_t s_cr[SCENE_MAX_CR][2], s_cr_fb;
static int s_ncr;
static void cloud_range(uint32_t fb, uint32_t a, uint32_t b) {
    if (fb != s_cr_fb) { s_ncr = 0; s_cr_fb = fb; }
    if (s_ncr < SCENE_MAX_CR) { s_cr[s_ncr][0] = a; s_cr[s_ncr][1] = b; s_ncr++; }
}
/* (by address: the ranges are the frame's being built, renewed when the
 * next frame's first cloud is drawn; at DrawOTag the buffer word may have
 * moved on already) */
static int in_cloud(uint32_t a) {
    for (int i = 0; i < s_ncr; i++)
        if (a >= s_cr[i][0] && a < s_cr[i][1]) return 1;
    return 0;
}

/* The frame's packets follow its OT (base at 0x800A9B10), up to the prim
 * cursor. The scene is the dresser's chain: the game draws the sky (clouds)
 * before it and then the blocks, titles, level card and the prompts and army
 * men (those taken by the menu element code). The packet after a, 0 where
 * the chain leaves the frame's packets. */
static uint32_t scene_next(uint32_t a, uint32_t lo, uint32_t hi) {
    const uint32_t t = psx_mod_read_word(a) & 0x00FFFFFFu;
    if (t == 0x00FFFFFFu) return 0;
    const uint32_t n = 0x80000000u | t;
    return n >= lo && n + 8u <= hi && (n & 3u) == 0u ? n : 0;
}
static uint32_t s_scene_dresser;
static int scene_bounds(uint32_t *lo, uint32_t *hi) {
    const uint32_t otb = 0x80000000u | (psx_mod_read_word(0x800A9B10u) & 0x00FFFFFFu);
    const uint32_t end = psx_mod_read_word(PRIM_CURSOR);
    if (!ram_address(otb) || !ram_address(end) || end < otb || end - otb > 0x40000u) return 0;
    *lo = otb; *hi = end;
    return 1;
}
/* Set (2) by the level select's own drawing calls while a frame is built
 * (its blocks, army man, counter): scrolled up the stack the dresser is off
 * the screen and not drawn. The game calls DrawOTag twice a frame, the first
 * time before the sky is drawn: the mark lasts until the scene is done, or
 * two DrawOTags. */
static int s_scene_mark;
/* The level select's own drawing code ran: its scene this frame. Back from
 * a race the racing flag still held for up to a second (the progress bar's
 * hold), so the first frames of the level select were left at the 4:3 size
 * and the scene jumped smaller when it ran out: the race is over now. */
static void level_select_seen(void) {
    s_ui_lvsel = 1;
    s_scene_mark = 2;
    s_race_seen = 0;
    g_tsr_racing = 0;
}
static uint32_t s_scene_done_frame = 0xFFFFFFFFu;
/* DrawOTag, before the menu elements are processed: is this the level select? */
static void scene_detect(void) {
    s_scene = 0;
    s_scene_dresser = 0;
    const int mark = s_scene_mark > 0;
    if (s_scene_mark > 0) s_scene_mark--;
    if (s_scene_done_frame == g_tsr_game_frames) return;   /* done this frame */
    if (!menu_screen() || psx_mod_widescreen_x_margin() <= 0) return;
    uint32_t lo, hi;
    if (!scene_bounds(&lo, &hi)) return;
    for (uint32_t a = lo; a + 40u <= hi; a += 4u)
        if (dresser_quad(a)) { s_scene_dresser = a; break; }
    s_scene = mark || s_scene_dresser;
}
/* After them: shrink the rest of the scene, then complete the dresser. */
static void scene_apply(void) {
    if (!s_scene) return;
    s_scene = 0;   /* once per frame (DrawOTag can come more than once) */
    uint32_t lo, hi;
    if (!scene_bounds(&lo, &hi)) return;
    if (s_scene_dresser && !dresser_quad(s_scene_dresser)) s_scene_dresser = 0;
    /* the scene's chain starts after the sky: the first cloud packet drawn
     * (the frame's first cloud call, the last in the chain) links on to it */
    uint32_t a = 0;
    for (int i = 0; i < s_ncr; i++)
        if (s_cr[i][1] > s_cr[i][0] && s_cr[i][0] >= lo && s_cr[i][0] < hi && (!a || s_cr[i][0] < a)) a = s_cr[i][0];
    if (a < lo || a >= hi) a = s_scene_dresser;
    if (!a) return;   /* the sky not drawn yet (the frame's first DrawOTag) */
    s_scene_mark = 0;
    s_scene_done_frame = g_tsr_game_frames;
    int32_t w = (int32_t)psx_mod_display_width();
    if (w <= 0) w = 512;
    const int32_t h = anchor_y(0x7FFF);   /* the screen's bottom */
    for (int guard = 0; a && guard < 2000; guard++, a = scene_next(a, lo, hi)) {
        const uint32_t cmd = psx_mod_read_word(a + 4u) >> 24;
        if (cmd >= 0x40u && cmd < 0x60u && !(cmd & 0x08u) && !touched(a) && !in_cloud(a)) {
            /* a line (the star's rope): shrunk with the scene, its upper end
             * then taken back up along it to its own height (it hangs from
             * above the screen) */
            const uint32_t o0 = 8u, o1 = (cmd & 0x10u) ? 16u : 12u;
            const int32_t y0 = (int16_t)psx_mod_read_half(a + o0 + 2u), y1 = (int16_t)psx_mod_read_half(a + o1 + 2u);
            scale_packet_at(a, w / 2, h);
            const uint32_t ot = y0 < y1 ? o0 : o1, ob = y0 < y1 ? o1 : o0;
            const int32_t ytop = y0 < y1 ? y0 : y1;
            const int32_t tx = (int16_t)psx_mod_read_half(a + ot), ty = (int16_t)psx_mod_read_half(a + ot + 2u);
            const int32_t bx = (int16_t)psx_mod_read_half(a + ob), by = (int16_t)psx_mod_read_half(a + ob + 2u);
            if (ty < by && ytop < ty) {
                const int32_t nx = bx + (int32_t)((int64_t)(tx - bx) * (ytop - by) / (ty - by));
                psx_mod_write_half(a + ot, (uint16_t)nx);
                psx_mod_write_half(a + ot + 2u, (uint16_t)ytop);
            }
            psx_mod_tag_hud_primitive(a, 0);
            continue;
        }
        if ((cmd & 0xE4u) != 0x24u) continue;   /* textured polygons only */
        if (touched(a) || in_cloud(a)) continue;
        int32_t x0, x1, y0, y1;
        if (!prim_box(a, &x0, &x1, &y0, &y1) || y0 >= h) continue;
        psx_mod_tag_hud_primitive(a, 0);
        scale_packet_at(a, w / 2, h);
    }
    /* the dresser's mirrored copy, from its shrunk quad */
    const uint32_t p = s_scene_dresser;
    if (!p) return;
    const int32_t x0 = (int16_t)psx_mod_read_half(p + 8u), x1 = (int16_t)psx_mod_read_half(p + 16u);
    const int32_t dw = x1 - x0;
    if (dw < 2) return;
    /* GPU x is 11-bit signed: past 1023 a vertex wraps to the left and the
     * quad is dropped. Sliding in, the dresser's right edge is out there
     * (unseen in 4:3, not in the widest reveals) and so is the copy's: both
     * are cut at 1000, past any reveal, with u to match. */
    if (x1 > 1000) {
        const uint32_t uc = (uint32_t)(((1000 - x0) * 255 + dw / 2) / dw);
        for (uint32_t k = 1u; k < 4u; k += 2u) {
            psx_mod_write_half(p + 8u + 8u * k, 1000u);
            psx_mod_write_half(p + 12u + 8u * k, (uint16_t)((psx_mod_read_half(p + 12u + 8u * k) & 0xFF00u) | uc));
        }
        return;
    }
    /* the copy starts one pixel inside the dresser and two texels in from
     * the texture's edge: the edge column (the cut) and the filtering across
     * the seam drew a thin line there */
    const int32_t xl = x1 - 1, xe = x1 + dw, xr = xe < 1000 ? xe : 1000;
    if (xr <= xl + 1) return;
    const uint32_t ul = 253u;
    const uint32_t ur = (uint32_t)((int32_t)ul - ((xr - xl) * (int32_t)ul + (xe - xl) / 2) / (xe - xl));
    const uint32_t q = psx_mod_read_word(PRIM_CURSOR);
    if (!ram_address(q) || q + 40u >= psx_mod_read_word(PRIM_LIMIT)) return;
    for (uint32_t k = 4u; k < 40u; k += 4u) psx_mod_write_word(q + k, psx_mod_read_word(p + k));
    for (uint32_t k = 0; k < 4u; k++) {
        const int right = (k & 1u) != 0u;
        const uint32_t v = k < 2u ? 0x00u : 0xFFu;
        psx_mod_write_half(q + 8u + 8u * k, (uint16_t)(right ? xr : xl));
        psx_mod_write_half(q + 12u + 8u * k, (uint16_t)((v << 8) | (right ? ur : ul)));
    }
    const uint32_t t = psx_mod_read_word(p);
    psx_mod_write_word(q, (9u << 24) | (t & 0x00FFFFFFu));
    psx_mod_write_word(p, (t & 0xFF000000u) | (q & 0x00FFFFFFu));
    psx_mod_write_word(PRIM_CURSOR, q + 40u);
    psx_mod_tag_hud_primitive(q, 0);
}

static void cloud_flush(void);
/* DrawOTag: the frame's packets are complete, nothing drawn yet. */
static void tsr_linked_list_hook(void) {
    star_wipe_widen();   /* before anything is appended after the star */
    /* the element still being recorded (the race-end prompt) ends here:
     * otherwise it reached over the particles' copies appended next and
     * shrank those near it into the prompt */
    ui_flush();
    snow_widen();
    cloud_flush();
    sky_split_flush();
    ui_flush();
    scene_detect();
    if (s_nel) ui_process_frame();
    else {
        /* a new frame without menu elements (DrawOTag can come more than
         * once per frame: only the frame buffer tells a new frame) */
        uint32_t fb = psx_mod_read_word(0x800A9E34u);
        if (fb != s_ui_done_fb && menu_screen()) { ui_tags_clear(); s_ui_done_fb = fb; }
    }
    ui_zone_pass();
    scene_apply();
    particle_close(psx_mod_read_word(0x800A9E34u));
}

/* The results screens (race and cup standings, the winner) come from the race
 * HUD's faces routine 0x80038364 over the cloud sky: each row's points, the
 * arrow after them and the leader's trophy glyph are texts at the row of a
 * character's head, the heads and the leader's glow icons; the labels around
 * them come from 0x8003D3A8/0x8003D494/0x8003D518 (GLOBALE). Shrunk each
 * about its own centre they slid off the heads' diagonal: all of them shrink
 * about one point, the screen's centre. In a race the same calls draw the
 * HUD's faces, which the race HUD code scales (no sky there). */
static uint32_t s_clouds_vb = 0x80000000u;   /* VBlank of the last sky cloud */
static int results_screen(void) { return s_vblank - s_clouds_vb < 8u; }
/* tsr_online.c: no quarters over it; the sky drawn this frame (results_screen
 * stays on a few frames after the sky: the frames after a wipe opened) */
int tsr_results_screen(void) { return s_vblank - s_clouds_vb < 2u; }
static int results_text(uint32_t ra) {
    return results_screen() &&
           (ra == 0x800393F8u || ra == 0x800394BCu || ra == 0x80039624u ||
            ra == 0x80039704u || ra == 0x80039804u || ra == 0x80039A0Cu ||
            ra == 0x8003D3A8u || ra == 0x8003D494u || ra == 0x8003D518u ||
            /* the battle standings: "ROUND n/m" and the boxing glove over
             * the leader (they stayed put while the heads moved in) */
            ra == 0x8003D004u || ra == 0x8003D1ECu);
}
static int results_icon(uint32_t ra) {
    return results_screen() &&
           (ra == 0x80039B14u || ra == 0x80039C28u || ra == 0x80039CCCu || ra == 0x8003D168u);
}

/* A text drawn by another plugin as part of a menu prompt (the online
 * plugin's "SELECT ONLINE" under the main menu's prompt): the drawer call
 * site it stands for, taken by the next text element. */
uint32_t g_tsr_ui_ra_override;

#define UI_LBL_RIGHT_RA 0x800364A4u   /* the prompt's right label */
static void tsr_ui_text_entry(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->gpr[31] == UI_LBL_RIGHT_RA) {   /* OPTIONS: SCREEN is SETTINGS (tsr_settings.c) */
        extern const char* tsr_settings_label(uint32_t text);
        extern uint32_t tsr_guest_text(const char* s);
        const char* t = tsr_settings_label(cpu->gpr[4]);
        if (t) cpu->gpr[4] = tsr_guest_text(t);
    }
    sky_split_flush();
    ui_flush();
    const int overridden = g_tsr_ui_ra_override != 0;
    uint32_t ra = overridden ? g_tsr_ui_ra_override : cpu->gpr[31];
    g_tsr_ui_ra_override = 0;
    s_ui_ra = ra;
    if (ra >= UI_COUNTER_FN && ra < UI_COUNTER_END) {
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = 1;
        return;
    }
    if ((ra >= UI_MENU_FN && ra < UI_MENU_END) || ra == UI_PAUSE_RA) {
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = ra == UI_PAUSE_RA ? 1 : 0;
        s_ui_pause = ra == UI_PAUSE_RA;
        s_ui_str = cpu->gpr[4];
        /* the player number in the middle of a prompt (character select,
         * preview, pause) */
        s_ui_num = ra == UI_NUMBER_RA;
        /* the bottom label of a prompt: a level name (2-player level
         * select) is built in a buffer past the program's data, a
         * character's name is the program's own string */
        /* (another plugin's prompt builds its own name there too: not a level) */
        if (ra == 0x80036218u && cpu->gpr[4] >= 0x800C0000u && !overridden) s_ui_lvsel = 1;
        /* the prompt's centre from the drawer's (x, y): each part is drawn
         * at a fixed offset from it */
        if (ra != UI_PAUSE_RA) {
            int32_t px = (int32_t)cpu->gpr[5], py = (int32_t)cpu->gpr[6];
            int dx = 0, dy = 0;
            switch (ra) {
            case 0x80036218u: case 0x800362C8u: dy = 1; break;    /* bottom */
            case 0x8003635Cu: case 0x8003640Cu: dy = -1; break;   /* top */
            case 0x800364A4u: case 0x80036554u: dx = 1; break;    /* right */
            case 0x800365ECu: case 0x800366A0u: dx = -1; break;   /* left */
            default: break;                                       /* number */
            }
            px -= dx * 40; py -= dy * 25;
            s_ui_rdx = (int8_t)dx; s_ui_rdy = (int8_t)dy;
            s_ui_has_c = 1; s_ui_pcx = (int16_t)px; s_ui_pcy = (int16_t)py;
        }
    } else if (ra == UI_GLOVE_RA1 || ra == UI_GLOVE_RA2) {
        /* the battle preview's boxing gloves (a font glyph, one per player):
         * by side, like the race preview's flags */
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = 0;
        s_ui_str = 0;
        s_ui_maxlen = 96u;
        s_ui_lvsel = 1;   /* not the character select */
    } else {
        /* any other text (titles, credits): never anchored; clear stale tags */
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = 2;
        s_ui_str = 0;
        /* shrunk with the menus, except the race HUD's own texts (scaled
         * by the race HUD code) and the start screen's legal text */
        if (ra == 0x8003B558u) s_f_levels = 1;   /* "N LIVELLI DISPONIBILI" */
        s_ui_legal = ra == 0x8003CB98u || ra == 0x80037100u;
        s_ui_right = ra == 0x8003F4B8u;   /* level select "0/200" */
        if (ra == 0x8003F4B8u || ra == 0x8003F640u || ra == 0x8003F9B4u) level_select_seen();
        s_ui_scale_mid = ra != 0x8007A934u && ra != 0x80038CB8u && ra != 0x80038D1Cu &&
                         ra != 0x8003CB98u && ra != 0x80037100u;
        s_ui_results = results_text(ra); s_ui_res_ra = ra;
        /* the cup winner screen (standings mode 3): its two trophies, top
         * right (383, 64) and bottom left (128, 191), sit in the corners
         * the prompts leave free: by side, like the prompts (shrunk about
         * the centre with the standings they ended up next to the head).
         * The same calls draw the standings' labels in the other modes. */
        if (results_screen() && psx_mod_read_half(0x800A9CF2u) == 3u &&
            (ra == 0x8003D3A8u || ra == 0x8003D494u || ra == 0x8003D518u)) {
            s_ui_results = 0;
            s_ui_edge = 0;
            s_ui_lvsel = 1;   /* not the character select */
        }
    }
}

/* Title/menu sky: 0x8004B448 scrolls its clouds over a 1024-wide period
 * (x = (pos mod 1024) - 256); in the widest aspects the margins reach past
 * that span. Each cloud packet is copied one period left/right when the copy
 * lands on screen. */
#define CLOUD_RA1 0x8004B614u
#define CLOUD_RA2 0x8004B70Cu
static uint32_t s_cloud_start, s_cloud_fb;
static int s_cloud_pending;

static void cloud_flush_run(void);
static void cloud_flush(void) {
    if (!s_cloud_pending) return;
    const uint32_t a = s_cloud_start, fb = s_cloud_fb;
    cloud_flush_run();
    cloud_range(fb, a, psx_mod_read_word(PRIM_CURSOR));
}
static void cloud_flush_run(void) {
    if (!s_cloud_pending) return;
    s_cloud_pending = 0;
    uint32_t p = s_cloud_start, end = psx_mod_read_word(PRIM_CURSOR);
    /* only while the same frame is being built (else its packets are
     * already drawn and the cursor is in the next frame's buffer) */
    if (psx_mod_read_word(0x800A9E34u) != s_cloud_fb) return;
    if (!ram_address(p) || end < p || end - p > 0x100u) return;
    int32_t m = psx_mod_widescreen_x_margin();
    if (m <= 0) return;
    int32_t w = (int32_t)psx_mod_display_width();
    if (w <= 0) w = 512;
    for (; p + 40u <= end; ) {
        uint32_t tag = psx_mod_read_word(p), words = tag >> 24;
        uint32_t cmd = psx_mod_read_word(p + 4u) >> 24;
        if (words == 0u || words > 16u) break;
        /* clouds are never HUD: clear a tag an earlier frame's menu element
         * left at this address (it shifted the cloud by the margin) */
        psx_mod_tag_hud_primitive(p, 0);
        if (words == 9u && (cmd & 0xFCu) == 0x2Cu) {
            int32_t lo = 0x7FFF, hi = -0x7FFF;
            prim_x_range(p, &lo, &hi);
            for (int dir = -1; dir <= 1; dir += 2) {
                int32_t dx = dir * 1024;
                if (hi + dx < -m || lo + dx > w + m) continue;
                uint32_t q = psx_mod_read_word(PRIM_CURSOR);
                if (!ram_address(q) || q + 40u >= psx_mod_read_word(PRIM_LIMIT)) return;
                for (uint32_t k = 4u; k < 40u; k += 4u) psx_mod_write_word(q + k, psx_mod_read_word(p + k));
                static const uint8_t off[4] = { 8, 16, 24, 32 };
                for (int k = 0; k < 4; k++) {
                    int32_t x = (int16_t)psx_mod_read_half(q + off[k]) + dx;
                    psx_mod_write_half(q + off[k], (uint16_t)x);
                }
                /* linked right after the original in its OT chain */
                uint32_t t = psx_mod_read_word(p);
                psx_mod_write_word(q, (9u << 24) | (t & 0x00FFFFFFu));
                psx_mod_write_word(p, (t & 0xFF000000u) | (q & 0x00FFFFFFu));
                psx_mod_write_word(PRIM_CURSOR, q + 40u);
                psx_mod_tag_hud_primitive(q, 0);
            }
        }
        p += (words + 1u) * 4u;
    }
}

/* ---- sky dome cap ----------------------------------------------------------
 * 0x80011C18 (a0 block list, a1 count) draws the sky of the outdoor tracks: a
 * dome of Gouraud cells around the camera (rotation-only matrix), 8 sectors in
 * two rings. The upper ring stops about 46 degrees above the horizon and the
 * dome has no top: in 4:3 that edge is never seen, but the corners of a wide
 * view with the camera rolled (the track preview flights) look past it, onto
 * the black background. Widescreen only, the cap is filled in: a fan of
 * triangles from the upper edge to the zenith, coloured like the edge and
 * linked into the sky's OT slot before the game adds its cells (the cap does
 * not overlap them, so the order does not matter).
 * Block (44 bytes): +0 vertex base, +4 cells (12 bytes: four int16 vertex
 * offsets, flag pointer), +12 four corners (int16 x y z), +38 cell count.
 * Vertex (12 bytes): int16 x y z, pad, colour word. */
#define SKY_DRAW_FN    0x80011C18u
#define SKY_OT_OFFSET  4152u   /* the sky's OT entry: OT base + 1038 * 4 */
#define CAP_MAX_RING   256

typedef struct { int32_t x, y, z; uint32_t rgb; float az; } CapVert;

/* The current GTE matrix (the game's own setup for the dome): view space,
 * then the RTPS projection. */
typedef struct { float x, y, z, r, g, b; } CapPt;
static void cap_view(const struct CPUState *cpu, int32_t vx, int32_t vy, int32_t vz,
                     uint32_t rgb, CapPt *o) {
    const uint32_t *c = cpu->gte_ctrl;
    float r11 = (int16_t)(c[0] & 0xFFFFu), r12 = (int16_t)(c[0] >> 16);
    float r13 = (int16_t)(c[1] & 0xFFFFu), r21 = (int16_t)(c[1] >> 16);
    float r22 = (int16_t)(c[2] & 0xFFFFu), r23 = (int16_t)(c[2] >> 16);
    float r31 = (int16_t)(c[3] & 0xFFFFu), r32 = (int16_t)(c[3] >> 16);
    float r33 = (int16_t)(c[4] & 0xFFFFu);
    o->x = (int32_t)c[5] + (r11 * vx + r12 * vy + r13 * vz) / 4096.0f;
    o->y = (int32_t)c[6] + (r21 * vx + r22 * vy + r23 * vz) / 4096.0f;
    o->z = (int32_t)c[7] + (r31 * vx + r32 * vy + r33 * vz) / 4096.0f;
    o->r = (float)(rgb & 0xFFu); o->g = (float)((rgb >> 8) & 0xFFu); o->b = (float)((rgb >> 16) & 0xFFu);
}
static void cap_screen(const struct CPUState *cpu, const CapPt *p, int32_t *sx, int32_t *sy) {
    const uint32_t *c = cpu->gte_ctrl;
    float h = (float)(c[26] & 0xFFFFu);
    float div = h / p->z;
    float x = (int32_t)c[24] / 65536.0f + p->x * div, y = (int32_t)c[25] / 65536.0f + p->y * div;
    if (x < -1024.0f) x = -1024.0f; if (x > 1023.0f) x = 1023.0f;
    if (y < -1024.0f) y = -1024.0f; if (y > 1023.0f) y = 1023.0f;
    *sx = (int32_t)floorf(x); *sy = (int32_t)floorf(y);
}

/* One cap triangle in view space: clipped at the near plane (z = h/2, where
 * the GTE's quotient limit is reached), split while it is larger on screen
 * than a GPU polygon may be (1023 x 511), then linked into the OT. */
typedef struct { uint32_t cur, lim, ot; float near; } CapOut;
static void cap_emit(const struct CPUState *cpu, CapOut *co, const CapPt *a, const CapPt *b,
                     const CapPt *c, int depth) {
    const CapPt *in[3] = { a, b, c };
    CapPt out[4];
    int m = 0;
    for (int k = 0; k < 3; k++) {
        const CapPt *p = in[k], *q = in[(k + 1) % 3];
        int pin = p->z >= co->near, qin = q->z >= co->near;
        if (pin) out[m++] = *p;
        if (pin != qin) {
            float t = (co->near - p->z) / (q->z - p->z);
            CapPt *o = &out[m++];
            o->x = p->x + (q->x - p->x) * t; o->y = p->y + (q->y - p->y) * t; o->z = co->near;
            o->r = p->r + (q->r - p->r) * t; o->g = p->g + (q->g - p->g) * t; o->b = p->b + (q->b - p->b) * t;
        }
    }
    for (int t = 0; t + 2 < m; t++) {   /* fan: 3 or 4 vertices */
        const CapPt *v[3] = { &out[0], &out[t + 1], &out[t + 2] };
        int32_t sx[3], sy[3];
        for (int k = 0; k < 3; k++) cap_screen(cpu, v[k], &sx[k], &sy[k]);
        int32_t x0 = sx[0], x1 = sx[0], y0 = sy[0], y1 = sy[0];
        for (int k = 1; k < 3; k++) {
            if (sx[k] < x0) x0 = sx[k]; if (sx[k] > x1) x1 = sx[k];
            if (sy[k] < y0) y0 = sy[k]; if (sy[k] > y1) y1 = sy[k];
        }
        if ((x1 - x0 > 1000 || y1 - y0 > 500) && depth < 5) {
            CapPt mid[3];
            for (int k = 0; k < 3; k++) {
                const CapPt *p = v[k], *q = v[(k + 1) % 3];
                mid[k].x = (p->x + q->x) * 0.5f; mid[k].y = (p->y + q->y) * 0.5f; mid[k].z = (p->z + q->z) * 0.5f;
                mid[k].r = (p->r + q->r) * 0.5f; mid[k].g = (p->g + q->g) * 0.5f; mid[k].b = (p->b + q->b) * 0.5f;
            }
            cap_emit(cpu, co, v[0], &mid[0], &mid[2], depth + 1);
            cap_emit(cpu, co, &mid[0], v[1], &mid[1], depth + 1);
            cap_emit(cpu, co, &mid[2], &mid[1], v[2], depth + 1);
            cap_emit(cpu, co, &mid[0], &mid[1], &mid[2], depth + 1);
            continue;
        }
        if (!ram_address(co->cur) || co->cur + 28u + 36u > co->lim) return;
        uint32_t head = psx_mod_read_word(co->ot);
        psx_mod_write_word(co->cur, (6u << 24) | (head & 0x00FFFFFFu));
        for (int k = 0; k < 3; k++) {
            uint32_t rgb = (uint32_t)v[k]->r | ((uint32_t)v[k]->g << 8) | ((uint32_t)v[k]->b << 16);
            psx_mod_write_word(co->cur + 4u + (uint32_t)k * 8u, (k == 0 ? 0x30000000u : 0u) | rgb);
            psx_mod_write_word(co->cur + 8u + (uint32_t)k * 8u, ((uint32_t)(uint16_t)sy[k] << 16) | (uint16_t)sx[k]);
        }
        psx_mod_write_word(co->ot, (head & 0xFF000000u) | (co->cur & 0x00FFFFFFu));
        co->cur += 28u;
    }
}

static int cap_cmp(const void *a, const void *b) {
    float d = ((const CapVert *)a)->az - ((const CapVert *)b)->az;
    return d < 0.0f ? -1 : d > 0.0f ? 1 : 0;
}

static void sky_cap(struct CPUState *cpu) {
    uint32_t list = cpu->gpr[4];
    int count = (int32_t)cpu->gpr[5];
    if (!ram_address(list) || count <= 0 || count > 64) return;
    static CapVert ring[CAP_MAX_RING];
    int n = 0;
    int32_t top = 0;
    /* the upper edge: the highest corners of the dome */
    for (int b = 0; b < count; b++)
        for (int k = 0; k < 4; k++) {
            int32_t y = (int16_t)psx_mod_read_half(list + (uint32_t)b * 44u + 14u + (uint32_t)k * 6u);
            if (y < top) top = y;
        }
    if (top >= 0) return;
    for (int b = 0; b < count && n < CAP_MAX_RING; b++) {
        uint32_t blk = list + (uint32_t)b * 44u;
        int top_corners = 0;
        for (int k = 0; k < 4; k++)
            top_corners += (int16_t)psx_mod_read_half(blk + 14u + (uint32_t)k * 6u) == top;
        if (top_corners < 2) continue;
        uint32_t base = psx_mod_read_word(blk), cells = psx_mod_read_word(blk + 4u);
        int ncell = (int16_t)psx_mod_read_half(blk + 38u);
        if (!ram_address(base) || !ram_address(cells) || ncell <= 0 || ncell > 256) continue;
        for (int ci = 0; ci < ncell && n < CAP_MAX_RING; ci++)
            for (int k = 0; k < 4 && n < CAP_MAX_RING; k++) {
                uint32_t v = base + (uint32_t)(int16_t)psx_mod_read_half(cells + (uint32_t)ci * 12u + (uint32_t)k * 2u);
                if ((int16_t)psx_mod_read_half(v + 2u) != top) continue;
                /* neighbouring blocks repeat their shared edge vertices */
                int32_t x = (int16_t)psx_mod_read_half(v), z = (int16_t)psx_mod_read_half(v + 4u);
                int dup = 0;
                for (int s = 0; s < n && !dup; s++) dup = ring[s].x == x && ring[s].z == z;
                if (dup) continue;
                CapVert *cv = &ring[n++];
                cv->x = x;
                cv->y = top;
                cv->z = z;
                cv->rgb = psx_mod_read_word(v + 8u) & 0x00FFFFFFu;
                cv->az = atan2f((float)cv->x, (float)cv->z);
            }
    }
    if (n < 3) return;
    qsort(ring, (size_t)n, sizeof ring[0], cap_cmp);
    /* the zenith: above the dome's centre, coloured like the edge on average */
    uint32_t sr = 0, sg = 0, sb = 0;
    float rad = 0.0f;
    for (int i = 0; i < n; i++) {
        sr += ring[i].rgb & 0xFFu; sg += (ring[i].rgb >> 8) & 0xFFu; sb += (ring[i].rgb >> 16) & 0xFFu;
        rad += sqrtf((float)ring[i].x * ring[i].x + (float)ring[i].z * ring[i].z);
    }
    uint32_t zrgb = (sr / (uint32_t)n) | ((sg / (uint32_t)n) << 8) | ((sb / (uint32_t)n) << 16);
    int32_t zy = top - (int32_t)(rad / (float)n);
    uint32_t ot = psx_mod_read_word(0x800A9B10u) + SKY_OT_OFFSET;
    if (!ram_address(ot)) return;
    CapOut co;
    co.cur = psx_mod_read_word(PRIM_CURSOR);
    co.lim = psx_mod_read_word(PRIM_LIMIT);
    co.ot = ot;
    co.near = (float)(cpu->gte_ctrl[26] & 0xFFFFu) * 0.5f;
    if (co.near < 16.0f) co.near = 16.0f;
    CapPt zen;
    cap_view(cpu, 0, zy, 0, zrgb, &zen);
    for (int i = 0; i < n; i++) {
        const CapVert *a = &ring[i], *b = &ring[(i + 1) % n];
        CapPt pa, pb;
        cap_view(cpu, a->x, a->y, a->z, a->rgb, &pa);
        cap_view(cpu, b->x, b->y, b->z, b->rgb, &pb);
        cap_emit(cpu, &co, &pa, &pb, &zen, 0);
    }
    psx_mod_write_word(PRIM_CURSOR, co.cur);
}

/* The dome's own cells: in a wide view the cells near the screen edges
 * project far wider than in 4:3, and the GPU drops any triangle more than
 * 1023 pixels wide or 511 tall (as the PlayStation does), which left black
 * wedges in the sky. After the game has drawn the dome, each such cell
 * (POLY_G4 in the sky's OT entry) is cut into a grid of smaller quads with
 * the same corners and colours, linked in its place. */
static uint32_t s_sky_split_start, s_sky_split_fb;
static int s_sky_split_pending;

static int g4_tri_oversize(const int32_t *x, const int32_t *y, int a, int b, int c) {
    int32_t x0 = x[a], x1 = x[a], y0 = y[a], y1 = y[a];
    const int v[2] = { b, c };
    for (int k = 0; k < 2; k++) {
        if (x[v[k]] < x0) x0 = x[v[k]]; if (x[v[k]] > x1) x1 = x[v[k]];
        if (y[v[k]] < y0) y0 = y[v[k]]; if (y[v[k]] > y1) y1 = y[v[k]];
    }
    return x1 - x0 > 1023 || y1 - y0 > 511;
}

static void sky_split_flush(void) {
    if (!s_sky_split_pending) return;
    s_sky_split_pending = 0;
    /* only while the same frame is being built */
    if (psx_mod_read_word(0x800A9E34u) != s_sky_split_fb) return;
    uint32_t start = s_sky_split_start, end = psx_mod_read_word(PRIM_CURSOR);
    uint32_t lim = psx_mod_read_word(PRIM_LIMIT), cur = end;
    if (!ram_address(start) || end < start) return;
    /* the dome's cells: consecutive 36-byte POLY_G4 packets from where the
     * call started, each linked to the one before it */
    for (uint32_t a = start; a + 36u <= end && a < start + 1024u * 36u; a += 36u) {
        uint32_t tag = psx_mod_read_word(a);
        uint32_t next = tag & 0x00FFFFFFu;
        uint32_t cmd = psx_mod_read_word(a + 4u) >> 24;
        if ((tag >> 24) != 8u || (cmd & 0xFDu) != 0x38u) break;
        if (a != start && next != ((a - 36u) & 0x00FFFFFFu)) break;
        {
            int32_t x[4], y[4];
            uint32_t col[4];
            for (int k = 0; k < 4; k++) {
                col[k] = psx_mod_read_word(a + 4u + (uint32_t)k * 8u) & 0x00FFFFFFu;
                uint32_t xy = psx_mod_read_word(a + 8u + (uint32_t)k * 8u);
                x[k] = (int16_t)(xy & 0xFFFFu); y[k] = (int16_t)(xy >> 16);
            }
            if (g4_tri_oversize(x, y, 0, 1, 2) || g4_tri_oversize(x, y, 2, 1, 3)) {
                int32_t x0 = x[0], x1 = x[0], y0 = y[0], y1 = y[0];
                for (int k = 1; k < 4; k++) {
                    if (x[k] < x0) x0 = x[k]; if (x[k] > x1) x1 = x[k];
                    if (y[k] < y0) y0 = y[k]; if (y[k] > y1) y1 = y[k];
                }
                int nx = (x1 - x0) / 600 + 1, ny = (y1 - y0) / 300 + 1;
                if (nx > 8) nx = 8; if (ny > 8) ny = 8;
                if (cur + (uint32_t)(nx * ny) * 36u + 64u > lim) break;
                /* bilinear over the quad: v0 v1 top, v2 v3 bottom */
                uint32_t link = next;
                for (int j = 0; j < ny; j++)
                    for (int i = 0; i < nx; i++) {
                        uint32_t q = cur;
                        cur += 36u;
                        for (int k = 0; k < 4; k++) {
                            float u = (float)(i + (k & 1)) / nx, v = (float)(j + (k >> 1)) / ny;
                            float w0 = (1 - u) * (1 - v), w1 = u * (1 - v), w2 = (1 - u) * v, w3 = u * v;
                            int32_t qx = (int32_t)floorf(w0 * x[0] + w1 * x[1] + w2 * x[2] + w3 * x[3] + 0.5f);
                            int32_t qy = (int32_t)floorf(w0 * y[0] + w1 * y[1] + w2 * y[2] + w3 * y[3] + 0.5f);
                            uint32_t rgb = 0;
                            for (int s = 0; s < 24; s += 8) {
                                float c = w0 * ((col[0] >> s) & 0xFFu) + w1 * ((col[1] >> s) & 0xFFu) +
                                          w2 * ((col[2] >> s) & 0xFFu) + w3 * ((col[3] >> s) & 0xFFu);
                                rgb |= ((uint32_t)(c + 0.5f) & 0xFFu) << s;
                            }
                            psx_mod_write_word(q + 4u + (uint32_t)k * 8u, (k == 0 ? (cmd << 24) : 0u) | rgb);
                            psx_mod_write_word(q + 8u + (uint32_t)k * 8u,
                                               ((uint32_t)(uint16_t)qy << 16) | (uint16_t)qx);
                        }
                        psx_mod_write_word(q, (8u << 24) | (link & 0x00FFFFFFu));
                        link = q & 0x00FFFFFFu;
                    }
                /* the cell itself becomes an empty link to the new quads */
                psx_mod_write_word(a, link & 0x00FFFFFFu);
            }
        }
    }
    psx_mod_write_word(PRIM_CURSOR, cur);
}

static void tsr_sky_draw_entry(struct CPUState *cpu, uint32_t address) {
    (void)address;
    sky_split_flush();   /* the other view's dome (two players) */
    if (tsr_native_sky_draw(cpu)) return;   /* drawn natively, routine finished */
    if (psx_mod_widescreen_x_margin() <= 0) return;   /* 4:3: as the game draws it */
    sky_cap(cpu);
    s_sky_split_start = psx_mod_read_word(PRIM_CURSOR);
    s_sky_split_fb = psx_mod_read_word(0x800A9E34u);
    s_sky_split_pending = 1;
}

/* 0x8004DB54: called by the sky routine right after its cloud loop, still in
 * the same frame: the last cloud's copies are made there. */
#define SKY_END_FN 0x8004DB54u
static void tsr_sky_end_entry(struct CPUState* cpu, uint32_t address) {
    (void)cpu; (void)address;
    s_sky_vb = s_vblank;
    cloud_flush();
}

static void tsr_ui_icon_entry(struct CPUState* cpu, uint32_t address) {
    (void)address;
    uint32_t ra = cpu->gpr[31];
    sky_split_flush();
    cloud_flush();
    if (ra == CLOUD_RA1 || ra == CLOUD_RA2) {
        s_clouds_vb = s_vblank;
        s_cloud_start = psx_mod_read_word(PRIM_CURSOR);
        s_cloud_fb = psx_mod_read_word(0x800A9E34u);
        s_cloud_pending = 1;
    }
    ui_flush();
    /* a falling star or snowflake: widened at DrawOTag, never a HUD element */
    if (ra == PARTICLE_RA) {
        extern void tsr_rank_text_flush(void);
        tsr_rank_text_flush();   /* a marker's text moved before the particle is drawn */
        particle_record(); return; }
    /* the counter's army man, and the alarm clock next to the timer (drawn
     * by the menu screen 0x8003B8BC) */
    if ((ra >= UI_COUNTER_FN && ra < UI_COUNTER_END) || ra == UI_CLOCK_RA) {
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = 1;
        s_ui_maxlen = 64u;
    } else if (ra == UI_FLAG_RA1 || ra == UI_FLAG_RA2 || ra == UI_SOLDIER_RA) {
        /* the track preview's chequered flags (one per player): by side.
         * The winner screen's army man too: its shadow is drawn through the
         * flags' call, and the two must stay together in their corner */
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_lvsel = 1;   /* not the character select (after the attract
                           * demo the preview's stage number differs) */
        s_ui_pending = 1;
        s_ui_edge = 0;
        s_ui_str = 0;
        s_ui_maxlen = 64u;
    } else if (ra != CLOUD_RA1 && ra != CLOUD_RA2) {
        /* other icons: never anchored; clear stale tags */
        s_ui_start = psx_mod_read_word(PRIM_CURSOR);
        s_ui_pending = 1;
        s_ui_edge = 2;
        s_ui_str = 0;
        s_ui_maxlen = 64u;
        s_ui_legal = 0;
        s_ui_right = ra == 0x8003F5ACu;   /* level select army man */
        if (ra >= LVSEL_FN_LO && ra < LVSEL_FN_HI && (int32_t)cpu->gpr[5] < 96 &&
            menu_screen() && psx_mod_widescreen_x_margin() > 0) {
            s_ui_yshift = 128 - (int32_t)cpu->gpr[5];
            cpu->gpr[5] = 128u;
        }
        if (ra == 0x8003F5ACu || ra == 0x8003F1A0u || ra == 0x8003FD6Cu) level_select_seen();
        /* the toy blocks beside "1 LIVELLO DISPONIBILE" shrink with it */
        /* (the level select's dresser, blocks and level cards are scenery:
         * left at their size) */
        s_ui_scale_mid = ra == 0x8003B6C0u || ra == 0x8003B73Cu ||
                         ra == 0x8003F1A0u ||   /* locked level: Mr. Potato Head */
                         results_icon(ra);
        s_ui_results = results_icon(ra); s_ui_res_ra = ra;
    }
}

static void tsr_draw_sprite_entry(struct CPUState* cpu, uint32_t address) {
    (void)address;
    uint32_t ra = cpu->gpr[31];
    if (ra < HUD_ROPE_FN || ra >= HUD_ROPE_END || !hud_active()) return;
    uint32_t sp = cpu->gpr[29];
    uint32_t p = psx_mod_read_word(PRIM_CURSOR);
    if (!ram_address(p) || !ram_address(sp)) return;
    /* Leave room for the game's own DR_TPAGE + SPRT (its 104-byte check). */
    if (p + 40u + 104u >= psx_mod_read_word(PRIM_LIMIT)) return;

    int32_t x = (int16_t)cpu->gpr[4], y = (int16_t)cpu->gpr[5];
    uint32_t u = cpu->gpr[6] & 0xFFu, v = cpu->gpr[7] & 0xFFu;
    int32_t w = psx_mod_read_half(sp + 16u), h = psx_mod_read_half(sp + 20u);
    uint32_t rgb = psx_mod_read_byte(sp + 24u) |
                   ((uint32_t)psx_mod_read_byte(sp + 28u) << 8) |
                   ((uint32_t)psx_mod_read_byte(sp + 32u) << 16);
    uint32_t index = psx_mod_read_half(sp + 36u);
    uint32_t clut_add = psx_mod_read_half(sp + 40u);
    uint32_t mode = psx_mod_read_half(sp + 44u);
    uint32_t ot = psx_mod_read_word(sp + 48u);
    if (!ram_address(ot) || w <= 0 || h <= 0) return;
    uint32_t entry = TPAGE_TABLE + ((index & 0xFFFFu) << 4);
    uint32_t clut = (psx_mod_read_half(entry + 2u) + clut_add) & 0xFFFFu;
    uint32_t page = (psx_mod_read_half(entry) + mode) & 0xFFFFu;
    uint32_t cmd = mode == 96u ? 0x2Cu : 0x2Eu;   /* DrawSprite: 96 = opaque */

    int32_t base = hud_base_y();
    /* A quad's far UV is the texel edge: u + w maps the whole sprite. One
     * that ends on the page edge (256) loses that column instead. */
    uint32_t u1 = u + (uint32_t)w, v1 = v + (uint32_t)h;
    int32_t qw = w, qh = h;
    if (u1 > 0xFFu) { qw -= (int32_t)(u1 - 0xFFu); u1 = 0xFFu; }
    if (v1 > 0xFFu) { qh -= (int32_t)(v1 - 0xFFu); v1 = 0xFFu; }
    int32_t x0 = scale_x(x), x1 = scale_x(x + qw);
    int32_t y0 = scale_y(y, base), y1 = scale_y(y + qh, base);
    uint32_t xy0 = ((uint32_t)y0 << 16) | ((uint32_t)x0 & 0xFFFFu);
    uint32_t xy1 = ((uint32_t)y0 << 16) | ((uint32_t)x1 & 0xFFFFu);
    uint32_t xy2 = ((uint32_t)y1 << 16) | ((uint32_t)x0 & 0xFFFFu);
    uint32_t xy3 = ((uint32_t)y1 << 16) | ((uint32_t)x1 & 0xFFFFu);

    psx_mod_write_byte(p + 3u, 9);
    psx_mod_write_word(p + 4u, (cmd << 24) | rgb);
    psx_mod_write_word(p + 8u, xy0);
    psx_mod_write_word(p + 12u, (clut << 16) | (v << 8) | u);
    psx_mod_write_word(p + 16u, xy1);
    psx_mod_write_word(p + 20u, (page << 16) | (v << 8) | u1);
    psx_mod_write_word(p + 24u, xy2);
    psx_mod_write_word(p + 28u, (v1 << 8) | u);
    psx_mod_write_word(p + 32u, xy3);
    psx_mod_write_word(p + 36u, (v1 << 8) | u1);
    psx_mod_write_word(PRIM_CURSOR, p + 40u);
    add_prim(ot, p);

    psx_mod_write_half(sp + 16u, 0);   /* the game's SPRT: zero size */
    psx_mod_write_half(sp + 20u, 0);
}

extern int g_tsr_rules_on, g_tsr_rule_overclock, g_tsr_rule_music;
static int s_smooth_music;
void tsr_settings_vblank(void);
static void tsr_vblank(void) {
    ++s_vblank;
    tsr_settings_vblank();
    for (int i = 0; i < 2; ++i) {   /* a state saved when the option was written into the program (ori) */
        const uint32_t at = i ? HUD_FACES_BASE : HUD_ROPE_BASE, w = psx_mod_read_word(at);
        if (w >> 24 == 0x34u) psx_mod_write_code_word(at, (w & 0x00FFFFFFu) | 0x24000000u);
    }
    ui_tags_refresh();
    tsr_native_scene_debug_vblank();
    if (s_fps_word)
        psx_mod_write_word(s_fps_word, (s_fps50 &&
                                        (psx_mod_read_byte(SPLIT_SCREEN) == 0u || s_fps50_2p ||
                                         tsr_native_scene_debug_byte(27u) == 1u)) ? 0xFFFFFFFEu : 0xFFFFFFFFu);
    {
        /* In a race: the progress bar was drawn recently (one or two
         * players; the split-screen flag stays set in the menus after a
         * two-player race, where the menu characters then grew a fringe) */
        int racing = s_race_seen && s_vblank - s_last_race_vblank <= OVERCLOCK_HOLD_VBLANKS;
        g_tsr_racing = racing;
        /* everywhere (the menus' 3D scenes need it at 50 fps too) */
        uint32_t want = g_tsr_rules_on ? (uint32_t)g_tsr_rule_overclock : s_overclock_pct;
        g_psx_cd_pause_cycles_cap = (g_tsr_rules_on ? g_tsr_rule_music : s_smooth_music) ? CD_PAUSE_FAST_CYCLES : -1;
        if (g_psx_cpu_overclock_override) want = g_psx_cpu_overclock_override;
        if (g_psx_cpu_overclock_pct != want) g_psx_cpu_overclock_pct = want;
    }
    /* Re-assert periodically: the runtime resets the interval whenever the
     * window changes display or the panel refresh changes. */
    /* Online play: no vsync. The two games advance together; a swap that
     * waits for the panel refresh turns a frame finished just after it into
     * a whole refresh lost (33 ms on a 60 Hz panel, both PCs slowed). The
     * runtime's deadline pacer still holds the speed. */
    {
        extern int tsr_online_status(void);
        static int s_online_was;
        const int online = tsr_online_status() == 4;   /* TSR_ONLINE_PLAYING */
        if (online && (!s_online_was || s_vblank % VSYNC_REASSERT_VBLANKS == 1u))
            gl_renderer_set_swap_interval(0);
        else if (!online && s_online_was)
            gl_renderer_set_swap_interval(1);   /* back to synced (re-asserted below when forced) */
        s_online_was = online;
        if (online) return;
    }
    if (s_force_vsync && s_vblank % VSYNC_REASSERT_VBLANKS == 1u)
        gl_renderer_set_swap_interval(1);
}

/* Fit to window opens its first window in the shape of the primary monitor
 * (a 3440x1440 monitor starts at 43:18, not 16:9); the view then follows the
 * window. The runtime takes terms up to 99 and 4:3 through 32:9. The screen
 * size keeps its aspect even when the process is DPI-virtualised. */
#if defined(_WIN32)
__declspec(dllimport) int __stdcall GetSystemMetrics(int index);
#endif
static void desktop_aspect(unsigned* num, unsigned* den) {
#if defined(_WIN32)
    unsigned w = (unsigned)GetSystemMetrics(0);   /* SM_CXSCREEN */
    unsigned h = (unsigned)GetSystemMetrics(1);   /* SM_CYSCREEN */
    if (w == 0u || h == 0u) return;
    if (3u * w < 4u * h) { *num = 4u; *den = 3u; return; }
    if (9u * w > 32u * h) { *num = 32u; *den = 9u; return; }
    unsigned a = w, b = h;
    while (b) { unsigned t = a % b; a = b; b = t; }
    w /= a; h /= a;
    if (w > 99u || h > 99u) {   /* nearest ratio whose terms fit */
        unsigned d = (unsigned)(99.0 * h / w);
        w = (unsigned)((double)w * d / h + 0.5);
        h = d;
    }
    *num = w; *den = h;
#else
    (void)num; (void)den;
#endif
}

/* The options that count at once: read when the mod starts and again when the
 * settings page changes one (tsr_settings.c). */
static char s_aspect[16];
static int s_smooth_music = 1;
void tsr_settings_activate(void);
void tsr_settings_vblank(void);
/* An online game: these two change how the console runs, so all the PCs take
 * the host's (tsr_online.c, MSG_RULES); each PC's own again after it. */
int g_tsr_rules_on, g_tsr_rule_overclock = 100, g_tsr_rule_music = 1;
void tsr_own_rules(int* overclock, int* music) { *overclock = (int)s_overclock_pct; *music = s_smooth_music; }
void tsr_picture_options(void) {
    static int s_running;
    char v[16];
    int pct;
    if (!psx_mod_option_value(PKG, FEATURE, "aspect", v, sizeof v)) strcpy(v, "fit");
    if (strcmp(v, s_aspect) != 0) {
        unsigned num = 16u, den = 9u;
        const int fit = strcmp(v, "16-9") != 0 && strcmp(v, "21-9") != 0 && strcmp(v, "32-9") != 0;
        if (strcmp(v, "21-9") == 0) num = 21u;
        else if (strcmp(v, "32-9") == 0) num = 32u;
        else if (fit) desktop_aspect(&num, &den);
        strcpy(s_aspect, v);
        if (!s_running) (void)psx_mod_set_fixed_display_aspect(num, den);
        else if (!fit) {   /* the picture shown changes shape too */
            extern int psx_debug_display_aspect(int num, int den, int adaptive);
            (void)psx_debug_display_aspect((int)num, (int)den, 0);
        }
        if (fit) (void)psx_mod_set_adaptive_display_aspect(0u, 0u);
    }
    s_running = 1;
    s_force_vsync = !(psx_mod_option_value(PKG, FEATURE, "high_refresh_vsync", v, sizeof v) && strcmp(v, "off") == 0);
    s_hud_percent = 100;
    if (psx_mod_option_value(PKG, FEATURE, "hud_size", v, sizeof v) && sscanf(v, "%d", &pct) == 1 && pct >= 50 && pct <= 100)
        s_hud_percent = pct;
    s_bar_lower = !(psx_mod_option_value(PKG, FEATURE, "minimap_position", v, sizeof v) && strcmp(v, "original") == 0);
    s_overclock_pct = 100u;
    if (psx_mod_option_value(PKG, FEATURE, "cpu_overclock", v, sizeof v) && sscanf(v, "%d", &pct) == 1 && pct >= 100 && pct <= 800)
        s_overclock_pct = (uint32_t)pct;
    s_smooth_music = !(psx_mod_option_value(PKG, FEATURE, "music_change", v, sizeof v) && strcmp(v, "original") == 0);
}

int g_tsr_widescreen_on;   /* the widescreen feature is on (tsr_online.c compares it with the other PC) */
static void tsr_widescreen_activate(void) {
    g_tsr_widescreen_on = 1;
    {   /* the draw lists consumed at once (dma_gpu_ll.c): the game no longer
         * polls the GPU while the console would be sending them */
        extern int g_dma_gpu_ll_instant;
        const char* q = getenv("TSR_LLINSTANT");   /* test: 0 = the console's timing */
        g_dma_gpu_ll_instant = !(q && q[0] == '0');
    }
    {   /* controller bytes exchanged in a few cycles (sio.c): the pad routine
         * no longer polls the port's status thousands of times a frame */
        extern uint32_t g_sio_baud_cycles, g_sio_ack_cycles;
        const char* q = getenv("TSR_SIOFAST");   /* test: 0 = the console's timing */
        unsigned div = q && q[0] ? (unsigned)atoi(q) : 8u;   /* 0 or 1 = the console's timing */
        if (div > 1u) { g_sio_baud_cycles = 1088u / div; g_sio_ack_cycles = 170u / div; }
    }
    char pool[16], smooth[16];

    /* First mod-memory allocation: the frame-rate word the recompiled main
     * loop reads at 0x9F000000 (see game.toml). */
    if (!s_fps_word) {
        s_fps_word = psx_mod_memory_alloc(4u, 4u);
        if (s_fps_word != FPS_WORD_ADDR) {
            fprintf(stdout, "toystoryracer: frame-rate word at %08X, expected %08X; 50 fps unavailable\n",
                    s_fps_word, FPS_WORD_ADDR);
            s_fps_word = 0;
        }
    }
    if (s_fps_word) psx_mod_write_word(s_fps_word, 0xFFFFFFFFu);
    psx_mod_set_linked_list_hook(tsr_linked_list_hook);
    psx_mod_set_world_scene_predicate(tsr_world_scene);
    /* every VBlank (50 PAL / 60 NTSC), with any number of players */
    s_fps50 = s_fps_word != 0;
    s_fps50_2p = s_fps50;

    tsr_picture_options();
    s_race_seen = 0;

    /* Near-polygon pool (experimental): the manifest's "expanded" patches move
     * the pool into the upper 6 MB, which exists only with the 8 MB main RAM
     * map. Must be requested here, before memory_init(). */
    int pool_expanded = psx_mod_option_value(PKG, FEATURE, "polygon_pool", pool, sizeof pool) &&
                        strcmp(pool, "expanded") == 0;
    if (pool_expanded)
        (void)psx_mod_set_main_ram_8mb(1);

    /* Frame smoothing: the game shows a new frame every second VBlank (25 fps
     * on PAL). The OpenGL presenter can crossfade completed frames up to the
     * display rate; FLIP spreads each fade over the real flip period, and the
     * motion-adaptive blend cuts cleanly on large changes to avoid trails.
     * Presentation only: game speed, timers and audio are unchanged. */
    int smoothing = psx_mod_option_value(PKG, FEATURE, "frame_smoothing", smooth, sizeof smooth) &&
                    strcmp(smooth, "blend") == 0;
    if (smoothing) {
        (void)psx_mod_set_frame_interpolation(0u);
        (void)psx_mod_set_frame_interpolation_blend(PSX_MOD_FRAME_INTERPOLATION_MOTION_ADAPTIVE);
        (void)psx_mod_set_frame_interpolation_source(PSX_MOD_FRAME_SOURCE_FLIP);
    }

    /* the native renderer is always on: everything 3D relies on it */
    tsr_native_scene_activate(1, 0);

    /* The power-on logo videos are the game's only videos; the quick-start
     * feature skips them itself (manifest patches), else they play. */
    (void)psx_mod_set_auto_skip_fmv(0);

    fprintf(stdout, "TOY STORY RACER WIDESCREEN PLUGIN ACTIVATED (%s, HUD %d%%, vsync %s, CPU %u%%, pool %s, smoothing %s, music change %s, %s fps)\n",
            s_aspect, s_hud_percent, s_force_vsync ? "forced" : "runtime",
            (unsigned)s_overclock_pct, pool_expanded ? "4600/8MB" : "2300", smoothing ? "blend" : "off",
            s_smooth_music ? "smooth" : "original", s_fps50_2p ? "50 (also 2P)" : s_fps50 ? "50" : "25");
    s_vblank = 0;
    s_faces_start = 0;
    g_psx_cpu_overclock_pct = 100u;
    tsr_settings_activate();
}

PSX_MOD_CONSTRUCTOR(psx_register_toy_story_racer_widescreen_plugin) {
    (void)psx_mod_register_activation_plugin(
        "toystoryracer.widescreen", tsr_widescreen_activate);
    (void)psx_mod_register_vblank_plugin(
        "toystoryracer.widescreen", tsr_vblank);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", HUD_FACES_FN, tsr_faces_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", HUD_ROPE_FN, tsr_rope_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", DRAW_SPRITE_FN, tsr_draw_sprite_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", SECTION_DRAW_FN, tsr_native_scene_section_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", SECTION_LIST_FN, tsr_native_scene_builder_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", SECTION_LIST_FN2, tsr_native_scene_builder_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x8002207Cu, tsr_native_model_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x8002274Cu, tsr_native_model_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80023F58u, tsr_native_model_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80024568u, tsr_native_model_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80012040u, tsr_native_sprite_list_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x8004EA00u, tsr_native_sprite_queue);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80011058u, tsr_native_particles_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80054558u, tsr_native_antennas_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80054FD0u, tsr_native_crates_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x80055A24u, tsr_native_shadows_draw);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x8004010Cu, tsr_native_camera_update);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", 0x8007BCC4u, tsr_native_path_point);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", UI_TEXT_FN, tsr_ui_text_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", FRAME_START_FN, tsr_frame_start_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", UI_ICON_FN, tsr_ui_icon_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", SKY_END_FN, tsr_sky_end_entry);
    (void)psx_mod_register_function_entry_plugin(
        "toystoryracer.widescreen", SKY_DRAW_FN, tsr_sky_draw_entry);
}
