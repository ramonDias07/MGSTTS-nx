#include "runtime/platform/sdl_audio.h"
#include <switch.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
int mgs_menu_audio_muted(void);   /* PORT MENU HOOK (menu_nx.h) */

/* AX emits 160-frame packets at 32 kHz. Keep at least the mixer's 120 ms
   target (3840 frames) in flight, plus a little scheduling slack. */
enum { AUDIO_VOICE=0, AUDIO_SLOTS=32, AUDIO_SLOT_FRAMES=4096 };
static AudioDriver driver;
static AudioDriverWaveBuf wave[AUDIO_SLOTS];
static int16_t* audio_mem;
static int mempool=-1, sink=-1;
static unsigned sample_rate;
static uint64_t pushed, dropped;
static uint64_t next_audio_report;
static uint64_t next_state_report;
static uint64_t next_driver_update_tick;
static Result last_update_result;
static int active, audren_initialized, audren_started;

/* audrvUpdate is also how libnx collects the renderer's played-sample count
   and releases completed wave buffers. Keep polling it while the mixer is
   waiting at its queue target; otherwise the queue appears frozen forever. */
static void audio_driver_update(void)
{
    last_update_result=audrvUpdate(&driver);
    next_driver_update_tick=armGetSystemTick()+armGetSystemTickFreq()/200u;
}

static void audio_driver_update_if_due(void)
{
    if (active && armGetSystemTick()>=next_driver_update_tick)
        audio_driver_update();
}

int mgs_audio_open(unsigned rate)
{
    AudioRendererConfig cfg={0};
    Result rc;
    u8 channels[2]={0,1};
    if (active) return 1;
    if (!rate) {
        fprintf(stderr, "[audio] open refused: sample rate is zero\n");
        return 0;
    }
    cfg.output_rate = rate <= 32000u ? AudioRendererOutputRate_32kHz
                                     : AudioRendererOutputRate_48kHz;
    /* audrvVoiceInit receives one stereo voice, which consumes two channel
     * slots in AudioDriver's pool. */
    cfg.num_voices=2; cfg.num_sinks=1; cfg.num_mix_objs=1;
    cfg.num_mix_buffers=2;
    fprintf(stderr, "[audio] config rate=%u stereo channels=2 voice-slots=%d mix-objects=%d final-buffers=%d\n",
            rate, cfg.num_voices, cfg.num_mix_objs, cfg.num_mix_buffers);
    rc=audrenInitialize(&cfg);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[audio] audrenInitialize failed result=0x%08X\n", (unsigned)rc);
        return 0;
    }
    audren_initialized=1;
    rc=audrvCreate(&driver,&cfg,2);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[audio] audrvCreate failed result=0x%08X\n", (unsigned)rc);
        goto fail;
    }
    sink=audrvDeviceSinkAdd(&driver,AUDREN_DEFAULT_DEVICE_NAME,2,channels);
    if (sink<0) { fprintf(stderr, "[audio] audrvDeviceSinkAdd failed result=%d\n", sink); goto fail; }
    audio_mem=(int16_t*)aligned_alloc(0x1000,
        AUDIO_SLOTS*AUDIO_SLOT_FRAMES*2u*sizeof(int16_t));
    if (!audio_mem) { fprintf(stderr, "[audio] sample-buffer allocation failed\n"); goto fail; }
    mempool=audrvMemPoolAdd(&driver,audio_mem,
        AUDIO_SLOTS*AUDIO_SLOT_FRAMES*2u*sizeof(int16_t));
    if (mempool<0) { fprintf(stderr, "[audio] audrvMemPoolAdd failed result=%d\n", mempool); goto fail; }
    if (!audrvMemPoolAttach(&driver,mempool)) {
        fprintf(stderr, "[audio] audrvMemPoolAttach failed\n"); goto fail;
    }
    armDCacheFlush(audio_mem,
        AUDIO_SLOTS*AUDIO_SLOT_FRAMES*2u*sizeof(int16_t));
    sample_rate=rate;
    pushed=0; dropped=0; next_audio_report=(uint64_t)rate*5u;
    next_state_report=armGetSystemTick()+5u*armGetSystemTickFreq();
    last_update_result=0;
    rc=audrvUpdate(&driver);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[audio] audrvUpdate before start failed result=0x%08X\n", (unsigned)rc);
        goto fail;
    }
    rc=audrenStartAudioRenderer();
    if (R_FAILED(rc)) {
        fprintf(stderr, "[audio] audrenStartAudioRenderer failed result=0x%08X\n", (unsigned)rc);
        goto fail;
    }
    audren_started=1;
    if (!audrvVoiceInit(&driver,AUDIO_VOICE,2,PcmFormat_Int16,(int)rate)) {
        fprintf(stderr, "[audio] audrvVoiceInit failed\n"); goto fail;
    }
    audrvVoiceSetDestinationMix(&driver,AUDIO_VOICE,AUDREN_FINAL_MIX_ID);
    audrvVoiceSetVolume(&driver,AUDIO_VOICE,1.0f);
    audrvVoiceSetMixFactor(&driver,AUDIO_VOICE,1.0f,0,0);
    audrvVoiceSetMixFactor(&driver,AUDIO_VOICE,1.0f,1,1);
    audrvVoiceStart(&driver,AUDIO_VOICE);
    rc=audrvUpdate(&driver);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[audio] audrvUpdate after voice start failed result=0x%08X\n", (unsigned)rc);
        goto fail;
    }
    active=1;
    next_driver_update_tick=armGetSystemTick();
    return 1;
