/*
 * The launcher's settings inside the game.
 *
 * OPTIONS had VOLUME, SCREEN and VIBRATION: SCREEN moved the picture for a
 * television that cuts it, of no use here, so its place (and its button,
 * Circle) is SETTINGS: the players' controllers, picture and sound, the mod's
 * options. What the rows are and do is the runtime's (psx_mod_settings_*).
 *
 * The page is written with the game's own letters (their pictures read from
 * video memory, their table from the program) but drawn here, over the window,
 * when the picture is shown: the console's memory, its packets, its save
 * states and an online game know nothing of it. Each PC opens its own; its
 * buttons stay here and never reach the game or the other PCs. Nothing in this
 * file writes the console's memory, so nothing here can ever look like a
 * difference between two PCs.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_state.h"
#include "gpu.h"
#include "mod_plugins.h"

#define PKG     "toystoryracer.widescreen"
#define LETTERS      0x8009ED40u   /* from ' ' on: u, v, width, palette (-1: the text's colours) */
#define ACCENTS      0x8009EE40u   /* u, v, width, height */
#define FONT_PAGE    0x800DB160u   /* halfword: texture page */
#define FONT_CLUT    0x800DB162u   /* halfword: palette */

#define B_SELECT 0x0001u
#define B_START  0x0008u
#define B_UP     0x0010u
#define B_RIGHT  0x0020u
#define B_DOWN   0x0040u
#define B_LEFT   0x0080u
#define B_L1     0x0400u
#define B_R1     0x0800u
#define B_TRI    0x1000u
#define B_CIRCLE 0x2000u
#define B_CROSS  0x4000u

const char* tsr_shoulders(void);      /* tsr_buttons.c */
void tsr_buttons_vblank(void);
int tsr_online_status(void);          /* 4 playing */
void tsr_picture_options(void);       /* mod_toy_story_racer_widescreen.c: the live options, read again */
void tsr_quick_start_options(void);   /* tsr_quick_start.c */
int g_tsr_page_open;                  /* tsr_quick_start.c: no demo meanwhile */

