#ifdef WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

#define USE_WINDOWS_DWORD
#endif

#ifndef WIN32
#include <time.h>
#endif
#include "i_system.h"
#include "g_level.h"
#include "c_console.h"
#include "c_dispatch.h"
#include "r_utility.h"
#include "v_video.h"
#include "gl/utility/gl_clock.h"
#include "gl/utility/gl_convert.h"
#include "gl/textures/gl_material.h"
#include "gl/textures/gl_spriteatlas.h"


glcycle_t RenderWall,SetupWall,ClipWall,SplitWall;
glcycle_t RenderFlat,SetupFlat;
glcycle_t RenderSprite,SetupSprite;
glcycle_t SpriteSort, SpriteLight, SpriteMake, SpriteOrder, SpriteSingle, SpriteModel, SpriteFlush, SpriteSpace, SpriteCopy, SpriteCall;
glcycle_t LightLinking;	// which surfaces the lights that moved reach now
int sprite_runs, sprite_singles, sprite_models;
int sprite_alone[NUM_SPRITEALONE];
static const FMaterial *AloneImage;		// the most common one (if it's more than half of them)
static int AloneImageCount;

void gl_CountSpriteAlone(int why, const FMaterial *tex)
{
	sprite_alone[why]++;
	if (AloneImageCount == 0) AloneImage = tex;
	AloneImageCount += tex == AloneImage ? 1 : -1;
}
glcycle_t All, Finish, PortalAll, Bsp;
glcycle_t ProcessAll;
glcycle_t RenderAll;
glcycle_t Dirty;
int vertexcount, flatvertices, flatprimitives;

int rendered_lines,rendered_flats,rendered_sprites,render_vertexsplit,render_texsplit,rendered_decals, rendered_portals;
int iter_dlightf, iter_dlight, draw_dlight, draw_dlightf;

double		gl_SecondsPerCycle = 1e-8;
double		gl_MillisecPerCycle = 1e-5;		// 100 MHz

// For GL timing the performance counter is far too costly so we still need RDTSC
// even though it may not be perfect.

void gl_CalculateCPUSpeed ()
{
	#ifdef WIN32
		LARGE_INTEGER freq;

		QueryPerformanceFrequency (&freq);

		if (freq.QuadPart != 0)
		{
			LARGE_INTEGER count1, count2;
			unsigned minDiff;
			long long ClockCalibration = 0;

			// Count cycles for at least 55 milliseconds.
			// The performance counter is very low resolution compared to CPU
			// speeds today, so the longer we count, the more accurate our estimate.
			// On the other hand, we don't want to count too long, because we don't
			// want the user to notice us spend time here, since most users will
			// probably never use the performance statistics.
			minDiff = freq.LowPart * 11 / 200;

			// Minimize the chance of task switching during the testing by going very
			// high priority. This is another reason to avoid timing for too long.
			SetPriorityClass (GetCurrentProcess (), REALTIME_PRIORITY_CLASS);
			SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_TIME_CRITICAL);
			ClockCalibration = __rdtsc();
			QueryPerformanceCounter (&count1);
			do
			{
				QueryPerformanceCounter (&count2);
			} while ((DWORD)((unsigned __int64)count2.QuadPart - (unsigned __int64)count1.QuadPart) < minDiff);
			ClockCalibration = __rdtsc() - ClockCalibration;
			QueryPerformanceCounter (&count2);
			SetPriorityClass (GetCurrentProcess (), NORMAL_PRIORITY_CLASS);
			SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_NORMAL);

			double CyclesPerSecond = (double)ClockCalibration *
				(double)freq.QuadPart /
				(double)((__int64)count2.QuadPart - (__int64)count1.QuadPart);
			gl_SecondsPerCycle = 1.0 / CyclesPerSecond;
			gl_MillisecPerCycle = 1000.0 / CyclesPerSecond;
		}
	#elif defined(__GNUG__) && (defined(__i386__) || defined(__x86_64__))
		// Same as above with the system's monotonic clock.
		timespec start, now;
		long long ns;

		clock_gettime(CLOCK_MONOTONIC, &start);
		long long cycles = GetClockCycle();
		do
		{
			clock_gettime(CLOCK_MONOTONIC, &now);
			ns = (long long)(now.tv_sec - start.tv_sec) * 1000000000 + (now.tv_nsec - start.tv_nsec);
		} while (ns < 55000000);
		cycles = GetClockCycle() - cycles;

		if (cycles > 0)
		{
			double CyclesPerSecond = (double)cycles * 1e9 / (double)ns;
			gl_SecondsPerCycle = 1.0 / CyclesPerSecond;
			gl_MillisecPerCycle = 1000.0 / CyclesPerSecond;
		}
	#endif
}


