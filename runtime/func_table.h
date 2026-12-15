// func_table.h - the sorted list of every translated function, so the runtime
// can find "the function at address X" when the game jumps through a pointer.
#pragma once
#include "ppc.h"
struct FuncEntry { uint32_t addr; GuestFn fn; };
extern const FuncEntry g_funcTable[];
extern const unsigned g_funcCount;