/* ---- texts ---------------------------------------------------------------- */
enum { L_EN, L_FR, L_DE, L_IT, L_ES, L_NL, LANGS };
static const char* const s_codes[LANGS] = { "en", "fr", "de", "it", "es", "nl" };
/* how the game writes SCREEN in each (its first letters tell the language) */
static const struct { const char* text; int lang; } s_screen[] = {
    { "SCREEN", L_EN }, { "ECRAN", L_FR }, { "BILDSCHIRM", L_DE },
    { "SCHERMO", L_IT }, { "PANTALLA", L_ES }, { "SCHERM", L_NL },
};
static const char* const s_name[LANGS] = { "SETTINGS", "REGLAGES", "EINSTELLUNGEN", "IMPOSTAZIONI", "AJUSTES", "INSTELLINGEN" };
static int s_lang;
static const char* const s_words[][LANGS] = {
    { "Players", "Joueurs", "Spieler", "Giocatori", "Jugadores", "Spelers" },
    { "Picture and sound", "Image et son", "Bild und Ton", "Video e audio", "Imagen y sonido", "Beeld en geluid" },
    { "Mod options", "Options du mod", "Mod-Optionen", "Opzioni della mod", "Opciones del mod", "Mod-opties" },
    { "Change", "Changer", "Ändern", "Cambia", "Cambiar", "Wijzigen" },
    { "Page", "Page", "Seite", "Pagina", "Página", "Pagina" },
    { "Back", "Retour", "Zurück", "Indietro", "Atrás", "Terug" },
    { "Counts from the next start", "Au prochain démarrage", "Gilt ab dem nächsten Start", "Vale dal prossimo avvio", "Vale desde el próximo inicio", "Geldt vanaf de volgende start" },
    { "Online: the host's counts for all", "En ligne : celui de l'hôte vaut pour tous", "Online: es gilt der des Hosts", "Online: vale quella dell'host per tutti", "En línea: vale el del anfitrión", "Online: die van de host geldt" },
    { "Player", "Joueur", "Spieler", "Giocatore", "Jugador", "Speler" },
    { "Not connected", "Non connectée", "Nicht verbunden", "Non collegato", "No conectado", "Niet verbonden" },
    { "Nobody", "Personne", "Niemand", "Nessuno", "Nadie", "Niemand" },
    { "Keyboard", "Clavier", "Tastatur", "Tastiera", "Teclado", "Toetsenbord" },
    { "Type", "Type", "Typ", "Tipo", "Tipo", "Type" },
    { "Digital", "Numérique", "Digital", "Digitale", "Digital", "Digitaal" },
    { "Analog", "Analogique", "Analog", "Analogico", "Analógico", "Analoog" },
    { "Screen", "Écran", "Bildschirm", "Schermo", "Pantalla", "Scherm" },
    { "Window", "Fenêtre", "Fenster", "Finestra", "Ventana", "Venster" },
    { "Full screen", "Plein écran", "Vollbild", "Schermo intero", "Pantalla completa", "Volledig scherm" },
    { "Exclusive full screen", "Plein écran exclusif", "Exklusives Vollbild", "Schermo intero esclusivo", "Pantalla completa exclusiva", "Exclusief volledig scherm" },
    { "Volume", "Volume", "Lautstärke", "Volume", "Volumen", "Volume" },
    { "Scanlines", "Lignes de balayage", "Scanlines", "Scanline", "Líneas de barrido", "Scanlines" },
    { "Renderer", "Moteur de rendu", "Renderer", "Motore grafico", "Renderizador", "Renderer" },
    { "Resolution", "Résolution", "Auflösung", "Risoluzione", "Resolución", "Resolutie" },
    { "Match display", "Celle de l'écran", "Wie Bildschirm", "Come lo schermo", "La de la pantalla", "Als het scherm" },
    { "Native", "D'origine", "Original", "Originale", "Original", "Origineel" },
    { "Texture filter", "Filtre de textures", "Texturfilter", "Filtro texture", "Filtro de texturas", "Textuurfilter" },
    { "Smooth", "Lisse", "Weich", "Morbido", "Suave", "Zacht" },
    { "Sharp", "Net", "Scharf", "Nitido", "Nítido", "Scherp" },
    { "Antialiasing", "Anticrénelage", "Kantenglättung", "Antialiasing", "Antialiasing", "Antialiasing" },
    { "On", "Oui", "An", "Sì", "Sí", "Aan" },
    { "Off", "Non", "Aus", "No", "No", "Uit" },
    { "Restart the game now", "Redémarrer le jeu", "Spiel jetzt neu starten", "Riavvia il gioco ora", "Reiniciar el juego ahora", "Spel nu herstarten" },
    { "Watch the others", "Voir les autres", "Den anderen zusehen", "Guarda gli altri", "Ver a los demás", "Bekijk de anderen" },
    { "Every player has a controller already", "Chaque joueur a déjà une manette", "Jeder Spieler hat schon einen Controller", "Ogni giocatore ha già un controller", "Cada jugador ya tiene un mando", "Elke speler heeft al een controller" },
    { "Not possible with the other choices", "Impossible avec les autres choix", "Mit der übrigen Auswahl nicht möglich", "Non possibile con le altre scelte", "No es posible con las otras opciones", "Niet mogelijk met de andere keuzes" },
};
static const char* translate(const char* text) {
    if (s_lang > 0)
        for (size_t i = 0; i < sizeof s_words / sizeof s_words[0]; ++i)
            if (!strcmp(s_words[i][0], text)) return s_words[i][s_lang];
    return NULL;
}
static const char* say(const char* text) { const char* t = translate(text); return t ? t : text; }

/* ---- the options that count at once --------------------------------------- */
static const struct { const char* feature; const char* id; int host; } s_live[] = {
    { "widescreen", "aspect", 0 }, { "widescreen", "high_refresh_vsync", 0 }, { "widescreen", "hud_size", 0 },
    { "widescreen", "sketch_size", 0 }, { "widescreen", "three_players_side", 0 }, { "widescreen", "button_icons", 0 }, { "widescreen", "minimap_position", 0 },
    { "widescreen", "cpu_overclock", 1 }, { "widescreen", "music_change", 1 },
    { "online", "netcode", 1 }, { "quick-start", "demo", 0 },
};