static int printstats;

#ifndef __APPLE__
bool glcycle_t::active;
#endif

void ResetProfilingData()
{
#ifndef __APPLE__
	// This must not change while a frame is being rendered.
	static const char *const users[] = { "rendertimes", "missingtextures", "sectorhacks" };
	glcycle_t::active = !!printstats;
	for (unsigned i = 0; i < countof(users) && !glcycle_t::active; i++)
	{
		FStat *stat = FStat::FindStat(users[i]);
		glcycle_t::active = stat != NULL && stat->IsActive();
	}
#endif

	All.Reset();
	All.Clock();
	Bsp.Reset();
	PortalAll.Reset();
	RenderAll.Reset();
	ProcessAll.Reset();
	RenderWall.Reset();
	SetupWall.Reset();
	SplitWall.Reset();
	ClipWall.Reset();
	RenderFlat.Reset();
	SetupFlat.Reset();
	RenderSprite.Reset();
	SetupSprite.Reset();
	SpriteSort.Reset();
	SpriteLight.Reset();
	LightLinking.Reset();
	SpriteMake.Reset();
	SpriteOrder.Reset();
	SpriteSingle.Reset();
	SpriteModel.Reset();
	SpriteFlush.Reset();
	SpriteSpace.Reset();
	SpriteCopy.Reset();
	SpriteCall.Reset();
	sprite_runs = sprite_singles = sprite_models = 0;
	memset(sprite_alone, 0, sizeof(sprite_alone));
	AloneImage = NULL;
	AloneImageCount = 0;

	batch_primitives=batch_drawcalls=batch_cached=0;
	flatvertices=flatprimitives=vertexcount=0;
	render_texsplit=render_vertexsplit=rendered_lines=rendered_flats=rendered_sprites=rendered_decals=rendered_portals = 0;
}

//-----------------------------------------------------------------------------
//
// Rendering statistics
//
//-----------------------------------------------------------------------------

void gl_OcclusionStats(int &out, int &skipped, int &part, int &tested, bool &late);
double gl_MissingTexturesMS();

static void AppendRenderTimes(FString &str)
{
	int out, hidden, part, tested;
	bool late;
	gl_OcclusionStats(out, hidden, part, tested, late);
	double setupwall = SetupWall.TimeMS() - SplitWall.TimeMS();
	double clipwall = ClipWall.TimeMS() - SetupWall.TimeMS();
	double bsp = Bsp.TimeMS() - ClipWall.TimeMS() - SetupFlat.TimeMS() - SetupSprite.TimeMS();

	str.AppendFormat("W: Render=%2.3f, Split = %2.3f, Setup=%2.3f, Clip=%2.3f\n"
		"F: Render=%2.3f, Setup=%2.3f\n"
		"S: Render=%2.3f, Setup=%2.3f\n"
		"S render parts: Lights=%2.3f, Make=%2.3f, Order=%2.3f, Single=%2.3f, Models=%2.3f, Flush=%2.3f, Space=%2.3f, Copy=%2.3f, Call=%2.3f (Sort=%2.3f)\n"
		"S: %d sprites, %d big draws, %d drawn alone, %d models, %d draw calls in all, %d image sheets of %d\n"
		"Alone: first of a draw: %d, new image: %d, special: %d, different: %d, whole list: %d (%s)\n"
		"Map: %d walls, %d flats, areas out of view: %d, hidden: %d, in part: %d, tested: %d%s, missing textures=%2.3f\n"
		"All=%2.3f, Render=%2.3f, Setup=%2.3f, BSP = %2.3f, Portal=%2.3f, Moved lights=%2.3f, Finish=%2.3f\n",
	RenderWall.TimeMS(), SplitWall.TimeMS(), setupwall, clipwall, RenderFlat.TimeMS(), SetupFlat.TimeMS(),
	RenderSprite.TimeMS(), SetupSprite.TimeMS(),
	SpriteLight.TimeMS(), SpriteMake.TimeMS(), SpriteOrder.TimeMS(), SpriteSingle.TimeMS(), SpriteModel.TimeMS(), SpriteFlush.TimeMS(), SpriteSpace.TimeMS(), SpriteCopy.TimeMS(), SpriteCall.TimeMS(), SpriteSort.TimeMS(),
	rendered_sprites, sprite_runs, sprite_singles, sprite_models, batch_drawcalls, gl_SpriteAtlas.NumPages(), gl_SpriteAtlas.PageSize(),
	sprite_singles - sprite_alone[SPRITEALONE_NEWIMAGE] - sprite_alone[SPRITEALONE_SPECIAL] - sprite_alone[SPRITEALONE_DIFFERENT] - sprite_alone[SPRITEALONE_LIST],
	sprite_alone[SPRITEALONE_NEWIMAGE], sprite_alone[SPRITEALONE_SPECIAL], sprite_alone[SPRITEALONE_DIFFERENT], sprite_alone[SPRITEALONE_LIST],
	AloneImageCount > 0 && AloneImage != NULL ? AloneImage->tex->Name : "-",
	rendered_lines, rendered_flats, out, hidden, part, tested, late ? " (late)" : "", gl_MissingTexturesMS(),
	All.TimeMS() + Finish.TimeMS(), RenderAll.TimeMS(),
	ProcessAll.TimeMS(), bsp, PortalAll.TimeMS(), LightLinking.TimeMS(), Finish.TimeMS());
}

