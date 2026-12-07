# sljit (https://github.com/zherczeg/sljit, BSD-2-Clause, see LICENSE): the code generator of the ZScript JIT on
# 32-bit ARM (src/common/scripting/jit_arm32), configured in sljitConfigPre.h
add_library( sljit STATIC sljit_uzdoom.c )
target_include_directories( sljit PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/sljit_src )
target_compile_definitions( sljit PUBLIC SLJIT_HAVE_CONFIG_PRE=1 )