/* ---- the page ------------------------------------------------------------- */
#define ROWS 9
static const char* const s_tabs[3] = { "Players", "Picture and sound", "Mod options" };
static int s_open, s_tab, s_sel, s_top, s_wait;
static uint32_t s_calls, s_seen = 0x80000000u, s_repeat;
static uint16_t s_was;
static uint32_t s_serial = 1u;
static int s_dirty;
static char s_status[96];
static uint32_t s_status_at;

static int playing(void) { return tsr_online_status() == 4; }
/* an online game goes on: no row that would end it */
static int rows_n(void) {
    int n = psx_mod_settings_rows();
    PSXModSettingsRow r;
    if (playing()) while (n > 0 && psx_mod_settings_row(n - 1, &r) && r.kind == PSX_MOD_SETTINGS_ACTION) --n;
    return n;
}
static void to_tab(int tab) {
    s_tab = (tab + 3) % 3;
    s_sel = s_top = 0;
    s_dirty = 1;
    s_status[0] = 0;
    (void)psx_mod_settings_open(s_tab);
}
static int s_tip, s_tip_player;       /* the line over the game (tsr_settings_prompt) */
static void page_close(void) {
    if (!s_open) return;
    s_open = g_tsr_page_open = 0;
    s_wait = 1;
    psx_mod_settings_close();
    psx_mod_window_pictures_show(s_tip);
}
static void page_open(void) {
    psx_mod_set_text_language(s_codes[s_lang]);
    if (!psx_mod_settings_open(s_tab)) return;
    s_open = g_tsr_page_open = 1;
    to_tab(s_tab);
    psx_mod_window_pictures_show(1);
}
static int s_sound;
int tsr_settings_sound(void) { const int k = s_sound; s_sound = 0; return k; }   /* a move: the menu's sound is due */

static uint16_t held(const PSXModPad* p) {
    uint16_t b = (uint16_t)~p->buttons;
    if (p->analog) {
        if (p->lx < 40) b |= B_LEFT; else if (p->lx > 215) b |= B_RIGHT;
        if (p->ly < 40) b |= B_UP; else if (p->ly > 215) b |= B_DOWN;
    }
    return b;
}
static void nothing(PSXModPad* p) {
    p->buttons = 0xFFFFu;
    p->lx = p->ly = p->rx = p->ry = 0x80u;
}
static void change(int dir, int accept) {
    PSXModSettingsRow r;
    if (!psx_mod_settings_row(s_sel, &r)) return;
    psx_mod_settings_change(s_sel, dir, accept);
    tsr_picture_options();
    tsr_quick_start_options();
    snprintf(s_status, sizeof s_status, "%s", psx_mod_settings_status());
    s_status_at = s_calls;
    s_dirty = 1;
}

/* This PC's pads on their way to the game (and to the other PCs), once a
 * frame. Returns 1 when they are the page's: the game gets none. */
