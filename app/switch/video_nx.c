#include <switch.h>
#include <stdint.h>
#include <string.h>
#include "platform/sdl_video.h"
#include "platform/font8x8.h"
#include "pad/pad.h"
#include "host/mgs_prof.h"
#include "gfx/gpu.h"
#include "menu_nx.h"   /* PORT MENU HOOK (22/11/2026) */
#include "host/mgs_step.h"   /* Fase 8 */
#include <stdlib.h>
static Framebuffer nx_fb;
static int ready;
/* PRESENTING THROUGH DEKO3D (Phase 3a, 22/11/2026). The GPU device is
 * brought up here, WITH the window, before anything else can claim it:
 * the libnx framebuffer and a deko3d swapchain cannot share the default
 * NWindow (that was crash 2359-0001, a second swapchain over a window
 * already taken). So exactly one of the two is created. Game frames are
 * presented by display.c straight from the GPU's copy of the external
 * framebuffer; this file presents only its own CPU picture (the boot
 * overlay, the movie fallback, the exit screen) by uploading it.
 * MGS_NX_FRAMEBUFFER=1 keeps the old libnx path (and with it the readback
 * renderer). */
static int s_gpu;
/* EFB size, as gx/efb.h has it. */
#define NX_EFB_W 640u
#define NX_EFB_H 528u
static uint32_t s_fb[MGS_XFB_WIDTH * MGS_XFB_HEIGHT];
void mgs_input_poll(void);
void mgs_input_read(unsigned port, MgsPadState* out);

int mgs_video_init(const char* title) {
    (void)title;
    if (ready) return 1;
    if (!getenv("MGS_NO_GPU") && !getenv("MGS_NX_FRAMEBUFFER") &&
        mgs_gpu_init_present(NX_EFB_W, NX_EFB_H)) {
        s_gpu=1; ready=1;
        return 1;
    }
    Result rc=framebufferCreate(&nx_fb,nwindowGetDefault(),1280,720,PIXEL_FORMAT_BGRA_8888,2);
    if (R_FAILED(rc)) return 0;
    rc=framebufferMakeLinear(&nx_fb);
    if (R_FAILED(rc)) { framebufferClose(&nx_fb); return 0; }
    ready=1;
    return 1;
}
void mgs_video_shutdown(void) {
    if (ready && !s_gpu) framebufferClose(&nx_fb);
    ready=0; s_gpu=0;
}
uint32_t* mgs_video_framebuffer(void) { return s_fb; }
int mgs_video_pump(void) {
    MGS_STEP("video_nx pump: appletMainLoop");
    if (!ready || !appletMainLoop()) return 0;
    {   /* hid scan at most once per ~4 ms; the timestamp is under the menu mutex (Fase 4c) */
        if (mgs_menu_poll_due()) {
            MGS_STEP("video_nx pump: mgs_input_poll");
            mgs_input_poll();
            MGS_STEP("video_nx pump: mgs_menu_tick");
            mgs_menu_tick();
            MGS_STEP("video_nx pump: tick returned");   /* PORT MENU HOOK: shortcuts, navigation, overlay */
        }
    }
    if (mgs_menu_quit_requested()) return 0;   /* PORT MENU HOOK: QUIT GAME */
    return 1;
}
uint16_t mgs_video_pad(void) {
    MgsPadState pad;
    mgs_input_read(0,&pad);
    return pad.button;
}
int mgs_video_present(void) {
    MGS_STEP("video_nx present: pump");
    if (!mgs_video_pump()) return 0;
    if (s_gpu) {
        /* Already on screen from the GPU: do not cover it with s_fb. */
        if (mgs_gpu_take_presented()) {
            /* FASE 196: the boot text stayed in s_fb and came back over the game when the counter redrew with no GPU
             * picture at hand (US, Heliport). The first game picture wipes it. */
            static int wiped;
            if (!wiped) { wiped = 1; memset(s_fb, 0, sizeof s_fb); }
            return 1;
        }
        mgs_menu_note_cpu_frame();   /* PORT MENU HOOK: CPU picture, with the box / counter over it */
        if (mgs_menu_overlay_active() && mgs_video_menu_present(0, 0)) { mgs_menu_note_present(); return 1; }
        PROF_BEGIN(prof_g0);
        mgs_gpu_present_argb(s_fb, MGS_XFB_WIDTH, MGS_XFB_HEIGHT, MGS_XFB_WIDTH);
        PROF_END(prof_g0, MGS_PROF_PRESENT);
        mgs_menu_note_present();
        return 1;
    }
    mgs_menu_note_cpu_frame();   /* PORT MENU HOOK */
    if (mgs_menu_overlay_active() && mgs_video_menu_present(0, 0)) { mgs_menu_note_present(); return 1; }
    u32 stride;
    uint8_t* dst=framebufferBegin(&nx_fb,&stride);
    PROF_BEGIN(prof_t0);
    /* Scale the native framebuffer over the Switch's 16:9 output.  The game
       keeps its original 640x480 render size; only presentation is stretched.
       BGRA uses the same little-endian RGB byte order as XRGB8888. */
    for (unsigned y=0;y<720;++y) {
        uint32_t* row=(uint32_t*)(dst+y*stride);
        for (unsigned x=0;x<1280;++x)
            row[x]=s_fb[(y*2/3)*MGS_XFB_WIDTH+x/2]|0xff000000u;
    }
    PROF_END(prof_t0, MGS_PROF_PRESENT);
    framebufferEnd(&nx_fb);
    mgs_menu_note_present();   /* PORT MENU HOOK */
    return 1;
}

