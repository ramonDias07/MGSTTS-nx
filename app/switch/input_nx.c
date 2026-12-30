#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "pad/pad.h"
#include "menu_nx.h"   /* PORT MENU HOOK (22/11/2026) */

static PadState nx_pad;
static Mutex nx_pad_mutex;
static int initialized;
void mgs_log_flush_now(void);
int mgs_logic2x_menu_mode(void);   /* host/logic2x.c, Fase 70 */
#define MGS_PM_MASK ((u64)(HidNpadButton_Plus|HidNpadButton_Minus))
static u64 last_hid_held=~0ull;
static u64 last_raw_pm=0, last_raw_pm_btn=0;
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
/* Fase 117: the button mapping as a table, changed live from the CONTROLS tab of the menu (menu_nx.cpp). One Switch button (0 = none)
   per game input; the defaults are the layout used until now (Fase 62-95, user 04/12-05/12). */
enum { MGS_PM_A, MGS_PM_B, MGS_PM_X, MGS_PM_Y, MGS_PM_Z, MGS_PM_PAUSE, MGS_PM_CODEC, MGS_PM_DUP, MGS_PM_DDOWN, MGS_PM_DLEFT, MGS_PM_DRIGHT,
       MGS_PADMAP_BUTTONS,                                       /* the inputs that are plain GC button bits */
       MGS_PM_LFULL = MGS_PADMAP_BUTTONS, MGS_PM_RFULL, MGS_PM_LHALF, MGS_PM_RHALF, /* triggers */
       MGS_PADMAP_N };
static const uint16_t mgs_pad_gc[MGS_PADMAP_BUTTONS] = {
    MGS_SRC_A, MGS_SRC_B, MGS_SRC_X, MGS_SRC_Y, MGS_SRC_Z,
    (uint16_t)(MGS_SRC_START|MGS_SRC_B),   /* Fase 95: pause is START+B on the GC */
    (uint16_t)(MGS_SRC_START|MGS_SRC_A),   /* codec: START+A */
    MGS_SRC_DUP, MGS_SRC_DDOWN, MGS_SRC_DLEFT, MGS_SRC_DRIGHT };
static const u64 mgs_pad_sw_default[MGS_PADMAP_N] = {
    HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y, HidNpadButton_R,
    HidNpadButton_Plus, HidNpadButton_Minus,
    HidNpadButton_Up, HidNpadButton_Down, HidNpadButton_Left, HidNpadButton_Right,
    HidNpadButton_ZL, HidNpadButton_ZR, HidNpadButton_L, HidNpadButton_StickR };
/* FASE 187: gyro aiming (user), the recipe of the Lost Planet 2/3 ports: the controller's turn speed is added to the stick that aims.
 * Only while the first person button is held or a scope sight (Stinger, PSG1) is on screen, never in a cutscene. Off by default. */