int tsr_settings_pads(PSXModPad pads[2]) {
    ++s_calls;
    const int shown = s_calls - s_seen < 8u;         /* the OPTIONS prompt is on the screen */
    const uint16_t now = held(&pads[0]), pressed = (uint16_t)(now & ~s_was);
    s_was = now;
    if (!s_open) {
        if (s_wait) {                                 /* until the last button is let go */
            if (!((uint16_t)~pads[0].buttons)) s_wait = 0;
            nothing(&pads[0]);
            return 1;
        }
        if (!shown) return 0;
        pads[1].buttons |= B_CIRCLE;                  /* the old SCREEN page is gone */
        if (!(pressed & B_CIRCLE)) { pads[0].buttons |= B_CIRCLE; return 0; }
        page_open();
        nothing(&pads[0]);
        nothing(&pads[1]);
        return 1;
    }
    nothing(&pads[0]);
    nothing(&pads[1]);
    if (!shown) { page_close(); return 1; }           /* the game went elsewhere */
    if (psx_mod_settings_poll()) s_dirty = 1;
    if (s_status[0] && s_calls - s_status_at > 240u) { s_status[0] = 0; s_dirty = 1; }
    uint16_t act = pressed;
    const uint16_t dirs = B_UP | B_DOWN | B_LEFT | B_RIGHT;
    if (pressed & dirs) s_repeat = s_calls + 22u;
    else if ((now & dirs) && (int32_t)(s_calls - s_repeat) >= 0) { act |= now & dirs; s_repeat = s_calls + 5u; }
    const int n = rows_n();
    if (act) s_sound = 1;
    if (act & (B_TRI | B_CIRCLE | B_START)) { page_close(); return 1; }
    if (act & B_L1) to_tab(s_tab + 2);
    else if (act & B_R1) to_tab(s_tab + 1);
    else if (n > 0) {
        if (act & B_UP) { s_sel = (s_sel + n - 1) % n; s_dirty = 1; }
        else if (act & B_DOWN) { s_sel = (s_sel + 1) % n; s_dirty = 1; }
        else if (act & B_LEFT) change(-1, 0);
        else if (act & B_RIGHT) change(1, 0);
        else if (act & B_CROSS) change(1, 1);
    }
    if (s_sel >= rows_n()) s_sel = rows_n() > 0 ? rows_n() - 1 : 0;
    return 1;
}

/* the OPTIONS prompt: SCREEN is SETTINGS (the language: the word shown) */
static char s_label[24];
const char* tsr_settings_label(uint32_t text) {
    char t[16];
    int n = 0;
    for (; n < 15; ++n) if (!(t[n] = (char)psx_mod_read_byte(text + (uint32_t)n))) break;
    t[n] = 0;
    if ((uint8_t)t[0] == 0x90u) t[0] = 'E';           /* an accented E */
    for (size_t i = 0; i < sizeof s_screen / sizeof s_screen[0]; ++i)
        if (!strcmp(t, s_screen[i].text)) {
            s_lang = s_screen[i].lang;
            s_seen = s_calls;
            snprintf(s_label, sizeof s_label, "%s", s_name[s_lang]);
            return s_label;
        }
    return NULL;
}

/* ---- the game's letters, in the window's pixels --------------------------- */
static uint32_t* s_px;
static int s_pw, s_ph;
static const uint16_t* s_vram;
static int s_page, s_clut, s_clip0, s_clip1;

typedef struct { uint32_t top, foot; } Colour;        /* 0xRRGGBB, as the game shades its texts */
static const Colour C_TITLE = { 0xFFE060u, 0xFF7010u }, C_LINE = { 0xFFFFFFu, 0x90B8FFu }, C_VALUE = { 0xB0FF80u, 0x30C020u },
                    C_ON = { 0xFFFF60u, 0xFFA000u }, C_DIM = { 0xA0A8C0u, 0x707898u }, C_NOTE = { 0xFFB0A0u, 0xFF5040u };

