#ifndef __GL_BATCH_H
#define __GL_BATCH_H

#include <math.h>
#include <string.h>
#include "tarray.h"
#include "gl/system/gl_interface.h"

//==========================================================================
//
// FRenderBatch
//
// Collects the walls, flats, sprites, decals and dynamic lights of a draw
// list and sends everything that shares the same GL state to the driver with
// one single draw call, instead of issuing one for each wall segment, each
// subsector and each sprite.
//
// The order in which the primitives are drawn is never changed. A batch ends
// as soon as something is needed that isn't a vertex attribute, for example
// another texture or another blend mode. The values that differ most often
// between two primitives (color, light level, fog density) are attributes.
//
// How this is supposed to be used:
//
//  - Between Begin and End, all primitives must go through BeginPrimitive,
//    TexCoord, Vertex and EndPrimitive.
//  - Code which needs to use OpenGL directly in there has to be put between
//    Suspend and Resume (FRenderBatchSuspender does this automatically).
//  - When batching isn't active, all functions do the same as the respective
//    OpenGL functions. The calling code doesn't have to care about this.
//
//==========================================================================

//==========================================================================
//
// Geometry cache
//
// Vertices stay in the GPU buffer until it's full. A primitive that's drawn
// again with exactly the same input (same subsector, same plane, same texture
// placement, same color, light and fog) doesn't have to be created and sent
// again, it only needs new indices.
//
// The caller owns one FBatchCacheSlot for each thing that can be cached and
// describes everything that goes into its vertices with an FBatchKey. The
// batch adds the current vertex attributes to the key. Anything that changes,
// like a moving floor or a flickering light, just gets a different key and
// creates new vertices. All slots become invalid when the buffer is full and
// gets replaced, and when a new level starts.
//
//==========================================================================

struct FBatchKey
{
	unsigned long long a, b;		// two independent 64 bit hashes

	FBatchKey() : a(0x243F6A8885A308D3ULL), b(0x13198A2E03707344ULL) {}

	static unsigned long long Mix(unsigned long long k)
	{
		k ^= k >> 33;
		k *= 0xff51afd7ed558ccdULL;
		k ^= k >> 33;
		k *= 0xc4ceb9fe1a85ec53ULL;
		k ^= k >> 33;
		return k;
	}

	// Cheap on purpose because this is done for every flat. Finish() does the
	// thorough mixing once at the end.
	void Add(unsigned long long v)
	{
		a = (a ^ v) * 0x9E3779B97F4A7C15ULL;
		b = (b + v) * 0xC2B2AE3D27D4EB4FULL;
		b ^= b >> 29;
	}

	void Finish()
	{
		a = Mix(a);
		b = Mix(b ^ 0x165667B19E3779F9ULL);
	}

	void Add(int v) { Add((unsigned long long)(unsigned int)v); }
	void Add(unsigned int v) { Add((unsigned long long)v); }

	void Add(float v)
	{
		unsigned int i;
		memcpy(&i, &v, sizeof(i));
		Add((unsigned long long)i);
	}

	void Add(double v)
	{
		unsigned long long i;
		memcpy(&i, &v, sizeof(i));
		Add(i);
	}

	bool operator== (const FBatchKey &o) const { return a == o.a && b == o.b; }
};

struct FBatchCacheSlot
{
	unsigned long long a, b;	// the key
	unsigned int first;			// absolute index of the first vertex in the GPU buffer
	unsigned int count;
	unsigned int generation;	// 0 is never valid
};

//==========================================================================
//
// Static floors and ceilings
//
// The geometry cache above loses everything whenever the streaming buffer is
// full, which happens every few seconds because walls are sent every frame.
// Floors and ceilings that don't change go into a second buffer instead that
// lives as long as the level: each sector's floor and ceiling is sent once
// and then drawn from there with indices that are already on the card, too.
// Only when the visible ones are scattered over too many separate pieces of
// the buffer, their indices are sent instead of one draw per piece, but never
// their vertices again. If a plane changes (a moving floor,
// a flickering light), it's drawn the normal way until it has been the same
// for a while, then its part of the static buffer is overwritten.
//
//==========================================================================

