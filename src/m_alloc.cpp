/*
** m_alloc.cpp
** Wrappers for the malloc family of functions that count used bytes.
**
**---------------------------------------------------------------------------
** Copyright 1998-2008 Randy Heit
** All rights reserved.
**
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
*/

#if defined(__FreeBSD__)
#include <stdlib.h>
#include <malloc_np.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

#include "i_system.h"
#include "dobject.h"
#include <atomic>

// Several threads of the renderer allocate memory at the same time, so the
// count of allocated bytes is changed atomically.
static_assert(sizeof(std::atomic<size_t>) == sizeof(size_t), "atomic size_t must be as large as size_t");
static inline void AddAllocBytes(size_t n)
{
	reinterpret_cast<std::atomic<size_t> *>(&GC::AllocBytes)->fetch_add(n, std::memory_order_relaxed);
}
static inline void SubAllocBytes(size_t n)
{
	reinterpret_cast<std::atomic<size_t> *>(&GC::AllocBytes)->fetch_sub(n, std::memory_order_relaxed);
}

#ifndef _MSC_VER
#define _NORMAL_BLOCK			0
#define _malloc_dbg(s,b,f,l)	malloc(s)
#define _realloc_dbg(p,s,b,f,l)	realloc(p,s)
#endif
#if defined(__APPLE__)
#define _msize(p)				malloc_size(p)
#elif defined(__sun)
#define _msize(p)				(*((size_t*)(p)-1))
#elif !defined(_WIN32)
#define _msize(p)				malloc_usable_size(p)	// from glibc/FreeBSD
#endif

#ifndef _DEBUG
#if !defined(__sun)
void *M_Malloc(size_t size)
{
	void *block = malloc(size);

	if (block == NULL)
		I_FatalError("Could not malloc %zu bytes", size);

	AddAllocBytes(_msize(block));
	return block;
}

void *M_Realloc(void *memblock, size_t size)
{
	if (memblock != NULL)
	{
		SubAllocBytes(_msize(memblock));
	}
	void *block = realloc(memblock, size);
	if (block == NULL)
	{
		I_FatalError("Could not realloc %zu bytes", size);
	}
	AddAllocBytes(_msize(block));
	return block;
}
#else
void *M_Malloc(size_t size)
{
	void *block = malloc(size+sizeof(size_t));

	if (block == NULL)
		I_FatalError("Could not malloc %zu bytes", size);

	size_t *sizeStore = (size_t *) block;
	*sizeStore = size;
	block = sizeStore+1;

	AddAllocBytes(_msize(block));
	return block;
}

void *M_Realloc(void *memblock, size_t size)
{
	if(memblock == NULL)
		return M_Malloc(size);

	if (memblock != NULL)
	{
		SubAllocBytes(_msize(memblock));
	}
	void *block = realloc(((size_t*) memblock)-1, size+sizeof(size_t));
	if (block == NULL)
	{
		I_FatalError("Could not realloc %zu bytes", size);
	}

	size_t *sizeStore = (size_t *) block;
	*sizeStore = size;
	block = sizeStore+1;

	AddAllocBytes(_msize(block));
	return block;
}
#endif
#else
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

#if !defined(__sun)
void *M_Malloc_Dbg(size_t size, const char *file, int lineno)
{
	void *block = _malloc_dbg(size, _NORMAL_BLOCK, file, lineno);

	if (block == NULL)
		I_FatalError("Could not malloc %zu bytes", size);

	AddAllocBytes(_msize(block));
	return block;
}

void *M_Realloc_Dbg(void *memblock, size_t size, const char *file, int lineno)
{
	if (memblock != NULL)
	{
		SubAllocBytes(_msize(memblock));
	}
	void *block = _realloc_dbg(memblock, size, _NORMAL_BLOCK, file, lineno);
	if (block == NULL)
	{
		I_FatalError("Could not realloc %zu bytes", size);
	}
	AddAllocBytes(_msize(block));
	return block;
}
#else
void *M_Malloc_Dbg(size_t size, const char *file, int lineno)
{
	void *block = _malloc_dbg(size+sizeof(size_t), _NORMAL_BLOCK, file, lineno);

	if (block == NULL)
		I_FatalError("Could not malloc %zu bytes", size);

	size_t *sizeStore = (size_t *) block;
	*sizeStore = size;
	block = sizeStore+1;

	AddAllocBytes(_msize(block));
	return block;
}

void *M_Realloc_Dbg(void *memblock, size_t size, const char *file, int lineno)
{
	if(memblock == NULL)
		return M_Malloc_Dbg(size, file, lineno);

	if (memblock != NULL)
	{
		SubAllocBytes(_msize(memblock));
	}
	void *block = _realloc_dbg(((size_t*) memblock)-1, size+sizeof(size_t), _NORMAL_BLOCK, file, lineno);

	if (block == NULL)
	{
		I_FatalError("Could not realloc %zu bytes", size);
	}

	size_t *sizeStore = (size_t *) block;
	*sizeStore = size;
	block = sizeStore+1;

	AddAllocBytes(_msize(block));
	return block;
}
#endif
#endif

#if !defined(__sun)
void M_Free (void *block)
{
	if (block != NULL)
	{
		SubAllocBytes(_msize(block));
		free(block);
	}
}
#else
void M_Free (void *block)
{
	if(block != NULL)
	{
		SubAllocBytes(_msize(block));
		free(((size_t*) block)-1);
	}
}
#endif

//==========================================================================
//
// Memory for objects
//
//==========================================================================

struct FObjectMemory
{
	union
	{
		void *memory;			// what malloc returned
		FObjectMemory *next;	// only for free ones. They are never given back.
	};
	size_t size;				// of what comes after this
};
enum
{
	OBJECTMEM_ALIGN = 64,		// Actors are sorted by what's needed together, for cache lines of this size.
	OBJECTMEM_MAX = 8192
};
static FObjectMemory *FreeObjectMemory[OBJECTMEM_MAX / OBJECTMEM_ALIGN + 1];

void *M_AllocObject (size_t size)
{
	size = (size + OBJECTMEM_ALIGN - 1) & ~(size_t)(OBJECTMEM_ALIGN - 1);

	FObjectMemory *mem = size <= OBJECTMEM_MAX ? FreeObjectMemory[size / OBJECTMEM_ALIGN] : NULL;
	if (mem != NULL)
	{
		FreeObjectMemory[size / OBJECTMEM_ALIGN] = mem->next;
	}
	else
	{
		void *memory = malloc (sizeof(FObjectMemory) + OBJECTMEM_ALIGN - 1 + size);
		if (memory == NULL) I_FatalError ("Could not malloc %zu bytes", size);
		mem = (FObjectMemory *)(((size_t)memory + sizeof(FObjectMemory) + OBJECTMEM_ALIGN - 1) & ~(size_t)(OBJECTMEM_ALIGN - 1)) - 1;
		mem->memory = memory;
		mem->size = size;
	}
	AddAllocBytes (size);
	return mem + 1;
}

void M_FreeObject (void *block)
{
	if (block == NULL) return;

	FObjectMemory *mem = (FObjectMemory *)block - 1;
	SubAllocBytes (mem->size);
	if (mem->size <= OBJECTMEM_MAX)
	{
		mem->next = FreeObjectMemory[mem->size / OBJECTMEM_ALIGN];
		FreeObjectMemory[mem->size / OBJECTMEM_ALIGN] = mem;
	}
	else free (mem->memory);
}