static uint16_t texel(int u, int v, int clut) {
    const int mode = s_page >> 7 & 3, x0 = (s_page & 15) * 64, y0 = (s_page >> 4 & 1) * 256;
    const uint16_t* line = s_vram + 1024 * ((y0 + (v & 255)) & 511);
    u &= 255;
    if (mode >= 2) return line[(x0 + u) & 1023];
    const uint16_t w = line[(x0 + (mode ? u >> 1 : u >> 2)) & 1023];
    const int i = mode ? w >> (8 * (u & 1)) & 255 : w >> (4 * (u & 3)) & 15;
    return s_vram[1024 * (clut >> 6 & 511) + (((clut & 63) * 16 + i) & 1023)];
}
/* a letter's picture at x, y, w x h window pixels, its texels mixed smoothly */
static void blit(int u, int v, int tw, int th, int clut, int own, double x, double y, double w, double h, Colour c) {
    const int x0 = (int)x, x1 = (int)(x + w + 0.999), y0 = (int)y, y1 = (int)(y + h + 0.999);
    if (tw <= 0 || th <= 0 || w <= 0.0 || h <= 0.0) return;
    for (int py = y0 < 0 ? 0 : y0; py < y1 && py < s_ph; ++py) {
        const double fv = (py + 0.5 - y) * th / h - 0.5;
        const double t = (py + 0.5 - y) / h, g = t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
        double shade[3];
        for (int k = 0; k < 3; ++k) {
            const int a = c.top >> (16 - 8 * k) & 255, b = c.foot >> (16 - 8 * k) & 255;
            shade[k] = own ? 1.0 : (a + (b - a) * g) / 150.0;   /* the console's full shade is 128 */
        }
        for (int px = x0 < s_clip0 ? s_clip0 : x0; px < x1 && px < s_clip1; ++px) {
            const double fu = (px + 0.5 - x) * tw / w - 0.5;
            double sum[4] = { 0, 0, 0, 0 };
            const int bu = (int)(fu + 1.0) - 1, bv = (int)(fv + 1.0) - 1;
            for (int k = 0; k < 4; ++k) {
                const int tu = bu + (k & 1), tv = bv + (k >> 1);
                const double q = (k & 1 ? fu - bu : 1.0 - (fu - bu)) * (k >> 1 ? fv - bv : 1.0 - (fv - bv));
                if (tu < 0 || tv < 0 || tu >= tw || tv >= th || q <= 0.0) continue;
                const uint16_t e = texel(u + tu, v + tv, clut);
                if (!e) continue;
                sum[0] += q * (e & 31); sum[1] += q * (e >> 5 & 31); sum[2] += q * (e >> 10 & 31); sum[3] += q;
            }
            if (sum[3] < 0.02) continue;
            uint32_t* to = s_px + (size_t)py * (size_t)s_pw + px;
            const double a = sum[3] > 1.0 ? 1.0 : sum[3], under = (*to >> 24) / 255.0, whole = a + under * (1.0 - a);
            uint32_t out = (uint32_t)(whole * 255.0 + 0.5) << 24;
            for (int k = 0; k < 3; ++k) {
                double m = sum[k] / sum[3] * 255.0 / 31.0 * shade[k];
                m = (m * a + (*to >> (16 - 8 * k) & 255) * under * (1.0 - a)) / whole;
                out |= (uint32_t)(m > 255.0 ? 255.0 : m + 0.5) << (16 - 8 * k);
            }
            *to = out;
        }
    }
}

/* the next letter of a UTF-8 text: the game's code (32 on), its accent or -1;
 * raw: small letters are the buttons' pictures */
static int letter(const char** at, int raw, int* accent) {
    const uint8_t* t = (const uint8_t*)*at;
    int c = *t++;
    *accent = -1;
    if (c == 0xC3 && *t) {
        static const char base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPS";
        static const signed char mark[] = { 2,1,0,4,3,-1,-1,5,2,1,0,3,2,1,0,3,-1,4,2,1,0,4,3,-1,-1,2,1,0,3,1,-1,-1 };
        int k = *t++ & 63;
        if (k >= 32 && k != 63) k -= 32;
        if (k > 31) k = 31;
        c = base[k]; *accent = mark[k];
    } else if (c >= 0x80) {
        while ((*t & 0xC0) == 0x80) ++t;
        c = ' ';
    } else if (c >= 'a' && c <= 'z' && !raw) c -= 32;
    else if (raw) {                                    /* as the game's drawer does */
        static const char from[] = "toxscflwbdna", to[] = "\x5B\x5C\x5D\x5E\x5E\x5F\x24\x23\x22\x28\x29\x3D";
        const char* f = strchr(from, c);
        if (f && c) c = c == 's' ? 0x5E : c == 'c' ? 0x5F : c == 'f' ? 0x24 : c == 'l' ? 0x23 : (uint8_t)to[f - from];
    }
    *at = (const char*)t;
    /* the places of these hold buttons and signs */
    if (!raw && (c < 32 || c > 'Z' || strchr("\"#$()*<=>&", c))) c = c == '(' || c == ')' ? 0 : ' ';
    return c;
}
/* a text at x, y (window pixels), its letters h high; returns its width.
 * squeeze < 1: narrower letters. draw 0: only measured */