static volatile int gyro_on, gyro_sens = 300, gyro_ix, gyro_iy;
extern unsigned mgs_sight_live, mgs_scene_live;   /* logic2x.c */
void mgs_gyro_set(int on, int sens, int inv_x, int inv_y);
void mgs_gyro_set(int on, int sens, int inv_x, int inv_y)
{
    if (sens < 25) sens = 25; if (sens > 1000) sens = 1000;
    gyro_on = on; gyro_sens = sens; gyro_ix = inv_x; gyro_iy = inv_y;
}
static float gyro_shape(float dps)   /* degrees a second -> stick travel past the dead zone, full at 120 */
{
    const float m = fabsf(dps); float t;
    if (!(m >= 1.5f)) return 0.0f;
    t = (m - 1.5f) / 118.5f; if (t > 1.0f) t = 1.0f;
    return copysignf(0.24f + 0.76f * t, dps);
}
static void gyro_add(HidAnalogStickState* st, int first_person)
{
    static const struct { HidNpadIdType id; HidNpadStyleTag style; int n, use; float sign; } kS[5] = {
        {HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld, 1, 0, 1.0f}, {HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey, 1, 0, -1.0f},
        {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual, 2, 1, -1.0f}, {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyRight, 1, 0, -1.0f},
        {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyLeft, 1, 0, -1.0f}};
    static HidSixAxisSensorHandle h; static int cur = -1, was; static unsigned lines;
    HidSixAxisSensorState s; int i, k = -1, act; float len, up, yaw, pit, gx, gy; s32 vx, vy;
    if (!gyro_on) { if (cur >= 0) { hidStopSixAxisSensor(h); cur = -1; } was = 0; return; }
    for (i = 0; i < 5 && k < 0; ++i) if (hidGetNpadStyleSet(kS[i].id) & kS[i].style) k = i;
    if (k < 0) return;
    if (k != cur) {
        HidSixAxisSensorHandle hs[2];
        if (cur >= 0) hidStopSixAxisSensor(h);
        cur = -1; memset(hs, 0, sizeof hs);
        if (R_FAILED(hidGetSixAxisSensorHandles(hs, kS[k].n, kS[k].id, kS[k].style)) || R_FAILED(hidStartSixAxisSensor(hs[kS[k].use]))) return;
        h = hs[kS[k].use]; cur = k;
        fprintf(stderr, "[gyro] sensor started, controller style %d\n", k);
    }
    act = (first_person || mgs_sight_live) && !mgs_scene_live;
    if (act != was && lines < 200u) { ++lines; fprintf(stderr, "[gyro] %s (first person button=%d scope=%d)\n", act ? "aiming" : "idle", first_person, mgs_sight_live != 0u); }
    was = act;
    if (!act) return;
    memset(&s, 0, sizeof s);
    if (hidGetSixAxisSensorStates(h, &s, 1) == 0) return;
    len = sqrtf(s.acceleration.x * s.acceleration.x + s.acceleration.y * s.acceleration.y + s.acceleration.z * s.acceleration.z);
    up = len > 0.3f ? (s.angular_velocity.x * s.acceleration.x + s.angular_velocity.y * s.acceleration.y + s.angular_velocity.z * s.acceleration.z) / len
                    : s.angular_velocity.z;
    yaw = -up * kS[cur].sign * 3.6f * (float)gyro_sens;
    pit = s.angular_velocity.x * 3.6f * (float)gyro_sens;
    gx = gyro_shape(gyro_ix ? -yaw : yaw); gy = gyro_shape(gyro_iy ? -pit : pit);
    vx = st->x + (s32)(gx * 32767.0f); vy = st->y + (s32)(gy * 32767.0f);
    st->x = vx > 32767 ? 32767 : vx < -32767 ? -32767 : vx;
    st->y = vy > 32767 ? 32767 : vy < -32767 ? -32767 : vy;
}
static volatile u64 mgs_pad_sw[MGS_PADMAP_N] = {
    HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y, HidNpadButton_R,
    HidNpadButton_Plus, HidNpadButton_Minus,
    HidNpadButton_Up, HidNpadButton_Down, HidNpadButton_Left, HidNpadButton_Right,
    HidNpadButton_ZL, HidNpadButton_ZR, HidNpadButton_L, HidNpadButton_StickR };
static const char* const mgs_pad_names[MGS_PADMAP_N] = {
    "GC A", "GC B", "GC X", "GC Y", "GC Z (first person)", "Pause (START+B)", "Codec (START+A)",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "L trigger (full)", "R trigger (full)", "L trigger (light)", "R trigger (light)" };
