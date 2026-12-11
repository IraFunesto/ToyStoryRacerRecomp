#include <stdint.h>
#include "cpu_state.h"
#include "mod_plugins.h"

/* Toy Story Racer - PAL 60 Hz: the data values the PAL conversion changed
 * (speeds scaled for 50 Hz, the 256-line screen rectangles), set back to the
 * 60 Hz ones once the program is loaded. The code values are recompiler
 * patches in game.toml (pal60-*). Each word is written only while it holds
 * the PAL value. */

static const struct { uint32_t addr, pal, ntsc; } k_data[] = {
    { 0x8009F258u, 0x00700000u, 0x005D0000u },
    { 0x8009F25Cu, 0x02A00150u, 0x022E0117u },
    { 0x8009F260u, 0x00000460u, 0x000003A2u },
    { 0x800A1BDCu, 0xFFC0FF20u, 0xFFCAFF46u },
    { 0x800A1BE8u, 0x00800000u, 0x006A0000u },
    { 0x800A1BF4u, 0xFF800000u, 0xFF950000u },
    { 0x800A1C00u, 0x0080FFF2u, 0x006AFFF4u },
    { 0x800A1C18u, 0x00800000u, 0x006A0000u },
    { 0x800A1C2Cu, 0xFFC00000u, 0xFFCA0000u },
    { 0x800A1C38u, 0x00400000u, 0x00350000u },
    { 0x800A5DF4u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5DF8u, 0x00800100u, 0x00780100u },
    { 0x800A5DFCu, 0x01000200u, 0x00F00200u },
    { 0x800A5E04u, 0x007F01FFu, 0x007701FFu },
    { 0x800A5E08u, 0x00400100u, 0x003C0100u },
    { 0x800A5E0Cu, 0x00800200u, 0x00780200u },
    { 0x800A5E10u, 0x00800000u, 0x00780000u },
    { 0x800A5E14u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5E18u, 0x00C00100u, 0x00B40100u },
    { 0x800A5E1Cu, 0x00800200u, 0x00780200u },
    { 0x800A5E24u, 0x00FF00FFu, 0x00EF00FFu },
    { 0x800A5E28u, 0x00800080u, 0x00780080u },
    { 0x800A5E2Cu, 0x01000100u, 0x00F00100u },
    { 0x800A5E34u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5E38u, 0x00800180u, 0x00780180u },
    { 0x800A5E3Cu, 0x01000100u, 0x00F00100u },
    { 0x800A5E44u, 0x00FF013Fu, 0x00EF013Fu },
    { 0x800A5E48u, 0x008000A0u, 0x007800A0u },
    { 0x800A5E4Cu, 0x01000140u, 0x00F00140u },
    { 0x800A958Cu, 0x00400080u, 0x003C0080u },
    { 0x800A9590u, 0x00BF017Fu, 0x00B3017Fu },
    { 0x800A970Cu, 0x00003232u, 0x00003C3Cu },
    { 0x800A9710u, 0x00003232u, 0x00003C3Cu },
    { 0x800A9810u, 0x0000000Cu, 0x0000000Fu },
};

static int s_done;

static void pal60_vblank(void) {
    if (s_done) return;
    /* the program is in RAM: the SetVideoMode call is there */
    if (psx_mod_read_word(0x8005D840u) != 0x0C023792u) return;
    /* the code arrives before the data (a few vblanks later): wait until
     * every word holds its PAL or its 60 Hz value, then write them all */
    for (unsigned i = 0; i < sizeof k_data / sizeof k_data[0]; i++) {
        const uint32_t v = psx_mod_read_word(k_data[i].addr);
        if (v != k_data[i].pal && v != k_data[i].ntsc) return;
    }
    for (unsigned i = 0; i < sizeof k_data / sizeof k_data[0]; i++)
        if (psx_mod_read_word(k_data[i].addr) == k_data[i].pal)
            psx_mod_write_word(k_data[i].addr, k_data[i].ntsc);
    s_done = 1;
}

/* the race bar's two-player base line (the pal60 patch of its addiu: 120) */
extern int32_t g_tsr_rope_base2;

PSX_MOD_CONSTRUCTOR(psx_register_tsr_pal60_plugin) {
    g_tsr_rope_base2 = 120;
    (void)psx_mod_register_vblank_plugin("toystoryracer.pal60", pal60_vblank);
}