static double text(const char* s, double x, double y, double h, double squeeze, Colour c, int raw, int draw) {
    const double sy = h / 32.0, sx = sy * squeeze, from = x;
    while (*s) {
        int accent;
        const int code = letter(&s, raw, &accent);
        if (!code) continue;
        const uint32_t e = LETTERS + 4u * (uint32_t)(code - 32);
        const int w = (signed char)psx_mod_read_byte(e + 2u), pal = (signed char)psx_mod_read_byte(e + 3u);
        if (draw && code != ' ') {
            blit(psx_mod_read_byte(e), psx_mod_read_byte(e + 1u), w, 32, pal == -1 ? s_clut : s_clut + pal, pal != -1, x, y, w * sx, h, c);
            if (accent >= 0) {
                const uint32_t a = ACCENTS + 4u * (uint32_t)accent;
                const int aw = psx_mod_read_byte(a + 2u), ah = psx_mod_read_byte(a + 3u);
                blit(psx_mod_read_byte(a), psx_mod_read_byte(a + 1u), aw, ah, s_clut, 0, x + (w * sx - aw * sx) / 2.0,
                     accent == 5 ? y + h - 2.0 * sy : y - ah * sy + 4.0 * sy, aw * sx, ah * sy, c);
            }
        }
        x += (w - 6) * sx;                             /* as close as the game sets them */
    }
    return x - from + (x > from ? 6 * sx : 0.0);
}
/* in at most `most` pixels, right or left of x */
static void line(const char* s, double x, double y, double h, double most, int right, Colour c, int raw) {
    const double w = text(s, 0, 0, h, 1.0, c, raw, 0), q = w > most && w > 0.0 ? most / w : 1.0;
    (void)text(s, right ? x - w * q : x, y, h, q, c, raw, 1);
}
static void box(double x, double y, double w, double h, double r, uint32_t argb) {
    const int y1 = (int)(y + h), x1 = (int)(x + w);
    for (int py = (int)y < 0 ? 0 : (int)y; py < y1 && py < s_ph; ++py) {
        double in = 0.0;
        const double d = py + 0.5 < y + r ? y + r - py - 0.5 : py + 0.5 > y + h - r ? py + 0.5 - (y + h - r) : 0.0;
        if (d > 0.0) { double k = 1.0 - d * d / (r * r), q = r; if (k < 0) k = 0; for (int i = 0; i < 12; ++i) q = (q + r * r * k / (q > 0.01 ? q : 0.01)) / 2.0; in = r - q; }
        for (int px = (int)(x + in) < 0 ? 0 : (int)(x + in); px < x1 - (int)in && px < s_pw; ++px) s_px[(size_t)py * (size_t)s_pw + px] = argb;
    }
}