struct FBatchStaticSlot
{
	unsigned long long a, b;			// key of the stored vertices
	unsigned long long seena, seenb;	// the key that was last asked for
	unsigned int vfirst, vcount;		// place in the static vertex buffer
	unsigned int ifirst, icount;		// place in the static index buffer
	int lastchange;						// frame when the key last changed
	unsigned int generation;			// 0 is never valid
	bool stored;
	bool locked;						// [Karto] in the level cache, so only that one's main view can replace it
};

// Walls have no slot array of their own like the sector planes. They are found
// by an id in a hash table, and their key is a hash of their vertices, because
// that's cheaper than finding out what changed in all that goes into a wall.
struct FBatchWallSlot
{
	unsigned long long hash;		// of the stored vertices
	unsigned int id;				// 0 is an empty entry
	unsigned int vfirst, ifirst;
	unsigned short vcount, icount;	// 0 if nothing is stored
	unsigned int seen;				// part of the hash that was last seen
	int lastchange;
	int lastframe;					// frame when it was last used
	unsigned int piece;				// part of the key, see EndStaticPrimitive
	bool locked;
};

struct FBatchStaticUpload
{
	unsigned int dest, count;	// where it goes, in vertices or indices
};

struct FBatchPosition
{
	float x, z, y;			// same order as in FFlatVertex
	float u, v;
};

struct FBatchAttributes
{
	float color[4];
	float fogparams[3];
	float lightlevel;
	float glowdist[2];
	float lightindex;		// entry in the light buffer, -1 for no lights
};

struct FBatchVertex : public FBatchPosition, public FBatchAttributes
{
};

class FRenderBatch
{
	enum
	{
		// Large enough to keep the geometry of a big map for a while.
		VERTEX_BUFFER_SIZE = 32*1024*1024,
		INDEX_BUFFER_SIZE = 4*1024*1024,
		// A batch must always fit into the buffers.
		MAX_BATCH_VERTICES = 16384,
		MAX_BATCH_INDICES = 65536,
		// Space that's reserved for the new vertices of one batch. A batch is flushed
		// once it has MAX_BATCH_VERTICES, this leaves room for the last primitive.
		RESERVED_VERTICES = 2*MAX_BATCH_VERTICES,
		// Quads that are drawn with DrawQuads
		QUAD_SIZE = 4*sizeof(FBatchVertex),
		MANY_QUADS = 256,				// with less, they're added to the batch
		MAX_QUADS = 32768,				// for one draw call
	};

	struct FBlendState
	{
		int SrcBlend, DstBlend, BlendEquation;
		int AlphaFunc;
		float AlphaThreshold;
		bool AlphaTest;

		bool operator== (const FBlendState &o) const
		{
			return SrcBlend == o.SrcBlend && DstBlend == o.DstBlend && BlendEquation == o.BlendEquation &&
				AlphaFunc == o.AlphaFunc && AlphaThreshold == o.AlphaThreshold && AlphaTest == o.AlphaTest;
		}
	};

	bool mActive;
	bool mArraysBound;

	// [Karto] Mapping a buffer for each batch makes some drivers wait for their own thread each time. So there are two
	// that stay mapped and take turns, if the driver can do that. The fence tells when the card is done with one.
	struct FMappedBuffer
	{
		unsigned int buffer;
		char *map;
		GLsync fence;
	};
	FMappedBuffer mMappedVertices[2], mMappedIndices[2];

	unsigned int mVertexBuffer, mIndexBuffer;
	unsigned int mVertexPos, mIndexPos;		// Write positions inside the buffers
	unsigned int mQuadIndexBuffer;			// Never changes: indices for a vertex buffer full of quads (see DrawQuads)

	TArray<FBatchVertex> mVertices;
	TArray<unsigned int> mIndices;
	unsigned int mVertexCount, mIndexCount;	// used entries of these arrays, they never shrink

