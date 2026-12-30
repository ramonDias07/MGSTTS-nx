#include <string.h>
#include "core/cpu.h"
#include "StaticRecompABI.h"

extern const StaticRecompModuleDesc* staticrecomp_get_module(void);
extern void mgs_dispatch_set_patch_hook(int (*hook)(CPUState*, u32));
extern void mgs_dispatch_set_patch_query(int (*query)(u32));
extern void mgs_dispatch_set_vmem(u8* base);
extern void mgs_dispatch_set_patch_inline(int (*fn)(CPUState*, u32));   /* fase39b D1 */
extern void mgs_dispatch_set_rfi_hooks(int (*irq_line)(void), const volatile int* idle_busy);   /* D2 */
extern void mgs_dispatch_set_owed_hook(int (*fn)(void*));   /* fase46 f46_strict */
extern unsigned long mgs_dispatch_patched_calls(void);
extern unsigned long long mgs_dispatch_fpu_switches;
extern u32 dolrecomp_msr_ee_exit_wanted;
static int module_token;
static const char* last_error = "";

/* Switch links the translated module into the NRO. There is no runtime
   library loading; this adapter preserves the host's existing lookup API. */
void* mgs_nx_module_open(const char* path) {
    (void)path;
    last_error = "";
    return &module_token;
}
void* mgs_nx_module_symbol(void* handle, const char* name) {
    if (handle != &module_token || !name) {
        last_error = "invalid static module lookup";
        return NULL;
    }
#define FUNCTION(symbol) if (!strcmp(name, #symbol)) return (void*)(symbol)
#define VARIABLE(symbol) if (!strcmp(name, #symbol)) return (void*)&(symbol)
    FUNCTION(staticrecomp_get_module);
    FUNCTION(mgs_dispatch_set_patch_hook);
    FUNCTION(mgs_dispatch_set_patch_query);
    FUNCTION(mgs_dispatch_set_vmem);
    FUNCTION(mgs_dispatch_set_patch_inline);
    FUNCTION(mgs_dispatch_set_rfi_hooks);
    FUNCTION(mgs_dispatch_set_owed_hook);
    FUNCTION(mgs_dispatch_patched_calls);
    VARIABLE(mgs_dispatch_fpu_switches);
    VARIABLE(dolrecomp_msr_ee_exit_wanted);
#undef FUNCTION
#undef VARIABLE
    last_error = "symbol not exported by static Switch module";
    return NULL;
}
void mgs_nx_module_close(void* handle) { (void)handle; }
const char* mgs_nx_module_error(void) { return last_error; }