static void compose(void) {
    const uint32_t veil = 0x70060A20u;                 /* the game stays in sight behind */
    for (size_t i = 0; i < (size_t)s_pw * (size_t)s_ph; ++i) s_px[i] = veil;
    s_vram = gpu_get_vram();
    s_page = psx_mod_read_half(FONT_PAGE);
    s_clut = psx_mod_read_half(FONT_CLUT);
    s_clip0 = 0; s_clip1 = s_pw;
    double k = s_ph / 240.0;                           /* the console's lines */
    if (s_pw < 316.0 * k) k = s_pw / 316.0;
    const double wide = s_pw / k > 420.0 ? 400.0 * k : s_pw - 16.0 * k, x0 = (s_pw - wide) / 2.0, x1 = x0 + wide;
    double y = (s_ph - 240.0 * k) / 2.0 + 12.0 * k;
    box(x0 - 10.0 * k, y - 6.0 * k, wide + 24.0 * k, 228.0 * k, 9.0 * k, 0xDC0A1232u);   /* the game's prompt may be under it */
    double w = text(s_name[s_lang], 0, 0, 20.0 * k, 1.0, C_TITLE, 0, 0);
    (void)text(s_name[s_lang], (s_pw - w) / 2.0, y, 20.0 * k, 1.0, C_TITLE, 0, 1);
    y += 25.0 * k;
    for (int i = 0; i < 3; ++i) {                      /* the pages' names side by side */
        const double cell = wide / 3.0, cx = x0 + cell * i;
        const char* t = say(s_tabs[i]);
        w = text(t, 0, 0, 12.0 * k, 1.0, C_DIM, 0, 0);
        const double most = cell - 8.0 * k, q = w > most ? most / w : 1.0;
        if (i == s_tab) box(cx + 1.0 * k, y - 2.0 * k, cell - 2.0 * k, 16.0 * k, 4.0 * k, 0xE0284890u);
        (void)text(t, cx + (cell - w * q) / 2.0, y, 12.0 * k, q, i == s_tab ? C_ON : C_DIM, 0, 1);
    }
    y += 21.0 * k;
    const int n = rows_n();
    if (s_sel < s_top) s_top = s_sel;
    if (s_sel >= s_top + ROWS) s_top = s_sel - ROWS + 1;
    if (s_top > n - ROWS) s_top = n > ROWS ? n - ROWS : 0;
    PSXModSettingsRow r, sel;
    memset(&sel, 0, sizeof sel);
    for (int i = s_top; i < n && i < s_top + ROWS; ++i, y += 15.5 * k) {
        if (!psx_mod_settings_row(i, &r)) break;
        const int on = i == s_sel;
        if (on) { sel = r; box(x0 - 3.0 * k, y - 1.5 * k, wide + 6.0 * k, 15.0 * k, 4.0 * k, 0xD0183070u); }
        const double in = r.indent ? 10.0 * k : 0.0;
        line(r.label, x0 + in, y, 12.0 * k, (r.value[0] ? wide * 0.60 : wide) - in, 0, on ? C_ON : C_LINE, 0);
        if (r.value[0]) line(r.value, x1, y, 12.0 * k, wide * 0.38, 1, on ? C_ON : C_VALUE, 0);
    }
    if (n > ROWS) {                                    /* where in the list */
        const double top = (s_ph - 240.0 * k) / 2.0 + 58.0 * k, all = 15.5 * k * ROWS;
        box(x1 + 6.0 * k, top, 2.5 * k, all, 1.2 * k, 0x80405080u);
        box(x1 + 6.0 * k, top + all * s_top / n, 2.5 * k, all * ROWS / n, 1.2 * k, 0xFFFFC040u);
    }
    y = (s_ph - 240.0 * k) / 2.0 + 201.0 * k;
    const char* note = s_status[0] ? s_status : sel.restart ? say("Counts from the next start") : "";
    if (playing() && !s_status[0])
        for (size_t i = 0; i < sizeof s_live / sizeof s_live[0]; ++i)
            if (s_live[i].host && psx_mod_settings_row_is(s_sel, s_live[i].feature, s_live[i].id))
                note = say("Online: the host's counts for all");
    if (note[0]) {
        w = text(note, 0, 0, 11.0 * k, 1.0, C_NOTE, 0, 0);
        const double q = w > wide ? wide / w : 1.0;
        (void)text(note, (s_pw - w * q) / 2.0, y, 11.0 * k, q, C_NOTE, 0, 1);
    }
    y += 15.0 * k;                                     /* the buttons */
    double x = 0.0;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) x = (s_pw - x) / 2.0;
        const char* const b[3] = { "x", "", "t" };
        const char* const t[3] = { "Change", "Page", "Back" };
        for (int i = 0; i < 3; ++i) {
            x += i == 1 ? text(tsr_shoulders(), x, y, 12.0 * k, 1.0, C_VALUE, 0, pass) : text(b[i], x, y, 12.0 * k, 1.0, C_LINE, 1, pass);
            x += 5.0 * k;
            x += text(say(t[i]), x, y, 12.0 * k, 1.0, C_DIM, 0, pass) + (i < 2 ? 16.0 * k : 0.0);
        }
    }
}

/* An eliminated player online may watch the others (tsr_online.c): a line at
 * the top says how, and whose view it is (player 1.., -1 the game's own, 0
 * the player's). */