	int mPrimType;
	unsigned int mPrimStart;

	// Absolute index in the GPU buffer of the first new vertex of the current batch.
	unsigned int mBatchBase;

	unsigned int mGeneration;		// slots with another generation are invalid
	FBatchCacheSlot *mCacheSlot;	// the current primitive gets stored here
	FBatchKey mCacheKey;
	bool mAttrKeyValid;
	FBatchKey mAttrKey;				// key of the current vertex attributes
	FBatchKey mLastInKey, mLastOutKey;	// the last result of adding the attributes and the type
	int mLastType;
	bool mLastKeyValid;

	// Cached groups store their indices here. Like the vertices they are only valid
	// for one generation.
	TArray<unsigned int> mGroupIndices;
	FBatchCacheSlot *mGroupSlot;
	FBatchKey mGroupKey;
	unsigned int mGroupStartIndex;
	unsigned int mGroupGeneration;
	unsigned int mGroupFlushCount;
	unsigned int mFlushCount;

	// Static floors and ceilings
	unsigned int mStaticVertexBuffer, mStaticIndexBuffer;
	unsigned int mStaticVertexCapacity, mStaticIndexCapacity;	// in vertices and indices
	unsigned int mStaticVertexUsed, mStaticIndexUsed;
	unsigned int mStaticWanted;			// vertex capacity for the current level
	unsigned int mStaticGeneration;
	bool mStaticResetPending;
	TArray<int> mStaticCounts;			// ranges for the next glMultiDrawElements
	TArray<const void *> mStaticOffsets;
	FBatchStaticSlot *mStaticCapture;	// the slot that's being recorded
	FBatchKey mStaticKey;
	unsigned int mStaticStartVertex, mStaticStartIndex;
	unsigned int mStaticFlushCount, mStaticCacheGeneration;
	// New static data is collected and sent right before it's drawn, so that
	// a frame with many new planes needs only a few uploads.
	TArray<FBatchVertex> mStaticNewVertices;
	TArray<unsigned int> mStaticNewIndices;
	TArray<FBatchStaticUpload> mStaticVertexUploads, mStaticIndexUploads;
	// A copy of the static indices, for draws with too many ranges for glMultiDrawElements.
	TArray<unsigned int> mStaticIndexCopy;
	TArray<unsigned int> mStaticGathered;
	// Walls
	TArray<FBatchWallSlot> mWallSlots;
	unsigned int mWallSlotsUsed, mWallSlotsWanted;
	bool mStaticMarked;
	FBatchWallSlot *mLastWallSlot;
	unsigned int mMarkVertex, mMarkIndex, mMarkFlushCount, mMarkGeneration;

	FBatchVertex mCurrent;			// the current vertex attributes
	FBlendState mBlend;				// the requested state
	FBlendState mAppliedBlend;		// the state that the driver knows about
	FBlendState mSavedBlend;
	float mSavedGlow[2];

	// [Karto] The position doesn't go through mCurrent, because copying it all right after a part was written is slow.
	void SetVertex(FBatchVertex &vertex, float x, float z, float y, float u, float v) { SetVertex(vertex, x, z, y, u, v, mCurrent); }
	void SetVertex(FBatchVertex &vertex, float x, float z, float y, float u, float v, const FBatchAttributes &attributes)
	{
		vertex.x = x;
		vertex.z = z;
		vertex.y = y;
		vertex.u = u;
		vertex.v = v;
		static_cast<FBatchAttributes &>(vertex) = attributes;
	}

	bool IsDirect() const { return !mActive && !gl.vulkan; }

