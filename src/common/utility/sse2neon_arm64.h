#pragma once
// The engine's SSE paths on Android's arm64: the same intrinsics on NEON through the app's sse2neon (its
// third_party/sse2neon is on the include path of every engine: the app's root CMakeLists.txt). One place decides it:
// a path tests UZD_SSE2NEON beside its x86 condition and keeps its intrinsics as they are. Include it after the
// file's other headers: it is a large header with macros of its own (FORCE_INLINE, ALIGN_STRUCT).
//
// Taken: DoBlending_SSE2 (palette.cpp), Clipper::PointToPseudoPitch (hw_clipper.cpp: it called the software c_sqrt
// before), the worker thread's _mm_pause (hw_bsp.cpp), the hqNx "MMX" scalers (hqnx_asm.h, HAVE_MMX in CMake).
// Left out on purpose: VSMatrix::multMatrix and multMatrixPoint (matrix.cpp). clang makes NEON of their plain loops
// by itself, 32 instructions against 97 through the hadd form of the SSE path; check the generated code before
// taking a path whose scalar twin is a simple loop.

#if defined(__ANDROID__) && defined(__aarch64__)
#define UZD_SSE2NEON 1
#include "sse2neon.h"
#endif