#define LANGUAGE 0x800A9820u          /* byte: the game's text language, in s_codes' order */
void tsr_settings_prompt(int on, int player) {
    if (on == s_tip && player == s_tip_player) return;
    s_tip = on; s_tip_player = player;
    s_dirty = 1;
    if (!s_open) psx_mod_window_pictures_show(on);
}
static void compose_tip(double k) {
    const int own = s_lang, lang = psx_mod_read_byte(LANGUAGE);
    char who[32];
    memset(s_px, 0, (size_t)s_pw * (size_t)s_ph * 4u);
    s_vram = gpu_get_vram();
    s_page = psx_mod_read_half(FONT_PAGE);
    s_clut = psx_mod_read_half(FONT_CLUT);
    s_clip0 = 0; s_clip1 = s_pw;
    if (lang < LANGS) s_lang = lang;
    if (s_tip_player > 0) snprintf(who, sizeof who, "%s %d", say("Player"), s_tip_player);
    else snprintf(who, sizeof who, "%s", s_tip_player ? "CPU" : say("Watch the others"));
    s_lang = own;
    const double h = 11.0 * k, a = text(tsr_shoulders(), 0, 0, h, 1.0, C_VALUE, 0, 0), gap = 6.0 * k,
                 w = a + gap + text(who, 0, 0, h, 1.0, C_ON, 0, 0), x = (s_pw - w) / 2.0;
    box(x - 7.0 * k, 0, w + 14.0 * k, 16.0 * k, 5.0 * k, 0xB00A1232u);
    (void)text(tsr_shoulders(), x, 2.5 * k, h, 1.0, C_VALUE, 0, 1);
    (void)text(who, x + a + gap, 2.5 * k, h, 1.0, C_ON, 0, 1);
}

static int picture(PSXModWindowPicture* out, int ww, int wh, const int rect[4]) {
    (void)ww; (void)wh;
    if ((!s_open && !s_tip) || rect[2] <= 0 || rect[3] <= 0) return 0;
    const double k = rect[3] / 240.0;
    const int high = s_open ? rect[3] : (int)(17.0 * k) + 1;
    if (!s_px || s_pw != rect[2] || s_ph != high) {
        free(s_px);
        s_pw = rect[2]; s_ph = high;
        s_px = (uint32_t*)malloc((size_t)s_pw * (size_t)s_ph * 4u);
        s_dirty = 1;
        if (!s_px) return 0;
    }
    if (s_dirty) { s_dirty = 0; if (s_open) compose(); else compose_tip(k); ++s_serial; }
    out[0].pixels = s_px; out[0].w = s_pw; out[0].h = s_ph;
    out[0].x = rect[0]; out[0].y = rect[1] + (s_open ? 0 : (int)(6.0 * k)); out[0].serial = s_serial;
    return 1;
}

/* called by the widescreen plugin (one callback of a kind for each plugin id) */
extern int g_tsr_online_pads;         /* tsr_online.c reads the pads and calls tsr_settings_pads */
static void own_pads(PSXModPad pads[2]) { (void)tsr_settings_pads(pads); }
void tsr_settings_activate(void) {
    for (size_t i = 0; i < sizeof s_live / sizeof s_live[0]; ++i) psx_mod_option_live(PKG, s_live[i].feature, s_live[i].id);
    /* Left to the launcher: what this page itself or an online game needs on
     * (all the PCs must have it alike), files and discs. */
    static const char* const only[] = { "version", "widescreen", "online", "quick-start", "file-loading", "card-instant",
                                        "track-data-fix", "8mb-ram", "bezel" };
    for (size_t i = 0; i < sizeof only / sizeof only[0]; ++i) psx_mod_settings_hide(only[i], NULL);
    psx_mod_settings_hide("version", "setup");
    psx_mod_settings_hide("widescreen", "polygon_pool");
    psx_mod_set_settings_translator(translate);
    psx_mod_set_window_pictures(picture);
}
void tsr_settings_vblank(void) {
    tsr_buttons_vblank();
    static int s_checked;
    if (s_checked) return;
    s_checked = 1;
    if (!g_tsr_online_pads) psx_mod_set_pad_hook(own_pads);
}
