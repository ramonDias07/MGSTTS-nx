#include "sdl_compat_nx.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct SDL_Mutex { Mutex value; };
struct SDL_Condition { CondVar value; };
struct SDL_Properties {
    int (*entry)(void*);
    void* userdata;
    size_t stack;
    int core;
    int prio;
};
struct SDL_Thread {
    Thread value;
    int (*entry)(void*);
    void* userdata;
    int result;
};

static void nx_thread_entry(void* opaque)
{
    SDL_Thread* thread = (SDL_Thread*)opaque;
    {   void mgs_core_meter_register(const char*);
        char nm[16];
        snprintf(nm, sizeof nm, "sdl%d", (int)svcGetCurrentProcessorNumber());
        mgs_core_meter_register(nm);
    }
    thread->result = thread->entry(thread->userdata);
}

static SDL_Thread* create_thread(int (*entry)(void*), void* userdata,
                                 size_t stack_size, int core, int prio)
{
    SDL_Thread* thread;
    if (!entry) return NULL;
    thread = (SDL_Thread*)calloc(1, sizeof *thread);
    if (!thread) return NULL;
    thread->entry = entry;
    thread->userdata = userdata;
    if (R_FAILED(threadCreate(&thread->value, nx_thread_entry, thread, NULL,
                              stack_size ? stack_size : 2u*1024u*1024u,
                              (u32)prio, core))) {
        free(thread);
        return NULL;
    }
    if (R_FAILED(threadStart(&thread->value))) {
        threadClose(&thread->value);
        free(thread);
        return NULL;
    }
    return thread;
}

SDL_Mutex* SDL_CreateMutex(void)
{
    SDL_Mutex* m = (SDL_Mutex*)calloc(1, sizeof *m);
    if (m) mutexInit(&m->value);
    return m;
}
void SDL_LockMutex(SDL_Mutex* m) { if (m) mutexLock(&m->value); }
void SDL_UnlockMutex(SDL_Mutex* m) { if (m) mutexUnlock(&m->value); }
SDL_Condition* SDL_CreateCondition(void)
{
    SDL_Condition* c = (SDL_Condition*)calloc(1, sizeof *c);
    if (c) condvarInit(&c->value);
    return c;
}
int SDL_WaitConditionTimeout(SDL_Condition* c, SDL_Mutex* m, uint32_t ms)
{
    return c && m && R_SUCCEEDED(condvarWaitTimeout(&c->value, &m->value,
                                                    (uint64_t)ms*1000000u));
}
void SDL_SignalCondition(SDL_Condition* c)
{ if (c) condvarWake(&c->value, 1); }
SDL_Thread* SDL_CreateThread(int (*entry)(void*), const char* name, void* arg)
{ (void)name; return create_thread(entry, arg, 2u*1024u*1024u, -2, 0x2C); }
SDL_PropertiesID SDL_CreateProperties(void)
{
    SDL_Properties* p = (SDL_Properties*)calloc(1, sizeof(SDL_Properties));
    if (p) { p->core = -2; p->prio = 0x2C; }
    return p;
}
void SDL_SetPointerProperty(SDL_PropertiesID p, const char* key, void* value)
{
    if (!p || !key) return;
    if (!strcmp(key, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER))
        p->entry = (int (*)(void*))value;
    else if (!strcmp(key, SDL_PROP_THREAD_CREATE_USERDATA_POINTER))
        p->userdata = value;
}
void SDL_SetStringProperty(SDL_PropertiesID p, const char* k, const char* v)
{ (void)p; (void)k; (void)v; }
void SDL_SetNumberProperty(SDL_PropertiesID p, const char* key, int64_t value)
{
    if (!p || !key) return;
    if (!strcmp(key, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER) && value > 0) p->stack=(size_t)value;
    else if (!strcmp(key, SDL_PROP_THREAD_CREATE_CORE_NUMBER)) p->core=(int)value;
    else if (!strcmp(key, SDL_PROP_THREAD_CREATE_PRIORITY_NUMBER)) p->prio=(int)value;
}
SDL_Thread* SDL_CreateThreadWithProperties(SDL_PropertiesID p)
{ return p ? create_thread(p->entry, p->userdata, p->stack, p->core, p->prio) : NULL; }
void SDL_DestroyProperties(SDL_PropertiesID p) { free(p); }
void SDL_WaitThread(SDL_Thread* t, int* result)
{
    if (!t) return;
    threadWaitForExit(&t->value);
    if (result) *result = t->result;
    threadClose(&t->value);
    free(t);
}
void SDL_Delay(uint32_t ms) { svcSleepThread((int64_t)ms*1000000); }
void SDL_DelayNS(uint64_t ns) { svcSleepThread((int64_t)ns); }
bool SDL_SetCurrentThreadPriority(int priority)
{
    Thread* self = threadGetSelf();
    return self && R_SUCCEEDED(svcSetThreadPriority(self->handle,
                                                    priority ? 0x2A : 0x2D));
}
const char* SDL_GetError(void) { return "libnx operation failed"; }
bool SDL_PollEvent(SDL_Event* event) { (void)event; return false; }
bool SDL_SetWindowFullscreen(SDL_Window* window, bool fullscreen)
{ (void)window; (void)fullscreen; return false; }

/* For threads created elsewhere (pthread): pin the calling thread to a core
 * and set its Horizon priority (prio <= 0 leaves the priority alone). */
void mgs_nx_pin_this_thread(int core, int prio);
void mgs_nx_pin_this_thread(int core, int prio)
{
    if (core >= 0)
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    if (prio > 0)
        svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio);
}

#include "host/mgs_prof.h"
uint64_t mgs_prof_ns[MGS_PROF_N];
