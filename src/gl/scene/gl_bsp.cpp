/*
** gl_bsp.cpp
** Main rendering loop / BSP traversal / visibility clipping
**
**---------------------------------------------------------------------------
** Copyright 2000-2005 Christoph Oelckers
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
** 4. When not used as part of GZDoom or a GZDoom derivative, this code will be
**    covered by the terms of the GNU Lesser General Public License as published
**    by the Free Software Foundation; either version 2.1 of the License, or (at
**    your option) any later version.
** 5. Full disclosure of the entire project's source code, except for third
**    party libraries is mandatory. (NOTE: This clause is non-negotiable!)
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

#include "prefetch.h"
#include "gl/system/gl_system.h"
#include "p_lnspec.h"
#include "p_local.h"
#include "r_drawworld.h"
#include "a_sharedglobal.h"
#include "r_sky.h"
#include "r_data/r_interpolate.h"
#include "p_effect.h"
#include "po_man.h"

#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/data/gl_data.h"
#include "gl/data/gl_vertexbuffer.h"
#include "gl/scene/gl_clipper.h"
#include "gl/scene/gl_portal.h"
#include "gl/scene/gl_spritecache.h"
#include "gl/scene/gl_levelcache.h"
#include "gl/scene/gl_wall.h"
#include "gl/system/gl_cvars.h"
#include "gl/textures/gl_material.h"
#include "gl/utility/gl_clock.h"
#include "gl/system/gl_interface.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/renderer/gl_batch.h"
#include "c_dispatch.h"
#include "doomstat.h"

#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <exception>
#include <unordered_set>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <emmintrin.h>
#define SETUP_X86
#endif
#ifdef HAVE_FPU_CONTROL
#include <fpu_control.h>
#endif
#include <float.h>

EXTERN_CVAR(Bool, gl_render_segs)

Clipper clipper;


// [BB] Don't allow this in release builds.
CVAR(Bool, gl_render_things, true, CVAR_DEBUGONLY)
CVAR(Bool, gl_render_walls, true, CVAR_DEBUGONLY)
CVAR(Bool, gl_render_flats, true, CVAR_DEBUGONLY)


//==========================================================================
//
// The walk's own bookkeeping. These used to be marks in the map structures
// (vertex_t::viewangle, line_t::validcount, the SSRF_PROCESSED bit of
// sectorrenderflags), but the setup thread reads those structures while
// the walk runs, and every write to them takes the cache line away from
// the other core. The values are the same as before.
//
//==========================================================================

struct FWalkClipAngle
{
	angle_t angle;
	int time;
};
static TArray<FWalkClipAngle> WalkClipAngles;	// per vertex, like vertex_t::GetClipAngle
static TArray<int> WalkLineValid;				// per line, like line_t::validcount
static TArray<unsigned> WalkSectorDone;			// per sector: walk number when its flats were processed
static TArray<unsigned> WalkSectorUpdated;		// per sector: walk number when the vertex buffer was checked
static TArray<unsigned> WalkSectorThings;		// per sector: walk number when a hidden area made its things
static unsigned walknumber;
static GLPortal *walkportal;					// GLRenderer->mCurrentPortal
static FFlatVertexBuffer *walkvbo;				// GLRenderer->mVBO

static void StartWalk()
{
	if (WalkClipAngles.Size() != (unsigned)numvertexes)
	{
		WalkClipAngles.Resize(numvertexes);
		if (numvertexes > 0) memset(&WalkClipAngles[0], 0, numvertexes * sizeof(FWalkClipAngle));
	}
	if (WalkLineValid.Size() != (unsigned)numlines)
	{
		WalkLineValid.Resize(numlines);
		if (numlines > 0) memset(&WalkLineValid[0], 0, numlines * sizeof(int));
	}
	if (WalkSectorDone.Size() != (unsigned)numsectors)
	{
		WalkSectorDone.Resize(numsectors);
		WalkSectorUpdated.Resize(numsectors);
		WalkSectorThings.Resize(numsectors);
		if (numsectors > 0) memset(&WalkSectorDone[0], 0, numsectors * sizeof(unsigned));
		if (numsectors > 0) memset(&WalkSectorUpdated[0], 0, numsectors * sizeof(unsigned));
		if (numsectors > 0) memset(&WalkSectorThings[0], 0, numsectors * sizeof(unsigned));
		walknumber = 0;
	}
	if (++walknumber == 0)
	{
		memset(&WalkSectorDone[0], 0, numsectors * sizeof(unsigned));
		memset(&WalkSectorUpdated[0], 0, numsectors * sizeof(unsigned));
		memset(&WalkSectorThings[0], 0, numsectors * sizeof(unsigned));
		walknumber = 1;
	}
	walkportal = GLRenderer->mCurrentPortal;
	walkvbo = GLRenderer->mVBO;
}

//==========================================================================
//
// One walk through the BSP. Normally there is one, on the main thread.
// With gl_walkthreads the main view of a big scene is split into slices of
// the screen, and each slice is walked on its own thread, with its own
// clipper and bookkeeping (see gl_RenderBSPNode).
//
//==========================================================================

enum
{
	WALK_MAXWALKERS = 8,
	WALK_BINS = 64,				// for balancing the slices
};

struct FWalker
{
	Clipper *clip;
	FWalkClipAngle *angles;		// per vertex
	int *linevalid;				// per line
	unsigned *sectordone;		// per sector: flats made
	unsigned *sectorseen;		// per sector: things made. NULL: sector_t::validcount
	unsigned walkno;			// for sectordone and sectorseen of a split walk
	int stream;					// the setup thread's job stream
	bool parallel;				// one of several walkers of a split scene
	bool main;					// on the main thread

	// what used to be the globals currentsubsector etc.
	subsector_t *sub;
	sector_t *sector;			// currentsector
	sector_t *realsector;		// the sector currentsector was made from
	area_t area;				// the area currentsector was made with

	// Deep water (Boom 242) seen from outside: a walk decides on the way what
	// the viewer sees (gl_CheckViewArea). The walkers of a split walk all use
	// the decision of the last frame, and each finds the closest line that
	// would decide it, for the next frame.
	bool areashadow;
	bool areadecided;
	area_t areadecision;
	double areadist;

	// the slice of a split walk, in pseudo angles
	angle_t slicestart, sliceend;
	angle_t frustumlo, frustumhi;
	bool frustum;

	// results, collected after the walk
	int lines;					// for rendered_lines
	int work;					// to decide whether the next scene is split
	int occsky;					// regions outside of the view whose sky walls were made
	int occout;					// regions outside of the view
	int occskipped, occpart;	// regions, and those of which only the lower box is hidden
	TArray<int> occqueue;
	TArray<sector_t *> seen;	// sectors whose things this walker made
	TArray<subsector_t *> hacked;
	TArray<line_t *> mapped;	// lines to mark on the automap
	TArray<subsector_t *> drawn;	// subsectors to mark as seen
	TArray<subsector_t *> processed;	// subsectors to mark for drawing (ss_renderflags)
	TArray<int> occinside;		// occlusion regions the viewer is in
	float bins[WALK_BINS];
	angle_t binlo;
	double binscale;
	int binpending;				// nodes walked since the last subsector went into a bin

	// the storage of the walkers of a split walk
	Clipper ownclip;
	TArray<FWalkClipAngle> ownangles;
	TArray<int> ownlinevalid;
	TArray<unsigned> ownsectordone, ownsectorseen;
};

static FWalker MainWalker;

#define WALKCLOCK(w, c) if ((w).main) c.Clock()
#define WALKUNCLOCK(w, c) if ((w).main) c.Unclock()

static inline angle_t WalkClipAngle(FWalker &w, vertex_t *v)
{
	if (v >= rvertexes && v < rvertexes + numvertexes)
	{
		FWalkClipAngle &c = w.angles[unsigned(v - rvertexes)];
		if (c.time != Clipper::anglecache)
		{
			c.time = Clipper::anglecache;
			c.angle = R_PointToPseudoAngle(viewx, viewy, v->x, v->y);
		}
		return c.angle;
	}
	// polyobject vertices. Their own cache can't be written by several threads.
	if (w.parallel) return R_PointToPseudoAngle(viewx, viewy, v->x, v->y);
	return v->GetClipAngle();
}

static inline int &LineValid(FWalker &w, line_t *line)
{
	return w.linevalid[unsigned(line - rlines)];
}

static void UnclipSubsector(FWalker &w, subsector_t *sub)
{
	int count = sub->numlines;
	seg_t * seg = sub->firstline;

	while (count--)
	{
		angle_t startAngle = WalkClipAngle(w, seg->v2);
		angle_t endAngle = WalkClipAngle(w, seg->v1);

		// Back side, i.e. backface culling	- read: endAngle >= startAngle!
		if (startAngle-endAngle >= ANGLE_180)
		{
			w.clip->SafeRemoveClipRange(startAngle, endAngle);
		}
		seg++;
	}
}

// Like gl_CheckViewArea, but only notes what it would decide, for the line
// closest to the viewer.
static void WalkShadowViewArea(FWalker &w, seg_t *seg)
{
	sector_t *frontsector = seg->frontsector, *backsector = seg->backsector;
	if ((backsector->heightsec && !(backsector->heightsec->MoreFlags & SECF_IGNOREHEIGHTSEC)) &&
		(!frontsector->heightsec || frontsector->heightsec->MoreFlags & SECF_IGNOREHEIGHTSEC))
	{
		const double mx = (FIXED2DBL(seg->v1->x) + FIXED2DBL(seg->v2->x)) / 2 - FIXED2DBL(viewx);
		const double my = (FIXED2DBL(seg->v1->y) + FIXED2DBL(seg->v2->y)) / 2 - FIXED2DBL(viewy);
		const double dist = mx * mx + my * my;
		if (w.areadecided && dist >= w.areadist) return;

		sector_t * s = backsector->heightsec;
		fixed_t cz1 = frontsector->ceilingplane.ZatPoint(seg->v1);
		fixed_t cz2 = frontsector->ceilingplane.ZatPoint(seg->v2);
		fixed_t fz1 = s->floorplane.ZatPoint(seg->v1);
		fixed_t fz2 = s->floorplane.ZatPoint(seg->v2);

		// allow some tolerance in case slopes are involved
		w.areadecision = (cz1 <= fz1 + FRACUNIT/100 && cz2<=fz2 + FRACUNIT/100) ? area_below : area_normal;
		w.areadecided = true;
		w.areadist = dist;
	}
}

// Notes where the walk had work, to balance the slices of the next frame.
// The nodes walked to get to a subsector count for it, too.
static inline void WalkBin(FWalker &w, subsector_t *sub)
{
	unsigned bin = unsigned((WalkClipAngle(w, sub->firstline->v1) - w.binlo) * w.binscale);
	w.bins[bin < WALK_BINS ? bin : WALK_BINS - 1] += float(sub->numlines * 2 + w.binpending + 2);
	w.binpending = 0;
}

// Marks for the automap. The walkers of a split walk only collect them, and
// the main thread sets them when all are done: several threads must not
// change the same flags at the same time.
static void MarkDrawn(subsector_t *sub);
static void MarkMapped(line_t *line);

static inline void WalkMarkDrawn(FWalker &w, subsector_t *sub)
{
	if (!w.parallel) MarkDrawn(sub);
	else if (w.drawn.Size() == 0 || w.drawn.Last() != sub) w.drawn.Push(sub);
}

static inline void WalkMarkMapped(FWalker &w, line_t *line)
{
	if (!w.parallel) MarkMapped(line);
	else w.mapped.Push(line);
}

//==========================================================================
//
// Setup thread
//
// The BSP walk and the clipper must run in order on one thread, but the
// walls, flats and sprites it finds only need their own data. With
// gl_setupthread they are handed to a second thread as jobs and made
// there while this thread keeps walking. The jobs are run strictly in
// the order they were made, by one thread at a time, so the draw lists
// come out exactly as they do without the thread.
//
// A split walk (see gl_RenderBSPNode) has one stream of jobs per walker.
//
// Things the jobs must not depend on, because the walk changes them:
// - in_area: it's per thread and each job carries the value it had.
// - the fake sectors: they live on the walker's stack, so each job says
//   how to make them again (sector + area).
// - portal lists: sector stack portals are added by jobs too, so all
//   portals are made in the original order.
//
//==========================================================================

CVAR(Bool, gl_setupthread, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
EXTERN_CVAR(Bool, gl_seamless)

// Threads that make walls and sprites for the setup thread (see
// FSetupThread). -1: one per spare core, up to 3. 0: none.
CUSTOM_CVAR(Int, gl_helperthreads, -1, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (self < -1) self = -1;
	else if (self > 7) self = 7;
}

enum
{
	HELPER_AUTOMAX = 3,		// most helper threads gl_helperthreads -1 uses
	HELPER_MAX = 7
};

thread_local bool gl_insetuphelper;	// this thread is a helper thread
thread_local bool gl_madeshared;	// see FLevelCache
thread_local bool gl_setupretry;

static void MakeWall(subsector_t *sub, seg_t *seg, sector_t *front, sector_t *back, bool cacheable)
{
	GLWall wall;
	wall.sub = sub;
	const bool recording = gl_LevelCache.BeginWall(cacheable ? seg : NULL);
	wall.Process(seg, front, back);
	if (recording && !gl_setupretry) gl_LevelCache.EndWall();
}

// [Karto] Only if the wall is made with the real sectors.
static inline bool CanCacheWall(const seg_t *seg, const sector_t *front, const sector_t *back)
{
	return !(seg->sidedef->Flags & WALLF_POLYOBJ) && front == seg->frontsector && (back == NULL || back == seg->backsector);
}

static void MakeManyThings(sector_t *sec, sector_t *front, bool lights = true);

static int WalkCores();
static int WalkThreadCount();

// Helper threads for a scene. The cores the walk can use (the main thread
// and the walkers of a split walk) and the setup thread come first.
static int HelperCount()
{
	if (gl_helperthreads == 0) return 0;
	const int cores = WalkCores();
	int n = gl_helperthreads < 0 ? MIN<int>(cores - 1 - WalkThreadCount(), HELPER_AUTOMAX) : (int)gl_helperthreads;
	n = MIN<int>(n, cores - 2);
	n = MIN<int>(n, HELPER_MAX);
	return MAX(n, 0);
}

// [Karto] With this many helpers, making the sprites again is faster than taking them from the cache on one thread.
bool gl_ManySpriteHelpers()
{
	return gl_setupthread && HelperCount() >= HELPER_AUTOMAX;
}

struct FSetupJob
{
	enum
	{
		Wall,
		Flats,
		Sprites,
		Crowd,			// the sprites of a sector with very many things, see MakeManyThings
		Particles,
		StackPortal
	};
	enum
	{
		BackNone,		// no back sector
		BackFront,		// the back sector is the front sector
		BackDirect,		// use 'back' as it is
		BackFake		// make it with gl_FakeFlat(back, area, true)
	};

	BYTE type;
	BYTE frontfake;		// front must be made with gl_FakeFlat(front, frontarea, false)
	BYTE frontarea;
	BYTE backtype;
	BYTE backarea;
	BYTE viewarea;		// in_area when the job was made
	BYTE which;			// StackPortal: 0 ceiling, 1 floor
	subsector_t *sub;
	sector_t *front;
	sector_t *back;
	void *data;			// seg_t or FPortal
	int side;			// [Karto] for the level cache, -1 if it can't be in there
};

static inline void SetupPause()
{
#ifdef SETUP_X86
	_mm_pause();
#else
	std::this_thread::yield();
#endif
}

// Same floating point settings on all threads of the renderer (see D_DoomMain)
static void SetupThreadFPU(unsigned mxcsr)
{
#ifdef SETUP_X86
	_mm_setcsr(mxcsr);
#endif
#if defined(_FPU_GETCW) && defined(_FPU_EXTENDED) && defined(_FPU_DOUBLE)
	{
		int cw;
		_FPU_GETCW(cw);
		cw = (cw & ~_FPU_EXTENDED) | _FPU_DOUBLE;
		_FPU_SETCW(cw);
	}
#elif defined(_PC_53) && !defined(_WIN64)
	_control87(_PC_53, _MCW_PC);
#endif
}

class FSetupThread
{
	enum
	{
		CHUNKBITS = 12,
		CHUNKSIZE = 1 << CHUNKBITS,
		MAXCHUNKS = 4096,			// 16 million jobs per stream
		SPINMICROSECONDS = 300,		// how long the thread waits for the next scene before it sleeps
		PUBLISHGROUP = 16			// jobs per store to mPublished
	};
	enum
	{
		OwnerNone,		// scene open, nobody runs its jobs yet
		OwnerWorker,
		OwnerMain,
		OwnerClosed		// no scene
	};

	// The thread's buffers for fake sectors.
	struct FContext
	{
		sector_t frontbuf;
		sector_t backbuf;
	};

	struct FSpriteSplit;

	// What became of a job (see the helper threads below)
	struct FJobResult
	{
		std::atomic<unsigned> state;
		unsigned short helper;
		unsigned start, count;
		FSpriteSplit *split;
	};

	// The jobs of one walker. A scene has one stream, or one per walker if
	// its walk is split. The streams are run one after the other, in the
	// order of the walkers, so the draw lists come out the same every time.
	// The walker writes mCount for every job and the setup thread keeps
	// reading mPublished, so they must not share a cache line with each
	// other or with anything else.
	struct FStream
	{
		char mPad0[64];
		unsigned mCount;			// jobs made in this scene (walker only)
		unsigned mUnpublished;		// jobs made but not published yet (walker only)
		char mPad1[64];
		std::atomic<unsigned> mPublished;
		std::atomic<bool> mFinished;
		char mPad2[64];
		std::atomic<unsigned> mHelperCursor;	// the next job for the helper threads
		char mPadH[64];
		FSetupJob *mChunks[MAXCHUNKS];
		FJobResult *mResults[MAXCHUNKS];

		FSetupJob &Job(unsigned i)
		{
			return mChunks[i >> CHUNKBITS][i & (CHUNKSIZE - 1)];
		}

		FJobResult &Result(unsigned i)
		{
			return mResults[i >> CHUNKBITS][i & (CHUNKSIZE - 1)];
		}
	};

	FStream mStreams[WALK_MAXWALKERS];
	int mNumStreams;
	bool mDedupe;				// streams of a split walk: the same thing can come in several of them
	char mPad3[64];
	std::atomic<bool> mWorkerDone;
	std::atomic<int> mOwner;
	std::atomic<unsigned> mScene;
	char mPad4[64];
	std::exception_ptr mError;	// thrown by a job on the worker

	std::mutex mMutex;
	std::condition_variable mWake;
	bool mSleeping;
	bool mPrewake;

	std::thread *mThread;
	FContext mWorkerContext;
	FContext mMainContext;

	unsigned mMXCSR;

	// What was made in this scene, for mDedupe. Only the thread that runs
	// the jobs uses these.
	TArray<unsigned> mLineDone, mThingsDone, mFlatsDone, mParticlesDone, mPortalDone;
	std::unordered_set<seg_t *> mPolySegsDone;
	unsigned mStamp;

	//======================================================================
	//
	// Helper threads
	//
	// Making walls (GLWall::Process) and sprites (GLSprite::Process) is most
	// of the setup thread's work. With spare cores, helper threads do it
	// ahead of the setup thread and keep what would have gone into the draw
	// lists. When the setup thread comes to that job, it copies what was
	// kept into the draw lists, so everything still goes in in the same
	// order as without the helpers. A job no helper has started yet is done
	// by the setup thread itself, so it never waits for one that hasn't
	// started.
	//
	// The things of one sector are one job, and a sector can hold thousands
	// of them. So a helper that takes a big sprite job lists its things and
	// splits them into chunks, which all helpers and the setup thread take
	// one by one. The setup thread puts the chunks into the draw lists in
	// order. Sprites get their sort index (GLRenderer->gl_spriteindex) when
	// they're put into the draw lists, so they sort as before.
	//
	// A wall or sprite that would create or change something shared
	// (portals, the missing texture lists, skies, a texture's first use,
	// seamless vertex heights) stops on the helper with FSetupHelperAbort,
	// and the setup thread does that job or chunk again. Flats, particles,
	// sector stack portals and polyobject walls are made by the setup thread
	// as before.
	//
	//======================================================================

	enum
	{
		RESULT_FREE,		// nobody has started this job or chunk
		RESULT_BUSY,		// someone is doing it
		RESULT_KEPT,		// a helper did it and kept the walls or sprites
		RESULT_RETRY,		// the setup thread must do it
		RESULT_SPLIT		// sprite job: split into chunks, see FSpriteSplit
	};

	enum
	{
		SPRITECHUNK = 32	// things per chunk
	};

	struct FWallRecord
	{
		GLWall wall;
		int list;
		int piece;			// [Karto] in the level cache, instead of the wall
		bool lights;
	};

	struct FSpriteRecord
	{
		GLSprite sprite;
		int list;
	};

	// What helpers keep, in chunks that never move
	template<class T> struct FRecords
	{
		enum
		{
			BITS = 9,
			CHUNK = 1 << BITS,
			MAXCHUNKS = 2048		// a million per scene
		};

		T *mChunks[MAXCHUNKS];
		unsigned mCount;

		FRecords() : mCount(0)
		{
			memset(mChunks, 0, sizeof(mChunks));
		}

		T &Get(unsigned i)
		{
			return mChunks[i >> BITS][i & (CHUNK - 1)];
		}

		T &Add()
		{
			const unsigned c = mCount >> BITS;
			if (c >= MAXCHUNKS) throw FSetupHelperAbort();
			if (mChunks[c] == NULL) mChunks[c] = new T[CHUNK];
			return mChunks[c][mCount++ & (CHUNK - 1)];
		}
	};

	// Memory for the thing lists of split sprite jobs. It's used again in
	// every scene and never moves while a scene is made.
	struct FByteArena
	{
		struct Block
		{
			char *mem;
			size_t size;
		};
		TArray<Block> mBlocks;
		unsigned mCurrent;
		size_t mUsed;

		FByteArena() : mCurrent(0), mUsed(0) {}

		void Reset()
		{
			mCurrent = 0;
			mUsed = 0;
		}

		void *Alloc(size_t n)
		{
			n = (n + 63) & ~size_t(63);
			while (mCurrent < mBlocks.Size())
			{
				if (mUsed + n <= mBlocks[mCurrent].size)
				{
					void *p = mBlocks[mCurrent].mem + mUsed;
					mUsed += n;
					return p;
				}
				mCurrent++;
				mUsed = 0;
			}
			Block b;
			b.size = MAX<size_t>(n, 256 * 1024);
			b.mem = new char[b.size];
			mBlocks.Push(b);
			mCurrent = mBlocks.Size() - 1;
			mUsed = n;
			return b.mem;
		}
	};

	struct FChunkResult
	{
		std::atomic<unsigned> state;
		unsigned short helper;
		unsigned start, count;
	};

	// A big sprite job, split into chunks of SPRITECHUNK things
	struct FSpriteSplit
	{
		const FSetupJob *job;
		AActor **things;
		unsigned numthings;
		unsigned numchunks;
		FChunkResult *chunks;
		std::atomic<unsigned> next;		// the next chunk for the helpers
		bool lights;			// [Karto] the helpers also work out the dynamic light on its sprites
	};

	struct FHelper : public FSetupSink
	{
		FRecords<FWallRecord> mWalls;
		FRecords<FSpriteRecord> mSprites;
		FByteArena mArena;
		int mSpriteIndex;		// stand-in sort indices: negative, one per sprite made
		int mIndex;
		std::thread *mThread;
		FContext mContext;

		FHelper(int index) : mSpriteIndex(0), mIndex(index), mThread(NULL) {}

		void BeginScene()
		{
			mWalls.mCount = 0;
			mSprites.mCount = 0;
			mArena.Reset();
			mSpriteIndex = 0;
		}

		// PutWall and PutSprite call these instead of putting it into a draw list.
		virtual void Add(GLWall *wall, int list)
		{
			FWallRecord &r = mWalls.Add();
			r.wall = *wall;
			r.list = list;
			r.piece = -1;
		}

		virtual void AddPiece(int piece, bool lights, int list)
		{
			FWallRecord &r = mWalls.Add();
			r.list = list;
			r.piece = piece;
			r.lights = lights;
		}

		virtual void AddSprite(GLSprite *sprite, int list)
		{
			FSpriteRecord &r = mSprites.Add();
			r.sprite = *sprite;
			r.list = list;
		}

		virtual int NextSpriteIndex()
		{
			return --mSpriteIndex;	// starts again in every scene
		}
	};

	FHelper *mHelpers[HELPER_MAX];
	int mNumHelpers;			// threads started
	int mHelperCount;			// helpers working in the current scene
	bool mHelpersOn;			// the current scene uses helpers
	char mPad5[64];
	std::atomic<unsigned> mHelperScene;
	std::atomic<bool> mHelperStop;
	std::atomic<int> mHelpersActive;
	std::atomic<FSpriteSplit *> mActiveSplit;	// the newest split sprite job
	std::atomic<bool> mLightsListed;	// [Karto] only one split job per scene can list lights, the others would move the lists
	bool mCrowdLights;			// the setup thread is the one that lists them
	char mPad6[64];
	std::mutex mHelperMutex;
	std::condition_variable mHelperWake;
	int mHelpersSleeping;

	static bool HelperCanDo(const FSetupJob &job)
	{
		if (job.type == FSetupJob::Sprites) return job.frontfake || !gl_SpriteCache.HasSector(job.sub->sector);
		if (job.type != FSetupJob::Wall) return false;
		seg_t *seg = (seg_t *)job.data;
		if (job.side >= 0) return !gl_LevelCache.HasWall(seg, job.side);
		return !(seg->sidedef->Flags & WALLF_POLYOBJ);
	}

	// The front sector of a job, made with the given buffers
	static sector_t *JobFront(const FSetupJob &job, FContext &ctx)
	{
		in_area = (area_t)job.viewarea;
		if (job.frontfake) return gl_FakeFlat(job.front, &ctx.frontbuf, (area_t)job.frontarea, false);
		return job.front;
	}

	// A helper makes a wall job and keeps the walls.
	void HelperWall(FHelper *h, const FSetupJob &job, FJobResult &r)
	{
		r.helper = (unsigned short)h->mIndex;
		r.start = h->mWalls.mCount;
		gl_setupretry = false;
		try
		{
			sector_t *front = JobFront(job, h->mContext);
			sector_t *back;
			switch (job.backtype)
			{
			default:
			case FSetupJob::BackNone:	back = NULL; break;
			case FSetupJob::BackFront:	back = front; break;
			case FSetupJob::BackDirect:	back = job.back; break;
			case FSetupJob::BackFake:	back = gl_FakeFlat(job.back, &h->mContext.backbuf, (area_t)job.backarea, true); break;
			}
			MakeWall(job.sub, (seg_t *)job.data, front, back, job.side >= 0);
			if (gl_setupretry) h->mWalls.mCount = r.start;
			r.count = h->mWalls.mCount - r.start;
			r.state.store(gl_setupretry ? RESULT_RETRY : RESULT_KEPT, std::memory_order_release);
		}
		catch (...)
		{
			// FSetupHelperAbort, or an error the setup thread will get again
			h->mWalls.mCount = r.start;
			r.state.store(RESULT_RETRY, std::memory_order_release);
		}
	}

	// A helper makes sprites of things[first..last) and keeps them.
	// Returns false if the setup thread must make them.
	bool HelperSprites(FHelper *h, const FSetupJob &job, AActor **things, unsigned first, unsigned last, unsigned &start, unsigned &count)
	{
		start = h->mSprites.mCount;
		try
		{
			sector_t *front = JobFront(job, h->mContext);
			for (unsigned i = first; i < last; i++) GLRenderer->ProcessSprite(things[i], front);
			count = h->mSprites.mCount - start;
			return true;
		}
		catch (...)
		{
			h->mSprites.mCount = start;
			return false;
		}
	}

	// Does one chunk of a split sprite job. False if there was none left.
	bool HelperChunk(FHelper *h, FSpriteSplit *sp)
	{
		const unsigned c = sp->next.fetch_add(1, std::memory_order_relaxed);
		if (c >= sp->numchunks)
		{
			FSpriteSplit *expected = sp;
			mActiveSplit.compare_exchange_strong(expected, NULL, std::memory_order_acq_rel);
			return false;
		}
		FChunkResult &cr = sp->chunks[c];
		unsigned expected = RESULT_FREE;
		if (!cr.state.compare_exchange_strong(expected, RESULT_BUSY, std::memory_order_acq_rel)) return true;	// the setup thread has it
		cr.helper = (unsigned short)h->mIndex;
		const unsigned first = c * SPRITECHUNK;
		const unsigned last = MIN(first + SPRITECHUNK, sp->numthings);
		const bool kept = HelperSprites(h, *sp->job, sp->things, first, last, cr.start, cr.count);
		if (kept && sp->lights)
		{
			for (unsigned i = 0; i < cr.count; i++)
			{
				const GLSprite &sprite = h->mSprites.Get(cr.start + i).sprite;
				if (sprite.actor != NULL && !sprite.fullbright) gl_PrepareSpriteLight(sprite.actor, sprite.Colormap.colormap);
			}
		}
		cr.state.store(kept ? RESULT_KEPT : RESULT_RETRY, std::memory_order_release);
		return true;
	}

	// A helper takes a sprite job: a small one is made at once, a big one
	// is split into chunks.
	void HelperSpriteJob(FHelper *h, const FSetupJob &job, FJobResult &r)
	{
		unsigned n = 0;
		for (AActor *thing = job.sub->sector->thinglist; thing; thing = thing->snext) n++;
		if (n <= SPRITECHUNK)
		{
			r.helper = (unsigned short)h->mIndex;
			AActor *things[SPRITECHUNK];
			unsigned i = 0;
			for (AActor *thing = job.sub->sector->thinglist; thing; thing = thing->snext) things[i++] = thing;
			const bool kept = HelperSprites(h, job, things, 0, n, r.start, r.count);
			r.state.store(kept ? RESULT_KEPT : RESULT_RETRY, std::memory_order_release);
			return;
		}
		FSpriteSplit *sp = (FSpriteSplit *)h->mArena.Alloc(sizeof(FSpriteSplit));
		new (sp) FSpriteSplit;
		sp->job = &job;
		sp->numthings = n;
		sp->numchunks = (n + SPRITECHUNK - 1) / SPRITECHUNK;
		sp->things = (AActor **)h->mArena.Alloc(n * sizeof(AActor *));
		sp->chunks = (FChunkResult *)h->mArena.Alloc(sp->numchunks * sizeof(FChunkResult));
		unsigned i = 0;
		for (AActor *thing = job.sub->sector->thinglist; thing; thing = thing->snext) sp->things[i++] = thing;
		for (unsigned c = 0; c < sp->numchunks; c++)
		{
			new (&sp->chunks[c]) FChunkResult;
			sp->chunks[c].state.store(RESULT_FREE, std::memory_order_relaxed);
		}
		sp->lights = gl_light_sprites && gl_lights && GLRenderer->mLightCount && gl_fixedcolormap < CM_FIRSTSPECIALCOLORMAP && !mLightsListed.exchange(true);
		if (sp->lights)
		{
			for (unsigned k = 0; k < n; k++) gl_ListSpriteLights(sp->things[k]->subsector);
		}
		sp->next.store(0, std::memory_order_relaxed);
		r.split = sp;
		r.state.store(RESULT_SPLIT, std::memory_order_release);
		mActiveSplit.store(sp, std::memory_order_release);
		while (!mHelperStop.load(std::memory_order_relaxed) && HelperChunk(h, sp)) {}
	}

	// Helps with the newest split sprite job. False if there's nothing to do.
	bool HelperHelp(FHelper *h)
	{
		FSpriteSplit *sp = mActiveSplit.load(std::memory_order_acquire);
		return sp != NULL && HelperChunk(h, sp);
	}

	// Takes the next jobs of the scene, in order, until the scene is done.
	void HelperWork(FHelper *h)
	{
		h->BeginScene();
		for (int s = 0; s < mNumStreams; s++)
		{
			FStream &st = mStreams[s];
			for (;;)
			{
				if (mHelperStop.load(std::memory_order_relaxed)) return;
				if (HelperHelp(h)) continue;
				unsigned i = st.mHelperCursor.load(std::memory_order_relaxed);
				if (i >= st.mPublished.load(std::memory_order_acquire))
				{
					// everything was published before mFinished was set
					if (st.mFinished.load(std::memory_order_acquire) && i >= st.mPublished.load(std::memory_order_acquire)) break;
					SetupPause();
					continue;
				}
				if (!st.mHelperCursor.compare_exchange_weak(i, i + 1, std::memory_order_relaxed)) continue;
				const FSetupJob &job = st.Job(i);
				if (!HelperCanDo(job)) continue;
				FJobResult &r = st.Result(i);
				unsigned expected = RESULT_FREE;
				if (!r.state.compare_exchange_strong(expected, RESULT_BUSY, std::memory_order_acq_rel)) continue;	// the setup thread has it
				if (job.type == FSetupJob::Wall) HelperWall(h, job, r);
				else HelperSpriteJob(h, job, r);
			}
		}
		while (!mHelperStop.load(std::memory_order_relaxed) && HelperHelp(h)) {}
	}

	void HelperLoop(FHelper *h)
	{
		SetupThreadFPU(mMXCSR);
		gl_insetuphelper = true;
		gl_setupsink = h;

		unsigned lastscene = 0;
		for (;;)
		{
			// Wait for a new scene: spin for a short time, then sleep.
			if (mHelperScene.load(std::memory_order_acquire) == lastscene)
			{
				auto start = std::chrono::steady_clock::now();
				int spins = 0;
				while (mHelperScene.load(std::memory_order_acquire) == lastscene)
				{
					SetupPause();
					if (++spins == 256)
					{
						spins = 0;
						if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(SPINMICROSECONDS))
						{
							std::unique_lock<std::mutex> lock(mHelperMutex);
							mHelpersSleeping++;
							while (mHelperScene.load(std::memory_order_acquire) == lastscene) mHelperWake.wait(lock);
							mHelpersSleeping--;
							start = std::chrono::steady_clock::now();
						}
					}
				}
			}
			lastscene = mHelperScene.load(std::memory_order_acquire);

			// EndScene waits until no helper is in the scene anymore. A helper
			// that comes too late sees mHelperStop.
			mHelpersActive.fetch_add(1);
			if (!mHelperStop.load() && mHelperScene.load() == lastscene && h->mIndex < mHelperCount)
			{
				HelperWork(h);
			}
			mHelpersActive.fetch_sub(1);
		}
	}

	void StartHelpers(int n)
	{
		while (mNumHelpers < n)
		{
			FHelper *h = new FHelper(mNumHelpers);
			mHelpers[mNumHelpers] = h;
			try
			{
				h->mThread = new std::thread(&FSetupThread::HelperLoop, this, h);
			}
			catch (...)
			{
				mHelpers[mNumHelpers] = NULL;
				delete h;
				return;		// no more threads: fewer helpers
			}
			// Like the setup thread, it's never joined.
			h->mThread->detach();
			mNumHelpers++;
		}
	}

	// Waits until nobody is doing a job or chunk anymore.
	static unsigned WaitResult(std::atomic<unsigned> &state)
	{
		unsigned s = state.load(std::memory_order_acquire);
		while (s == RESULT_BUSY)
		{
			SetupPause();
			s = state.load(std::memory_order_acquire);
		}
		return s;
	}

	void CommitWalls(FHelper *h, unsigned start, unsigned count)
	{
		for (unsigned i = 0; i < count; i++)
		{
			FWallRecord &rec = h->mWalls.Get(start + i);
			if (rec.piece < 0) gl_drawinfo->drawlists[rec.list].AddWall(&rec.wall);
			else gl_drawinfo->drawlists[rec.list].drawitems.Push(GLDrawItem(rec.lights ? GLDIT_LITPIECE : GLDIT_PIECE, rec.piece));
		}
	}

	// The sprites of one Process call share a stand-in index, and get the
	// next real one here.
	void CommitSprites(FHelper *h, unsigned start, unsigned count)
	{
		int standin = 1, index = 0;	// stand-ins are negative
		for (unsigned i = 0; i < count; i++)
		{
			FSpriteRecord &rec = h->mSprites.Get(start + i);
			if (rec.sprite.index != standin)
			{
				standin = rec.sprite.index;
				index = GLRenderer->gl_spriteindex++;
				rendered_sprites++;
			}
			rec.sprite.index = index;
			gl_drawinfo->drawlists[rec.list].AddSprite(&rec.sprite);
		}
	}

	// The setup thread comes to a job a helper may have done. True if it's
	// in the draw lists now; false if the setup thread must do it.
	bool TakeHelperJob(const FSetupJob &job, FContext &ctx, FJobResult &r)
	{
		if (!HelperCanDo(job)) return false;
		// [Karto] Lets the next frame take them from the cache; this one still has to make them.
		if (job.type == FSetupJob::Sprites && !job.frontfake) gl_SpriteCache.AddSector(job.front, gl_drawinfo->drawlists[GLDL_TRANSLUCENT].picks);
		unsigned s = r.state.load(std::memory_order_acquire);
		if (s == RESULT_FREE && r.state.compare_exchange_strong(s, RESULT_BUSY, std::memory_order_acq_rel)) return false;
		if (s == RESULT_BUSY) s = WaitResult(r.state);
		if (s == RESULT_RETRY) return false;
		if (s == RESULT_KEPT)
		{
			if (job.type == FSetupJob::Wall) CommitWalls(mHelpers[r.helper], r.start, r.count);
			else CommitSprites(mHelpers[r.helper], r.start, r.count);
			return true;
		}

		// RESULT_SPLIT: the chunks go in in order. One that no helper has
		// started yet is made here.
		FSpriteSplit *sp = r.split;
		if (!job.frontfake) gl_SpriteCache.ListThings(job.front, sp->things, sp->numthings);
		sector_t *front = NULL;
		for (unsigned c = 0; c < sp->numchunks; c++)
		{
			FChunkResult &cr = sp->chunks[c];
			unsigned cs = cr.state.load(std::memory_order_acquire);
			if (cs == RESULT_FREE && cr.state.compare_exchange_strong(cs, RESULT_BUSY, std::memory_order_acq_rel)) cs = RESULT_RETRY;
			else if (cs == RESULT_BUSY) cs = WaitResult(cr.state);
			if (cs == RESULT_KEPT)
			{
				CommitSprites(mHelpers[cr.helper], cr.start, cr.count);
			}
			else
			{
				if (front == NULL) front = JobFront(job, ctx);
				const unsigned last = MIN((c + 1) * SPRITECHUNK, sp->numthings);
				for (unsigned i = c * SPRITECHUNK; i < last; i++) GLRenderer->ProcessSprite(sp->things[i], front);
			}
		}
		return true;
	}

	void BeginHelpers()
	{
		mHelpersOn = false;
		int n = HelperCount();
		if (n <= 0 || gl_seamless) return;	// seamless: the setup thread changes vertex heights while walls are made
		StartHelpers(n);
		if (mNumHelpers == 0) return;
		mHelperCount = MIN(n, mNumHelpers);
		for (int s = 0; s < mNumStreams; s++) mStreams[s].mHelperCursor.store(0, std::memory_order_relaxed);
		mActiveSplit.store(NULL, std::memory_order_relaxed);
		mLightsListed.store(false, std::memory_order_relaxed);
		mCrowdLights = false;
		mHelperStop.store(false);
		mHelpersOn = true;
		mHelperScene.fetch_add(1, std::memory_order_acq_rel);
		std::lock_guard<std::mutex> lock(mHelperMutex);
		if (mHelpersSleeping > 0) mHelperWake.notify_all();
	}

	// All jobs are done: the helpers must leave the scene before its jobs
	// and results can be used again.
	void EndHelpers()
	{
		if (!mHelpersOn) return;
		mHelperStop.store(true);
		int spins = 0;
		while (mHelpersActive.load() != 0)
		{
			SetupPause();
			if (++spins > 4096) std::this_thread::yield();
		}
		mHelpersOn = false;
	}


	// Each wall, the things of each sector, the flats of each sector, the
	// particles of each subsector and each sector stack portal of each
	// subsector are made only once, by the first walker that found them.
	bool Claim(const FSetupJob &job)
	{
		unsigned *mark;
		switch (job.type)
		{
		case FSetupJob::Wall:
		{
			seg_t *seg = (seg_t *)job.data;
			if (seg->sidedef->Flags & WALLF_POLYOBJ) return mPolySegsDone.insert(seg).second;
			mark = &mLineDone[unsigned(seg->linedef - rlines)];
			break;
		}
		case FSetupJob::Flats:			mark = &mFlatsDone[unsigned(job.front - rsectors)]; break;
		case FSetupJob::Sprites:
		case FSetupJob::Crowd:			mark = &mThingsDone[unsigned(job.sub->sector - rsectors)]; break;
		case FSetupJob::Particles:		mark = &mParticlesDone[unsigned(job.sub - rsubsectors)]; break;
		case FSetupJob::StackPortal:	mark = &mPortalDone[unsigned(job.sub - rsubsectors) * 2 + job.which]; break;
		default:						return true;
		}
		if (*mark == mStamp) return false;
		*mark = mStamp;
		return true;
	}

	static void ResizeMarks(TArray<unsigned> &marks, int size)
	{
		if (marks.Size() != (unsigned)size)
		{
			marks.Resize(size);
			if (size > 0) memset(&marks[0], 0, size * sizeof(unsigned));
		}
	}

	void Run(const FSetupJob &job, FContext &ctx, FStream &st, unsigned index)
	{
		if (mDedupe && !Claim(job)) return;
		if (mHelpersOn && TakeHelperJob(job, ctx, st.Result(index))) return;

		in_area = (area_t)job.viewarea;

		sector_t *front = job.front;
		if (job.frontfake) front = gl_FakeFlat(job.front, &ctx.frontbuf, (area_t)job.frontarea, false);

		switch (job.type)
		{
		case FSetupJob::Wall:
		{
			sector_t *back;
			switch (job.backtype)
			{
			default:
			case FSetupJob::BackNone:	back = NULL; break;
			case FSetupJob::BackFront:	back = front; break;
			case FSetupJob::BackDirect:	back = job.back; break;
			case FSetupJob::BackFake:	back = gl_FakeFlat(job.back, &ctx.backbuf, (area_t)job.backarea, true); break;
			}
			seg_t *seg = (seg_t *)job.data;
			if (job.side >= 0 && gl_LevelCache.AddWall(seg, job.side)) break;
			MakeWall(job.sub, seg, front, back, job.side >= 0);
			break;
		}

		case FSetupJob::Flats:
			if (!gl_LevelCache.AddFlats(front)) GLRenderer->ProcessSector(front);
			break;

		case FSetupJob::Sprites:
			if (gl_SpriteCache.AddSector(front, gl_drawinfo->drawlists[GLDL_TRANSLUCENT].picks)) break;
			for (AActor * thing = job.sub->sector->thinglist; thing; thing = thing->snext)
			{
				GLRenderer->ProcessSprite(thing, front);
			}
			break;

		case FSetupJob::Crowd:
			// The threads that share this work are not the helpers of the setup thread, so it doesn't
			// matter on which thread this is. Nobody else uses them until the scene is done.
			if (gl_SpriteCache.AddSector(front, gl_drawinfo->drawlists[GLDL_TRANSLUCENT].picks)) break;
			if (mHelpersOn && !mCrowdLights) mCrowdLights = !mLightsListed.exchange(true);
			MakeManyThings(job.sub->sector, front, !mHelpersOn || mCrowdLights);
			break;

		case FSetupJob::Particles:
			for (WORD i = ParticlesInSubsec[DWORD(job.sub-rsubsectors)]; i != NO_PARTICLE; i = rparticles[i].snext)
			{
				GLRenderer->ProcessParticle(&rparticles[i], front);
			}
			break;

		case FSetupJob::StackPortal:
			((FPortal *)job.data)->GetGLPortal()->AddSubsector(job.sub);
			break;
		}
	}

	// Runs the jobs of the current scene until the walkers have finished it.
	void RunScene(FContext &ctx)
	{
		for (int s = 0; s < mNumStreams; s++)
		{
			FStream &st = mStreams[s];
			unsigned done = 0;
			for (;;)
			{
				unsigned count = st.mPublished.load(std::memory_order_acquire);
				if (done < count)
				{
					do
					{
						if (done + 8 < count)
						{
							const FSetupJob &next = st.Job(done + 8);
							if (next.type == FSetupJob::Wall && next.side >= 0) gl_LevelCache.Prefetch(next.side);
						}
						Run(st.Job(done), ctx, st, done);
						done++;
					}
					while (done < count);
				}
				else if (st.mFinished.load(std::memory_order_acquire))
				{
					// everything was published before mFinished was set
					if (done == st.mPublished.load(std::memory_order_acquire)) break;
				}
				else SetupPause();
			}
		}
	}

	void WorkerLoop()
	{
		SetupThreadFPU(mMXCSR);

		unsigned lastscene = 0;
		for (;;)
		{
			// Wait for a new scene: spin for a short time, then sleep.
			if (mScene.load(std::memory_order_acquire) == lastscene)
			{
				auto start = std::chrono::steady_clock::now();
				int spins = 0;
				while (mScene.load(std::memory_order_acquire) == lastscene)
				{
					SetupPause();
					if (++spins == 256)
					{
						spins = 0;
						if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(SPINMICROSECONDS))
						{
							std::unique_lock<std::mutex> lock(mMutex);
							mSleeping = true;
							while (mScene.load(std::memory_order_acquire) == lastscene && !mPrewake) mWake.wait(lock);
							mSleeping = false;
							mPrewake = false;
							start = std::chrono::steady_clock::now();
						}
					}
				}
			}
			lastscene = mScene.load(std::memory_order_acquire);

			int expected = OwnerNone;
			if (!mOwner.compare_exchange_strong(expected, OwnerWorker, std::memory_order_acq_rel)) continue;	// the walker ran it itself
			lastscene = mScene.load(std::memory_order_acquire);

			try
			{
				RunScene(mWorkerContext);
			}
			catch (...)
			{
				// Hand the error to the walker. It throws it after the scene.
				mError = std::current_exception();
			}
			mWorkerDone.store(true, std::memory_order_release);
		}
	}

	FSetupThread()
	{
		for (int s = 0; s < WALK_MAXWALKERS; s++)
		{
			memset(mStreams[s].mChunks, 0, sizeof(mStreams[s].mChunks));
			mStreams[s].mCount = 0;
			mStreams[s].mUnpublished = 0;
			mStreams[s].mPublished.store(0);
			mStreams[s].mFinished.store(true);
			mStreams[s].mHelperCursor.store(0);
			memset(mStreams[s].mResults, 0, sizeof(mStreams[s].mResults));
		}
		memset(mHelpers, 0, sizeof(mHelpers));
		mNumHelpers = 0;
		mHelperCount = 0;
		mHelpersOn = false;
		mHelperScene.store(0);
		mHelperStop.store(true);
		mHelpersActive.store(0);
		mActiveSplit.store(NULL);
		mHelpersSleeping = 0;
		mNumStreams = 0;
		mDedupe = false;
		mStamp = 0;
		mWorkerDone.store(true);
		mOwner.store(OwnerClosed);
		mScene.store(0);
		mSleeping = false;
		mPrewake = false;
#ifdef SETUP_X86
		mMXCSR = _mm_getcsr();
#else
		mMXCSR = 0;
#endif
		mThread = new std::thread(&FSetupThread::WorkerLoop, this);
		// The thread lives until the program ends. It's never joined, so
		// neither this object nor the thread object may ever be destroyed.
		mThread->detach();
	}

public:
	static bool Usable();

	unsigned MXCSR() const
	{
		return mMXCSR;
	}

	FSetupJob &NewJob(int stream, int type, subsector_t *sub, sector_t *realsector, sector_t *fakesector, area_t area, void *data)
	{
		FStream &st = mStreams[stream];
		unsigned i = st.mCount;
		FSetupJob *&chunk = st.mChunks[i >> CHUNKBITS];
		if (chunk == NULL) chunk = new FSetupJob[CHUNKSIZE];
		FSetupJob &job = chunk[i & (CHUNKSIZE - 1)];
		FJobResult *&results = st.mResults[i >> CHUNKBITS];
		if (results == NULL) results = new FJobResult[CHUNKSIZE];
		results[i & (CHUNKSIZE - 1)].state.store(RESULT_FREE, std::memory_order_relaxed);
		job.type = (BYTE)type;
		job.sub = sub;
		job.front = realsector;
		job.frontfake = fakesector != realsector;
		job.frontarea = (BYTE)area;
		job.backtype = FSetupJob::BackNone;
		job.backarea = 0;
		job.back = NULL;
		job.viewarea = (BYTE)in_area;
		job.which = 0;
		job.data = data;
		return job;
	}

	// Makes the jobs of NewJob visible to the setup thread. This is done in
	// small groups, because every store to mPublished takes the cache line
	// away from the setup thread.
	void Publish(int stream)
	{
		FStream &st = mStreams[stream];
		++st.mCount;
		if (++st.mUnpublished == PUBLISHGROUP)
		{
			st.mUnpublished = 0;
			st.mPublished.store(st.mCount, std::memory_order_release);
		}
	}

	// The walker of this stream is done.
	void FinishStream(int stream)
	{
		FStream &st = mStreams[stream];
		st.mPublished.store(st.mCount, std::memory_order_release);
		st.mFinished.store(true, std::memory_order_release);
	}

	// The walk calls this when a scene looks like it's going to be big
	// enough for the thread, so the thread is awake when the jobs come.
	void PreWake()
	{
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSleeping)
		{
			mPrewake = true;
			mWake.notify_one();
		}
	}

	void BeginScene(int streams = 1, bool dedupe = false)
	{
		mNumStreams = streams;
		mDedupe = dedupe;
		if (dedupe)
		{
			ResizeMarks(mLineDone, numlines);
			ResizeMarks(mThingsDone, numsectors);
			ResizeMarks(mFlatsDone, numsectors);
			ResizeMarks(mParticlesDone, numsubsectors);
			ResizeMarks(mPortalDone, numsubsectors * 2);
			if (++mStamp == 0)
			{
				TArray<unsigned> *all[] = { &mLineDone, &mThingsDone, &mFlatsDone, &mParticlesDone, &mPortalDone };
				for (int i = 0; i < 5; i++)
				{
					if (all[i]->Size() > 0) memset(&(*all[i])[0], 0, all[i]->Size() * sizeof(unsigned));
				}
				mStamp = 1;
			}
			mPolySegsDone.clear();
		}
		for (int s = 0; s < streams; s++)
		{
			FStream &st = mStreams[s];
			st.mCount = 0;
			st.mUnpublished = 0;
			st.mPublished.store(0, std::memory_order_relaxed);
			st.mFinished.store(false, std::memory_order_relaxed);
		}
		BeginHelpers();
		mWorkerDone.store(false, std::memory_order_relaxed);
		mError = nullptr;
		mOwner.store(OwnerNone, std::memory_order_release);
		mScene.fetch_add(1, std::memory_order_acq_rel);
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSleeping) mWake.notify_one();
	}

	// Waits until all jobs of the scene are done. If the setup thread hasn't
	// started on them yet, they are run here. All walkers must be done.
	void EndScene(bool aborting)
	{
		for (int s = 0; s < mNumStreams; s++) FinishStream(s);
		int expected = OwnerNone;
		if (mOwner.compare_exchange_strong(expected, OwnerMain, std::memory_order_acq_rel))
		{
			if (!aborting)
			{
				area_t savedarea = in_area;
				try
				{
					RunScene(mMainContext);
				}
				catch (...)
				{
					in_area = savedarea;
					EndHelpers();
					mOwner.store(OwnerClosed, std::memory_order_release);
					throw;
				}
				in_area = savedarea;
			}
		}
		else
		{
			int spins = 0;
			while (!mWorkerDone.load(std::memory_order_acquire))
			{
				SetupPause();
				if (++spins > 4096) std::this_thread::yield();
			}
		}
		EndHelpers();
		mOwner.store(OwnerClosed, std::memory_order_release);
		if (mError && !aborting)
		{
			std::exception_ptr error = mError;
			mError = nullptr;
			std::rethrow_exception(error);
		}
	}
};

static FSetupThread *SetupThread;
static bool setupthreaded;	// the jobs of the current scene go to the setup thread
static bool setupcandidate;	// the current scene can switch to the setup thread
static int inlinewalls;		// walls made by the walk itself in the current scene
static int inlinethings;	// the same for things, up to SETUP_STARTTHINGS

// Small scenes (most portal scenes, small rooms) are faster without the
// thread, so every scene starts without it. When a scene has had this many
// walls, the rest of its jobs go to the thread. The order of the jobs stays
// the same. A split walk always uses the thread.
enum
{
	SETUP_WAKEWALLS = 64,
	SETUP_STARTWALLS = 192,
	SETUP_STARTTHINGS = 256
};

static inline void StartSetupThread()
{
	SetupThread->BeginScene();
	setupthreaded = true;
}

static inline void CheckSetupThread()
{
	if (setupcandidate && !setupthreaded)
	{
		++inlinewalls;
		if (inlinewalls == SETUP_WAKEWALLS) SetupThread->PreWake();
		else if (inlinewalls == SETUP_STARTWALLS) StartSetupThread();
	}
}

// [Karto] An open map can have few walls but thousands of monsters.
static inline void CheckSetupThread(sector_t *sector)
{
	if (setupcandidate && !setupthreaded && !gl_SpriteCache.HasSector(sector))
	{
		for (AActor *thing = sector->thinglist; thing && inlinethings < SETUP_STARTTHINGS; thing = thing->snext) ++inlinethings;
		if (inlinethings >= SETUP_STARTTHINGS) StartSetupThread();
	}
}

// True if the jobs of this walker go to the setup thread
static inline bool WalkThreaded(FWalker &w)
{
	return w.parallel || setupthreaded;
}

bool FSetupThread::Usable()
{
	if (!gl_setupthread) return false;
	if (SetupThread == NULL)
	{
		static bool tried = false;
		if (tried) return false;
		tried = true;
		if (std::thread::hardware_concurrency() < 2) return false;	// it would only slow down a single core
		try
		{
			SetupThread = new FSetupThread;
		}
		catch (...)
		{
			SetupThread = NULL;
			return false;
		}
	}
	return true;
}


//==========================================================================
//
// R_AddLine
// Clips the given segment
// and adds any visible pieces to the line list.
//
//==========================================================================

static void AddLine (FWalker &w, seg_t *seg)
{
	angle_t startAngle, endAngle;
	sector_t * backsector = NULL;
	sector_t bs;

	if (walkportal)
	{
		int clipres = walkportal->ClipSeg(seg);
		if (clipres == GLPortal::PClip_InFront) return;
	}

	startAngle = WalkClipAngle(w, seg->v2);
	endAngle = WalkClipAngle(w, seg->v1);

	// Back side, i.e. backface culling	- read: endAngle >= startAngle!
	if (startAngle-endAngle<ANGLE_180)
	{
		return;
	}

	if (seg->sidedef == NULL)
	{
		if (!(w.sub->flags & SSECF_DRAWN))
		{
			if (w.clip->SafeCheckRange(startAngle, endAngle))
			{
				WalkMarkDrawn(w, w.sub);
			}
		}
		return;
	}

	if (!w.clip->SafeCheckRange(startAngle, endAngle))
	{
		return;
	}
	if (!(w.sub->flags & SSECF_DRAWN)) WalkMarkDrawn(w, w.sub);

	if (!seg->backsector)
	{
		w.clip->SafeAddClipRange(startAngle, endAngle);
	}
	else if (!(seg->sidedef->Flags & WALLF_POLYOBJ))	// Two-sided polyobjects never obstruct the view
	{
		if (w.sector->sectornum == seg->backsector->sectornum)
		{
			FTexture * tex = TexMan(seg->sidedef->GetTexture(side_t::mid));
			if (!tex || tex->UseType==FTexture::TEX_Null)
			{
				// nothing to do here!
				LineValid(w, seg->linedef)=R_ValidCount();
				return;
			}
			backsector=w.sector;
		}
		else
		{
			// clipping checks are only needed when the backsector is not the same as the front sector
			if (!w.parallel) gl_CheckViewArea(seg->v1, seg->v2, seg->frontsector, seg->backsector);
			else if (w.areashadow) WalkShadowViewArea(w, seg);

			backsector = gl_FakeFlat(seg->backsector, &bs, true);

			if (gl_CheckClip(seg->sidedef, w.sector, backsector))
			{
				w.clip->SafeAddClipRange(startAngle, endAngle);
			}
		}
	}
	else
	{
		// Backsector for polyobj segs is always the containing sector itself
		backsector = w.sector;
	}

	if (!(seg->linedef->flags & ML_MAPPED)) WalkMarkMapped(w, seg->linedef);

	if ((seg->sidedef->Flags & WALLF_POLYOBJ) || LineValid(w, seg->linedef)!=R_ValidCount())
	{
		if (!(seg->sidedef->Flags & WALLF_POLYOBJ)) LineValid(w, seg->linedef)=R_ValidCount();

		// [AK] Don't let clients not render walls in online games. There's very little
		// reason to do this in an online setting, and at worst, it can be used as a cheat.
		if (gl_render_walls || NETWORK_GetState() == NETSTATE_CLIENT)
		{
			WALKCLOCK(w, SetupWall);

			if (!w.parallel) CheckSetupThread();
			if (WalkThreaded(w))
			{
				FSetupJob &job = SetupThread->NewJob(w.stream, FSetupJob::Wall, w.sub, w.realsector, w.sector, w.area, seg);
				if (backsector == NULL) job.backtype = FSetupJob::BackNone;
				else if (backsector == w.sector) job.backtype = FSetupJob::BackFront;
				else
				{
					// backsector was made from seg->backsector with the current area
					job.back = seg->backsector;
					job.backtype = backsector == seg->backsector ? FSetupJob::BackDirect : FSetupJob::BackFake;
					job.backarea = (BYTE)in_area;
				}
				job.side = CanCacheWall(seg, w.sector, backsector) ? FLevelCache::SideIndex(seg) : -1;
				SetupThread->Publish(w.stream);
			}
			else
			{
				const bool cacheable = CanCacheWall(seg, w.sector, backsector);
				if (!cacheable || !gl_LevelCache.AddWall(seg, FLevelCache::SideIndex(seg))) MakeWall(w.sub, seg, w.sector, backsector, cacheable);
			}
			if (w.parallel) w.lines++;
			else rendered_lines++;

			WALKUNCLOCK(w, SetupWall);
		}
	}
}

//==========================================================================
//
// R_Subsector
// Determine floor/ceiling planes.
// Add sprites of things in sector.
// Draw one or more line segments.
//
//==========================================================================

static void PolySubsector(FWalker &w, subsector_t * sub)
{
	int count = sub->numlines;
	seg_t * line = sub->firstline;

	while (count--)
	{
		if (line->linedef)
		{
			AddLine (w, line);
		}
		line++;
	}
}

//==========================================================================
//
// RenderBSPNode
// Renders all subsectors below a given node,
//  traversing subtree recursively.
// Just call with BSP root.
//
//==========================================================================

static void RenderPolyBSPNode (FWalker &w, void *node)
{
	while (!((size_t)node & 1))  // Keep going until found a subsector
	{
		node_t *bsp = (node_t *)node;

		// Decide which side the view point is on.
		int side = R_PointOnSide(viewx, viewy, bsp);

		// Recursively divide front space (toward the viewer).
		RenderPolyBSPNode (w, bsp->children[side]);

		// Possibly divide back space (away from the viewer).
		side ^= 1;

		// It is not necessary to use the slower precise version here
		if (!w.clip->CheckBox(bsp->bbox[side]))
		{
			return;
		}

		node = bsp->children[side];
	}
	PolySubsector (w, (subsector_t *)((BYTE *)node - 1));
}

//==========================================================================
//
// Unlilke the software renderer this function will only draw the walls,
// not the flats. Those are handled as a whole by the parent subsector.
//
//==========================================================================

static void AddPolyobjs(FWalker &w, subsector_t *sub)
{
	if (sub->BSP == NULL || sub->BSP->bDirty)
	{
		// A split walk builds them all before it starts (see SplitWalk).
		sub->BuildPolyBSP();
	}
	if (sub->BSP->Nodes.Size() == 0)
	{
		PolySubsector(w, &sub->BSP->Subsectors[0]);
	}
	else
	{
		RenderPolyBSPNode(w, &sub->BSP->Nodes.Last());
	}
}


//==========================================================================
//
//
//
//==========================================================================

static inline void AddLines(FWalker &w, subsector_t * sub, sector_t * sector, sector_t * realsector, area_t area)
{
	w.sector = sector;
	w.sub = sub;
	w.realsector = realsector;
	w.area = area;

	WALKCLOCK(w, ClipWall);
	if (sub->polys != NULL)
	{
		AddPolyobjs(w, sub);
	}
	else
	{
		int count = sub->numlines;
		seg_t * seg = sub->firstline;

		while (count--)
		{
			if (seg->linedef == NULL)
			{
				if (!(sub->flags & SSECF_DRAWN)) AddLine (w, seg);
			}
			else if (!(seg->sidedef->Flags & WALLF_POLYOBJ))
			{
				AddLine (w, seg);
			}
			seg++;
		}
	}
	WALKUNCLOCK(w, ClipWall);
}


//==========================================================================
//
// Sectors with very many things
//
// The setup thread starts when a scene has many walls, but a big open map
// can have thousands of monsters and hardly any walls. Their sprites are
// made here in chunks, on this thread and those of gl_RunParallel, and then
// go into the draw list in the same order and with the same sort index as
// if they had been made one by one.
//
// As on the helpers of the setup thread, a chunk that would create or change
// something shared stops with FSetupHelperAbort and is made again by this
// thread alone.
//
//==========================================================================

enum
{
	MANY_THINGS = 256,			// with less, they're made one by one
	THINGCHUNK = 64				// things per chunk
};

struct FThingSink : public FSetupSink
{
	TArray<GLSprite> mSprites;
	TArray<BYTE> mLists;
	unsigned mJob;				// which call of MakeManyThings this is for
	int mIndices;				// sort indices given out

	FThingSink() : mJob(0), mIndices(0) {}

	virtual void Add(GLWall *, int)
	{
		throw FSetupHelperAbort();
	}

	virtual void AddPiece(int, bool, int)
	{
		throw FSetupHelperAbort();
	}

	virtual void AddSprite(GLSprite *sprite, int list)
	{
		mSprites.Push(*sprite);
		mLists.Push((BYTE)list);
	}

	virtual int NextSpriteIndex()
	{
		return mIndices++;
	}
};

struct FThingChunk
{
	FThingSink *sink;			// NULL: must be made by the main thread
	unsigned start, count;		// sprites in the sink
	int firstindex, indices;	// sort indices used, and the first one of them in the sink
	int list;					// the draw list for all of them, -1 if there are none, -2 if they differ
	unsigned dest;				// place in the draw list
	int destindex;				// the real sort index of the first one
};

struct FThingJob
{
	unsigned job;
	sector_t *front;
	area_t area;
	AActor **things;
	unsigned numthings;
	FThingChunk *chunks;
	bool lights;				// the lists of these things' subsectors are there
	GLSprite *dest;				// the first one in the draw list
	GLDrawItem *destitems;
	int destindex;
};

static inline void PrefetchThing(const AActor *thing)
{
	// what GLSprite::IsThingOutOfView reads
	PREFETCH_MEMORY(&thing->x);
	PREFETCH_MEMORY(&thing->PrevX);
	PREFETCH_MEMORY(&thing->renderflags);
	PREFETCH_MEMORY(thing);		// the class, to find out if it's a model
}

static inline void PrefetchVisibleThing(const AActor *thing)
{
	// what GLSprite::Process reads if it's not far out of the view
	if (GLRenderer->DistanceOutOfView(FIXED2FLOAT(thing->x), FIXED2FLOAT(thing->y), FIXED2FLOAT(thing->z)) > 128.f) return;
	PREFETCH_MEMORY(&thing->Sector);
	PREFETCH_MEMORY(&thing->subsector);
	PREFETCH_MEMORY(&thing->velx);
	PREFETCH_MEMORY(&thing->NetworkFlags);
	PREFETCH_MEMORY(&thing->Translation);
}

static void MakeThingChunk(const FThingJob &job, unsigned c)
{
	static thread_local FThingSink *threadsink;

	FThingChunk &chunk = job.chunks[c];
	chunk.sink = NULL;

	FSetupSink *const oldsink = gl_setupsink;
	const bool oldhelper = gl_insetuphelper;
	const area_t oldarea = in_area;
	try
	{
		if (threadsink == NULL) threadsink = new FThingSink;
		FThingSink *sink = threadsink;
		if (sink->mJob != job.job)
		{
			sink->mJob = job.job;
			sink->mSprites.Clear();
			sink->mLists.Clear();
			sink->mIndices = 0;
		}
		chunk.start = sink->mSprites.Size();
		chunk.firstindex = sink->mIndices;

		gl_setupsink = sink;
		gl_insetuphelper = true;
		in_area = job.area;
		const unsigned first = c * THINGCHUNK;
		const unsigned last = MIN(first + THINGCHUNK, job.numthings);
		for (unsigned i = first; i < last; i++)
		{
			if (i + 8 < last) PrefetchThing(job.things[i + 8]);
			if (i + 4 < last) PrefetchVisibleThing(job.things[i + 4]);
			GLRenderer->ProcessSprite(job.things[i], job.front);
		}
		chunk.count = sink->mSprites.Size() - chunk.start;
		chunk.indices = sink->mIndices - chunk.firstindex;
		chunk.list = -1;
		for (unsigned i = 0; i < chunk.count; i++)
		{
			const int list = sink->mLists[chunk.start + i];
			if (i == 0) chunk.list = list;
			else if (chunk.list != list) chunk.list = -2;
			const GLSprite &sprite = sink->mSprites[chunk.start + i];
			if (job.lights && sprite.actor != NULL && !sprite.fullbright) gl_PrepareSpriteLight(sprite.actor, sprite.Colormap.colormap);
		}
		chunk.sink = sink;
	}
	catch (...)
	{
		// FSetupHelperAbort, or an error that the main thread will get again. What's already in
		// the sink is not used.
	}
	gl_setupsink = oldsink;
	gl_insetuphelper = oldhelper;
	in_area = oldarea;
}

static void MakeThingChunks(void *context, unsigned from, unsigned to)
{
	const FThingJob &job = *(const FThingJob *)context;
	for (unsigned c = from; c < to; c++) MakeThingChunk(job, c);
}

static void CopyThingChunks(void *context, unsigned from, unsigned to)
{
	const FThingJob &job = *(const FThingJob *)context;
	for (unsigned c = from; c < to; c++)
	{
		const FThingChunk &chunk = job.chunks[c];
		for (unsigned i = 0; i < chunk.count; i++)
		{
			GLSprite &sprite = job.dest[chunk.dest + i];
			sprite = chunk.sink->mSprites[chunk.start + i];
			sprite.index += chunk.destindex - chunk.firstindex;
			job.destitems[chunk.dest + i] = GLDrawItem(GLDIT_SPRITE, job.destindex + chunk.dest + i);
		}
	}
}

// Lists the things of a sector. Going from one to the next has to wait for the memory of each,
// so this gets them early in the order that they had the last time. That's only a guess and
// doesn't change the result. These pointers may be to things that don't exist anymore, so they
// must not be used for anything else.
static TArray<AActor *> &ListThings(sector_t *sec)
{
	struct FThingList
	{
		sector_t *sec;
		int current;
		unsigned int changes;		// R_ThingListSerial when this was made
		TArray<AActor *> things[2];
	};
	enum { NUMLISTS = 8, AHEAD = 32 };
	static FThingList lists[NUMLISTS];

	FThingList &list = lists[(sec - rsectors) & (NUMLISTS - 1)];
	if (list.sec != sec)
	{
		list.sec = sec;
		list.things[list.current].Clear();
	}
	// Without a tic since the last time, it's still the same.
	else if (list.changes == R_ThingListSerial() && list.things[list.current].Size() > 0)
	{
		return list.things[list.current];
	}
	list.changes = R_ThingListSerial();
	const TArray<AActor *> &last = list.things[list.current];
	list.current ^= 1;
	TArray<AActor *> &things = list.things[list.current];
	things.Clear();

	const size_t nextoffset = (size_t)((char *)&sec->thinglist->snext - (char *)sec->thinglist);
	const unsigned numlast = last.Size();
	unsigned pos = 0;
	int misses = 0;
	for (AActor *thing = sec->thinglist; thing != NULL; thing = thing->snext)
	{
		things.Push(thing);
		if (pos < numlast)
		{
			if (last[pos] == thing)
			{
				pos++;
				misses = 0;
			}
			else
			{
				// It's new, or some that were before it have left.
				for (unsigned skip = 1; skip <= 4 && pos + skip < numlast; skip++)
				{
					if (last[pos + skip] == thing)
					{
						pos += skip + 1;
						misses = 0;
						break;
					}
				}
				if (++misses > 8) pos++;
			}
			if (pos + AHEAD < numlast) PREFETCH_MEMORY((const char *)last[pos + AHEAD] + nextoffset);
		}
	}
	return things;
}

static void MakeManyThings(sector_t *sec, sector_t *front, bool lights)
{
	static unsigned jobs;
	static TArray<FThingChunk> chunks;

	TArray<AActor *> &things = ListThings(sec);
	const unsigned numchunks = (things.Size() + THINGCHUNK - 1) / THINGCHUNK;
	chunks.Resize(numchunks);

	FThingJob job;
	if (++jobs == 0) jobs = 1;
	job.job = jobs;
	job.front = front;
	job.area = in_area;
	job.things = &things[0];
	job.numthings = things.Size();
	job.chunks = &chunks[0];
	gl_SpriteCache.ListThings(front, &things[0], things.Size());
	// [Karto] Without the cache, FSpriteQuads does this.
	job.lights = lights && gl_SpriteCache.IsActive() && gl_light_sprites && gl_lights && GLRenderer->mLightCount && gl_fixedcolormap < CM_FIRSTSPECIALCOLORMAP;
	if (job.lights)
	{
		static TArray<subsector_t *> subs;
		subs.Clear();
		for (unsigned i = 0; i < things.Size(); i++)
		{
			if (subs.Size() == 0 || subs[subs.Size() - 1] != things[i]->subsector) subs.Push(things[i]->subsector);
		}
		gl_PrepareSpriteLights(subs);
	}
	job.dest = NULL;
	job.destitems = NULL;
	job.destindex = 0;
	gl_RunParallel(numchunks, 1, MakeThingChunks, &job);

	// Nearly always, everything goes into the same list.
	unsigned count = 0;
	int indices = 0, list = -1;
	bool same = true;
	for (unsigned c = 0; c < numchunks && same; c++)
	{
		FThingChunk &chunk = chunks[c];
		if (chunk.sink == NULL)
		{
			same = false;
			break;
		}
		chunk.dest = count;
		chunk.destindex = GLRenderer->gl_spriteindex + indices;
		count += chunk.count;
		indices += chunk.indices;
		if (list == -1) list = chunk.list;
		if (list == -2 || (chunk.list != -1 && chunk.list != list)) same = false;
	}
	if (same)
	{
		GLRenderer->gl_spriteindex += indices;
		rendered_sprites += indices;
		if (count == 0) return;
		GLDrawList &drawlist = gl_drawinfo->drawlists[list];
		job.destindex = drawlist.sprites.Reserve(count);
		job.dest = &drawlist.sprites[job.destindex];
		job.destitems = &drawlist.drawitems[drawlist.drawitems.Reserve(count)];
		gl_RunParallel(numchunks, 4, CopyThingChunks, &job);
		return;
	}

	for (unsigned c = 0; c < numchunks; c++)
	{
		const FThingChunk &chunk = chunks[c];
		if (chunk.sink != NULL)
		{
			for (unsigned i = 0; i < chunk.count; i++)
			{
				GLSprite &sprite = chunk.sink->mSprites[chunk.start + i];
				sprite.index += GLRenderer->gl_spriteindex - chunk.firstindex;
				gl_drawinfo->drawlists[chunk.sink->mLists[chunk.start + i]].AddSprite(&sprite);
			}
			GLRenderer->gl_spriteindex += chunk.indices;
			rendered_sprites += chunk.indices;
		}
		else
		{
			const unsigned last = MIN((c + 1) * THINGCHUNK, things.Size());
			for (unsigned i = c * THINGCHUNK; i < last; i++) GLRenderer->ProcessSprite(things[i], front);
		}
	}
}

static bool HasManyThings(const sector_t *sec)
{
	unsigned count = 0;
	for (const AActor *thing = sec->thinglist; thing != NULL; thing = thing->snext)
	{
		if (++count >= MANY_THINGS) return true;
	}
	return false;
}

//==========================================================================
//
// R_RenderThings
//
//==========================================================================

static inline void RenderThings(FWalker &w, subsector_t * sub, sector_t * sector, area_t fakearea)
{

	WALKCLOCK(w, SetupSprite);
	sector_t * sec=sub->sector;
	if (sec->thinglist != NULL)
	{
		if (!w.parallel) CheckSetupThread(sec);
		const bool crowd = gl_CanRunParallel() && (sector != sec || !gl_SpriteCache.HasSector(sec)) && HasManyThings(sec);
		if (WalkThreaded(w))
		{
			SetupThread->NewJob(w.stream, crowd ? FSetupJob::Crowd : FSetupJob::Sprites, sub, sec, sector, fakearea, NULL);
			SetupThread->Publish(w.stream);
		}
		else if (gl_SpriteCache.AddSector(sector, gl_drawinfo->drawlists[GLDL_TRANSLUCENT].picks))
		{
		}
		else if (crowd)
		{
			MakeManyThings(sec, sector);
		}
		else
		{
			// Handle all things in sector.
			for (AActor * thing = sec->thinglist; thing; thing = thing->snext)
			{
				GLRenderer->ProcessSprite(thing, sector);
			}
		}
	}
	WALKUNCLOCK(w, SetupSprite);
}

//==========================================================================
//
// A sector stack portal of a subsector
//
//==========================================================================

static inline void AddStackPortal(FWalker &w, subsector_t *sub, FPortal *portal, int which)
{
	if (WalkThreaded(w))
	{
		FSetupJob &job = SetupThread->NewJob(w.stream, FSetupJob::StackPortal, sub, NULL, NULL, area_default, portal);
		job.which = (BYTE)which;
		SetupThread->Publish(w.stream);
	}
	else
	{
		GLSectorStackPortal *glportal = portal->GetGLPortal();
		glportal->AddSubsector(sub);
	}
}

//==========================================================================
//
// The particles in a subsector, and all things in its sector if no other
// subsector of it was here before
//
//==========================================================================

static void MakeParticles(FWalker &w, subsector_t *sub, sector_t *sector, sector_t *fakesector, area_t fakearea)
{
	// [RH] Add particles
	//int shade = LIGHT2SHADE((floorlightlevel + ceilinglightlevel)/2 + r_actualextralight);
	// [AK] Don't let clients not render things in online games.
	if (gl_render_things || NETWORK_GetState() == NETSTATE_CLIENT)
	{
		WALKCLOCK(w, SetupSprite);

		if (WalkThreaded(w))
		{
			if (ParticlesInSubsec[DWORD(sub-rsubsectors)] != NO_PARTICLE)
			{
				SetupThread->NewJob(w.stream, FSetupJob::Particles, sub, sector, fakesector, fakearea, NULL);
				SetupThread->Publish(w.stream);
			}
		}
		else
		{
			for (unsigned int i = ParticlesInSubsec[DWORD(sub-rsubsectors)]; i != NO_PARTICLE; i = rparticles[i].snext)
			{
				GLRenderer->ProcessParticle(&rparticles[i], fakesector);
			}
		}
		WALKUNCLOCK(w, SetupSprite);
	}
}

static void MakeThings(FWalker &w, subsector_t *sub, sector_t *sector, sector_t *fakesector, area_t fakearea)
{
	// BSP is traversed by subsector.
	// A sector might have been split into several
	//	subsectors during BSP building.
	// Thus we check whether it was already added.
	bool firstvisit;
	if (w.sectorseen == NULL)
	{
		firstvisit = sector->validcount != R_ValidCount();
		if (firstvisit) sector->validcount = R_ValidCount();
	}
	else
	{
		// A split walk sets validcount afterwards, when all its walkers are done.
		unsigned &seen = w.sectorseen[sector->sectornum];
		firstvisit = seen != w.walkno;
		if (firstvisit)
		{
			seen = w.walkno;
			w.seen.Push(sector);
		}
	}
	if (firstvisit)
	{
		// [AK] Don't let clients not render things in online games.
		if (gl_render_things || NETWORK_GetState() == NETSTATE_CLIENT)
		{
			RenderThings(w, sub, fakesector, fakearea);
		}
		// a split walk sets this afterwards, too
		if (w.sectorseen == NULL && !(sector->MoreFlags & SECF_DRAWN)) R_MarkSectorDrawn(sector);
	}
}


//==========================================================================
//
// R_Subsector
// Determine floor/ceiling planes.
// Add sprites of things in sector.
// Draw one or more line segments.
//
//==========================================================================

static void DoSubsector(FWalker &w, subsector_t * sub)
{
	sector_t * sector;
	sector_t * fakesector;
	sector_t fake;

	// check for visibility of this entire subsector. This requires GL nodes.
	// (disabled because it costs more time than it saves.)
	//if (!clipper.CheckBox(sub->bbox)) return;

	sector=sub->sector;
	if (!sector) return;

	// If the mapsections differ this subsector can't possibly be visible from the current view point
	if (!(currentmapsection[sub->mapsection>>3] & (1 << (sub->mapsection & 7)))) return;

	w.work += sub->numlines;
	if (w.parallel) WalkBin(w, sub);

	if (gl_drawinfo->ss_renderflags[sub-rsubsectors] & SSRF_SEEN)
	{
		// This means that we have reached a subsector in a portal that has been marked 'seen'
		// from the other side of the portal. This means we must clear the clipper for the
		// range this subsector spans before going on.
		UnclipSubsector(w, sub);
	}

	area_t fakearea = in_area;
	fakesector=gl_FakeFlat(sector, &fake, false);

	// A split walk updates the vertex buffer before it starts (see SplitWalk).
	if (!w.parallel && WalkSectorUpdated[sector->sectornum] != walknumber)
	{
		WalkSectorUpdated[sector->sectornum] = walknumber;
		walkvbo->CheckUpdate(sector);
	}

	MakeParticles(w, sub, sector, fakesector, fakearea);

	AddLines(w, sub, fakesector, sector, fakearea);

	MakeThings(w, sub, sector, fakesector, fakearea);

	// [AK] Don't let clients not render flats in online games. There's very little
	// reason to do this in an online setting, and at worst, it can be used as a cheat.
	if (gl_render_flats || NETWORK_GetState() == NETSTATE_CLIENT)
	{
		// Subsectors with only 2 lines cannot have any area!
		if (sub->numlines>2 || (sub->hacked&1))
		{
			// Exclude the case when it tries to render a sector with a heightsec
			// but undetermined heightsec state. This can only happen if the
			// subsector is obstructed but not excluded due to a large bounding box.
			// Due to the way a BSP works such a subsector can never be visible
			if (!sector->heightsec || sector->heightsec->MoreFlags & SECF_IGNOREHEIGHTSEC || in_area!=area_default)
			{
				if (sector != sub->render_sector)
				{
					sector = sub->render_sector;
					// the planes of this subsector are faked to belong to another sector
					// This means we need the heightsec parts and light info of the render sector, not the actual one.
					fakearea = in_area;
					fakesector = gl_FakeFlat(sector, &fake, false);
				}

				unsigned &done = w.sectordone[sub->render_sector->sectornum];
				const unsigned walkno = w.parallel ? w.walkno : walknumber;
				if (done != walkno)
				{
					done = walkno;

					WALKCLOCK(w, SetupFlat);
					if (WalkThreaded(w))
					{
						SetupThread->NewJob(w.stream, FSetupJob::Flats, sub, sector, fakesector, fakearea, NULL);
						SetupThread->Publish(w.stream);
					}
					else
					{
						if (!gl_LevelCache.AddFlats(fakesector)) GLRenderer->ProcessSector(fakesector);
					}
					WALKUNCLOCK(w, SetupFlat);
				}
				// mark subsector as processed - but mark for rendering only if it has an actual area.
				// (A split walk does it afterwards: the walkers read these flags.)
				if (w.parallel) w.processed.Push(sub);
				else gl_drawinfo->ss_renderflags[sub-rsubsectors] =
					(sub->numlines > 2) ? SSRF_PROCESSED|SSRF_RENDERALL : SSRF_PROCESSED;
				if (sub->hacked & 1)
				{
					if (w.parallel) w.hacked.Push(sub);	// added afterwards, once
					else gl_drawinfo->AddHackedSubsector(sub);
				}

				// Walls can make portals too, so the portals must be made in
				// the same order as the walls are processed.
				FPortal *portal = fakesector->portals[sector_t::ceiling];
				if (portal != NULL) AddStackPortal(w, sub, portal, 0);

				portal = fakesector->portals[sector_t::floor];
				if (portal != NULL) AddStackPortal(w, sub, portal, 1);
			}
		}
	}
}




//==========================================================================
//
// Occlusion culling with the graphics card's occlusion queries
//
// The clipper above can only skip what is completely hidden from floor to
// ceiling. In maps with tall rooms full of windows, railings and ledges
// that is almost nothing: in the busiest views of Sunder MAP15 the walk made
// 20000 to 30000 walls per frame, and only 1 or 2 of every 100 had a single
// visible pixel.
//
// So the map is split into regions: BSP subtrees with at most
// OCC_REGION_SIZE subsectors. After the main view's opaque geometry has been
// drawn, the bounding boxes of some regions are drawn invisibly, each with an
// occlusion query that counts how many of its pixels would be in front of
// what's already there. A region whose box has no visible pixel is skipped by
// the walk in the next frames: its walls, flats and actors are not made.
//
// - A hidden region is tested again in every frame where the viewer moved
//   or turned or a sector or polyobject moved, so it comes back one frame
//   after it can be seen. Only results from the last frame are used for this.
//   If the card hasn't finished them, the region is drawn.
//   The boxes are made larger than the regions so that this happens a bit
//   before anything in them can be seen.
// - Other regions are tested again every OCC_RETEST frames.
// - What's hidden doesn't depend on the direction the viewer looks, only on
//   where the viewer is, as long as the whole box was inside the view. Then
//   turning around doesn't need new tests. Moving more than OCC_MOVE units
//   from where the test was made does, and so does going through a wall
//   (with noclip) or a jump in one frame (teleports, but also falling fast
//   or a fast lift with a low frame rate). If a part of the box was outside the view, nothing is
//   known about that part, so the result is only used as long as no edge of
//   the view that cut the box has moved further out over the box since then.
//   If the near plane cut the box, only its back was tested, so the result
//   is not used at all.
// - Results are read when the card has them.
// - Regions with polyobjects, 3D floors or sector portals are never skipped.
// - Outdoors, the sky is above everything, so a box that reaches up to it can
//   nearly always be seen. These regions have a second, lower box (see
//   Occ_AddLowRegion) that ends above what can be seen from the side: floors,
//   lower textures, ceilings that are not sky. If only that is hidden, just
//   those are skipped and the rest is made as always (Occ_WalkLow): walls next
//   to the sky, high middle textures, actors and particles.
// - Regions that are above, below or beside the view are not tested by the card.
//   Looking steeply up or down, the walk goes all around the viewer, but most of
//   the map is far outside of the view then (Occ_OutOfView, Occ_WalkOut).
// - Only the main view uses it, not portals, mirrors or camera textures.
//
//==========================================================================

static bool occ_forget;		// set when the old results must not be used

CUSTOM_CVAR(Bool, gl_occlusion, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	occ_forget = true;
}

bool gl_OcclusionMainView;	// set by FGLRenderer::RenderViewpoint

namespace
{
	enum
	{
		OCC_REGION_SIZE = 32,		// subsectors
		OCC_RETEST = 4,				// frames
		OCC_POOLS = 4,				// frames whose queries can be on the way at the same time
		OCC_MIN_SUBSECTORS = 256,	// smaller maps don't need it
	};
	const double OCC_MOVE = 64;		// units
	const double OCC_JUMP = 32;		// a move of more than this in one frame is a jump
	const double OCC_JUMP_Z = 8;	// up or down
	const double OCC_GROW = 48;		// how much larger the boxes are than the regions
	const double OCC_GROW_UP = 96;	// and above the ceiling, for sprites and sky walls
	const double OCC_MARGIN = 0.1;	// and this much per unit of distance from the viewer
	const double OCC_VIEW_GROW = 64;	// the same to find out if they are outside of the view
	const double OCC_VIEW_GROW_THINGS = 256;	// the same for actors. They can be larger than their region.
	const float OCC_SKY = 40000;	// Sky walls go up to 32768.
	const int OCC_SKY_KEEP = 4;		// regions outside of the view that still make their sky walls
	// The lower boxes outdoors only grow as much as needed for the viewer's movement, because that decides
	// how much can be skipped there, and nothing sticks out of them. A test is made for a move of
	// 1 unit more than 2.5 times (up or down: 1.5 times) the fastest one in the last frames, up to these. That's when the
	// box grows by OCC_GROW and OCC_MARGIN, and less for a smaller move.
	const double OCC_LOW_MOVE = 10;
	const double OCC_LOW_MOVE_Z = 8;
	const double OCC_LOW_GROW_UP = 2.4;		// upwards, per unit of the move up or down
	const double OCC_LOW_MARGIN_UP = 0.005;	// and this much per unit of distance
	const double OCC_LOW_FORWARD = 0.8;		// how much of the horizontal move counts for that, too

	struct FOccRegion
	{
		fixed_t box[4];				// BOXTOP etc.
		float zmin, zmax;
		bool nevercull;
		int low;					// the region with the lower box for this one, or -1
		bool islow;					// this is one of those
		bool skyup, skydown;		// has a ceiling or floor with sky
		bool keep;					// has subsectors that must always be made (see Occ_CheckLine)
		float maxmove, maxmovez;	// for a lower box: how far the viewer can move until the result is void
		bool hidden;				// result of the newest test that was read
		int resultframe;			// frame of that test
		int queryframe;				// frame of the last test that was made
		float testx, testy, testz;	// where the viewer was for the newest result
		unsigned char cut;			// edges of the view that cut the box for that result, bits 0-3
		float edges[4][4];			// those edges, as planes
		float tested[6];			// the box that was tested: x, height, y; low, then high
	};

	struct FOccQuery
	{
		int region;
		unsigned char cut;			// edges of the view that cut the box
		bool nearclip;				// a part of the box was behind the near plane
		float x, y, z;				// viewer
		float maxmove, maxmovez;
		float tested[6];
	};

	struct FOccPool
	{
		TArray<unsigned int> queries;	// GL query objects, as many as were needed so far
		TArray<FOccQuery> issued;
		int frame;
		float edges[4][4];			// left, right, bottom, top edges of the view as planes
	};

	// What the walk needs to know about a seg in an area that can't be seen, all in one place. The data
	// of the level itself is spread over many structures, and waiting for the memory takes most of
	// the time then. Everything that's not certain is looked up there as always.
	enum
	{
		OSF_MINISEG = 1,			// has no wall
		OSF_ONESIDED = 2,
		OSF_SELF = 4,				// the same sector on both sides
		OSF_MAYCLIP = 8,			// could be a closed door: ask gl_CheckClip
		OSF_MAYBEHIGH = 16,			// ask Occ_SegIsHigh
	};
	struct FOccSeg
	{
		fixed_t x1, y1, x2, y2;
		int seg;
		BYTE flags;
		BYTE mapped;				// the line is marked on the automap
	};
	struct FOccSub
	{
		int start, count;			// of its segs
		int sector;
		short mapsection;
		BYTE drawn;					// it's marked on the automap
	};

	struct FOccPlanes
	{
		fixed_t f[4], c[4];
		bool sky, floorsky;			// has a sky ceiling or floor
		bool moves;					// it moved at least once, so its height can be different in each frame
		fixed_t texz[2];
		const void *colormap, *heightsec;
	};

	struct FOcclusion
	{
		bool active;				// for this walk
		bool walked;				// a main view walk happened and its queries aren't made yet
		int frame;
		const void *levelkey;
		int levelsize;
		TArray<FOccRegion> regions;
		TArray<int> noderegion;		// region that starts at this node, or -1
		TArray<int> subregion;		// region that starts at this subsector, or -1
		TArray<int> subinregion;	// region this subsector is in
		TArray<FOccPlanes> planes;	// to see which sectors moved
		TArray<bool> isheightsec;
		TArray<BYTE> keep;			// per subsector: must be made even outside of the view (Occ_CheckLine)
		int nextline;				// line to check next
		TArray<FOccSeg> segs;		// ordered by region
		TArray<FOccSub> subs;		// per subsector
		TArray<int> segindex;		// per seg: its place in segs, or -1
		unsigned sidesread;			// changes of side textures that were looked at
		unsigned automapresets;
		unsigned serial;			// counts the changes of planes and side textures
		bool moving;				// something moved or could move in this tic
		TArray<float> seclo, sechi;	// height range of each sector, while the regions are made
		TArray<float> seclow;		// and without the sky
		TArray<int> queue;			// regions to test after this frame's walk
		TArray<float> boxes;		// their vertices
		FOccPool pools[OCC_POOLS];
		int skipped, part, out, tested;	// statistics for the last walk
		float edges[4][4];			// of the view for this walk
		bool checkview;				// they can be used for this walk
		fixed_t x, y, z;			// view position for this walk
		float angle, pitch, fov;
		float speed, speedz;		// fastest moves in the last frames, for the lower boxes
		float planemove;			// largest move of a floor or ceiling since the last look at them
		sector_t *viewsector;		// and where it was in the last walk
		fixed_t lastx, lasty, lastz;
		bool insolid;				// viewer is inside a floor or ceiling
		unsigned long long polykey;	// of the polyobjects' positions
		bool changed;				// view or level moved since the last walk
		int lastchange;				// frame when that last happened
		unsigned int readyframes, resultframes;	// for gl_occlusion_info
		bool late;					// the last frame's results weren't there in time
		int scantic;				// gametic when the sectors were last looked at
		bool planesmoved;			// result of that
	};

	FOcclusion Occ;
}

//==========================================================================
//
// Regions for a new level
//
//==========================================================================

static int Occ_CountSubsectors(void *child, TArray<int> &counts)
{
	if ((size_t)child & 1) return 1;
	node_t *node = (node_t *)child;
	int n = Occ_CountSubsectors(node->children[0], counts) + Occ_CountSubsectors(node->children[1], counts);
	counts[node - rnodes] = n;
	return n;
}

static void Occ_SectorRange(sector_t *sec, float &lo, float &hi)
{
	for (int i = 0; i < sec->linecount; i++)
	{
		line_t *l = sec->lines[i];
		vertex_t *v[2] = { l->v1, l->v2 };
		for (int j = 0; j < 2; j++)
		{
			const float f = FIXED2FLOAT(sec->floorplane.ZatPoint(v[j]));
			const float c = FIXED2FLOAT(sec->ceilingplane.ZatPoint(v[j]));
			if (f < lo) lo = f;
			if (c > hi) hi = c;
		}
	}
	if (sec->GetTexture(sector_t::ceiling) == skyflatnum)
	{
		// Sky walls go up from the ceiling.
		hi += 160;
	}
}

// Height of the floor, and of the ceiling if it's not the sky
static float Occ_SectorLowTop(sector_t *sec)
{
	const bool sky = sec->GetTexture(sector_t::ceiling) == skyflatnum;
	float hi = -1e30f;
	for (int i = 0; i < sec->linecount; i++)
	{
		line_t *l = sec->lines[i];
		vertex_t *v[2] = { l->v1, l->v2 };
		for (int j = 0; j < 2; j++)
		{
			hi = MAX(hi, FIXED2FLOAT(sec->floorplane.ZatPoint(v[j])));
			if (!sky) hi = MAX(hi, FIXED2FLOAT(sec->ceilingplane.ZatPoint(v[j])));
		}
	}
	return hi;
}

static void Occ_AddSubsector(int r, subsector_t *sub)
{
	FOccRegion &reg = Occ.regions[r];
	Occ.subinregion[sub - rsubsectors] = r;
	FOccSub &os = Occ.subs[sub - rsubsectors];
	os.start = Occ.segs.Size();
	os.count = sub->numlines;
	os.sector = sub->sector != NULL ? sub->sector->sectornum : -1;
	os.mapsection = sub->mapsection;
	os.drawn = !!(sub->flags & SSECF_DRAWN);
	for (DWORD j = 0; j < sub->numlines; j++)
	{
		const seg_t *seg = &sub->firstline[j];
		FOccSeg q = { seg->v1->x, seg->v1->y, seg->v2->x, seg->v2->y, int(seg - rsegs), 0, 0 };
		Occ.segindex[seg - rsegs] = Occ.segs.Push(q);
	}
	for (DWORD j = 0; j < sub->numlines; j++)
	{
		vertex_t *v = sub->firstline[j].v1;
		if (v->x < reg.box[BOXLEFT]) reg.box[BOXLEFT] = v->x;
		if (v->x > reg.box[BOXRIGHT]) reg.box[BOXRIGHT] = v->x;
		if (v->y < reg.box[BOXBOTTOM]) reg.box[BOXBOTTOM] = v->y;
		if (v->y > reg.box[BOXTOP]) reg.box[BOXTOP] = v->y;
	}
	sector_t *secs[3] = { sub->sector, sub->render_sector, sub->sector != NULL ? sub->sector->heightsec : NULL };
	for (int i = 0; i < 3; i++)
	{
		sector_t *sec = secs[i];
		if (sec == NULL) continue;
		const int s = int(sec - rsectors);
		if (Occ.seclo[s] < reg.zmin) reg.zmin = Occ.seclo[s];
		if (Occ.sechi[s] > reg.zmax) reg.zmax = Occ.sechi[s];
		if (sec->GetTexture(sector_t::ceiling) == skyflatnum) reg.skyup = true;
		if (sec->GetTexture(sector_t::floor) == skyflatnum) reg.skydown = true;
		if (sec->e->XFloor.ffloors.Size() > 0 || sec->portals[sector_t::floor] != NULL || sec->portals[sector_t::ceiling] != NULL)
		{
			reg.nevercull = true;
		}
	}
	if (sub->polys != NULL || (sub->hacked & 1) || sub->sector == NULL || sub->numlines < 3) reg.nevercull = true;
}

static void Occ_AddChild(int r, void *child)
{
	if ((size_t)child & 1)
	{
		Occ_AddSubsector(r, (subsector_t *)((BYTE *)child - 1));
	}
	else
	{
		node_t *node = (node_t *)child;
		Occ_AddChild(r, node->children[0]);
		Occ_AddChild(r, node->children[1]);
	}
}

// Finds how high the lower box must be. False if there can't be one.
static bool Occ_LowTop(void *child, float &low)
{
	if (!((size_t)child & 1))
	{
		node_t *node = (node_t *)child;
		return Occ_LowTop(node->children[0], low) && Occ_LowTop(node->children[1], low);
	}
	subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
	if (sub->sector == NULL || sub->sector->heightsec != NULL || sub->render_sector->heightsec != NULL) return false;
	low = MAX(low, Occ.seclow[sub->sector - rsectors]);
	low = MAX(low, Occ.seclow[sub->render_sector - rsectors]);
	for (DWORD i = 0; i < sub->numlines; i++)
	{
		// lower textures
		const sector_t *back = sub->firstline[i].backsector;
		if (back == NULL) continue;
		if (back->heightsec != NULL) return false;
		low = MAX(low, Occ.seclow[back - rsectors]);
	}
	return true;
}

static void Occ_AddLowRegion(int r, void *child)
{
	Occ.regions[r].low = -1;
	float low = -1e30f;
	if (Occ.regions[r].nevercull || !Occ_LowTop(child, low)) return;
	if (low > Occ.regions[r].zmax - 128) return;	// no sky, or not worth it
	FOccRegion reg = Occ.regions[r];
	reg.zmax = MAX(low, reg.zmin);
	reg.islow = true;
	const int l = Occ.regions.Push(reg);
	Occ.regions[r].low = l;
}

static int Occ_NewRegion(void *child)
{
	FOccRegion reg;
	memset(&reg, 0, sizeof(reg));
	reg.box[BOXTOP] = reg.box[BOXRIGHT] = FIXED_MIN;
	reg.box[BOXBOTTOM] = reg.box[BOXLEFT] = FIXED_MAX;
	reg.zmin = 1e30f;
	reg.zmax = -1e30f;
	reg.resultframe = reg.queryframe = -0x3fffffff;
	const int r = Occ.regions.Push(reg);
	Occ_AddChild(r, child);
	if (Occ.regions[r].zmin > Occ.regions[r].zmax) Occ.regions[r].nevercull = true;
	Occ_AddLowRegion(r, child);
	return r;
}

// Called for children of nodes that are too large to be a region
static void Occ_MakeRegions(void *child, const TArray<int> &counts)
{
	if ((size_t)child & 1)
	{
		subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
		Occ.subregion[sub - rsubsectors] = Occ_NewRegion(child);
		return;
	}
	node_t *node = (node_t *)child;
	if (counts[node - rnodes] <= OCC_REGION_SIZE)
	{
		Occ.noderegion[node - rnodes] = Occ_NewRegion(child);
		return;
	}
	Occ_MakeRegions(node->children[0], counts);
	Occ_MakeRegions(node->children[1], counts);
}

static void Occ_CopyPlanes(int i)
{
	sector_t *sec = &rsectors[i];
	FOccPlanes &c = Occ.planes[i];
	c.f[0] = sec->floorplane.a; c.f[1] = sec->floorplane.b; c.f[2] = sec->floorplane.c; c.f[3] = sec->floorplane.d;
	c.sky = sec->GetTexture(sector_t::ceiling) == skyflatnum;
	c.floorsky = sec->GetTexture(sector_t::floor) == skyflatnum;
	c.texz[0] = sec->GetPlaneTexZ(sector_t::floor);
	c.texz[1] = sec->GetPlaneTexZ(sector_t::ceiling);
	c.colormap = sec->ColorMap;
	c.heightsec = sec->heightsec;
	c.c[0] = sec->ceilingplane.a; c.c[1] = sec->ceilingplane.b; c.c[2] = sec->ceilingplane.c; c.c[3] = sec->ceilingplane.d;
}

static void Occ_CheckLine(line_t *line);
static void Occ_UpdateLine(line_t *line);
static BYTE Occ_SegFlags(const seg_t *seg);

static void Occ_NewLevel()
{
	Occ.levelkey = rsectors;
	Occ.levelsize = numsectors + numsubsectors * 7 + numnodes * 13;
	Occ.regions.Clear();
	Occ.queue.Clear();
	Occ.noderegion.Resize(numnodes);
	Occ.subregion.Resize(numsubsectors);
	Occ.subinregion.Resize(numsubsectors);
	for (int i = 0; i < numnodes; i++) Occ.noderegion[i] = -1;
	for (int i = 0; i < numsubsectors; i++) Occ.subregion[i] = Occ.subinregion[i] = -1;
	for (int i = 0; i < OCC_POOLS; i++) Occ.pools[i].issued.Clear();
	Occ.planes.Resize(numsectors);
	Occ.isheightsec.Resize(numsectors);
	for (int i = 0; i < numsectors; i++)
	{
		Occ_CopyPlanes(i);
		Occ.planes[i].moves = false;
		Occ.isheightsec[i] = false;
	}
	for (int i = 0; i < numsectors; i++)
	{
		if (rsectors[i].heightsec != NULL) Occ.isheightsec[rsectors[i].heightsec - rsectors] = true;
	}
	Occ.keep.Resize(numsubsectors);
	for (int i = 0; i < numsubsectors; i++) Occ.keep[i] = 0;
	Occ.nextline = 0;
	Occ.segs.Clear();
	Occ.subs.Resize(numsubsectors);
	memset(&Occ.subs[0], 0, numsubsectors * sizeof(FOccSub));
	Occ.segindex.Resize(numsegs);
	for (int i = 0; i < numsegs; i++) Occ.segindex[i] = -1;
	Occ.sidesread = R_NumChangedSides();
	Occ.automapresets = r_NumAutomapResets;
	Occ.serial++;
	Occ.moving = true;
	if (numnodes == 0 || numsubsectors < OCC_MIN_SUBSECTORS) return;
	TArray<int> counts;
	counts.Resize(numnodes);
	Occ_CountSubsectors(&rnodes[numnodes - 1], counts);
	Occ.seclo.Resize(numsectors);
	Occ.sechi.Resize(numsectors);
	Occ.seclow.Resize(numsectors);
	for (int i = 0; i < numsectors; i++)
	{
		Occ.seclo[i] = 1e30f;
		Occ.sechi[i] = -1e30f;
		Occ_SectorRange(&rsectors[i], Occ.seclo[i], Occ.sechi[i]);
		Occ.seclow[i] = Occ_SectorLowTop(&rsectors[i]);
	}
	Occ_MakeRegions(&rnodes[numnodes - 1], counts);
	for (int i = 0; i < numlines; i++)
	{
		Occ_CheckLine(&rlines[i]);
		Occ_UpdateLine(&rlines[i]);
	}
	for (unsigned i = 0; i < Occ.segs.Size(); i++) Occ.segs[i].flags = Occ_SegFlags(&rsegs[Occ.segs[i].seg]);
	Occ.seclo.Clear();
	Occ.sechi.Clear();
	Occ.seclow.Clear();
}

//==========================================================================
//
// Regions grow when their sectors move. They never shrink until the next
// level, which only makes them be seen a bit more often. Sectors only move
// in game tics, so they are only looked at once per tic. What's seen between
// tics is interpolated, up to one tic ahead of what was seen at the last
// look, so the regions grow a bit more than needed.
//
//==========================================================================

static void Occ_GrowRegions(sector_t *sec, float lo, float hi)
{
	for (int j = 0; j < sec->subsectorcount; j++)
	{
		const int r = Occ.subinregion[sec->subsectors[j] - rsubsectors];
		if (r < 0) continue;
		FOccRegion &reg = Occ.regions[r];
		if (Occ.planes[sec - rsectors].sky) reg.skyup = true;
		if (Occ.planes[sec - rsectors].floorsky) reg.skydown = true;
		if (lo < reg.zmin || hi > reg.zmax)
		{
			reg.zmin = MIN(reg.zmin, lo);
			reg.zmax = MAX(reg.zmax, hi);
			reg.hidden = false;		// the old box was too small
		}
		if (reg.low >= 0 && lo < Occ.regions[reg.low].zmin)
		{
			Occ.regions[reg.low].zmin = lo;
			Occ.regions[reg.low].hidden = false;
		}
	}
}

// The same for the lower boxes. Lower textures at the edges of the sector belong to the sectors
// around it.
static void Occ_GrowLowRegions(sector_t *sec, float hi)
{
	for (int i = -1; i < sec->linecount; i++)
	{
		sector_t *s = sec;
		if (i >= 0) s = sec->lines[i]->frontsector == sec ? sec->lines[i]->backsector : sec->lines[i]->frontsector;
		if (s == NULL || (i >= 0 && s == sec)) continue;
		for (int j = 0; j < s->subsectorcount; j++)
		{
			const int r = Occ.subinregion[s->subsectors[j] - rsubsectors];
			if (r < 0 || Occ.regions[r].low < 0) continue;
			FOccRegion &reg = Occ.regions[Occ.regions[r].low];
			if (hi > reg.zmax)
			{
				reg.zmax = hi;
				reg.hidden = false;
			}
		}
	}
}

static void Occ_Keep(const subsector_t *sub)
{
	if (sub == NULL) return;
	const int s = int(sub - rsubsectors);
	Occ.keep[s] = 1;
	if (Occ.subinregion[s] >= 0) Occ.regions[Occ.subinregion[s]].keep = true;
}

// Finds lines whose missing textures the renderer fills with the floor or ceiling around them
// (FDrawInfo::HandleMissingTextures). That can be seen when the line itself isn't in the view, so
// everything at both sides of such lines must be made.
static void Occ_CheckLine(line_t *line)
{
	if (line->frontsector == NULL || line->backsector == NULL || line->frontsector == line->backsector) return;
	bool missing = false;
	for (int i = 0; i < 2 && !missing; i++)
	{
		const side_t *side = line->sidedef[i];
		if (side == NULL) continue;
		// as seen from this side
		const sector_t *front = i == 0 ? line->frontsector : line->backsector, *back = i == 0 ? line->backsector : line->frontsector;
		const bool deepwater = front->heightsec != NULL || back->heightsec != NULL;
		for (int k = 0; k < 2; k++)
		{
			const int plane = k == 0 ? sector_t::floor : sector_t::ceiling;
			const FTexture *tex = TexMan(side->GetTexture(k == 0 ? side_t::bottom : side_t::top));
			if (tex != NULL && tex->UseType != FTexture::TEX_Null) continue;
			if (back->GetTexture(plane) == skyflatnum && (k == 0 || front->GetTexture(plane) == skyflatnum)) continue;
			if (deepwater) missing = true;
			else if (k == 0) missing |= back->floorplane.ZatPoint(line->v1) > front->floorplane.ZatPoint(line->v1) ||
				back->floorplane.ZatPoint(line->v2) > front->floorplane.ZatPoint(line->v2);
			else missing |= back->ceilingplane.ZatPoint(line->v1) < front->ceilingplane.ZatPoint(line->v1) ||
				back->ceilingplane.ZatPoint(line->v2) < front->ceilingplane.ZatPoint(line->v2);
		}
	}
	if (!missing) return;
	for (int i = 0; i < 2; i++)
	{
		const side_t *side = line->sidedef[i];
		if (side == NULL) continue;
		for (int k = 0; k < side->numsegs; k++)
		{
			const seg_t *seg = side->segs[k];
			Occ_Keep(seg->Subsector);
			if (seg->PartnerSeg != NULL) Occ_Keep(seg->PartnerSeg->Subsector);
		}
	}
}

static bool Occ_HasNoTexture(const side_t *side, int which)
{
	const FTextureID id = side->GetTexture(which);
	if (!id.isValid()) return true;
	const FTexture *tex = TexMan(id);
	return tex == NULL || tex->UseType == FTexture::TEX_Null;
}

// Finds out what's certain about a seg. This only uses things whose changes are noticed: the planes
// and sky of the sectors (Occ_UpdatePlanes) and the textures of the sides (Occ_ReadChangedSides).
static BYTE Occ_SegFlags(const seg_t *seg)
{
	if (seg->sidedef == NULL || seg->linedef == NULL) return OSF_MINISEG;
	const line_t *line = seg->linedef;
	const sector_t *front = seg->frontsector, *back = seg->backsector;
	const int all = OSF_MAYCLIP | OSF_MAYBEHIGH;
	if (seg->sidedef->Flags & WALLF_POLYOBJ) return all;
	if (Occ.planes[front->sectornum].moves || front->heightsec != NULL) return back == NULL ? OSF_ONESIDED | OSF_MAYBEHIGH : all;
	const bool frontsky = front->GetTexture(sector_t::ceiling) == skyflatnum;
	bool high = line->special == Line_Horizon || front->GetTexture(sector_t::floor) == skyflatnum || (front->ColorMap->Fade.d & 0xffffff) != 0;
	if (back == NULL) return OSF_ONESIDED | (high || frontsky ? OSF_MAYBEHIGH : 0);
	if (Occ.planes[back->sectornum].moves || back->heightsec != NULL) return all;
	if (!Occ_HasNoTexture(seg->sidedef, side_t::mid)) high = true;
	if (!(line->flags & (ML_TWOSIDED|ML_3DMIDTEX)) && frontsky) high = true;

	bool clip = false;
	for (int i = 0; i < 2; i++)
	{
		const vertex_t *v = i == 0 ? line->v1 : line->v2;
		const fixed_t ff = front->floorplane.ZatPoint(v), fc = front->ceilingplane.ZatPoint(v);
		const fixed_t bf = back->floorplane.ZatPoint(v), bc = back->ceilingplane.ZatPoint(v);
		// with something to spare, because gl_CheckClip doesn't calculate it exactly like this
		if (bc <= ff + FRACUNIT || fc <= bf + FRACUNIT || bc <= bf + FRACUNIT) clip = true;
	}
	if (frontsky && (clip || back->GetTexture(sector_t::ceiling) != skyflatnum ||
		back->GetPlaneTexZ(sector_t::floor) == front->GetPlaneTexZ(sector_t::floor) + FRACUNIT)) high = true;
	return (front->sectornum == back->sectornum ? OSF_SELF : clip ? OSF_MAYCLIP : 0) | (high ? OSF_MAYBEHIGH : 0);
}

static void Occ_UpdateLine(line_t *line)
{
	for (int i = 0; i < 2; i++)
	{
		const side_t *side = line->sidedef[i];
		if (side == NULL) continue;
		for (int k = 0; k < side->numsegs; k++)
		{
			const int q = Occ.segindex[side->segs[k] - rsegs];
			if (q < 0) continue;
			Occ.segs[q].flags = Occ_SegFlags(side->segs[k]);
			Occ.segs[q].mapped = !!(line->flags & ML_MAPPED);
		}
	}
}

// All that changes flags of lines and subsectors for the automap goes through these. Never called
// while several threads walk.
static void MarkMapped(line_t *line)
{
	R_MarkLineMapped(line);
	if (Occ.levelkey != (void *)rsectors || Occ.segs.Size() == 0) return;
	for (int i = 0; i < 2; i++)
	{
		const side_t *side = line->sidedef[i];
		if (side == NULL) continue;
		for (int k = 0; k < side->numsegs; k++)
		{
			const int q = Occ.segindex[side->segs[k] - rsegs];
			if (q >= 0) Occ.segs[q].mapped = 1;
		}
	}
}

static void MarkDrawn(subsector_t *sub)
{
	R_MarkSubsectorDrawn(sub);
	if (Occ.levelkey == (void *)rsectors && Occ.segs.Size() > 0) Occ.subs[sub - rsubsectors].drawn = 1;
}

static void Occ_ReadChanges()
{
	const unsigned n = R_NumChangedSides() - Occ.sidesread;
	if (n > 0)
	{
		Occ.serial++;
		if (n > MAX_CHANGED_SIDES)
		{
			for (int i = 0; i < numlines; i++) { Occ_CheckLine(&rlines[i]); Occ_UpdateLine(&rlines[i]); }
		}
		else for (; Occ.sidesread != R_NumChangedSides(); Occ.sidesread++)
		{
			line_t *line = R_ChangedSide(Occ.sidesread)->linedef;
			if (line != NULL) { Occ_CheckLine(line); Occ_UpdateLine(line); }
		}
		Occ.sidesread = R_NumChangedSides();
	}
	if (Occ.automapresets != r_NumAutomapResets)
	{
		Occ.automapresets = r_NumAutomapResets;
		for (int i = 0; i < numlines; i++) Occ_UpdateLine(&rlines[i]);
	}
}

// Not 0 if nothing that's part of the map moved or got another texture as long as the number is the same.
unsigned gl_StaticMapSerial()
{
	if (Occ.levelkey != (void *)rsectors || Occ.segs.Size() == 0 || Occ.scantic != R_WorldNumber() || Occ.moving ||
		Occ.sidesread != R_NumChangedSides()) return 0;
	return Occ.serial;
}

// Scripts can remove textures, so all lines are checked again every now and then.
static void Occ_CheckSomeLines()
{
	if (Occ.regions.Size() == 0 || numlines == 0) return;
	for (int n = numlines / 70 + 1; n > 0; n--)
	{
		if (Occ.nextline >= numlines) Occ.nextline = 0;
		Occ_CheckLine(&rlines[Occ.nextline]);
		Occ_UpdateLine(&rlines[Occ.nextline++]);
	}
}

static bool Occ_UpdatePlanes()
{
	Occ.planemove = 0;
	Occ.moving = false;
	bool changed = false;
	for (int i = 0; i < numsectors; i++)
	{
		sector_t *sec = &rsectors[i];
		FOccPlanes &c = Occ.planes[i];
		// While a sector moves, its planes can be different in each frame.
		bool moves = sec->floordata != NULL || sec->ceilingdata != NULL || sec->interpolations[0] != NULL || sec->interpolations[1] != NULL;
		if (moves) Occ.moving = true;
		bool update = moves && !c.moves;
		if (c.colormap != sec->ColorMap || c.heightsec != sec->heightsec)
		{
			c.colormap = sec->ColorMap;
			c.heightsec = sec->heightsec;
			update = true;
			Occ.serial++;
		}
		if (update)
		{
			c.moves |= moves;
			for (int k = 0; k < sec->linecount; k++) Occ_UpdateLine(sec->lines[k]);
		}
		if (c.f[0] == sec->floorplane.a && c.f[1] == sec->floorplane.b && c.f[2] == sec->floorplane.c && c.f[3] == sec->floorplane.d &&
			c.sky == (sec->GetTexture(sector_t::ceiling) == skyflatnum) && c.floorsky == (sec->GetTexture(sector_t::floor) == skyflatnum) &&
			c.texz[0] == sec->GetPlaneTexZ(sector_t::floor) && c.texz[1] == sec->GetPlaneTexZ(sector_t::ceiling) &&
			c.c[0] == sec->ceilingplane.a && c.c[1] == sec->ceilingplane.b && c.c[2] == sec->ceilingplane.c && c.c[3] == sec->ceilingplane.d)
		{
			continue;
		}
		if (c.f[2] != sec->floorplane.c || c.c[2] != sec->ceilingplane.c) Occ.planemove = 64;
		else
		{
			// d is the distance, not the height, so a bit more for slopes.
			const double f = fabs(double(c.f[3]) - sec->floorplane.d) / MAX<double>(abs(sec->floorplane.c), 1);
			const double h = fabs(double(c.c[3]) - sec->ceilingplane.d) / MAX<double>(abs(sec->ceilingplane.c), 1);
			Occ.planemove = MAX(Occ.planemove, (float)MAX(f, h));
		}
		Occ_CopyPlanes(i);
		changed = true;
		float lo = 1e30f, hi = -1e30f;
		Occ_SectorRange(sec, lo, hi);
		lo -= 64;
		hi += 64;
		Occ_GrowRegions(sec, lo, hi);
		Occ_GrowLowRegions(sec, Occ_SectorLowTop(sec) + 64);
		Occ.serial++;
		c.moves = true;
		for (int k = 0; k < sec->linecount; k++)
		{
			Occ_CheckLine(sec->lines[k]);
			Occ_UpdateLine(sec->lines[k]);
		}
		if (Occ.isheightsec[i])
		{
			// Its planes can be shown in the sectors that use it.
			for (int k = 0; k < numsectors; k++)
			{
				if (rsectors[k].heightsec == sec) Occ_GrowRegions(&rsectors[k], lo, hi);
			}
		}
	}
	return changed;
}

static unsigned long long Occ_PolyKey()
{
	unsigned long long key = 0;
	for (int i = 0; i < po_NumPolyobjs; i++)
	{
		const FPolyObj &po = polyobjs[i];
		key = (key ^ (unsigned)po.StartSpot.x) * 0x100000001b3ULL;
		key = (key ^ (unsigned)po.StartSpot.y) * 0x100000001b3ULL;
		key = (key ^ (unsigned)po.angle) * 0x100000001b3ULL;
	}
	return key;
}

//==========================================================================
//
// Reads the results that the card has
//
//==========================================================================

static bool Occ_PoolReady(FOccPool &pool)
{
	// The card works through them in order, so if the last one is done, all are.
	return gl_State.QueryReady(pool.queries[pool.issued.Size() - 1]);
}

static void Occ_ApplyPool(FOccPool &pool, bool wait)
{
	const unsigned int n = pool.issued.Size();
	if (n == 0) return;
	if (!wait && !Occ_PoolReady(pool)) return;
	for (unsigned int i = 0; i < n; i++)
	{
		const FOccQuery &q = pool.issued[i];
		const unsigned int samples = gl_State.GetQuery(pool.queries[i]);
		if (q.region >= (int)Occ.regions.Size()) continue;
		FOccRegion &reg = Occ.regions[q.region];
		if (pool.frame < reg.resultframe) continue;
		reg.resultframe = pool.frame;
		// If the near plane cut off the front of the box, only its back was tested.
		reg.hidden = samples == 0 && !q.nearclip;
		reg.cut = q.cut;
		if (q.cut) memcpy(reg.edges, pool.edges, sizeof(reg.edges));
		memcpy(reg.tested, q.tested, sizeof(reg.tested));
		reg.maxmove = q.maxmove;
		reg.maxmovez = q.maxmovez;
		reg.testx = q.x;
		reg.testy = q.y;
		reg.testz = q.z;
	}
	pool.issued.Clear();
}

static void Occ_ReadResults()
{
	// While the view moves, only the last frame's results are used. They
	// were sent to the card in the middle of that frame, so they are normally
	// done by now.
	// [Karto] Late results are not waited for: the wait took longer than what they saved.
	FOccPool &last = Occ.pools[(Occ.frame + OCC_POOLS - 1) % OCC_POOLS];
	if (last.issued.Size() > 0)
	{
		Occ.late = !Occ_PoolReady(last);
		Occ.readyframes += !Occ.late;
		Occ.resultframes++;
	}
	for (int k = 1; k <= OCC_POOLS; k++)
	{
		// oldest first. The pool of this frame is used again after this, so it must be read now.
		Occ_ApplyPool(Occ.pools[(Occ.frame + k) % OCC_POOLS], k == OCC_POOLS);
	}
}

//==========================================================================
//
// For each walk
//
//==========================================================================

//==========================================================================
//
// The left, right, bottom and top edges of the current view as planes in
// GL coordinates (x, height, y), with their normals pointing into the view.
//
//==========================================================================

static void Occ_GetViewMatrix(float *m)
{
	float mv[16], pr[16];
	gl_State.GetMatrix(GL_MODELVIEW, mv);
	gl_State.GetMatrix(GL_PROJECTION, pr);
	for (int c = 0; c < 4; c++)
	{
		for (int r = 0; r < 4; r++)
		{
			m[c * 4 + r] = pr[0 * 4 + r] * mv[c * 4 + 0] + pr[1 * 4 + r] * mv[c * 4 + 1] + pr[2 * 4 + r] * mv[c * 4 + 2] + pr[3 * 4 + r] * mv[c * 4 + 3];
		}
	}
}

static void Occ_GetEdges(const float *m, float edges[4][4])
{
	for (int i = 0; i < 4; i++)
	{
		const int row = i >> 1;
		const float sign = (i & 1) ? -1.f : 1.f;
		float len = 0;
		for (int k = 0; k < 4; k++)
		{
			edges[i][k] = m[k * 4 + 3] + sign * m[k * 4 + row];
			if (k < 3) len += edges[i][k] * edges[i][k];
		}
		len = len > 0 ? 1.f / sqrtf(len) : 0;
		for (int k = 0; k < 4; k++) edges[i][k] *= len;
	}
}

// True if no edge of the view that cut the tested box has moved further out over it.
static bool Occ_EdgesStillValid(const FOccRegion &reg)
{
	for (int i = 0; i < 4; i++)
	{
		if (!(reg.cut & (1 << i))) continue;
		const float *o = reg.edges[i], *n = Occ.edges[i];
		for (int k = 0; k < 8; k++)
		{
			const float x = reg.tested[(k & 1) ? 3 : 0], y = reg.tested[(k & 4) ? 4 : 1], z = reg.tested[(k & 2) ? 5 : 2];
			const float dn = n[0] * x + n[1] * y + n[2] * z + n[3];
			const float dold = o[0] * x + o[1] * y + o[2] * z + o[3];
			if (dn > dold + 0.01f) return false;
		}
	}
	return true;
}

// True if the viewer went through a wall, a closed door or a middle texture
// (with noclip, or a camera that moves like that) on its way from the last
// position.
static bool Occ_ThroughWall(sector_t *sec, double x0, double y0, double x1, double y1)
{
	for (int i = 0; i < sec->linecount; i++)
	{
		line_t *l = sec->lines[i];
		const double ax = FIXED2DBL(l->v1->x), ay = FIXED2DBL(l->v1->y);
		const double bx = FIXED2DBL(l->v2->x), by = FIXED2DBL(l->v2->y);
		// Do the two segments cross?
		const double d1 = (bx - ax) * (y0 - ay) - (by - ay) * (x0 - ax);
		const double d2 = (bx - ax) * (y1 - ay) - (by - ay) * (x1 - ax);
		if ((d1 > 0) == (d2 > 0)) continue;
		const double d3 = (x1 - x0) * (ay - y0) - (y1 - y0) * (ax - x0);
		const double d4 = (x1 - x0) * (by - y0) - (y1 - y0) * (bx - x0);
		if ((d3 > 0) == (d4 > 0)) continue;
		if (l->backsector == NULL) return true;
		// A middle texture hides what's behind it, too.
		for (int side = 0; side < 2; side++)
		{
			if (l->sidedef[side] != NULL && l->sidedef[side]->GetTexture(side_t::mid).isValid()) return true;
		}
		sector_t *f = l->frontsector, *b = l->backsector;
		const fixed_t top = MIN(MIN(f->ceilingplane.ZatPoint(l->v1), b->ceilingplane.ZatPoint(l->v1)), MIN(f->ceilingplane.ZatPoint(l->v2), b->ceilingplane.ZatPoint(l->v2)));
		const fixed_t bottom = MAX(MAX(f->floorplane.ZatPoint(l->v1), b->floorplane.ZatPoint(l->v1)), MAX(f->floorplane.ZatPoint(l->v2), b->floorplane.ZatPoint(l->v2)));
		// Closed, or the opening isn't where the viewer is.
		if (viewz >= top || viewz <= bottom) return true;
	}
	return false;
}

static void Occ_BeginWalk()
{
	Occ.active = false;
	if (!gl_occlusion || !gl_OcclusionMainView || walkportal != NULL || GLPortal::GetRecursion() != 0 || !(gl.flags & RFL_OCCLUSION_QUERY)) return;
	if (Occ.levelkey != (void *)rsectors || Occ.levelsize != numsectors + numsubsectors * 7 + numnodes * 13) Occ_NewLevel();
	if (Occ.regions.Size() == 0) return;
	Occ.skipped = Occ.part = Occ.out = 0;
	if (occ_forget)
	{
		occ_forget = false;
		for (unsigned int i = 0; i < Occ.regions.Size(); i++) Occ.regions[i].hidden = false;
	}

	// A second walk in the same frame (the other eye in stereo 3D) uses the same results.
	Occ.checkview = !Occ.walked;
	if (!Occ.walked)
	{
		Occ.frame++;
		Occ_ReadResults();
		if (Occ.scantic != R_WorldNumber())
		{
			Occ.scantic = R_WorldNumber();
			Occ.planesmoved = Occ_UpdatePlanes();
			Occ_CheckSomeLines();
		}
		Occ_ReadChanges();
		const bool moved = Occ.planesmoved;
		const unsigned long long polykey = Occ_PolyKey();
		const float angle = (float)(viewangle * (360.0 / 4294967296.0));
		const float pitch = GLRenderer->mAngles.Pitch.Degrees;
		Occ.changed = moved || polykey != Occ.polykey || viewx != Occ.x || viewy != Occ.y || viewz != Occ.z ||
			angle != Occ.angle || pitch != Occ.pitch || GLRenderer->mCurrentFoV != Occ.fov;
		Occ.angle = angle;
		Occ.pitch = pitch;
		Occ.fov = GLRenderer->mCurrentFoV;
		float m[16];
		Occ_GetViewMatrix(m);
		Occ_GetEdges(m, Occ.edges);

		// Through a wall: nothing that was hidden is known to be hidden now.
		sector_t *viewsector = R_PointInDrawnSubsector(viewx, viewy)->sector;
		// The same if the viewer is or was inside the floor or ceiling, or
		// jumped further than anything walks or falls in one frame (teleports).
		const bool insolid = viewz <= viewsector->floorplane.ZatPoint(viewx, viewy) || viewz >= viewsector->ceilingplane.ZatPoint(viewx, viewy);
		const double jx = FIXED2DBL(viewx - Occ.lastx), jy = FIXED2DBL(viewy - Occ.lasty), jz = FIXED2DBL(viewz - Occ.lastz);
		bool through = insolid || Occ.insolid || jx * jx + jy * jy > OCC_JUMP * OCC_JUMP || fabs(jz) > OCC_JUMP_Z;
		if (!through && Occ.viewsector != NULL && (viewx != Occ.lastx || viewy != Occ.lasty))
		{
			const double x0 = FIXED2DBL(Occ.lastx), y0 = FIXED2DBL(Occ.lasty), x1 = FIXED2DBL(viewx), y1 = FIXED2DBL(viewy);
			through = Occ_ThroughWall(Occ.viewsector, x0, y0, x1, y1) || (viewsector != Occ.viewsector && Occ_ThroughWall(viewsector, x0, y0, x1, y1));
		}
		Occ.insolid = insolid;
		const bool jumped = jx * jx + jy * jy > OCC_JUMP * OCC_JUMP || fabs(jz) > OCC_JUMP_Z;
		Occ.speed = jumped ? 0.f : MAX(float(sqrt(jx * jx + jy * jy)), Occ.speed * 0.93f);
		Occ.speedz = jumped ? 0.f : MAX(float(fabs(jz)), Occ.speedz * 0.93f);
		// A floor that moves in front of a box is like a viewer that goes up or down.
		Occ.speedz = MAX(Occ.speedz, Occ.planemove);
		if (through)
		{
			for (unsigned int i = 0; i < Occ.regions.Size(); i++) Occ.regions[i].hidden = false;
		}
		Occ.viewsector = viewsector;
		Occ.lastx = viewx;
		Occ.lasty = viewy;
		Occ.lastz = viewz;
		if (Occ.changed) Occ.lastchange = Occ.frame;
		Occ.polykey = polykey;
		Occ.x = viewx;
		Occ.y = viewy;
		Occ.z = viewz;
		Occ.queue.Clear();
	}
	Occ.active = true;
	Occ.walked = true;
}

// True if a region is completely outside of the current view. 'zmax' is the top of the part to look at.
static bool Occ_OutOfView(const FOccRegion &reg, float zmax, float grow)
{
	const float x[2] = { FIXED2FLOAT(reg.box[BOXLEFT]) - grow, FIXED2FLOAT(reg.box[BOXRIGHT]) + grow };
	const float y[2] = { FIXED2FLOAT(reg.box[BOXBOTTOM]) - grow, FIXED2FLOAT(reg.box[BOXTOP]) + grow };
	const float z[2] = { reg.skydown ? -OCC_SKY : reg.zmin - grow, zmax + grow };
	for (int i = 0; i < 4; i++)
	{
		// the corner that's furthest inside
		const float *e = Occ.edges[i];
		if (e[0] * x[e[0] > 0] + e[1] * z[e[1] > 0] + e[2] * y[e[2] > 0] + e[3] < -1.f) return true;
	}
	return false;
}

static inline bool Occ_ViewerInside(const FOccRegion &reg)
{
	const double grow = OCC_GROW * FRACUNIT;
	return viewx > reg.box[BOXLEFT] - grow && viewx < reg.box[BOXRIGHT] + grow &&
		viewy > reg.box[BOXBOTTOM] - grow && viewy < reg.box[BOXTOP] + grow;
}

// True if the region that starts with this child can be skipped. Several
// walkers can call this for the same region at the same time, so it only
// reads the region; the regions to test are collected per walker and merged
// afterwards (Occ_Collect).
static bool Occ_Skip(FWalker &w, int r)
{
	if (r < 0) return false;
	FOccRegion &reg = Occ.regions[r];
	if (reg.nevercull) return false;
	if (Occ_ViewerInside(reg))
	{
		if (w.parallel) w.occinside.Push(r);	// set afterwards
		else reg.hidden = false;
		return false;
	}
	// Only a result from the last frame counts, or one made since nothing
	// changed. With older ones, what came into view in the meantime would show
	// up late, for as many frames as the result is old.
	bool hidden = reg.hidden && (reg.resultframe == Occ.frame - 1 || reg.resultframe >= Occ.lastchange);
	if (hidden)
	{
		const double dx = FIXED2FLOAT(viewx) - reg.testx, dy = FIXED2FLOAT(viewy) - reg.testy, dz = FIXED2FLOAT(viewz) - reg.testz;
		if (dx*dx + dy*dy + dz*dz > OCC_MOVE * OCC_MOVE) hidden = false;
		else if (reg.islow && (dx*dx + dy*dy > reg.maxmove * reg.maxmove || fabs(dz) + Occ.planemove > reg.maxmovez)) hidden = false;
		else if (reg.cut && !Occ_EdgesStillValid(reg)) hidden = false;
	}
	// Hidden ones are tested in every frame where something changed, also when
	// their last result can't be used, so that it can be used again in the
	// next frame. The others now and then, a few in each frame.
	if ((reg.hidden && Occ.changed) || Occ.frame - reg.queryframe > 2 * OCC_RETEST || (Occ.frame + r) % OCC_RETEST == 0)
	{
		w.occqueue.Push(r);
	}
	return hidden;
}

// Takes the results of a walker. Each region is tested once, even if
// several walkers want it.
static void Occ_Collect(FWalker &w)
{
	if (!Occ.active) return;
	Occ.skipped += w.occskipped;
	Occ.part += w.occpart;
	Occ.out += w.occout;
	for (unsigned i = 0; i < w.occinside.Size(); i++) Occ.regions[w.occinside[i]].hidden = false;
	for (unsigned i = 0; i < w.occqueue.Size(); i++)
	{
		const int r = w.occqueue[i];
		if (Occ.regions[r].queryframe != Occ.frame)
		{
			Occ.regions[r].queryframe = Occ.frame;
			Occ.queue.Push(r);
		}
	}
}

static void AddLine(FWalker &w, seg_t *seg);
static bool Occ_SegIsHigh(const seg_t *seg, float low);
static void Occ_ClipSeg(FWalker &w, seg_t *seg, sector_t *sector, angle_t startAngle, angle_t endAngle);

// The lines of a subsector that can't be seen, or, with 'high', of which only what's above 'low' can be.
static void Occ_HiddenLines(FWalker &w, subsector_t *sub, const FOccSub &os, bool high, float low)
{
	const FOccSeg *q = &Occ.segs[os.start], *end = q + os.count;
	const BYTE highflag = high ? OSF_MAYBEHIGH : 0;
	bool drawn = !!os.drawn;
	fixed_t lastx = 0, lasty = 0;
	angle_t lastangle = 0;
	bool first = true;
	for (; q < end; q++)
	{
		// Most segs start where the last one ended.
		const angle_t endAngle = !first && q->x1 == lastx && q->y1 == lasty ? lastangle : R_PointToPseudoAngle(viewx, viewy, q->x1, q->y1);
		const angle_t startAngle = R_PointToPseudoAngle(viewx, viewy, q->x2, q->y2);
		first = false;
		lastx = q->x2;
		lasty = q->y2;
		lastangle = startAngle;
		if (startAngle - endAngle < ANGLE_180) continue;	// back side
		if (!w.clip->SafeCheckRange(startAngle, endAngle)) continue;
		if (!drawn)
		{
			drawn = true;
			WalkMarkDrawn(w, sub);
		}
		if (q->flags & OSF_MINISEG) continue;
		seg_t *seg = &rsegs[q->seg];
		if ((q->flags & highflag) && Occ_SegIsHigh(seg, low))
		{
			AddLine(w, seg);
			continue;
		}
		if (q->flags & OSF_ONESIDED) w.clip->SafeAddClipRange(startAngle, endAngle);
		else if ((q->flags & OSF_MAYCLIP) || ((q->flags & OSF_SELF) && !q->mapped))
		{
			Occ_ClipSeg(w, seg, sub->sector, startAngle, endAngle);
			continue;
		}
		else if (q->flags & OSF_SELF) continue;
		if (!q->mapped) WalkMarkMapped(w, seg->linedef);
	}
}

// A skipped region still hides what's behind it from the clipper, like it
// would have if it had been walked. Otherwise the walk would go on to all
// that's behind it in the frame where it's first skipped. Only one-sided
// walls are used for this: it's much cheaper than the whole walk. Its lines
// are still marked on the automap like the walk marks them.
static void Occ_ClipOnly(FWalker &w, void *child);

// What AddLine does with a seg that can be seen, but without making the wall: one-sided lines and
// closed doors hide what's behind them, and the line is marked on the automap.
static void Occ_ClipSeg(FWalker &w, seg_t *seg, sector_t *sector, angle_t startAngle, angle_t endAngle)
{
	sector_t fs;
	sector_t *front = gl_FakeFlat(sector, &fs, false);
	if (seg->backsector == NULL)
	{
		w.clip->SafeAddClipRange(startAngle, endAngle);
	}
	else if (seg->sidedef->Flags & WALLF_POLYOBJ)
	{
	}
	else if (front->sectornum == seg->backsector->sectornum)
	{
		FTexture *tex = TexMan(seg->sidedef->GetTexture(side_t::mid));
		if (!tex || tex->UseType == FTexture::TEX_Null) return;	// not marked
	}
	else
	{
		if (!w.parallel) gl_CheckViewArea(seg->v1, seg->v2, seg->frontsector, seg->backsector);
		else if (w.areashadow) WalkShadowViewArea(w, seg);

		sector_t bs;
		if (gl_CheckClip(seg->sidedef, front, gl_FakeFlat(seg->backsector, &bs, true)))
		{
			w.clip->SafeAddClipRange(startAngle, endAngle);
		}
	}
	if (!(seg->linedef->flags & ML_MAPPED)) WalkMarkMapped(w, seg->linedef);
}

static void Occ_ClipOnly(FWalker &w, void *child)
{
	while (!((size_t)child & 1))
	{
		node_t *bsp = (node_t *)child;
		w.work++;
		w.binpending++;
		int side = R_PointOnSide(viewx, viewy, bsp);
		if (w.clip->CheckBox(bsp->bbox[side])) Occ_ClipOnly(w, bsp->children[side]);
		side ^= 1;
		if (!w.clip->CheckBox(bsp->bbox[side])) return;
		child = bsp->children[side];
	}
	subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
	const FOccSub &os = Occ.subs[sub - rsubsectors];
	w.work += os.count;
	if (w.parallel) WalkBin(w, sub);
	Occ_HiddenLines(w, sub, os, false, 0);
}

// True if this seg can show something above 'low', the top of its region's lower box. That box is
// above all planes that can be seen here except the sky.
static bool Occ_SegIsHigh(const seg_t *seg, float low)
{
	const line_t *line = seg->linedef;
	sector_t *front = seg->frontsector, *back = seg->backsector;
	const bool frontsky = front->GetTexture(sector_t::ceiling) == skyflatnum;
	if (line->special == Line_Horizon) return true;
	if (front->GetTexture(sector_t::floor) == skyflatnum) return true;
	if (back == NULL || !(line->flags & (ML_TWOSIDED|ML_3DMIDTEX))) return frontsky;
	if (frontsky)
	{
		// See GLWall::SkyTop. Between two sectors with sky there's only something if the back sector is closed.
		if (back->GetTexture(sector_t::ceiling) != skyflatnum) return true;
		if (back->ceilingplane.ZatPoint(line->v1) <= back->floorplane.ZatPoint(line->v1) ||
			back->ceilingplane.ZatPoint(line->v2) <= back->floorplane.ZatPoint(line->v2)) return true;
		if (back->GetPlaneTexZ(sector_t::floor) == front->GetPlaneTexZ(sector_t::floor) + FRACUNIT) return true;
	}
	if (gl_CheckFog(front, back)) return true;

	const side_t *side = seg->sidedef;
	const FTextureID mid = side->GetTexture(side_t::mid);
	if (!mid.isValid()) return false;
	FTexture *tex = TexMan(mid);
	if (tex == NULL || tex->UseType == FTexture::TEX_Null) return false;
	if (!(line->flags & ML_DONTPEGBOTTOM) || (line->flags & ML_WRAP_MIDTEX) || (side->Flags & WALLF_WRAP_MIDTEX)) return true;
	// It stands on the higher floor. The offset can be in pixels or in units.
	const double scale = fabs(FIXED2DBL(side->GetTextureYScale(side_t::mid)));
	if (scale < 0.01) return true;
	const double offset = fabs(FIXED2DBL(side->GetTextureYOffset(side_t::mid)));
	const double bottom = FIXED2DBL(MAX(front->GetPlaneTexZ(sector_t::floor), back->GetPlaneTexZ(sector_t::floor)));
	return bottom + (tex->GetScaledHeight() + offset) / scale + offset / MAX(scale * FIXED2DBL(tex->yScale), 0.001) + offset + 2 > low;
}

static void DoSubsector(FWalker &w, subsector_t *sub);
static void MakeParticles(FWalker &w, subsector_t *sub, sector_t *sector, sector_t *fakesector, area_t fakearea);
static void MakeThings(FWalker &w, subsector_t *sub, sector_t *sector, sector_t *fakesector, area_t fakearea);

// Walks a region of which only the lower box is hidden. Like DoSubsector for all of its subsectors,
// but without what's inside of that box: flats and most walls. The sectors have no 3D floors,
// portals, polyobjects or deep water.
//
// With 'out' the whole region is outside of the view, and only actors and particles are made: they
// can be larger than their region. The lines still clip and are marked on the automap.
static void Occ_WalkLow(FWalker &w, void *child, float low, bool out)
{
	while (!((size_t)child & 1))
	{
		node_t *bsp = (node_t *)child;
		w.work++;
		w.binpending++;
		int side = R_PointOnSide(viewx, viewy, bsp);
		if (w.clip->CheckBox(bsp->bbox[side])) Occ_WalkLow(w, bsp->children[side], low, out);
		side ^= 1;
		if (!w.clip->CheckBox(bsp->bbox[side])) return;
		child = bsp->children[side];
	}
	subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
	const int subnum = int(sub - rsubsectors);
	const FOccSub &os = Occ.subs[subnum];
	if (!(currentmapsection[os.mapsection>>3] & (1 << (os.mapsection & 7)))) return;
	if ((gl_drawinfo->ss_renderflags[subnum] & SSRF_SEEN) || Occ.keep[subnum] || os.sector < 0)
	{
		DoSubsector(w, sub);
		return;
	}
	w.work += os.count;
	if (w.parallel) WalkBin(w, sub);

	// Regions outside of the view can have deep water. The lines can change in_area, but not for this subsector.
	const area_t area = in_area;
	unsigned &thingsdone = w.parallel ? w.sectorseen[os.sector] : WalkSectorThings[os.sector];
	const bool things = thingsdone != (w.parallel ? w.walkno : walknumber);
	const bool particles = ParticlesInSubsec[subnum] != NO_PARTICLE;
	if (particles)
	{
		sector_t fake;
		MakeParticles(w, sub, sub->sector, gl_FakeFlat(sub->sector, &fake, false), area);
	}

	if (!out)
	{
		w.sector = w.realsector = &rsectors[os.sector];
		w.sub = sub;
		w.area = area;
	}
	Occ_HiddenLines(w, sub, os, !out, low);

	if (things)
	{
		sector_t *sector = sub->sector, fake;
		if (!w.parallel) thingsdone = walknumber;
		// with the area that this subsector was entered with
		const area_t newarea = in_area;
		in_area = area;
		sector_t *fakesector = gl_FakeFlat(sector, &fake, false);
		in_area = newarea;
		MakeThings(w, sub, sector, fakesector, area);
	}
}

static inline bool Occ_SkipChild(FWalker &w, void *child)
{
	if (!Occ.active) return false;
	const int r = ((size_t)child & 1) ? Occ.subregion[(subsector_t *)((BYTE *)child - 1) - rsubsectors] : Occ.noderegion[(node_t *)child - rnodes];
	if (r < 0) return false;
	const int low = Occ.regions[r].low;
	const FOccRegion &reg = Occ.regions[r];
	bool lowout = false;
	if (Occ.checkview && !reg.nevercull)
	{
		const float grow = (float)OCC_VIEW_GROW;
		if (Occ_OutOfView(reg, reg.skyup ? OCC_SKY : reg.zmax, grow))
		{
			w.occout++;
			// The sky is drawn behind everything if there's any wall with it, and could be seen through
			// holes in the map. So the first ones are made, wherever they are.
			if (reg.skyup && w.occsky < OCC_SKY_KEEP)
			{
				w.occsky++;
				if (low < 0) return false;
				Occ_WalkLow(w, child, Occ.regions[low].zmax, false);
			}
			else if (!reg.keep && Occ_OutOfView(reg, reg.zmax, (float)OCC_VIEW_GROW_THINGS)) Occ_ClipOnly(w, child);
			else Occ_WalkLow(w, child, 0, true);
			return true;
		}
		lowout = low >= 0 && Occ_OutOfView(reg, Occ.regions[low].zmax, grow);
	}
	if (low < 0)
	{
		if (!Occ_Skip(w, r)) return false;
		w.occskipped++;
		Occ_ClipOnly(w, child);
		return true;
	}
	// The lower box is a part of the other one, so that must only be tested if the lower one is hidden.
	if (!lowout && !Occ_Skip(w, low)) return false;
	if (Occ_Skip(w, r))
	{
		w.occskipped++;
		Occ_ClipOnly(w, child);
	}
	else
	{
		w.occpart++;
		Occ_WalkLow(w, child, Occ.regions[low].zmax, false);
	}
	return true;
}

//==========================================================================
//
// Draws the boxes of the queued regions with their queries. Called after
// the main view's opaque geometry has been drawn.
//
//==========================================================================

void gl_OcclusionQueries()
{
	if (!Occ.walked) return;
	Occ.walked = false;
	if (Occ.queue.Size() == 0) return;

	FOccPool &pool = Occ.pools[Occ.frame % OCC_POOLS];
	Occ_ApplyPool(pool, true);	// normally empty already
	pool.frame = Occ.frame;
	if (pool.queries.Size() < Occ.queue.Size())
	{
		while (pool.queries.Size() < Occ.queue.Size()) pool.queries.Push(gl_State.GenQuery());
	}

	// The view, to find out which edges of it cut the boxes
	float m[16];
	Occ_GetViewMatrix(m);
	Occ_GetEdges(m, pool.edges);

	gl_Batch.Flush();
	const bool batch = gl_Batch.IsActive();
	if (batch) gl_Batch.End();

	gl_RenderState.EnableTexture(false);
	gl_RenderState.EnableFog(false);
	gl_RenderState.EnableAlphaTest(false);
	gl_RenderState.Apply();
	const int depthfunc = gl_State.mDepthFunc;
	const bool depthmask = gl_State.mDepthMask;
	const bool stencil = gl_State.IsEnabled(GL_STENCIL_TEST);
	const bool cull = gl_State.IsEnabled(GL_CULL_FACE);
	const bool depthtest = gl_State.IsEnabled(GL_DEPTH_TEST);
	if (stencil) gl_State.Disable(GL_STENCIL_TEST);
	if (cull) gl_State.Disable(GL_CULL_FACE);
	if (!depthtest) gl_State.Enable(GL_DEPTH_TEST);
	gl_State.ColorMask(false);
	gl_State.DepthMask(GL_FALSE);
	gl_State.DepthFunc(GL_LEQUAL);
	if (!gl.vulkan)
	{
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_COLOR_ARRAY);
		glEnableClientState(GL_VERTEX_ARRAY);
	}

	static const int faces[36] =
	{
		0,1,3, 0,3,2,  4,6,7, 4,7,5,	// bottom, top
		0,4,5, 0,5,1,  2,3,7, 2,7,6,	// sides
		0,2,6, 0,6,4,  1,5,7, 1,7,3,
	};
	TArray<float> &verts = Occ.boxes;
	verts.Resize(Occ.queue.Size() * 36 * 3);
	const float vx = FIXED2FLOAT(viewx), vy = FIXED2FLOAT(viewy), vz = FIXED2FLOAT(viewz);
	const double lowmove = MIN(1 + 2.5 * Occ.speed, OCC_LOW_MOVE), lowmovez = MIN(1 + 1.5 * Occ.speedz, OCC_LOW_MOVE_Z);
	// After a larger move the results of the lower boxes don't count.
	const float maxmove = lowmove < OCC_LOW_MOVE ? float(lowmove) : float(OCC_MOVE), maxmovez = lowmovez < OCC_LOW_MOVE_Z ? float(lowmovez) : float(OCC_MOVE);
	for (unsigned int i = 0; i < Occ.queue.Size(); i++)
	{
		const FOccRegion &reg = Occ.regions[Occ.queue[i]];
		// What's hidden behind something close to the viewer can be seen after
		// a small move, so the boxes grow with their distance: something must
		// hide a region and a border around it of about OCC_MARGIN radians.
		const float left = FIXED2FLOAT(reg.box[BOXLEFT]), right = FIXED2FLOAT(reg.box[BOXRIGHT]);
		const float bottom = FIXED2FLOAT(reg.box[BOXBOTTOM]), top = FIXED2FLOAT(reg.box[BOXTOP]);
		const float dx = MAX(MAX(left - vx, vx - right), 0.f), dy = MAX(MAX(bottom - vy, vy - top), 0.f), dz = MAX(MAX(reg.zmin - vz, vz - reg.zmax), 0.f);
		float grow = float(OCC_GROW + OCC_MARGIN * sqrtf(dx * dx + dy * dy + dz * dz));
		float growup = MAX<float>(grow, OCC_GROW_UP);
		if (reg.islow)
		{
			const double dist = sqrtf(dx * dx + dy * dy + dz * dz);
			const double up = lowmovez + lowmove * OCC_LOW_FORWARD;
			grow = float((OCC_GROW + OCC_MARGIN * dist) * lowmove / OCC_LOW_MOVE);
			growup = float(OCC_LOW_GROW_UP * up + OCC_LOW_MARGIN_UP * up * dist);
		}
		float c[8][3];
		unsigned char cut = 0;
		bool nearclip = false;
		for (int k = 0; k < 8; k++)
		{
			// GL order: x, height, y
			c[k][0] = (k & 1) ? right + grow : left - grow;
			c[k][2] = (k & 2) ? top + grow : bottom - grow;
			c[k][1] = (k & 4) ? reg.zmax + growup : reg.zmin - grow;
			const float cx = m[0] * c[k][0] + m[4] * c[k][1] + m[8] * c[k][2] + m[12];
			const float cy = m[1] * c[k][0] + m[5] * c[k][1] + m[9] * c[k][2] + m[13];
			const float cz = m[2] * c[k][0] + m[6] * c[k][1] + m[10] * c[k][2] + m[14];
			const float cw = m[3] * c[k][0] + m[7] * c[k][1] + m[11] * c[k][2] + m[15];
			if (!(cw > 0 && cz >= -cw)) nearclip = true;
			if (cx < -cw) cut |= 1;
			if (cx > cw) cut |= 2;
			if (cy < -cw) cut |= 4;
			if (cy > cw) cut |= 8;
		}
		float *v = &verts[i * 36 * 3];
		for (int k = 0; k < 36; k++)
		{
			v[k * 3 + 0] = c[faces[k]][0];
			v[k * 3 + 1] = c[faces[k]][1];
			v[k * 3 + 2] = c[faces[k]][2];
		}
		// What's seen from inside a floor or ceiling is not what's seen from the room.
		if (Occ.insolid) nearclip = true;
		FOccQuery q = { Occ.queue[i], cut, nearclip, vx, vy, vz, maxmove, maxmovez, { c[0][0], c[0][1], c[0][2], c[7][0], c[7][1], c[7][2] } };
		pool.issued.Push(q);
	}
	if (!gl.vulkan) glVertexPointer(3, GL_FLOAT, 0, &verts[0]);
	for (unsigned int i = 0; i < Occ.queue.Size(); i++)
	{
		gl_State.BeginQuery(pool.queries[i]);
		if (gl.vulkan)
		{
			const float *v = &verts[i * 36 * 3];
			gl_Batch.BeginPrimitive(GL_TRIANGLES);
			for (int k = 0; k < 36; k++, v += 3) gl_Batch.Vertex(v[0], v[1], v[2]);
			gl_Batch.EndPrimitive();
		}
		else glDrawArrays(GL_TRIANGLES, i * 36, 36);
		gl_State.EndQuery(pool.queries[i]);
	}
	Occ.tested = Occ.queue.Size();
	Occ.queue.Clear();
	gl_State.Flush();	// [Karto] so that the card starts on them now and not only at the end of the frame

	if (!gl.vulkan) glDisableClientState(GL_VERTEX_ARRAY);
	GLRenderer->mVBO->BindVBO();	// the rest of the renderer expects it
	gl_State.DepthFunc(depthfunc);
	gl_State.DepthMask(depthmask);
	gl_State.ColorMask(true);
	if (stencil) gl_State.Enable(GL_STENCIL_TEST);
	if (cull) gl_State.Enable(GL_CULL_FACE);
	if (!depthtest) gl_State.Disable(GL_DEPTH_TEST);
	// As RenderScene leaves them
	gl_RenderState.EnableTexture(true);
	gl_RenderState.EnableFog(true);
	gl_RenderState.EnableAlphaTest(true);
	if (batch) gl_Batch.Begin();
}

void gl_ResetOcclusion()
{
	Occ.levelkey = NULL;
	Occ.walked = Occ.active = false;
	Occ.changed = true;
	Occ.scantic = -1;
	Occ.viewsector = NULL;
}

// [Karto] These keep pointers into the map that's drawn, and that's another one now (see r_drawworld.cpp).
void gl_ForgetMap()
{
	gl_ResetOcclusion();
	gl_LevelCache.Forget();
	gl_SpriteCache.Forget();
}

// [Karto] The queries end with the renderer they were made with.
void gl_ForgetQueries()
{
	for (int i = 0; i < OCC_POOLS; i++)
	{
		Occ.pools[i].queries.Clear();
		Occ.pools[i].issued.Clear();
	}
	gl_ResetOcclusion();
	GLPortal::ForgetQuery();
}

// For the statistics: areas of the map that were outside of the view of the last walk, those that it skipped, those that were skipped
// in part, those that were tested, and if the card had the results in time.
void gl_OcclusionStats(int &out, int &skipped, int &part, int &tested, bool &late)
{
	out = Occ.active ? Occ.out : 0;
	skipped = Occ.active ? Occ.skipped : 0;
	part = Occ.active ? Occ.part : 0;
	tested = Occ.active ? Occ.tested : 0;
	late = Occ.active && Occ.late;
}

CCMD(gl_occlusion_info)
{
	unsigned int hidden = 0, never = 0;
	for (unsigned int i = 0; i < Occ.regions.Size(); i++)
	{
		if (Occ.regions[i].nevercull) never++;
		else if (Occ.regions[i].hidden && (Occ.regions[i].resultframe == Occ.frame - 1 || Occ.regions[i].resultframe >= Occ.lastchange)) hidden++;
	}
	Printf("Occlusion culling %s: %u regions (%u never skipped), %u hidden, last frame skipped %d and %d in part, and tested %d\n",
		gl_occlusion && (gl.flags & RFL_OCCLUSION_QUERY) ? "on" : "off", Occ.regions.Size(), never, hidden, Occ.skipped, Occ.part, Occ.tested);
	if (Occ.resultframes > 0)
	{
		Printf("The card had the last frame's results in time in %u of %u frames since the last check\n", Occ.readyframes, Occ.resultframes);
	}
	Occ.readyframes = Occ.resultframes = 0;
}

//==========================================================================
//
// RenderBSPNode
// Renders all subsectors below a given node,
//  traversing subtree recursively.
// Just call with BSP root.
//
//==========================================================================

static void RenderBSPNode (FWalker &w, void *node)
{
	if (numnodes == 0)
	{
		DoSubsector (w, rsubsectors);
		return;
	}
	while (!((size_t)node & 1))  // Keep going until found a subsector
	{
		node_t *bsp = (node_t *)node;
		w.work++;
		w.binpending++;

		// Decide which side the view point is on.
		int side = R_PointOnSide(viewx, viewy, bsp);

		// Recursively divide front space (toward the viewer).
		if (!Occ_SkipChild(w, bsp->children[side])) RenderBSPNode (w, bsp->children[side]);

		// Possibly divide back space (away from the viewer).
		side ^= 1;

		// It is not necessary to use the slower precise version here
		if (!w.clip->CheckBox(bsp->bbox[side]))
		{
			if (!(gl_drawinfo->no_renderflags[bsp-rnodes] & SSRF_SEEN))
				return;
		}

		node = bsp->children[side];
		if (Occ_SkipChild(w, node)) return;
	}
	DoSubsector (w, (subsector_t *)((BYTE *)node - 1));
}

//==========================================================================
//
// Split walks
//
// The walk must go from front to back with one clipper, because whether
// something is hidden depends on what was found in front of it. But a
// slice of the screen can be walked on its own: its clipper starts with
// everything outside the slice already hidden. So the main view of a big
// scene is split into slices, and each is walked by its own thread at the
// same time. The main thread walks the first slice.
//
// - Each walker hands its walls, flats and sprites to the setup thread in
//   its own stream. The setup thread runs the streams in the order of the
//   slices and makes everything that several slices found only once, for
//   the first slice that found it. So the draw lists are the same in every
//   frame.
// - What only one walker may do, it collects, and the main thread does it
//   when all are done: sector validcount, subsectors to draw, hacked
//   subsectors, automap marks, statistics, the occlusion queue. The vertex buffer of moved sectors and the BSPs of
//   polyobjects are updated before the walkers start.
// - The slices are made as wide as needed to give every walker about the
//   same work, from where the work was in the last frames. They are only
//   changed when the work gets unequal: a line at the border of two slices
//   can be found through different segs, and with borders that keep moving,
//   the cached walls on the graphics card would keep changing.
// - Only the main view of big enough scenes is split. Portals, mirrors,
//   camera textures and stereo 3D are walked as one.
// - With fewer than 4 cores it's not used: the main thread and the setup
//   thread take 2, and one is left for the driver and the system. Each
//   further core can take one more walker, up to 4 (gl_walkthreads can set
//   more, up to 8, but never more than the cores beside the setup thread).
// - Boom deep water (242) seen from outside such a sector: a walk decides on
//   the way what the viewer sees (gl_CheckViewArea), from the first line into
//   such a sector, and the walkers could decide differently. So they all use
//   what was decided in the last frame, and each notes what the line closest
//   to the viewer would decide, which is used in the next frame. If that's
//   different, it shows one frame late. The first frame after the viewer
//   came out of such a sector is walked as one.
//
//==========================================================================

CUSTOM_CVAR(Int, gl_walkthreads, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (self < 0) self = 0;
	else if (self > WALK_MAXWALKERS) self = WALK_MAXWALKERS;
}

enum
{
	WALK_AUTOMAX = 4,			// most walkers gl_walkthreads 0 uses
	WALK_SPLITWORK = 6000,		// a scene with this much work is split (nodes and segs)
	WALK_JOINWORK = 4000,		// and with less than this, it isn't anymore
	WALK_SPINMICROSECONDS = 300,
};

static int WalkCores()
{
	static int cores = -1;
	if (cores < 0) cores = (int)std::thread::hardware_concurrency();
	return cores;
}

// Walkers that a split scene would use: 1 means no split.
static int WalkThreadCount()
{
	const int cores = WalkCores();
	if (cores < 4) return 1;
	int n = gl_walkthreads == 0 ? MIN<int>(cores - 2, WALK_AUTOMAX) : (int)gl_walkthreads;
	n = MIN<int>(n, cores - 1);
	n = MIN<int>(n, WALK_MAXWALKERS);
	return MAX(n, 1);
}

static bool WalkHasDeepWater()
{
	static const void *levelkey;
	static int levelsize;
	static bool deepwater;
	if (levelkey != (void *)rsectors || levelsize != numsectors)
	{
		levelkey = rsectors;
		levelsize = numsectors;
		deepwater = false;
		for (int i = 0; i < numsectors; i++)
		{
			sector_t *hs = rsectors[i].heightsec;
			if (hs != NULL && !(hs->MoreFlags & SECF_IGNOREHEIGHTSEC)) deepwater = true;
		}
	}
	return deepwater;
}

//==========================================================================
//
// The threads of the walkers beside the main thread
//
//==========================================================================

static void WalkSlice(FWalker &w, void *root);

class FWalkPool
{
	char mPad0[64];
	std::atomic<unsigned> mScene;
	char mPad1[64];
	std::atomic<int> mDone;
	char mPad2[64];
	int mHelpers;				// walkers of this scene beside the main thread
	void *mRoot;
	area_t mArea;
	unsigned mMXCSR;
	int mThreads;				// threads made
	std::exception_ptr mErrors[WALK_MAXWALKERS];
	std::mutex mMutex;
	std::condition_variable mWake;
	int mSleeping;

	void HelperLoop(int index)
	{
		SetupThreadFPU(mMXCSR);
		unsigned lastscene = 0;
		for (;;)
		{
			if (mScene.load(std::memory_order_acquire) == lastscene)
			{
				auto start = std::chrono::steady_clock::now();
				int spins = 0;
				while (mScene.load(std::memory_order_acquire) == lastscene)
				{
					SetupPause();
					if (++spins == 256)
					{
						spins = 0;
						if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(WALK_SPINMICROSECONDS))
						{
							std::unique_lock<std::mutex> lock(mMutex);
							mSleeping++;
							while (mScene.load(std::memory_order_acquire) == lastscene) mWake.wait(lock);
							mSleeping--;
							start = std::chrono::steady_clock::now();
						}
					}
				}
			}
			lastscene = mScene.load(std::memory_order_acquire);
			if (index > mHelpers) continue;	// not needed in this scene

			FWalker &w = *Walkers[index];
			in_area = mArea;
			try
			{
				WalkSlice(w, mRoot);
			}
			catch (...)
			{
				mErrors[index] = std::current_exception();
			}
			// even after an error, so that the setup thread doesn't wait for it forever
			SetupThread->FinishStream(w.stream);
			mDone.fetch_add(1, std::memory_order_acq_rel);
		}
	}

public:
	FWalker *Walkers[WALK_MAXWALKERS];	// [0] walks on the main thread

	FWalkPool()
	{
		mScene.store(0);
		mDone.store(0);
		mHelpers = 0;
		mRoot = NULL;
		mArea = area_default;
		mMXCSR = SetupThread != NULL ? SetupThread->MXCSR() : 0;
		mThreads = 0;
		mSleeping = 0;
		for (int i = 0; i < WALK_MAXWALKERS; i++) Walkers[i] = new FWalker;
	}

	// Makes the threads for this many walkers. False if that fails.
	bool Prepare(int walkers)
	{
		while (mThreads < walkers - 1)
		{
			try
			{
				// Like the setup thread, these live until the program ends.
				std::thread *t = new std::thread(&FWalkPool::HelperLoop, this, mThreads + 1);
				t->detach();
				mThreads++;
			}
			catch (...)
			{
				return false;
			}
		}
		return true;
	}

	void Start(int walkers, void *root)
	{
		mHelpers = walkers - 1;
		mRoot = root;
		mArea = in_area;
		for (int i = 0; i < walkers; i++) mErrors[i] = nullptr;
		mDone.store(0, std::memory_order_relaxed);
		mScene.fetch_add(1, std::memory_order_acq_rel);
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSleeping) mWake.notify_all();
	}

	// Waits for the walkers beside the main thread. Returns the first error.
	std::exception_ptr Wait()
	{
		int spins = 0;
		while (mDone.load(std::memory_order_acquire) < mHelpers)
		{
			SetupPause();
			if (++spins > 4096) std::this_thread::yield();
		}
		for (int i = 1; i <= mHelpers; i++)
		{
			if (mErrors[i]) return mErrors[i];
		}
		return nullptr;
	}
};

static FWalkPool *WalkPool;
static int walklastwork;		// work of the last main view walk
static bool walklastsplit;		// it was split
static int walklastwalkers;
static float walkbalance[WALK_BINS];	// where the work was in the last frames
static bool walkbalancevalid;
static float walkfractions[WALK_MAXWALKERS + 1];
static int walkfractionsfor;	// walkers the slices are for, 0: make them again
static TArray<unsigned> walkhackedmarks;
static unsigned walkhackedstamp;
static int walkvbotic = -1;
static area_t walkarea;			// the deep water decision of the last frame
static bool walkareavalid;

// Walkers for this scene: 1 means walk it as one.
static int WalkersForScene()
{
	if (!gl_OcclusionMainView || walkportal != NULL || GLPortal::GetRecursion() != 0) return 1;
	static const void *levelkey;
	static int levelsize;
	if (levelkey != (void *)rsectors || levelsize != numsectors + numsubsectors * 7)
	{
		// what was learned in the last level is no use here
		levelkey = rsectors;
		levelsize = numsectors + numsubsectors * 7;
		walkareavalid = false;
		walkbalancevalid = false;
		walkfractionsfor = 0;
		walkvbotic = -1;
	}
	const int n = WalkThreadCount();
	if (n < 2 || !FSetupThread::Usable()) return 1;
	if (in_area == area_default && WalkHasDeepWater() && !walkareavalid) return 1;
	if (walklastwork < (walklastsplit ? WALK_JOINWORK : WALK_SPLITWORK)) return 1;
	if (WalkPool == NULL)
	{
		static bool failed = false;
		if (failed) return 1;
		try
		{
			WalkPool = new FWalkPool;
		}
		catch (...)
		{
			failed = true;
			return 1;
		}
	}
	if (!WalkPool->Prepare(n)) return 1;
	return n;
}

template<class T> static void WalkPrepareArray(TArray<T> &a, int size)
{
	if (a.Size() != (unsigned)size)
	{
		a.Resize(size);
		if (size > 0) memset(&a[0], 0, size * sizeof(T));
	}
}

// Clips everything outside the walker's slice, then walks.
static void WalkSlice(FWalker &w, void *root)
{
	w.clip->ClearRanges();
	if (w.frustum) w.clip->SafeAddClipRange(w.frustumhi, w.frustumlo);
	w.clip->SafeAddClipRange(w.sliceend, w.slicestart);
	RenderBSPNode(w, root);
}

// Slice borders, as fractions of the view, from where the work was.
static void WalkMakeSlices(int n)
{
	walkfractions[0] = 0;
	walkfractions[n] = 1;
	double total = 0;
	if (walkbalancevalid)
	{
		for (int b = 0; b < WALK_BINS; b++) total += walkbalance[b];
	}
	if (total <= 0)
	{
		for (int i = 1; i < n; i++) walkfractions[i] = float(i) / n;
		return;
	}
	double sum = 0;
	int b = 0;
	for (int i = 1; i < n; i++)
	{
		const double target = total * i / n;
		while (b < WALK_BINS && sum + walkbalance[b] < target) sum += walkbalance[b++];
		double f = b;
		if (b < WALK_BINS && walkbalance[b] > 0) f += (target - sum) / walkbalance[b];
		walkfractions[i] = float(f / WALK_BINS);
	}
	// keep every slice at least a little wide, and in order
	const float minwidth = 0.25f / n;
	for (int i = 1; i < n; i++)
	{
		walkfractions[i] = MAX(walkfractions[i], walkfractions[i - 1] + minwidth);
	}
	for (int i = n - 1; i >= 1; i--)
	{
		walkfractions[i] = MIN(walkfractions[i], walkfractions[i + 1] - minwidth);
	}
}

static void SplitWalk(void *root, int n)
{
	// The view in pseudo angles, like the main clipper has it (see RenderViewpoint)
	const angle_t a1 = GLRenderer->FrustumAngle();
	const bool all = a1 >= ANGLE_180;
	angle_t lo, hi;
	double span;
	if (all)
	{
		lo = hi = Clipper::ToPseudo(viewangle + ANGLE_180);	// the seam is behind the viewer
		span = 4294967296.0;
	}
	else
	{
		lo = Clipper::ToPseudo(viewangle - a1);
		hi = Clipper::ToPseudo(viewangle + a1);
		span = (double)angle_t(hi - lo);
	}
	if (walkfractionsfor != n)
	{
		WalkMakeSlices(n);
		walkfractionsfor = n;
	}
	const bool areashadow = in_area == area_default && WalkHasDeepWater();
	if (areashadow) in_area = walkarea;

	// Things that only one thread may do before the walkers start
	if (walkvbotic != R_WorldNumber())
	{
		// Sectors only move in game tics. Moving sectors aren't updated anyway.
		walkvbotic = R_WorldNumber();
		for (int i = 0; i < numsectors; i++) walkvbo->CheckUpdate(&rsectors[i]);
	}
	if (po_NumPolyobjs > 0)
	{
		for (int i = 0; i < numsubsectors; i++)
		{
			subsector_t *sub = &rsubsectors[i];
			if (sub->polys != NULL && (sub->BSP == NULL || sub->BSP->bDirty)) sub->BuildPolyBSP();
		}
	}

	for (int i = 0; i < n; i++)
	{
		FWalker &w = *WalkPool->Walkers[i];
		w.parallel = true;
		w.main = i == 0;
		w.stream = i;
		w.clip = &w.ownclip;
		if (i == 0)
		{
			// the main thread's own arrays
			w.angles = numvertexes > 0 ? &WalkClipAngles[0] : NULL;
			w.linevalid = numlines > 0 ? &WalkLineValid[0] : NULL;
		}
		else
		{
			WalkPrepareArray(w.ownangles, numvertexes);
			WalkPrepareArray(w.ownlinevalid, numlines);
			w.angles = numvertexes > 0 ? &w.ownangles[0] : NULL;
			w.linevalid = numlines > 0 ? &w.ownlinevalid[0] : NULL;
		}
		if (w.ownsectordone.Size() != (unsigned)numsectors || ++w.walkno == 0)
		{
			w.ownsectordone.Resize(numsectors);
			w.ownsectorseen.Resize(numsectors);
			if (numsectors > 0)
			{
				memset(&w.ownsectordone[0], 0, numsectors * sizeof(unsigned));
				memset(&w.ownsectorseen[0], 0, numsectors * sizeof(unsigned));
			}
			w.walkno = 1;
		}
		w.sectordone = numsectors > 0 ? &w.ownsectordone[0] : NULL;
		w.sectorseen = numsectors > 0 ? &w.ownsectorseen[0] : NULL;
		w.slicestart = lo + angle_t(walkfractions[i] * span);
		w.sliceend = lo + angle_t(walkfractions[i + 1] * span);
		if (i == n - 1) w.sliceend = all ? lo + angle_t(span - 1) : hi;
		w.frustum = !all;
		w.frustumlo = lo;
		w.frustumhi = hi;
		w.lines = w.work = w.occskipped = w.occpart = w.occsky = w.occout = 0;
		w.areashadow = areashadow;
		w.areadecided = false;
		w.areadecision = area_default;
		w.areadist = 0;
		w.occqueue.Clear();
		w.occinside.Clear();
		w.seen.Clear();
		w.hacked.Clear();
		w.mapped.Clear();
		w.drawn.Clear();
		w.processed.Clear();
		memset(w.bins, 0, sizeof(w.bins));
		w.binpending = 0;
		w.binlo = lo;
		w.binscale = WALK_BINS / span;
	}

	SetupThread->BeginScene(n, true);
	WalkPool->Start(n, root);
	std::exception_ptr error;
	try
	{
		WalkSlice(*WalkPool->Walkers[0], root);
	}
	catch (...)
	{
		error = std::current_exception();
	}
	SetupThread->FinishStream(0);
	std::exception_ptr helpererror = WalkPool->Wait();
	if (!error) error = helpererror;
	if (error)
	{
		SetupThread->EndScene(true);
		std::rethrow_exception(error);
	}
	SetupThread->EndScene(false);

	// What only one thread may do, in the order of the slices
	if (walkhackedmarks.Size() != (unsigned)numsubsectors || ++walkhackedstamp == 0)
	{
		walkhackedmarks.Resize(numsubsectors);
		if (numsubsectors > 0) memset(&walkhackedmarks[0], 0, numsubsectors * sizeof(unsigned));
		walkhackedstamp = 1;
	}
	float bins[WALK_BINS] = { 0 };
	int work = 0;
	bool areadecided = false;
	double areadist = 0;
	area_t area = area_default;
	for (int i = 0; i < n; i++)
	{
		FWalker &w = *WalkPool->Walkers[i];
		if (w.areadecided && (!areadecided || w.areadist < areadist))
		{
			areadecided = true;
			areadist = w.areadist;
			area = w.areadecision;
		}
		rendered_lines += w.lines;
		work += w.work;
		Occ_Collect(w);
		for (unsigned j = 0; j < w.seen.Size(); j++)
		{
			w.seen[j]->validcount = R_ValidCount();
			R_MarkSectorDrawn(w.seen[j]);
		}
		for (unsigned j = 0; j < w.mapped.Size(); j++) MarkMapped(w.mapped[j]);
		for (unsigned j = 0; j < w.drawn.Size(); j++) MarkDrawn(w.drawn[j]);
		for (unsigned j = 0; j < w.processed.Size(); j++)
		{
			subsector_t *sub = w.processed[j];
			gl_drawinfo->ss_renderflags[sub-rsubsectors] = (sub->numlines > 2) ? SSRF_PROCESSED|SSRF_RENDERALL : SSRF_PROCESSED;
		}
		for (unsigned j = 0; j < w.hacked.Size(); j++)
		{
			unsigned &mark = walkhackedmarks[unsigned(w.hacked[j] - rsubsectors)];
			if (mark != walkhackedstamp)
			{
				mark = walkhackedstamp;
				gl_drawinfo->AddHackedSubsector(w.hacked[j]);
			}
		}
		for (int b = 0; b < WALK_BINS; b++) bins[b] += w.bins[b];
	}

	// Smooth over a few frames, so the slices don't jump around.
	double total = 0;
	for (int b = 0; b < WALK_BINS; b++) total += bins[b];
	int mostwork = 0;
	for (int i = 0; i < n; i++) mostwork = MAX(mostwork, WalkPool->Walkers[i]->work);
	if (total > 0)
	{
		// new slices when one walker has a fifth more work than the average
		if (mostwork * n > work * 6 / 5) walkfractionsfor = 0;
		for (int b = 0; b < WALK_BINS; b++)
		{
			const float share = float(bins[b] / total);
			walkbalance[b] = walkbalancevalid ? walkbalance[b] * 0.5f + share * 0.5f : share;
		}
		walkbalancevalid = true;
	}
	if (areashadow) walkarea = area;	// stays valid
	walklastwork = work;
	walklastsplit = true;
	walklastwalkers = n;
}

//==========================================================================
//
// Walks the BSP of one scene. With gl_setupthread the walls, flats and
// sprites found by the walk are made by the setup thread while this
// thread goes on walking. They are made in the same order as without it.
//
//==========================================================================

void gl_RenderBSPNode (void *node)
{
	StartWalk();
	Occ_BeginWalk();

	const int walkers = WalkersForScene();
	if (walkers > 1)
	{
		SplitWalk(node, walkers);
		return;
	}

	FWalker &w = MainWalker;
	w.clip = &clipper;
	w.angles = numvertexes > 0 ? &WalkClipAngles[0] : NULL;
	w.linevalid = numlines > 0 ? &WalkLineValid[0] : NULL;
	w.sectordone = numsectors > 0 ? &WalkSectorDone[0] : NULL;
	w.sectorseen = NULL;
	w.stream = 0;
	w.parallel = false;
	w.main = true;
	w.work = w.occskipped = w.occpart = w.occsky = w.occout = 0;
	w.occqueue.Clear();
	w.occinside.Clear();

	setupcandidate = FSetupThread::Usable();
	setupthreaded = false;
	inlinewalls = inlinethings = 0;
	const area_t startarea = in_area;
	try
	{
		RenderBSPNode(w, node);
	}
	catch(...)
	{
		if (setupthreaded) SetupThread->EndScene(true);
		setupthreaded = setupcandidate = false;
		throw;
	}
	if (setupthreaded)
	{
		SetupThread->EndScene(false);
	}
	setupthreaded = setupcandidate = false;
	Occ_Collect(w);
	if (gl_OcclusionMainView && walkportal == NULL && GLPortal::GetRecursion() == 0)
	{
		// what split walks of the next frames start with
		walkarea = in_area;
		walkareavalid = startarea == area_default;
		walklastwork = w.work;
		walklastsplit = false;
		walklastwalkers = 1;
	}
}

CCMD(gl_walkthreads_info)
{
	Printf("%d cores. Split walks would use %d walkers (gl_walkthreads %d).\n", WalkCores(), WalkThreadCount(), (int)gl_walkthreads);
	if (WalkThreadCount() < 2)
	{
		Printf("The walk isn't split: that needs at least 4 cores and gl_walkthreads 0 or more than 1.\n");
	}
	Printf("The last main view was walked by %d walker%s, with %d work (split from %d, back to one walker below %d).\n",
		walklastwalkers, walklastwalkers == 1 ? "" : "s", walklastwork, (int)WALK_SPLITWORK, (int)WALK_JOINWORK);
	if (walklastsplit)
	{
		Printf("Slices:");
		for (int i = 0; i < walklastwalkers; i++) Printf(" %.0f%%", (walkfractions[i + 1] - walkfractions[i]) * 100);
		Printf(" of the view\n");
	}
}

//==========================================================================
//
// Threads for work that can be cut into independent pieces, when the setup
// thread and its helpers have nothing to do. The main thread takes pieces,
// too, and never waits for a thread that hasn't started with one, so this
// can't take longer than doing it alone if the other cores are busy.
//
//==========================================================================

class FTaskPool
{
	enum
	{
		AUTOMAX = 5,			// most threads gl_helperthreads -1 uses here
		MAXTHREADS = 7,
		SPINMICROSECONDS = 100
	};

	char mPad0[64];
	std::atomic<unsigned> mTask;	// counts up
	std::atomic<bool> mOpen;		// there may be pieces left
	char mPad1[64];
	std::atomic<unsigned> mNext;	// start of the next piece
	char mPad2[64];
	std::atomic<int> mInside;		// threads that may be using the task
	char mPad3[64];
	unsigned mCount, mPiece;
	void (*mFunc)(void *, unsigned, unsigned);
	void *mContext;
	std::exception_ptr mError;		// protected by mMutex
	unsigned mMXCSR;
	int mThreads;
	std::mutex mMutex;
	std::condition_variable mWake;
	int mSleeping;

	void Work()
	{
		const unsigned count = mCount, piece = mPiece;
		for (;;)
		{
			const unsigned from = mNext.fetch_add(piece, std::memory_order_relaxed);
			if (from >= count) return;
			mFunc(mContext, from, MIN(from + piece, count));
		}
	}

	void ThreadLoop()
	{
		SetupThreadFPU(mMXCSR);
		gl_insetuphelper = true;
		unsigned last = 0;
		for (;;)
		{
			auto start = std::chrono::steady_clock::now();
			int spins = 0;
			while (mTask.load(std::memory_order_acquire) == last)
			{
				SetupPause();
				if (++spins < 256) continue;
				spins = 0;
				if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(SPINMICROSECONDS))
				{
					std::unique_lock<std::mutex> lock(mMutex);
					mSleeping++;
					while (mTask.load(std::memory_order_acquire) == last) mWake.wait(lock);
					mSleeping--;
				}
			}
			last = mTask.load(std::memory_order_acquire);

			// The main thread closes the task and then waits until nobody is inside, so either
			// it sees this thread or this thread sees that it's closed.
			mInside.fetch_add(1, std::memory_order_seq_cst);
			if (mOpen.load(std::memory_order_seq_cst))
			{
				try
				{
					Work();
				}
				catch (...)
				{
					std::lock_guard<std::mutex> lock(mMutex);
					mError = std::current_exception();
				}
			}
			mInside.fetch_sub(1, std::memory_order_seq_cst);
		}
	}

	void Close()
	{
		mOpen.store(false, std::memory_order_seq_cst);
		int spins = 0;
		while (mInside.load(std::memory_order_seq_cst) > 0)
		{
			SetupPause();
			if (++spins > 4096) std::this_thread::yield();
		}
	}

public:
	FTaskPool()
	{
		mTask.store(0);
		mOpen.store(false);
		mNext.store(0);
		mInside.store(0);
		mThreads = 0;
		mSleeping = 0;
#ifdef SETUP_X86
		mMXCSR = _mm_getcsr();
#else
		mMXCSR = 0;
#endif
	}

	static int WantedThreads()
	{
		if (gl_helperthreads == 0) return 0;
		const int cores = WalkCores();
		if (gl_helperthreads > 0) return clamp<int>(gl_helperthreads, 0, MIN<int>(cores - 1, MAXTHREADS));
		return clamp<int>(cores - 2, 0, AUTOMAX);
	}

	void Prepare()
	{
		const int wanted = WantedThreads();
		while (mThreads < wanted)
		{
			// Like the setup thread, these live until the program ends.
			std::thread *t = new std::thread(&FTaskPool::ThreadLoop, this);
			t->detach();
			mThreads++;
		}
	}

	void Run(unsigned count, unsigned piece, void (*func)(void *, unsigned, unsigned), void *context)
	{
		mCount = count;
		mPiece = piece;
		mFunc = func;
		mContext = context;
		mError = nullptr;
		mNext.store(0, std::memory_order_relaxed);
		mOpen.store(true, std::memory_order_seq_cst);
		{
			std::lock_guard<std::mutex> lock(mMutex);
			mTask.fetch_add(1, std::memory_order_acq_rel);
			if (mSleeping > 0) mWake.notify_all();
		}
		try
		{
			Work();
		}
		catch (...)
		{
			Close();
			throw;
		}
		Close();
		if (mError) std::rethrow_exception(mError);
	}
};

static bool taskpoolfailed;

bool gl_CanRunParallel()
{
	return !taskpoolfailed && FTaskPool::WantedThreads() > 0;
}

void gl_RunParallel(unsigned count, unsigned piece, void (*func)(void *, unsigned, unsigned), void *context)
{
	static FTaskPool *pool;

	if (count > piece && gl_CanRunParallel())
	{
		try
		{
			if (pool == NULL) pool = new FTaskPool;
			pool->Prepare();
		}
		catch (...)
		{
			taskpoolfailed = true;	// no more threads
		}
		if (!taskpoolfailed)
		{
			pool->Run(count, piece, func, context);
			return;
		}
	}
	func(context, 0, count);
}
