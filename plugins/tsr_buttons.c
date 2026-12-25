/* The pad's buttons in the game's texts, as the player's own pad has them.
 *
 * The four buttons are letters of the game's text sheet: a grey ball with a
 * sign on it, 32 x 32 texels of 16 colours, one palette for the four. Here the
 * same ball gets Xbox's or Nintendo's letter for that PLACE of the pad (the
 * cross is A on an Xbox pad, B on a Nintendo one). It is each PC's own choice
 * and the PCs of an online game must stay the same, so the pictures are changed
 * in the video memory only, with no console command (psx_mod_vram_put); what is
 * there is looked at first: the game's own pictures or ours, else another sheet
 * is loaded and nothing is touched. */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "gpu.h"
#include "mod_plugins.h"

#define PKG       "toystoryracer.widescreen"
#define LETTERS   0x8009ED40u   /* from ' ' on: u, v, width, palette */
#define FONT_PAGE 0x800DB160u   /* halfword: texture page */
#define FONT_CLUT 0x800DB162u   /* halfword: palette */

enum { PLAYSTATION, XBOX, SWITCH, STYLES };
enum { TRIANGLE, CIRCLE, CROSS, SQUARE, BUTTONS };   /* the sheet's letters 0x5B.. */
#define SIDE 32
typedef struct { uint16_t pal[16], row[BUTTONS][SIDE][SIDE / 4]; } Set;
static Set s_set[STYLES];       /* the first one: the game's, kept when first seen */
static int s_made;

/* the game's own pictures: a sum of their texels and colours */
#define OWN_SUM 0xECC676BCu
static uint32_t sum(const Set* s) {
    const uint8_t* b = (const uint8_t*)s;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *s; ++i) h = (h ^ b[i]) * 16777619u;
    return h;
}

static float seg(float x, float y, float ax, float ay, float bx, float by) {
    const float dx = bx - ax, dy = by - ay;
    float t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return hypotf(x - ax - t * dx, y - ay - t * dy);
}
/* how far from the letter's strokes; the ball is the circle of radius 1, y down */
static float strokes(char c, float x, float y) {
    float d;
    if (c == 'A') return fminf(seg(x, y, -.40f, .48f, 0, -.52f), fminf(seg(x, y, .40f, .48f, 0, -.52f), seg(x, y, -.25f, .17f, .25f, .17f)));
    if (c == 'X') return fminf(seg(x, y, -.38f, -.50f, .38f, .48f), seg(x, y, .38f, -.50f, -.38f, .48f));
    if (c == 'Y') return fminf(seg(x, y, -.38f, -.50f, 0, .02f), fminf(seg(x, y, .38f, -.50f, 0, .02f), seg(x, y, 0, .02f, 0, .48f)));
    d = seg(x, y, -.30f, -.50f, -.30f, .48f);                    /* B: the back, three bars, two bows */
    d = fminf(d, fminf(seg(x, y, -.30f, -.50f, .08f, -.50f), fminf(seg(x, y, -.30f, -.02f, .10f, -.02f), seg(x, y, -.30f, .48f, .10f, .48f))));
    if (x > .08f) d = fminf(d, fabsf(hypotf(x - .08f, y + .26f) - .24f));
    if (x > .10f) d = fminf(d, fabsf(hypotf(x - .10f, y - .23f) - .25f));
    return d;
}

static int texel(const Set* s, int b, int x, int y) { return s->row[b][y][x >> 2] >> (4 * (x & 3)) & 15; }
static uint16_t rgb(int r, int g, int b) { return (uint16_t)(0x8000 | r >> 3 | g >> 3 << 5 | b >> 3 << 10); }

/* Colours 1 to 7 are the signs', 8 to 15 the ball's: the bare ball is what
 * the four pictures have around their signs. */
