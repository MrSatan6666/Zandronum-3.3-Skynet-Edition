#ifndef __PREFETCH_H__
#define __PREFETCH_H__

// Asks for memory that will be needed soon. The address doesn't have to be valid.
#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define PREFETCH_MEMORY(p) _mm_prefetch((const char *)(p), _MM_HINT_T0)
#else
#define PREFETCH_MEMORY(p) (void)0
#endif

// Four integers at a time.
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define HAVE_SSE2_INTRINSICS
#endif

#endif //__PREFETCH_H__
