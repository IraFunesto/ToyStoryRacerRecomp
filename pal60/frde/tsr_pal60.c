#include <stdint.h>
#include "cpu_state.h"
#include "mod_plugins.h"

/* Toy Story Racer - PAL 60 Hz: the data values the PAL conversion changed
 * (speeds scaled for 50 Hz, the 256-line screen rectangles), set back to the
 * 60 Hz ones once the program is loaded. The code values are recompiler
 * patches in game.toml (pal60-*). Each word is written only while it holds
 * the PAL value. */

static const struct { uint32_t addr, pal, ntsc; } k_data[] = {
    { 0x8009F184u, 0x00700000u, 0x005D0000u },
    { 0x8009F188u, 0x02A00150u, 0x022E0117u },
    { 0x8009F18Cu, 0x00000460u, 0x000003A2u },
    { 0x800A1AD8u, 0xFFC0FF20u, 0xFFCAFF46u },
    { 0x800A1AE4u, 0x00800000u, 0x006A0000u },
    { 0x800A1AF0u, 0xFF800000u, 0xFF950000u },
    { 0x800A1AFCu, 0x0080FFF2u, 0x006AFFF4u },
    { 0x800A1B14u, 0x00800000u, 0x006A0000u },
    { 0x800A1B28u, 0xFFC00000u, 0xFFCA0000u },
    { 0x800A1B34u, 0x00400000u, 0x00350000u },
    { 0x800A5CF0u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5CF4u, 0x00800100u, 0x00780100u },
    { 0x800A5CF8u, 0x01000200u, 0x00F00200u },
    { 0x800A5D00u, 0x007F01FFu, 0x007701FFu },
    { 0x800A5D04u, 0x00400100u, 0x003C0100u },
    { 0x800A5D08u, 0x00800200u, 0x00780200u },
    { 0x800A5D0Cu, 0x00800000u, 0x00780000u },
    { 0x800A5D10u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5D14u, 0x00C00100u, 0x00B40100u },
    { 0x800A5D18u, 0x00800200u, 0x00780200u },
    { 0x800A5D20u, 0x00FF00FFu, 0x00EF00FFu },
    { 0x800A5D24u, 0x00800080u, 0x00780080u },
    { 0x800A5D28u, 0x01000100u, 0x00F00100u },
    { 0x800A5D30u, 0x00FF01FFu, 0x00EF01FFu },
    { 0x800A5D34u, 0x00800180u, 0x00780180u },
    { 0x800A5D38u, 0x01000100u, 0x00F00100u },
    { 0x800A5D40u, 0x00FF013Fu, 0x00EF013Fu },
    { 0x800A5D44u, 0x008000A0u, 0x007800A0u },
    { 0x800A5D48u, 0x01000140u, 0x00F00140u },
    { 0x800A9488u, 0x00400080u, 0x003C0080u },
    { 0x800A948Cu, 0x00BF017Fu, 0x00B3017Fu },
    { 0x800A9608u, 0x00003232u, 0x00003C3Cu },
    { 0x800A960Cu, 0x00003232u, 0x00003C3Cu },
    { 0x800A970Cu, 0x0000000Cu, 0x0000000Fu },
};

static int s_done;

/* The memory-card screens (FRONTEND/MEMORY.BIN, a separate module loaded at
 * the menu; the recompiler's patches only reach the program): laid out for
 * 256 lines (the soldier counter dropped 7 lines while a save loaded) and
 * timed for 50 Hz. Each word { address, PAL, 60 Hz as in the US module }. */
