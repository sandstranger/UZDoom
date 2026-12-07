/*
** sljitConfigPre.h
** UZDoom's configuration of sljit (libraries/sljit, upstream zherczeg/sljit 23d64b71) for the ZScript JIT on 32-bit
** ARM (src/common/scripting/jit_arm32). Included by sljitConfig.h (SLJIT_HAVE_CONFIG_PRE).
*/

#ifndef SLJIT_CONFIG_PRE_UZDOOM_H
#define SLJIT_CONFIG_PRE_UZDOOM_H

// ARM state code only (A32), never Thumb-2: armeabi-v7a is compiled to Thumb-2, which sljit's auto detection would
// follow. Calls between the two go through BLX (and returns through POP {pc} / BX), which switch the state.
#define SLJIT_CONFIG_ARM_V7 1

// The code memory is the JIT's own (jit_arm32.cpp): RWX blocks, or RW/RX switched where execmem is not allowed
#define SLJIT_EXECUTABLE_ALLOCATOR 0
#ifdef __cplusplus
extern "C" {
#endif
void *UZDoomSljitMallocExec(unsigned long size);
void UZDoomSljitUpdateWXFlags(void *from, void *to, int enable_exec);
#ifdef __cplusplus
}
#endif
#define SLJIT_MALLOC_EXEC(size, exec_allocator_data) UZDoomSljitMallocExec((unsigned long)(size))
#define SLJIT_FREE_EXEC(ptr, exec_allocator_data) ((void)(ptr))
#define SLJIT_EXEC_OFFSET(code) 0
#define SLJIT_UPDATE_WX_FLAGS(from, to, enable_exec) UZDoomSljitUpdateWXFlags((void *)(from), (void *)(to), (enable_exec))

#define SLJIT_DEBUG 0
#define SLJIT_VERBOSE 0
#ifndef SLJIT_ARGUMENT_CHECKS
#define SLJIT_ARGUMENT_CHECKS 0
#endif

#endif
