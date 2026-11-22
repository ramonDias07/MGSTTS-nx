#ifndef MGS_SDL_COMPAT_NX_H
#define MGS_SDL_COMPAT_NX_H

#include <switch.h>
#include <stdbool.h>
#include <stdint.h>

#define SDLCALL
#define SDL_THREAD_PRIORITY_HIGH 0
#define SDL_THREAD_PRIORITY_TIME_CRITICAL 1
#define SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER "entry"
#define SDL_PROP_THREAD_CREATE_USERDATA_POINTER "userdata"
#define SDL_PROP_THREAD_CREATE_NAME_STRING "name"
#define SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER "stack"
#define SDL_PROP_THREAD_CREATE_CORE_NUMBER "core"      /* libnx core id, -2 = default */
#define SDL_PROP_THREAD_CREATE_PRIORITY_NUMBER "prio"  /* Horizon priority, default 0x2C */
#define SDL_EVENT_KEY_DOWN 1
#define SDLK_SPACE 32

typedef struct SDL_Thread SDL_Thread;
typedef struct SDL_Mutex SDL_Mutex;
typedef struct SDL_Condition SDL_Condition;
typedef struct SDL_Properties SDL_Properties;
typedef SDL_Properties* SDL_PropertiesID;
typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Event { uint32_t type; struct { int key; } key; } SDL_Event;

SDL_Mutex* SDL_CreateMutex(void);
void SDL_LockMutex(SDL_Mutex*);
void SDL_UnlockMutex(SDL_Mutex*);
SDL_Condition* SDL_CreateCondition(void);
int SDL_WaitConditionTimeout(SDL_Condition*, SDL_Mutex*, uint32_t);
void SDL_SignalCondition(SDL_Condition*);
SDL_Thread* SDL_CreateThread(int (*)(void*), const char*, void*);
SDL_Thread* SDL_CreateThreadWithProperties(SDL_PropertiesID);
SDL_PropertiesID SDL_CreateProperties(void);
void SDL_SetPointerProperty(SDL_PropertiesID, const char*, void*);
void SDL_SetStringProperty(SDL_PropertiesID, const char*, const char*);
void SDL_SetNumberProperty(SDL_PropertiesID, const char*, int64_t);
void SDL_DestroyProperties(SDL_PropertiesID);
void SDL_WaitThread(SDL_Thread*, int*);
void SDL_Delay(uint32_t);
void SDL_DelayNS(uint64_t);
bool SDL_SetCurrentThreadPriority(int);
const char* SDL_GetError(void);
bool SDL_PollEvent(SDL_Event*);
bool SDL_SetWindowFullscreen(SDL_Window*, bool);

#endif
