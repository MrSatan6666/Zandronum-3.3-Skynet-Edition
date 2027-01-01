#ifndef __GL_CLOCK_H
#define __GL_CLOCK_H

#include "stats.h"
#include "x86.h"
#include "m_fixed.h"

#ifdef _MSC_VER

extern double gl_SecondsPerCycle;
extern double gl_MillisecPerCycle;


__forceinline long long GetClockCycle ()
{
#if _M_X64
	return __rdtsc();
#else
	return CPU.bRDTSC ? __rdtsc() : 0;
#endif
}

#elif defined(__GNUG__) && defined(__x86_64__)

extern double gl_SecondsPerCycle;
extern double gl_MillisecPerCycle;

// All 64-bit x86 CPUs have RDTSC. Without this the render timers were always 0 on 64-bit Linux.
inline long long GetClockCycle()
{
	return (long long)__builtin_ia32_rdtsc();
}

#elif defined(__GNUG__) && defined(__i386__)

extern double gl_SecondsPerCycle;
extern double gl_MillisecPerCycle;

inline long long GetClockCycle()
{
	if (CPU.bRDTSC)
	{
		long long res;
		asm volatile ("rdtsc" : "=A" (res));
		return res;
	}
	else
	{
		return 0;
	}	
}

#else

extern double gl_SecondsPerCycle;
extern double gl_MillisecPerCycle;

inline long long GetClockCycle ()
{
	return 0;
}
#endif

#if defined (__APPLE__)

typedef cycle_t glcycle_t;

#else // !__APPLE__

class glcycle_t
{
public:
	// Reading the clock for each wall, flat and sprite isn't free, so only do it if somebody wants to know.
	static bool active;

	glcycle_t &operator= (const glcycle_t &o)
	{
		Counter = o.Counter;
		return *this;
	}

	void Reset()
	{
		Counter = 0;
	}
	
	__forceinline void Clock()
	{
		if (!active) return;

		// Not using QueryPerformanceCounter directly, so we don't need
		// to pull in the Windows headers for every single file that
		// wants to do some profiling.
		long long time = GetClockCycle();
		Counter -= time;
	}
	
	__forceinline void Unclock()
	{
		if (!active) return;

		long long time = GetClockCycle();
		Counter += time;
	}
	
	double Time()
	{
		return double(Counter) * gl_SecondsPerCycle;
	}
	
	double TimeMS()
	{
		return double(Counter) * gl_MillisecPerCycle;
	}

private:
	long long Counter;
};

#endif // __APPLE__

extern glcycle_t RenderWall,SetupWall,ClipWall,SplitWall;
extern glcycle_t RenderFlat,SetupFlat;
extern glcycle_t RenderSprite,SetupSprite;
// The parts of drawing sorted sprites
extern glcycle_t SpriteSort, SpriteLight, SpriteMake, SpriteOrder, SpriteSingle, SpriteModel, SpriteFlush, SpriteSpace, SpriteCopy, SpriteCall;
extern glcycle_t LightLinking;
extern int sprite_runs, sprite_singles, sprite_models;
// Why sprites were drawn alone, for the statistics
enum ESpriteAlone
{
	SPRITEALONE_NEWIMAGE,		// not yet in the sprite atlas
	SPRITEALONE_SPECIAL,		// needs another shader or blend mode
	SPRITEALONE_DIFFERENT,		// FSpriteQuads didn't get the same result as GLSprite::Draw
	SPRITEALONE_LIST,			// FSpriteQuads can't be used for the whole list
	NUM_SPRITEALONE
};
class FMaterial;
extern int sprite_alone[NUM_SPRITEALONE];
void gl_CountSpriteAlone(int why, const FMaterial *tex);
extern glcycle_t All, Finish, PortalAll, Bsp;
extern glcycle_t ProcessAll;
extern glcycle_t RenderAll;
extern glcycle_t Dirty;

extern int iter_dlightf, iter_dlight, draw_dlight, draw_dlightf;
extern int rendered_lines,rendered_flats,rendered_sprites,rendered_decals,render_vertexsplit,render_texsplit;
extern int rendered_portals;

extern int vertexcount, flatvertices, flatprimitives;
extern int batch_primitives, batch_drawcalls, batch_cached;

void ResetProfilingData();
void CheckBench();


#endif