static const struct { uint32_t addr, pal, ntsc; } k_memcard[] = {
    { 0x800E461Cu, 0x24020100u, 0x240200F0u }, { 0x800E4B24u, 0x240500BFu, 0x240500B3u },
    { 0x800E4B7Cu, 0x24060036u, 0x24060032u }, { 0x800E4BC8u, 0x24060040u, 0x2406003Cu },
    { 0x800E4C0Cu, 0x24060049u, 0x24060045u }, { 0x800E4C70u, 0x24060036u, 0x24060032u },
    { 0x800E4CBCu, 0x24060040u, 0x2406003Cu }, { 0x800E4D00u, 0x24060049u, 0x24060045u },
    { 0x800E4D64u, 0x24060036u, 0x24060032u }, { 0x800E4DB0u, 0x24060040u, 0x2406003Cu },
    { 0x800E4DF4u, 0x24060049u, 0x24060045u }, { 0x800E4E6Cu, 0x24060080u, 0x24060078u },
    { 0x800E4ECCu, 0x24060080u, 0x24060078u }, { 0x800E4F08u, 0x2406007Fu, 0x24060077u },
    { 0x800E4F58u, 0x24060080u, 0x24060078u }, { 0x800E4FD8u, 0x24060080u, 0x24060078u },
    { 0x800E5038u, 0x24060080u, 0x24060078u }, { 0x800E5074u, 0x24060080u, 0x24060078u },
    { 0x800E50C0u, 0x240500BFu, 0x240500B3u }, { 0x800E5118u, 0x24060080u, 0x24060078u },
    { 0x800E515Cu, 0x240500BFu, 0x240500B3u }, { 0x800E5184u, 0x24060080u, 0x24060078u },
    { 0x800E522Cu, 0x240500BFu, 0x240500B3u }, { 0x800E5254u, 0x24060080u, 0x24060078u },
    { 0x800E52FCu, 0x240500BFu, 0x240500B3u }, { 0x800E5324u, 0x24060080u, 0x24060078u },
    { 0x800E5370u, 0x240500BFu, 0x240500B3u }, { 0x800E53ECu, 0x240500BFu, 0x240500B3u },
    { 0x800E548Cu, 0x240500BFu, 0x240500B3u }, { 0x800E586Cu, 0x240500BFu, 0x240500B3u },
    { 0x800E5958u, 0x240500BFu, 0x240500B3u }, { 0x800E599Cu, 0x240500BFu, 0x240500B3u },
    { 0x800E5A50u, 0x240500BFu, 0x240500B3u }, { 0x800E5B68u, 0x240500BFu, 0x240500B3u },
    { 0x800E5BF0u, 0x240500BFu, 0x240500B3u }, { 0x800E5C68u, 0x240500BFu, 0x240500B3u },
    { 0x800E5CB8u, 0x240500BFu, 0x240500B3u }, { 0x800E5D70u, 0x240500BFu, 0x240500B3u },
    { 0x800E5D98u, 0x28420064u, 0x28420078u }, { 0x800E5DB4u, 0x28820032u, 0x2882003Cu },
    { 0x800E5DBCu, 0x3C0351EBu, 0x3C034444u }, { 0x800E5DC8u, 0x3C0451EBu, 0x3C044444u },
    { 0x800E5DD0u, 0x3484851Fu, 0x34844445u }, { 0x800E5DE0u, 0x240500BFu, 0x240500B3u },
    { 0x800E5E14u, 0x240500BFu, 0x240500B3u }, { 0x800E5E20u, 0x3463851Fu, 0x34634445u },
    { 0x800E5E24u, 0x2482FFCEu, 0x2482FFC4u }, { 0x800E5E28u, 0x000211C0u, 0x00021040u },
    { 0x800E5E3Cu, 0x000217C3u, 0x00000000u }, { 0x800E5E48u, 0x00A22823u, 0x00402821u },
    { 0x800E5E50u, 0x24A500BFu, 0x24A500B3u }, { 0x800E5E6Cu, 0x240500BFu, 0x240500B3u },
    { 0x800E5E98u, 0x28820032u, 0x2882003Cu }, { 0x800E5EA0u, 0x3C0351EBu, 0x3C034444u },
    { 0x800E5EA4u, 0x3463851Fu, 0x34634445u }, { 0x800E5EB4u, 0x240500BFu, 0x240500B3u },
    { 0x800E5F00u, 0x2842000Cu, 0x2842000Fu }, { 0x800E5FF8u, 0x28420032u, 0x2842003Cu },
    { 0x800E6094u, 0x240500BFu, 0x240500B3u },
};

/* The module just read (or, without instant loading, read by the drive). */
static void pal60_memcard(void) {
    const unsigned n = sizeof k_memcard / sizeof k_memcard[0];
    if (psx_mod_read_word(k_memcard[0].addr) != k_memcard[0].pal) return;
    for (unsigned i = 0; i < n; i++)   /* the whole module, not another one there */
        if (psx_mod_read_word(k_memcard[i].addr) != k_memcard[i].pal) return;
    for (unsigned i = 0; i < n; i++) psx_mod_write_word(k_memcard[i].addr, k_memcard[i].ntsc);
}

static void pal60_vblank(void) {
    pal60_memcard();
    if (s_done) return;
    /* the program is in RAM: the SetVideoMode call is there */
    if (psx_mod_read_word(0x8005D794u) != 0x0C02375Du) return;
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
extern int32_t g_tsr_rope_base2, g_tsr_rope_base1;
extern void (*g_tsr_after_read)(void);   /* a file just read (tsr_disc_files.c) */

PSX_MOD_CONSTRUCTOR(psx_register_tsr_pal60_plugin) {
    g_tsr_rope_base2 = 120;
    g_tsr_rope_base1 = 202;   /* the lower bar, as the US version has it */
    g_tsr_after_read = pal60_memcard;
    (void)psx_mod_register_vblank_plugin("toystoryracer.pal60", pal60_vblank);
}
