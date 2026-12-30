/* menu_nx.h - the port menu of the Twin Snakes Switch port (22/11/2026).
 *
 * Applied from the standard port menu (ports criados/modelo-menu-port, taken
 * from the B3deko port): quick menu (+ and - together), advanced settings
 * (L + R + Right), diagnostic capture (L3 + R3). Same box, font, colours,
 * scroll window, marquee, profiles and SAVE / RESTORE behaviour; only the
 * options this port really has are listed (see menu_nx.cpp).
 *
 * While a menu is open the game is paused: the game thread parks in
 * mgs_menu_guest_checkpoint (called once per retrace from frame_pump) and
 * the pad reads neutral for it (mgs_menu_swallow_pad).
 *
 * Hook points (all marked "PORT MENU HOOK"):
 *   video_nx.c   mgs_video_pump -> mgs_menu_tick; mgs_video_present -> overlay
 *   input_nx.c   mgs_input_read -> mgs_menu_swallow_pad; mgs_input_buttons
 *   audio_nx.c   mgs_audio_push -> mgs_menu_audio_muted
 *   host/main.c  frame_pump -> mgs_menu_guest_checkpoint; config/no_log
 *   gpu_deko.cpp appended block: mgs_gpu_menu_* (canvas compose + present)
 *   link         -Wl,--wrap=mgs_gpu_present_xfb (menu_nx.cpp wraps it so a
 *                GPU frame can carry the box / FPS counter)
 */
#ifndef MGS_MENU_NX_H
#define MGS_MENU_NX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One ARGB (0xAARRGGBB) rectangle laid over the picture (alpha blended since Fase 117), in
 * swapchain pixels. `gen` changes whenever the pixels change (0 = always
 * upload), so an unchanged layer is not uploaded again. */
typedef struct MgsMenuLayer {
    const uint32_t* argb;
    unsigned w, h, x, y;
    uint64_t gen;
} MgsMenuLayer;

#define MGS_MENU_MAX_LAYERS 4   /* box, counter, details, notice */

/* ---- menu_nx.cpp ---------------------------------------------------- */
void mgs_menu_tick(void);                    /* presenter thread, from mgs_video_pump */
int  mgs_menu_poll_due(void);                /* 1: >= 4 ms since the last accepted poll (timestamp under s_mu) */
int  mgs_menu_swallow_pad(uint64_t held);    /* 1: the game must see a neutral pad */
void mgs_menu_guest_checkpoint(void);        /* game thread, once per retrace */
int  mgs_menu_quit_requested(void);          /* QUIT GAME was confirmed */
int  mgs_menu_overlay_active(void);          /* the box or the counter is on screen */
int  mgs_menu_audio_muted(void);             /* MUTE AUDIO, or the game is paused */
void mgs_menu_note_cpu_frame(void);          /* the next picture comes from the CPU framebuffer */
/* Fase 21d: on-screen notice for background actions (any thread, atomics only, no locks).
 * kind 1 capture armed, 2 capture written (value = pictures that failed), 3 capture abandoned,
 *      4 recording armed, 5 recording complete (value = frames), 6 recording abandoned. */
void mgs_menu_notice(int kind, int value);
void mgs_menu_note_present(void);            /* a game picture reached the screen */
/* Layers for a screen of w x h. Holds the menu lock until _end. */
unsigned mgs_menu_layers_begin(MgsMenuLayer* out, unsigned max, unsigned w, unsigned h);
void mgs_menu_layers_end(void);
void mgs_menu_step(const char* what);      /* Fase 6b: step trace (first 3 openings) */
void mgs_menu_debug_state(int* menu, int* pause, int* parked, unsigned long long* last_tick_ms_ago);

/* ---- video_nx.c ----------------------------------------------------- */
/* Presents the last picture (GPU frame `xfb_dest`, or the CPU framebuffer
 * when 0) with the current layers. `game_frame` = this is the game's own
 * present (display.c must then not present the CPU framebuffer over it). */
int  mgs_video_menu_present(uint32_t xfb_dest, int game_frame);

/* ---- input_nx.c ----------------------------------------------------- */
uint64_t mgs_input_buttons(void);            /* raw HidNpadButton_* held now */
/* Fase 117: the button mapping table (input_nx.c), edited by the CONTROLS tab. One Switch button (HidNpadButton_* mask, 0 = none)
 * per game input; defaults = the layout used until now. The menu chord (+ and -) never goes through it. */
unsigned mgs_pad_remap_count(void);
const char* mgs_pad_remap_name(unsigned i);
uint64_t mgs_pad_remap_get(unsigned i);
uint64_t mgs_pad_remap_default(unsigned i);
void mgs_pad_remap_set(unsigned i, uint64_t sw);

/* ---- gpu_deko.cpp (appended block) ---------------------------------- */
int  mgs_gpu_menu_screen(unsigned* w, unsigned* h);
int  mgs_gpu_menu_present(uint32_t xfb_dest, const uint32_t* bg, unsigned bw,
                          unsigned bh, unsigned bstride,
                          const MgsMenuLayer* layers, unsigned count,
                          int mark_presented);
void mgs_gpu_menu_vsync(int on);
int  mgs_gpu_menu_read_xfb(uint32_t xfb_dest, uint32_t* argb, unsigned max_pixels,
                           unsigned* w, unsigned* h);

#ifdef __cplusplus
}
#endif
#endif