	void ApplyBlendState();
	void BindArrays();
	void UnbindArrays();
	bool CreateMappedBuffers(unsigned int target, unsigned int size, FMappedBuffer *buffers);
	void DeleteMappedBuffers(FMappedBuffer *buffers);
	void RestartBuffer(unsigned int target);
	void Upload(unsigned int target, unsigned int offset, unsigned int size, const void *data);
	void DoFlush();
	void DoFlushStream();
	void DrawIndices(int type, int count);
	void DrawPrimitive();
	void SetArrayPointers();
	void PrepareStatic();
	void QueueStatic(const FBatchStaticSlot &slot) { QueueStaticRange(slot.ifirst, slot.icount); }
	bool AllocateStatic(unsigned int vcount, unsigned int icount, unsigned int &vfirst, unsigned int &ifirst);
	void StoreStatic(unsigned int vfirst, unsigned int ifirst, bool indices);
	FBatchWallSlot *FindWallSlot(unsigned int id, unsigned int piece);
	void DrawStatic();
	void UploadStatic();
	void GrowVertexArray();
	void PrepareVertexSpace();
	void RestartVertexBuffer();
	void DrawQuads(const FBatchVertex *vertices, unsigned int count);
	void AddIndices(unsigned int first, unsigned int count);
	const FBatchKey &FinishKey(const FBatchKey &inkey, int type);

public:
	FRenderBatch();

	void CreateBuffers();
	void DeleteBuffers();

	void Begin();
	void End();
	void Suspend() { End(); }
	void Resume();

	bool IsActive() const
	{
		return mActive;
	}

	// Must be called before changing any GL state that's not handled by this class.
	void Flush()
	{
		if (mIndexCount > 0 || mStaticCounts.Size() > 0) DoFlush();
	}

	// Makes all cache slots invalid. Must be called when a new level starts.
	void InvalidateCache();

	// Like BeginPrimitive, but returns true if this primitive is still in the
	// GPU buffer. Then it has already been added and the caller must skip it,
	// including EndPrimitive. Otherwise the caller creates it as usual and it
	// gets stored in the slot. In that case every vertex must get TexCoord and
	// Vertex, and the attributes must not be changed before EndPrimitive.
	bool BeginCachedPrimitive(int type, const FBatchKey &key, FBatchCacheSlot &slot);

	// The same for a group of primitives, e.g. all subsectors of a sector's floor.
	// If this returns false, the caller adds the primitives with BeginPrimitive and
	// EndPrimitive and then calls EndCachedGroup. The attributes must not change in between.
	bool BeginCachedGroup(const FBatchKey &key, FBatchCacheSlot &slot);
	void EndCachedGroup();

	// Static floors and ceilings. STATIC_DRAWN: nothing else to do. STATIC_RECORD:
	// the caller adds the primitives with BeginPrimitive and EndPrimitive and then
	// calls EndStaticGroup, which moves them into the static buffer. STATIC_NONE: the
	// caller has to draw it some other way. Only for opaque geometry, because static
	// primitives are drawn after the other primitives with the same render state.
	enum { STATIC_NONE, STATIC_DRAWN, STATIC_RECORD };
	// [Karto] With queue = false the caller draws the parts it needs with QueueStaticRange.
	int BeginStaticGroup(const FBatchKey &key, FBatchStaticSlot &slot, bool queue = true, bool owner = false);
	bool EndStaticGroup(bool queue = true);
	void QueueStaticRange(unsigned int ifirst, unsigned int icount);
	unsigned int StaticGeneration() const { return mStaticGeneration; }
	// [Karto] Makes sure that this many vertices can be added without drawing the batch. False if that's too many.
	bool ReserveBatch(unsigned int vertices);
	// For a new level: vertices is the number that all floors and ceilings have together.
	// walls is the number of segs.
	void ResetStatic(unsigned int vertices, unsigned int walls = 0);

	// Static walls: call MarkStaticPrimitive right before BeginPrimitive and
	// EndStaticPrimitive right after EndPrimitive. If the wall's vertices are
	// the same as last time, it's drawn from the static buffer instead. id must
	// be the same for the same wall every frame and must not be 0.
	void MarkStaticPrimitive();
	void PrefetchStatic(unsigned int id) const;
	void EndStaticPrimitive(unsigned int id, bool owner);
	void ForgetStaticWall() { mLastWallSlot = NULL; }
	bool HasStaticWall() const { return mLastWallSlot != NULL; }
	bool LockStaticWall(unsigned int &ifirst, unsigned int &icount);