unsigned mgs_pad_remap_count(void) { return MGS_PADMAP_N; }
const char* mgs_pad_remap_name(unsigned i) { return i < MGS_PADMAP_N ? mgs_pad_names[i] : ""; }
uint64_t mgs_pad_remap_get(unsigned i) { return i < MGS_PADMAP_N ? mgs_pad_sw[i] : 0; }
uint64_t mgs_pad_remap_default(unsigned i) { return i < MGS_PADMAP_N ? mgs_pad_sw_default[i] : 0; }
void mgs_pad_remap_set(unsigned i, uint64_t sw) { if (i < MGS_PADMAP_N) mgs_pad_sw[i] = sw; }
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
    /* PORT MENU HOOK: with a menu open, its chord held, or the buttons that
       closed it still down, the game sees a neutral (connected) pad. */
    const u64 raw_held = held;
    const int menu_swallow = mgs_menu_swallow_pad(held);
    if ((raw_held & MGS_PM_MASK) != last_raw_pm) {
        fprintf(stderr,"[pad] raw +/- change held=0x%016llX swallow=%d\n",(unsigned long long)raw_held,menu_swallow);
        mgs_log_flush_now();
        last_raw_pm = raw_held & MGS_PM_MASK;
    }
    if (menu_swallow) held = 0;
    {   /* FASE 178: + and - are the menu chord. The first of the two used to reach the game and open the codec / pause under the menu:
           a lone + or - now waits 120 ms for the other one, and is held for at least 80 ms after that. */
        static u64 t_down, t_until, pend; static int spent;
        const u64 now = armTicksToNs(armGetSystemTick()), pm = held & MGS_PM_MASK;
        held &= ~MGS_PM_MASK;
        if ((raw_held & MGS_PM_MASK) == MGS_PM_MASK || menu_swallow) { pend = 0; t_until = 0; spent = 1; }
        else if (!(raw_held & MGS_PM_MASK)) {
            if (pend && now - t_down < 90000000ull) t_until = now + 200000000ull;   /* short tap; FASE 179: 80 ms fell between two reads of a slow cutscene */
            else if (now >= t_until) pend = 0;
            t_down = now - 90000000ull; spent = 0;
            if (now < t_until) held |= pend;
        } else if (!spent) {
            if (pend != pm) { pend = pm; t_down = now; t_until = 0; }
            if (now - t_down >= 90000000ull) held |= pm;
        }
    }
    uint16_t src = 0;
    /* Fase 117: the mapping is a table (mgs_pad_sw, one Switch button per game input) that the CONTROLS tab of the menu edits live.
       The defaults (mgs_pad_sw_default) are the layout used since Fase 62-95:
       Fase 81b (user 04/12): face buttons as on the GameCube (A=A, B=B, X=X, Y=Y); R = GC Z (first person), + = START+B (pause on the
       GC, Fase 95), - = START+A (codec), ZL/ZR = L/R full press (with the click), L = GC L half, R3 = GC R half (not with L3: capture).
       The menu chord (+ and -) and the capture chord never go through this table: they read the raw buttons. */
    {
        unsigned i;
        for (i=0; i<MGS_PADMAP_BUTTONS; ++i)
            if (held & mgs_pad_sw[i]) src |= mgs_pad_gc[i];
    }
    HidAnalogStickState l=padGetStickPos(&nx_pad,0), r=padGetStickPos(&nx_pad,1);
    if (menu_swallow) { memset(&l,0,sizeof l); memset(&r,0,sizeof r); }   /* PORT MENU HOOK */
    /* ZL/ZR supply partial pressure; L/R add the GameCube trigger click.
       libnx stick Y is up-positive; the existing mapper expects SDL Y. */
    float tl=(held&mgs_pad_sw[MGS_PM_LFULL])?1.0f:0.0f;
    float tr=(held&mgs_pad_sw[MGS_PM_RFULL])?1.0f:0.0f;
    /* Light trigger presses (0.6 stays below the click point 230/255): the game's L half = quick item, R half = quick weapon. */
    if (!(held&mgs_pad_sw[MGS_PM_LFULL]) && (held&mgs_pad_sw[MGS_PM_LHALF])) tl=0.6f;
    /* Fase 85 (user 05/12): R3 as the R half is not taken with L3 (capture chord). */
    if (!(held&mgs_pad_sw[MGS_PM_RFULL]) && (held&mgs_pad_sw[MGS_PM_RHALF]) &&
        !((mgs_pad_sw[MGS_PM_RHALF]&HidNpadButton_StickR) && (held&HidNpadButton_StickL))) tr=0.6f;
    {   /* Fase 81: tell logic2x a START press began, so it logs the game's pause state for the next frames */
        static int start_was;
        extern volatile int mgs_start_probe;
        const int start_now = (src & MGS_SRC_START) != 0;
        extern volatile int mgs_start_held;
        if (start_now && !start_was) mgs_start_probe = 1;
        mgs_start_held = start_now;
        start_was = start_now;
    }
    if (!menu_swallow) gyro_add(&l, (held & mgs_pad_sw[MGS_PM_Z]) != 0);   /* FASE 187 */
    mgs_pad_map(out,l.x/32767.0f,-l.y/32767.0f,r.x/32767.0f,-r.y/32767.0f,tl,tr,src);
    uint8_t axes[6]={out->stick_x,out->stick_y,out->substick_x,
                     out->substick_y,out->trigger_l,out->trigger_r};
    if (held!=last_held || out->button!=last_buttons ||
        memcmp(axes,last_axes,sizeof axes)!=0) {
        extern int mgs_diag_on;   /* FASE 141 */
        if (mgs_diag_on) fprintf(stderr,"[pad] sample held=0x%016llX gc=0x%04X axes=%02X,%02X,%02X,%02X triggers=%02X,%02X\n",
                (unsigned long long)held,out->button,axes[0],axes[1],
                axes[2],axes[3],axes[4],axes[5]);
        last_held=held; last_buttons=out->button;
        memcpy(last_axes,axes,sizeof axes);
    }
    mutexUnlock(&nx_pad_mutex);
}
/* PORT MENU HOOK (22/11/2026): the raw buttons for the port menu's shortcuts
   and navigation (menu_nx.cpp), read on the presenter thread. */
uint64_t mgs_input_buttons(void) {
    u64 held;
    if (!initialized) return 0;
    mutexLock(&nx_pad_mutex);
    padUpdate(&nx_pad);
    held = padIsConnected(&nx_pad) ? padGetButtons(&nx_pad) : 0;
    if ((held & MGS_PM_MASK) != last_raw_pm_btn) {
        fprintf(stderr,"[pad] raw +/- change (mgs_input_buttons) held=0x%016llX swallow=-1\n",(unsigned long long)held);
        mgs_log_flush_now();
        last_raw_pm_btn = held & MGS_PM_MASK;
    }
    mutexUnlock(&nx_pad_mutex);
    return held;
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
