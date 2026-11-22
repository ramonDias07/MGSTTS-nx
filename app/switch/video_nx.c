#include <switch.h>
#include <stdint.h>
#include <string.h>
#include "platform/sdl_video.h"
#include "platform/font8x8.h"
#include "pad/pad.h"
#include "host/mgs_prof.h"
static Framebuffer nx_fb;
static int ready;
static uint32_t s_fb[MGS_XFB_WIDTH * MGS_XFB_HEIGHT];
void mgs_input_poll(void);
void mgs_input_read(unsigned port, MgsPadState* out);

int mgs_video_init(const char* title) {
    (void)title;
    if (ready) return 1;
    Result rc=framebufferCreate(&nx_fb,nwindowGetDefault(),1280,720,PIXEL_FORMAT_BGRA_8888,2);
    if (R_FAILED(rc)) return 0;
    rc=framebufferMakeLinear(&nx_fb);
    if (R_FAILED(rc)) { framebufferClose(&nx_fb); return 0; }
    ready=1;
    return 1;
}
void mgs_video_shutdown(void) {
    if (ready) framebufferClose(&nx_fb);
    ready=0;
}
uint32_t* mgs_video_framebuffer(void) { return s_fb; }
int mgs_video_pump(void) {
    if (!ready || !appletMainLoop()) return 0;
    {   /* hid scan at most once per ~4 ms */
        static u64 last_poll_ns;
        u64 now_ns = armTicksToNs(armGetSystemTick());
        if (!last_poll_ns || now_ns - last_poll_ns >= 4000000ull) {
            last_poll_ns = now_ns;
            mgs_input_poll();
        }
    }
    return 1;
}
uint16_t mgs_video_pad(void) {
    MgsPadState pad;
    mgs_input_read(0,&pad);
    return pad.button;
}
int mgs_video_present(void) {
    if (!mgs_video_pump()) return 0;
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
    return 1;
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