static void AppendRenderStats(FString &out)
{
	out.AppendFormat("Walls: %d (%d splits, %d t-splits, %d vertices)\n"
		"Flats: %d (%d primitives, %d vertices)\n"
		"Sprites: %d, Decals=%d, Portals: %d\n"
		"Batching: %d primitives in %d draw calls, %d cached\n",
		rendered_lines, render_vertexsplit, render_texsplit, vertexcount, rendered_flats, flatprimitives, flatvertices, rendered_sprites,rendered_decals, rendered_portals,
		batch_primitives, batch_drawcalls, batch_cached );
}

static void AppendLightStats(FString &out)
{
	out.AppendFormat("DLight - Walls: %d processed, %d rendered - Flats: %d processed, %d rendered\n", 
		iter_dlight, draw_dlight, iter_dlightf, draw_dlightf );
}

ADD_STAT(rendertimes)
{
	static FString buff;
	static unsigned int lasttime=0;
	static bool first = true;
	// This must be unsigned. On Windows I_FPSTime is the time since the system was started,
	// which doesn't fit into an int after 24.8 days and made this stay empty forever.
	unsigned int t=I_FPSTime();
	if (first || t-lasttime>1000) 
	{
		first = false;
		buff.Truncate(0);
		AppendRenderTimes(buff);
		lasttime=t;
	}
	return buff;
}

ADD_STAT(renderstats)
{
	FString out;
	AppendRenderStats(out);
	return out;
}

ADD_STAT(lightstats)
{
	FString out;
	AppendLightStats(out);
	return out;
}

void AppendMissingTextureStats(FString &out);


static bool switchfps;
static unsigned int waitstart;
EXTERN_CVAR(Bool, vid_fps)

void CheckBench()
{
	if (printstats && ConsoleState == c_up)
	{
		// if we started the FPS counter ourselves or ran from the console 
		// we need to wait for it to stabilize before using it.
		if (waitstart > 0 && I_MSTime() < waitstart + 5000) return;

		FString compose;

		compose.Format("Map %s: \"%s\",\nx = %1.4f, y = %1.4f, z = %1.4f, angle = %1.4f, pitch = %1.4f\n",
			level.mapname, level.LevelName.GetChars(), FIXED2FLOAT(viewx), FIXED2FLOAT(viewy), FIXED2FLOAT(viewz),
			ANGLE_TO_FLOAT(viewangle), ANGLE_TO_FLOAT(viewpitch));

		AppendRenderStats(compose);
		AppendRenderTimes(compose);
		AppendLightStats(compose);
		AppendMissingTextureStats(compose);
		compose.AppendFormat("%d fps\n\n", screen->GetLastFPS());

		FILE *f = fopen("benchmarks.txt", "at");
		if (f != NULL)
		{
			fputs(compose.GetChars(), f);
			fclose(f);
		}
		Printf("Benchmark info saved\n");
		if (switchfps) vid_fps = false;
		printstats = false;
	}
}

CCMD(bench)
{
	printstats = true;
	if (vid_fps == 0) 
	{
		vid_fps = 1;
		waitstart = I_MSTime();
		switchfps = true;
	}
	else
	{
		if (ConsoleState == c_up) waitstart = I_MSTime();
		switchfps = false;
	}
	C_HideConsole ();
}