	// Vertex attributes
	void Color(float r, float g, float b, float a = 1.f);
	void LightLevel(float light);
	void FogParams(float factor, float dist, float density);
	void GlowDistance(float top, float bottom);

	// For translucent sprites with premultiplied alpha (see GLSprite::Draw)
	bool GetPremultiplyParams(float &alphathreshold, float &blendmode) const;
	void SaveBlend()
	{
		mSavedBlend = mBlend;
		mSavedGlow[0] = mCurrent.glowdist[0];
		mSavedGlow[1] = mCurrent.glowdist[1];
	}
	void RestoreBlend()
	{
		mBlend = mSavedBlend;
		GlowDistance(mSavedGlow[0], mSavedGlow[1]);
	}
	void LightIndex(float index);

	// Primitives. type can be GL_TRIANGLE_FAN or GL_TRIANGLE_STRIP. Between End and Begin it can be any type.
	void BeginPrimitive(int type);

	void TexCoord(float u, float v)
	{
		mCurrent.u = u;
		mCurrent.v = v;
		if (IsDirect()) glTexCoord2f(u, v);
	}

	void Vertex(float x, float z, float y = 0)
	{
		if (IsDirect())
		{
			glVertex3f(x, z, y);
			return;
		}
		if (mVertexCount == mVertices.Size()) GrowVertexArray();
		SetVertex(mVertices[mVertexCount++], x, z, y, mCurrent.u, mCurrent.v);
	}

	void EndPrimitive();

	// A rectangle that needs the same render state as the last primitive. What was requested since then is ignored.
	void AddQuad(const float (&corners)[4][3], float ul, float ur, float vt, float vb, const FBatchAttributes &attributes);
	const FBatchAttributes &CurrentAttributes() const { return mCurrent; }

	// Changes when the render state has changed since a primitive was added, but not only then.
	unsigned int FlushCount() const { return mFlushCount; }
	const float *CurrentFogParams() const { return mCurrent.fogparams; }
	// Finished quads, 4 vertices each in the order of a triangle strip. Everything else
	// must be the same as for the last primitive (see FSpriteQuads).
	void AddQuads(const FBatchVertex *vertices, unsigned int count);
	// Whether the last primitive is this quad, and if so, whether it's the only one in the batch.
	// The same value, worked out in two places. With /fp:fast the last bits can be different.
	static bool SameQuad(const FBatchVertex *a, const FBatchVertex *b)
	{
		const float *fa = (const float *)a, *fb = (const float *)b;
		for (unsigned i = 0; i < 4 * sizeof(FBatchVertex) / sizeof(float); i++)
		{
			if (fa[i] != fb[i] && !(fabsf(fa[i] - fb[i]) <= 0.00001f + 0.000002f * fabsf(fa[i]))) return false;
		}
		return true;
	}
	bool IsLastQuad(const FBatchVertex *vertices, bool &only) const
	{
		if (!mActive || mVertexCount < 4 || !SameQuad(&mVertices[mVertexCount - 4], vertices)) return false;
		only = mVertexCount == 4 && mIndexCount == 6;
		return true;
	}
	void RemoveOnlyQuad()
	{
		mVertexCount = mIndexCount = 0;
	}
	const FBatchVertex &GetCurrent() const { return mCurrent; }

	// Render state. These are only called by FRenderState and return false if the caller has to set the state itself.
	bool BlendFunc(int src, int dst);
	bool BlendEquation(int eq);
	bool AlphaFunc(int func, float threshold);
	bool EnableAlphaTest(bool on);
};

extern FRenderBatch gl_Batch;

class FRenderBatchSuspender
{
	bool mSuspended;

public:
	FRenderBatchSuspender(bool condition = true)
	{
		mSuspended = condition && gl_Batch.IsActive();
		if (mSuspended) gl_Batch.Suspend();
	}

	~FRenderBatchSuspender()
	{
		if (mSuspended) gl_Batch.Resume();
	}
};

#endif
