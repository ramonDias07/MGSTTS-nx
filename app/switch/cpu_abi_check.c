#include <stddef.h>
#include "core/cpu.h"
_Static_assert(sizeof(CPUState)==3536,"host CPUState size mismatch");
_Static_assert(offsetof(CPUState,pc)==640,"host pc offset mismatch");
_Static_assert(offsetof(CPUState,host_call)==3440,"host callback offset mismatch");
_Static_assert(offsetof(CPUState,ram)==3456,"host RAM offset mismatch");
_Static_assert(offsetof(CPUState,ram_size)==3464,"host RAM size offset mismatch");
_Static_assert(offsetof(CPUState,downcount)==3480,"host timing offset mismatch");
