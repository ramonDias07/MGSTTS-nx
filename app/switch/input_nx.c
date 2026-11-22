#include <switch.h>
#include <stdio.h>
#include <string.h>
#include "pad/pad.h"

static PadState nx_pad;
static Mutex nx_pad_mutex;
static int initialized;
static u64 last_hid_held=~0ull;
static int last_hid_connected=-1;
void mgs_input_poll(void);
int mgs_input_init(void) {
    mutexInit(&nx_pad_mutex);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&nx_pad);
    initialized = 1;
    mgs_input_poll();
    return 1;
}
void mgs_input_shutdown(void) { initialized = 0; }
void mgs_input_poll(void) {
    if (!initialized) return;
    mutexLock(&nx_pad_mutex);
    padUpdate(&nx_pad);
    int connected=padIsConnected(&nx_pad);
    u64 held=connected?padGetButtons(&nx_pad):0;
    if (connected!=last_hid_connected || held!=last_hid_held) {
        fprintf(stderr,"[pad] HID connected=%d held=0x%016llX\n",
                connected,(unsigned long long)held);
        last_hid_connected=connected;
        last_hid_held=held;
    }
    mutexUnlock(&nx_pad_mutex);
}
void mgs_input_read(unsigned port, MgsPadState* out) {
    static u64 last_held=~0ull;
    static uint16_t last_buttons=0xFFFFu;
    static uint8_t last_axes[6]={0,0,0,0,0,0};
    memset(out, 0, sizeof *out);
    out->err = PAD_ERR_NO_CONTROLLER;
    if (!initialized || port) return;
    mutexLock(&nx_pad_mutex);
    /* Sample HID at the same point the guest asks the controller. The video
       pump can be delayed while the game is busy; relying on it alone made
       the GameCube SI path repeatedly see only the startup sample. */
    padUpdate(&nx_pad);
    if (!padIsConnected(&nx_pad)) {
        mutexUnlock(&nx_pad_mutex);
        return;
    }
    u64 held = padGetButtons(&nx_pad);
    uint16_t src = 0;
    static const struct { u64 nx; uint16_t gc; } map[] = {
        {HidNpadButton_A,MGS_SRC_A}, {HidNpadButton_B,MGS_SRC_B},
        {HidNpadButton_X,MGS_SRC_X}, {HidNpadButton_Y,MGS_SRC_Y},
        {HidNpadButton_Plus,MGS_SRC_START}, {HidNpadButton_Minus,MGS_SRC_Z},
        {HidNpadButton_Up,MGS_SRC_DUP}, {HidNpadButton_Down,MGS_SRC_DDOWN},
        {HidNpadButton_Left,MGS_SRC_DLEFT}, {HidNpadButton_Right,MGS_SRC_DRIGHT}
    };
    for (unsigned i=0; i<sizeof map/sizeof map[0]; ++i)
        if (held & map[i].nx) src |= map[i].gc;
    HidAnalogStickState l=padGetStickPos(&nx_pad,0), r=padGetStickPos(&nx_pad,1);
    /* ZL/ZR supply partial pressure; L/R add the GameCube trigger click.
       libnx stick Y is up-positive; the existing mapper expects SDL Y. */
    float tl=(held&HidNpadButton_L)?1.0f:(held&HidNpadButton_ZL)?0.5f:0.0f;
    float tr=(held&HidNpadButton_R)?1.0f:(held&HidNpadButton_ZR)?0.5f:0.0f;
    mgs_pad_map(out,l.x/32767.0f,-l.y/32767.0f,r.x/32767.0f,-r.y/32767.0f,tl,tr,src);
    uint8_t axes[6]={out->stick_x,out->stick_y,out->substick_x,
                     out->substick_y,out->trigger_l,out->trigger_r};
    if (held!=last_held || out->button!=last_buttons ||
        memcmp(axes,last_axes,sizeof axes)!=0) {
        fprintf(stderr,"[pad] sample held=0x%016llX gc=0x%04X axes=%02X,%02X,%02X,%02X triggers=%02X,%02X\n",
                (unsigned long long)held,out->button,axes[0],axes[1],
                axes[2],axes[3],axes[4],axes[5]);
        last_held=held; last_buttons=out->button;
        memcpy(last_axes,axes,sizeof axes);
    }
    mutexUnlock(&nx_pad_mutex);
}
const char* mgs_input_name(unsigned port) {
    int connected;
    if (!initialized || port) return NULL;
    mutexLock(&nx_pad_mutex);
    connected=padIsConnected(&nx_pad);
    mutexUnlock(&nx_pad_mutex);
    return connected ? "Switch controller" : NULL;
}
static uint8_t raw_axis(int8_t value, int range) {
    int v=128+(int)value*100/range;
    if (v<0) v=0;
    if (v>255) v=255;
    return (uint8_t)v;
}
uint64_t mgs_input_gc_raw(unsigned port) {
    MgsPadState s;
    uint64_t v;
    if (port) return (uint64_t)0x80u<<16 | (uint64_t)0x80u<<24 |
                       (uint64_t)0x80u<<32 | (uint64_t)0x80u<<40;
    mgs_input_read(port,&s);
    v=s.button;
    v|=(uint64_t)raw_axis(s.stick_x,PAD_STICK_RANGE)<<16;
    v|=(uint64_t)raw_axis(s.stick_y,PAD_STICK_RANGE)<<24;
    v|=(uint64_t)raw_axis(s.substick_x,PAD_SUBSTICK_RANGE)<<32;
    v|=(uint64_t)raw_axis(s.substick_y,PAD_SUBSTICK_RANGE)<<40;
    v|=(uint64_t)s.trigger_l<<48;
    v|=(uint64_t)s.trigger_r<<56;
    return v;
}