fail:
    mgs_audio_close();
    return 0;
}

void mgs_audio_close(void)
{
    if (audren_started) audrenStopAudioRenderer();
    if (driver.etc) audrvClose(&driver);
    if (audren_initialized) audrenExit();
    free(audio_mem); audio_mem=NULL;
    memset(&driver,0,sizeof driver);
    memset(wave,0,sizeof wave);
    mempool=sink=-1; sample_rate=0; active=0;
    audren_initialized=audren_started=0;
}

void mgs_audio_push(const int16_t* samples, unsigned frames)
{
    unsigned peak=0, k;
    if (!active || !samples) { dropped+=frames; return; }
    for (k=0;k<frames*2u;++k) {
        int v=samples[k];
        unsigned magnitude=(unsigned)(v<0?-v:v);
        if (magnitude>peak) peak=magnitude;
    }
    while (frames) {
        unsigned i, n=frames>AUDIO_SLOT_FRAMES?AUDIO_SLOT_FRAMES:frames;
        AudioDriverWaveBuf* slot=NULL;
        for (i=0;i<AUDIO_SLOTS;++i)
            if (wave[i].state==AudioDriverWaveBufState_Free ||
                wave[i].state==AudioDriverWaveBufState_Done) { slot=&wave[i]; break; }
        if (!slot) { dropped+=frames; return; }
        i=(unsigned)(slot-wave);
        if (mgs_menu_audio_muted())   /* PORT MENU HOOK: MUTE AUDIO, or paused by the menu */
            memset(audio_mem+i*AUDIO_SLOT_FRAMES*2u,0,(size_t)n*2u*sizeof(int16_t));
        else
        memcpy(audio_mem+i*AUDIO_SLOT_FRAMES*2u,samples,
               (size_t)n*2u*sizeof(int16_t));
        armDCacheFlush(audio_mem+i*AUDIO_SLOT_FRAMES*2u,
                       (size_t)n*2u*sizeof(int16_t));
        memset(slot,0,sizeof *slot);
        slot->data_pcm16=audio_mem+i*AUDIO_SLOT_FRAMES*2u;
        slot->size=(u64)n*2u*sizeof(int16_t);
        slot->start_sample_offset=0;
        slot->end_sample_offset=(s32)n;
        if (!audrvVoiceAddWaveBuf(&driver,AUDIO_VOICE,slot)) {
            slot->state=AudioDriverWaveBufState_Free;
            dropped+=frames;
            return;
        }
        pushed+=n; samples+=n*2u; frames-=n;
    }
    /* Fase 112: was audio_driver_update() on every push (one IPC per 5 ms packet, several per st_output loop).
       The mixer thread calls mgs_audio_queued() -> audio_driver_update_if_due() on every loop pass (sleeps at most
       1 ms), so a buffer added here reaches the renderer within ~5 ms; the queue target is 3840 frames (120 ms). */
    audio_driver_update_if_due();
    if (pushed>=next_audio_report) {
        fprintf(stderr,"[audio] health pushed=%llu queued=%u dropped=%llu peak=%u/32768\n",
                (unsigned long long)pushed,mgs_audio_queued(),
                (unsigned long long)dropped,peak);
        next_audio_report=pushed+(uint64_t)sample_rate*5u;
    }
}

unsigned mgs_audio_queued(void)
{
    uint64_t played;
    if (!active) return 0;
    audio_driver_update_if_due();
    played=audrvVoiceGetPlayedSampleCount(&driver,AUDIO_VOICE);
    if (armGetSystemTick()>=next_state_report) {
        unsigned states[5]={0,0,0,0,0};
        for (unsigned i=0;i<AUDIO_SLOTS;++i) {
            unsigned state=(unsigned)wave[i].state;
            if (state<5u) ++states[state];
        }
        fprintf(stderr,"[audio] renderer played=%u queued=%llu slots free=%u waiting=%u queued=%u playing=%u done=%u voice-playing=%d voice-drops=%u update=0x%08X\n",
                (unsigned)played,(unsigned long long)(pushed>played?pushed-played:0),
                states[AudioDriverWaveBufState_Free],states[AudioDriverWaveBufState_Waiting],
                states[AudioDriverWaveBufState_Queued],states[AudioDriverWaveBufState_Playing],
                states[AudioDriverWaveBufState_Done],
                audrvVoiceIsPlaying(&driver,AUDIO_VOICE),
                audrvVoiceGetVoiceDropsCount(&driver,AUDIO_VOICE),
                (unsigned)last_update_result);
        next_state_report=armGetSystemTick()+5u*armGetSystemTickFreq();
    }
    return (unsigned)(pushed>played?pushed-played:0);
}
int mgs_audio_have_device(void) { return active; }
void mgs_audio_pace(void)
{
    uint64_t target, deadline, freq;
    if (!active || !sample_rate) return;
    target=pushed>sample_rate/15u?pushed-sample_rate/15u:0;
    freq=armGetSystemTickFreq();
    deadline=armGetSystemTick()+freq/2u;
    while (audrvVoiceGetPlayedSampleCount(&driver,AUDIO_VOICE)<target &&
           armGetSystemTick()<deadline) {
        (void)audrvUpdate(&driver);
        svcSleepThread(1000000);
    }
}
void mgs_audio_stats(uint64_t* p, uint64_t* d, uint64_t* u)
{ if (p) *p=pushed; if (d) *d=dropped; if (u) *u=0; }