/* PORT MENU HOOK (22/11/2026): the last picture with the menu layers over
 * it (menu_nx.h). Deko3D: composed on the GPU (gpu_deko.cpp, appended
 * block), from the GPU frame `xfb_dest` or, when that is 0 or gone, from
 * s_fb. libnx framebuffer: s_fb scaled as above, layers copied on top. */
int mgs_video_menu_present(uint32_t xfb_dest, int game_frame)
{
    MgsMenuLayer layers[MGS_MENU_MAX_LAYERS];
    unsigned n, i, w = 1280, h = 720;
    int ok;
    if (!ready) return 0;
    if (s_gpu) {
        MGS_STEP("video_nx menu_present: mgs_gpu_menu_screen");
        if (!mgs_gpu_menu_screen(&w, &h)) return 0;
        MGS_STEP("video_nx menu_present: layers_begin (menu s_mu)");
        n = mgs_menu_layers_begin(layers, MGS_MENU_MAX_LAYERS, w, h);
        mgs_menu_step("menu present begin");
        MGS_STEP("video_nx menu_present: mgs_gpu_menu_present");
        PROF_BEGIN(prof_m0);
        ok = mgs_gpu_menu_present(xfb_dest, s_fb, MGS_XFB_WIDTH, MGS_XFB_HEIGHT,
                                  MGS_XFB_WIDTH, layers, n, game_frame);
        PROF_END(prof_m0, MGS_PROF_PRESENT);
        mgs_menu_step("menu present end");
        mgs_menu_layers_end();
        MGS_STEP("video_nx menu_present: done");
        return ok;
    }
    {
        u32 stride;
        uint8_t* dst;
        unsigned x, y;
        n = mgs_menu_layers_begin(layers, MGS_MENU_MAX_LAYERS, w, h);
        dst = framebufferBegin(&nx_fb, &stride);
        for (y = 0; y < 720; ++y) {
            uint32_t* row = (uint32_t*)(dst + y * stride);
            for (x = 0; x < 1280; ++x)
                row[x] = s_fb[(y * 2 / 3) * MGS_XFB_WIDTH + x / 2] | 0xff000000u;
        }
        for (i = 0; i < n; ++i) {
            const MgsMenuLayer* l = &layers[i];
            for (y = 0; y < l->h && l->y + y < 720; ++y) {
                uint32_t* row = (uint32_t*)(dst + (l->y + y) * stride);
                for (x = 0; x < l->w && l->x + x < 1280; ++x) {
                    /* Fase 117: layers carry alpha (menu panel); each colour byte is blended the same way, whatever the byte order */
                    const uint32_t s = l->argb[y * l->w + x], a = s >> 24, d = row[l->x + x];
                    if (a >= 255u) {
                        row[l->x + x] = s | 0xff000000u;
                    } else if (a) {
                        uint32_t o = 0xff000000u, sh;
                        for (sh = 0; sh < 24; sh += 8)
                            o |= (((s >> sh) & 0xffu) * a + ((d >> sh) & 0xffu) * (255u - a) + 127u) / 255u << sh;
                        row[l->x + x] = o;
                    }
                }
            }
        }
        framebufferEnd(&nx_fb);
        mgs_menu_layers_end();
        return 1;
    }
}
void mgs_video_clear(uint32_t argb)
{
    size_t i, n = MGS_XFB_WIDTH * MGS_XFB_HEIGHT;
    for (i = 0; i < n; ++i) s_fb[i] = argb;
}

void mgs_video_rect(int x, int y, int w, int h, uint32_t argb)
{
    int px, py;
    for (py = y; py < y + h; ++py) {
        if (py < 0 || py >= MGS_XFB_HEIGHT) continue;
        for (px = x; px < x + w; ++px) {
            if (px < 0 || px >= MGS_XFB_WIDTH) continue;
            s_fb[py * MGS_XFB_WIDTH + px] = argb;
        }
    }
}

void mgs_video_text(int x, int y, uint32_t argb, const char* text)
{
    int cx = x;
    for (; *text; ++text) {
        unsigned char c = (unsigned char)*text;
        const unsigned char* glyph;
        int row;

        if (c == '\n') { cx = x; y += 9; continue; }
        if (c < 32 || c > 127) c = '?';
        glyph = k_font8x8[c - 32];

        for (row = 0; row < 8; ++row) {
            int col;
            int py = y + row;
            if (py < 0 || py >= MGS_XFB_HEIGHT) continue;
            for (col = 0; col < 8; ++col) {
                int px = cx + col;
                if (px < 0 || px >= MGS_XFB_WIDTH) continue;
                /* Bit 7 is the leftmost pixel, matching how the glyph rows
                 * are written in the generator. */
                if (glyph[row] & (0x80u >> col))
                    s_fb[py * MGS_XFB_WIDTH + px] = argb;
            }
        }
        cx += 8;
    }
}