static void make(void) {
    static const char k_letter[STYLES][BUTTONS + 1] = { "", "YBAX", "XABY" };
    const Set* own = &s_set[PLAYSTATION];
    uint8_t ball[SIDE][SIDE];
    for (int y = 0; y < SIDE; ++y) for (int x = 0; x < SIDE; ++x) {
        int v = -1;
        for (int b = 0; b < BUTTONS && v < 0; ++b) { const int t = texel(own, b, x, y); if (!t || t > 7) v = t; }
        ball[y][x] = (uint8_t)(v < 0 ? (x ? ball[y][x - 1] : 0) : v);
        if (ball[y][x] == 13) ball[y][x] = 12;      /* (a grey given up for the blue's dark) */
    }
    for (int s = XBOX; s < STYLES; ++s) {
        Set* to = &s_set[s];
        memcpy(to->pal, own->pal, sizeof to->pal);
        if (s == XBOX) {                            /* each letter's colour, and between it and the ball */
            to->pal[1] = rgb(112, 224, 80);  to->pal[2] = rgb(88, 144, 80);
            to->pal[3] = rgb(248, 88, 72);   to->pal[4] = rgb(160, 72, 80);
            to->pal[5] = rgb(88, 168, 255);  to->pal[13] = rgb(80, 112, 168);
            to->pal[6] = rgb(255, 208, 48);  to->pal[7] = rgb(168, 136, 72);
        } else {
            to->pal[1] = rgb(248, 248, 248); to->pal[2] = rgb(160, 156, 168);
            to->pal[13] = own->pal[12];
        }
        for (int b = 0; b < BUTTONS; ++b) {
            const char c = k_letter[s][b];
            const int full = s == SWITCH || c == 'A' ? 1 : c == 'B' ? 3 : c == 'X' ? 5 : 6;
            const int half = s == SWITCH || c == 'A' ? 2 : c == 'B' ? 4 : c == 'X' ? 13 : 7;
            memset(to->row[b], 0, sizeof to->row[b]);
            for (int y = 0; y < SIDE; ++y) for (int x = 0; x < SIDE; ++x) {
                int n = 0, t = ball[y][x];
                for (int k = 0; k < 64; ++k)
                    n += strokes(c, ((float)x + ((float)(k & 7) + .5f) / 8 - 15.0f) / 14.5f, ((float)y + ((float)(k >> 3) + .5f) / 8 - 15.0f) / 14.5f) < .115f;
                if (n >= 42) t = full; else if (n >= 16) t = half;
                to->row[b][y][x >> 2] |= (uint16_t)(t << (4 * (x & 3)));
            }
        }
    }
    s_made = 1;
}

static int style(void) {
    char v[16];
    if (!psx_mod_option_value(PKG, "widescreen", "button_icons", v, sizeof v)) return PLAYSTATION;
    if (!strcmp(v, "xbox")) return XBOX;
    if (!strcmp(v, "switch")) return SWITCH;
    if (strcmp(v, "auto")) return PLAYSTATION;
    const int pad = psx_mod_pad_brand();
    return pad == 2 ? XBOX : pad == 3 ? SWITCH : PLAYSTATION;
}
/* the two upper shoulder buttons' names (tsr_settings.c) */
const char* tsr_shoulders(void) {
    static const char* const k[STYLES] = { "L1 R1", "LB RB", "L R" };
    return k[style()];
}

int tsr_buttons_known(void) { return s_made; }

/* once a vblank (tsr_settings_vblank) */
void tsr_buttons_vblank(void) {
    const int page = psx_mod_read_half(FONT_PAGE), clut = psx_mod_read_half(FONT_CLUT);
    if (!clut || page >> 7 & 3) return;
    const uint16_t* v = gpu_get_vram();
    int px[BUTTONS], py[BUTTONS], pal = -1;
    Set now;
    for (int b = 0; b < BUTTONS; ++b) {
        const uint32_t e = LETTERS + 4u * (uint32_t)(0x5B - 32 + b);
        const int p = psx_mod_read_byte(e + 3u);
        if (psx_mod_read_byte(e + 2u) != SIDE || (pal >= 0 && p != pal)) return;
        pal = p;
        px[b] = (page & 15) * 64 + psx_mod_read_byte(e) / 4;
        py[b] = (page >> 4 & 1) * 256 + psx_mod_read_byte(e + 1u);
        if (px[b] > 1024 - SIDE / 4 || py[b] > 512 - SIDE) return;
        for (int y = 0; y < SIDE; ++y) memcpy(now.row[b][y], v + 1024 * (py[b] + y) + px[b], SIDE / 2);
    }
    const int c = clut + pal, cx = (c & 63) * 16, cy = c >> 6 & 511;
    memcpy(now.pal, v + 1024 * cy + cx, sizeof now.pal);
    const int want = style();
    if (s_made && !memcmp(&now, &s_set[want], sizeof now)) return;
    int known = 0;
    for (int s = 0; s < STYLES && s_made && !known; ++s) known = !memcmp(&now, &s_set[s], sizeof now);
    if (!known) {
        if (s_made || sum(&now) != OWN_SUM) return;
        s_set[PLAYSTATION] = now;
        make();
        if (want == PLAYSTATION) return;
    }
    const Set* to = &s_set[want];
    psx_mod_vram_put(cx, cy, 16, 1, to->pal);
    for (int b = 0; b < BUTTONS; ++b) psx_mod_vram_put(px[b], py[b], SIDE / 4, SIDE, to->row[b][0]);
}
