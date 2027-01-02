/*
** gl_drawinfo.cpp
** Implements the draw info structure which contains most of the
** data in a scene and the draw lists - including a very thorough BSP 
** style sorting algorithm for translucent objects.
**
**---------------------------------------------------------------------------
** Copyright 2002-2005 Christoph Oelckers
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
#include <algorithm>
#include <atomic>
#include "gl/system/gl_system.h"
#include "r_sky.h"
#include "prefetch.h"
#include "r_utility.h"
#include "r_state.h"
#include "doomstat.h"

#include "gl/system/gl_cvars.h"
#include "gl/data/gl_data.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_spritegroup.h"
#include "gl/scene/gl_spritecache.h"
#include "gl/scene/gl_levelcache.h"
#include "gl/scene/gl_portal.h"
#include "gl/dynlights/gl_lightbuffer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/textures/gl_material.h"
#include "gl/utility/gl_clock.h"
#include "gl/utility/gl_templates.h"
#include "gl/shaders/gl_shader.h"
#include "gl/models/gl_models.h"

FDrawInfo * gl_drawinfo;

CVAR(Bool, gl_sort_textures, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

//==========================================================================
//
//
//
//==========================================================================
class StaticSortNodeArray : public TDeletingArray<SortNode*>
{
	unsigned usecount;
public:
	unsigned Size() { return usecount; }
	void Clear() { usecount=0; }
	void Release(int start) { usecount=start; }
	SortNode * GetNew();
};


SortNode * StaticSortNodeArray::GetNew()
{
	if (usecount==TArray<SortNode*>::Size())
	{
		Push(new SortNode);
	}
	return operator[](usecount++);
}


static StaticSortNodeArray SortNodes;

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::Reset()
{
	if (sorted) SortNodes.Release(SortNodeStart);
	sorted=NULL;
	walls.Clear();
	flats.Clear();
	sprites.Clear();
	drawitems.Clear();
	picks.Clear();
}


/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Translucent polygon sorting - uses a BSP algorithm with an additional 'equal' branch

inline double GLSprite::CalcIntersectionVertex(GLWall * w2)
{
	float ax = x1, ay=y1;
	float bx = x2, by=y2;
	float cx = w2->glseg.x1, cy=w2->glseg.y1;
	float dx = w2->glseg.x2, dy=w2->glseg.y2;
	return ((ay-cy)*(dx-cx)-(ax-cx)*(dy-cy)) / ((bx-ax)*(dy-cy)-(by-ay)*(dx-cx));
}



//==========================================================================
//
//
//
//==========================================================================
inline void SortNode::UnlinkFromChain()
{
	if (parent) parent->next=next;
	if (next) next->parent=parent;
	parent=next=NULL;
}

//==========================================================================
//
//
//
//==========================================================================
inline void SortNode::Link(SortNode * hook)
{
	if (hook)
	{
		parent=hook->parent;
		hook->parent=this;
	}
	next=hook;
	if (parent) parent->next=this;
}

//==========================================================================
//
//
//
//==========================================================================
inline void SortNode::AddToEqual(SortNode *child)
{
	child->UnlinkFromChain();
	child->equal=equal;
	equal=child;			
}

//==========================================================================
//
//
//
//==========================================================================
inline void SortNode::AddToLeft(SortNode * child)
{
	child->UnlinkFromChain();
	child->Link(left);
	left=child;
}

//==========================================================================
//
//
//
//==========================================================================
inline void SortNode::AddToRight(SortNode * child)
{
	child->UnlinkFromChain();
	child->Link(right);
	right=child;
}


//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::MakeSortList()
{
	SortNode * p, * n, * c;
	unsigned i;

	SortNodeStart=SortNodes.Size();
	p=NULL;
	n=SortNodes.GetNew();
	for(i=0;i<drawitems.Size();i++)
	{
		n->itemindex=(int)i;
		n->left=n->equal=n->right=NULL;
		n->parent=p;
		p=n;
		if (i!=drawitems.Size()-1)
		{
			c=SortNodes.GetNew();
			n->next=c;
			n=c;
		}
		else
		{
			n->next=NULL;
		}
	}
}


//==========================================================================
//
//
//
//==========================================================================
SortNode * GLDrawList::FindSortPlane(SortNode * head)
{
	while (head->next && drawitems[head->itemindex].rendertype!=GLDIT_FLAT) 
		head=head->next;
	if (drawitems[head->itemindex].rendertype==GLDIT_FLAT) return head;
	return NULL;
}


//==========================================================================
//
//
//
//==========================================================================
SortNode * GLDrawList::FindSortWall(SortNode * head)
{
	fixed_t farthest=INT_MIN;
	fixed_t nearest=INT_MAX;
	SortNode * best=NULL;
	SortNode * node=head;
	fixed_t bestdist=INT_MAX;

	while (node)
	{
		GLDrawItem * it=&drawitems[node->itemindex];
		if (it->rendertype==GLDIT_WALL)
		{
			fixed_t d=walls[it->index].viewdistance;
			if (d>farthest) farthest=d;
			if (d<nearest) nearest=d;
		}
		node=node->next;
	}
	if (farthest==INT_MIN) return NULL;
	node=head;
	farthest=(farthest+nearest)>>1;
	while (node)
	{
		GLDrawItem * it=&drawitems[node->itemindex];
		if (it->rendertype==GLDIT_WALL)
		{
			fixed_t di=abs(walls[it->index].viewdistance-farthest);
			if (!best || di<bestdist)
			{
				best=node;
				bestdist=di;
			}
		}
		node=node->next;
	}
	return best;
}

//==========================================================================
//
// Note: sloped planes are a huge problem...
//
//==========================================================================
void GLDrawList::SortPlaneIntoPlane(SortNode * head,SortNode * sort)
{
	GLFlat * fh=&flats[drawitems[head->itemindex].index];
	GLFlat * fs=&flats[drawitems[sort->itemindex].index];

	if (fh->z==fs->z) 
		head->AddToEqual(sort);
	else if ( (fh->z<fs->z && fh->ceiling) || (fh->z>fs->z && !fh->ceiling)) 
		head->AddToLeft(sort);
	else 
		head->AddToRight(sort);
}


//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::SortWallIntoPlane(SortNode * head,SortNode * sort)
{
	GLFlat * fh=&flats[drawitems[head->itemindex].index];
	GLWall * ws=&walls[drawitems[sort->itemindex].index];
	GLWall * ws1;

	bool ceiling = fh->z > FIXED2FLOAT(viewz);


	if (ws->ztop[0]>fh->z && ws->zbottom[0]<fh->z)
	{
		// We have to split this wall!

		// WARNING: NEVER EVER push a member of an array onto the array itself.
		// Bad things will happen if the memory must be reallocated!
		GLWall w=*ws;
		AddWall(&w);

		ws1=&walls[walls.Size()-1];
		ws=&walls[drawitems[sort->itemindex].index];	// may have been reallocated!
		float newtexv = ws->uplft.v + ((ws->lolft.v - ws->uplft.v) / (ws->zbottom[0] - ws->ztop[0])) * (fh->z - ws->ztop[0]);

		// I make the very big assumption here that translucent walls in sloped sectors
		// and 3D-floors never coexist in the same level. If that were the case this
		// code would become extremely more complicated.
		if (!ceiling)
		{
			ws->ztop[1] = ws1->zbottom[1] = ws->ztop[0] = ws1->zbottom[0] = fh->z;
			ws->uprgt.v = ws1->lorgt.v = ws->uplft.v = ws1->lolft.v = newtexv;
		}
		else
		{
			ws1->ztop[1] = ws->zbottom[1] = ws1->ztop[0] = ws->zbottom[0] = fh->z;
			ws1->uplft.v = ws->lolft.v = ws1->uprgt.v = ws->lorgt.v=newtexv;
		}

		SortNode * sort2=SortNodes.GetNew();
		memset(sort2,0,sizeof(SortNode));
		sort2->itemindex=drawitems.Size()-1;

		head->AddToLeft(sort);
		head->AddToRight(sort2);
	}
	else if ((ws->zbottom[0]<fh->z && !ceiling) || (ws->ztop[0]>fh->z && ceiling))	// completely on the left side
	{
		head->AddToLeft(sort);
	}
	else
	{
		head->AddToRight(sort);
	}

}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::SortSpriteIntoPlane(SortNode * head,SortNode * sort)
{
	GLFlat * fh=&flats[drawitems[head->itemindex].index];
	GLSprite * ss=&sprites[drawitems[sort->itemindex].index];
	GLSprite * ss1;

	bool ceiling = fh->z > FIXED2FLOAT(viewz);

	if (ss->z1>fh->z && ss->z2<fh->z)
	{
		// We have to split this sprite!
		ss->cacheable=false;	// [Karto] It's only a part of the thing now.
		GLSprite s=*ss;
		AddSprite(&s);
		ss1=&sprites[sprites.Size()-1];
		ss=&sprites[drawitems[sort->itemindex].index];	// may have been reallocated!
		float newtexv=ss->vt + ((ss->vb-ss->vt)/(ss->z2-ss->z1))*(fh->z-ss->z1);

		if (!ceiling)
		{
			ss->z1=ss1->z2=fh->z;
			ss->vt=ss1->vb=newtexv;
		}
		else
		{
			ss1->z1=ss->z2=fh->z;
			ss1->vt=ss->vb=newtexv;
		}

		SortNode * sort2=SortNodes.GetNew();
		memset(sort2,0,sizeof(SortNode));
		sort2->itemindex=drawitems.Size()-1;

		head->AddToLeft(sort);
		head->AddToRight(sort2);
	}
	else if ((ss->z2<fh->z && !ceiling) || (ss->z1>fh->z && ceiling))	// completely on the left side
	{
		head->AddToLeft(sort);
	}
	else
	{
		head->AddToRight(sort);
	}

}


//==========================================================================
//
//
//
//==========================================================================
#define MIN_EQ (0.0005f)

void GLDrawList::SortWallIntoWall(SortNode * head,SortNode * sort)
{
	GLWall * wh=&walls[drawitems[head->itemindex].index];
	GLWall * ws=&walls[drawitems[sort->itemindex].index];
	GLWall * ws1;
	float v1=wh->PointOnSide(ws->glseg.x1,ws->glseg.y1);
	float v2=wh->PointOnSide(ws->glseg.x2,ws->glseg.y2);

	if (fabs(v1)<MIN_EQ && fabs(v2)<MIN_EQ) 
	{
		if (ws->type==RENDERWALL_FOGBOUNDARY && wh->type!=RENDERWALL_FOGBOUNDARY) 
		{
			head->AddToRight(sort);
		}
		else if (ws->type!=RENDERWALL_FOGBOUNDARY && wh->type==RENDERWALL_FOGBOUNDARY) 
		{
			head->AddToLeft(sort);
		}
		else 
		{
			head->AddToEqual(sort);
		}
	}
	else if (v1<MIN_EQ && v2<MIN_EQ) 
	{
		head->AddToLeft(sort);
	}
	else if (v1>-MIN_EQ && v2>-MIN_EQ) 
	{
		head->AddToRight(sort);
	}
	else
	{
		double r=ws->CalcIntersectionVertex(wh);

		float ix=(float)(ws->glseg.x1+r*(ws->glseg.x2-ws->glseg.x1));
		float iy=(float)(ws->glseg.y1+r*(ws->glseg.y2-ws->glseg.y1));
		float iu=(float)(ws->uplft.u + r * (ws->uprgt.u - ws->uplft.u));
		float izt=(float)(ws->ztop[0]+r*(ws->ztop[1]-ws->ztop[0]));
		float izb=(float)(ws->zbottom[0]+r*(ws->zbottom[1]-ws->zbottom[0]));

		GLWall w=*ws;
		AddWall(&w);
		ws1=&walls[walls.Size()-1];
		ws=&walls[drawitems[sort->itemindex].index];	// may have been reallocated!

		ws1->glseg.x1=ws->glseg.x2=ix;
		ws1->glseg.y1=ws->glseg.y2=iy;
		ws1->ztop[0]=ws->ztop[1]=izt;
		ws1->zbottom[0]=ws->zbottom[1]=izb;
		ws1->lolft.u = ws1->uplft.u = ws->lorgt.u = ws->uprgt.u = iu;

		SortNode * sort2=SortNodes.GetNew();
		memset(sort2,0,sizeof(SortNode));
		sort2->itemindex=drawitems.Size()-1;

		if (v1>0)
		{
			head->AddToLeft(sort2);
			head->AddToRight(sort);
		}
		else
		{
			head->AddToLeft(sort);
			head->AddToRight(sort2);
		}
	}
}


//==========================================================================
//
// 
//
//==========================================================================
void GLDrawList::SortSpriteIntoWall(SortNode * head,SortNode * sort)
{
	GLWall * wh=&walls[drawitems[head->itemindex].index];
	GLSprite * ss=&sprites[drawitems[sort->itemindex].index];
	GLSprite * ss1;

	float v1 = wh->PointOnSide(ss->x1, ss->y1);
	float v2 = wh->PointOnSide(ss->x2, ss->y2);

	if (fabs(v1)<MIN_EQ && fabs(v2)<MIN_EQ) 
	{
		if (wh->type==RENDERWALL_FOGBOUNDARY) 
		{
			head->AddToLeft(sort);
		}
		else 
		{
			head->AddToEqual(sort);
		}
	}
	else if (v1<MIN_EQ && v2<MIN_EQ) 
	{
		head->AddToLeft(sort);
	}
	else if (v1>-MIN_EQ && v2>-MIN_EQ) 
	{
		head->AddToRight(sort);
	}
	else
	{
		double r=ss->CalcIntersectionVertex(wh);

		float ix=(float)(ss->x1 + r * (ss->x2-ss->x1));
		float iy=(float)(ss->y1 + r * (ss->y2-ss->y1));
		float iu=(float)(ss->ul + r * (ss->ur-ss->ul));

		ss->cacheable=false;
		GLSprite s=*ss;
		AddSprite(&s);
		ss1=&sprites[sprites.Size()-1];
		ss=&sprites[drawitems[sort->itemindex].index];	// may have been reallocated!

		ss1->x1=ss->x2=ix;
		ss1->y1=ss->y2=iy;
		ss1->ul=ss->ur=iu;

		SortNode * sort2=SortNodes.GetNew();
		memset(sort2,0,sizeof(SortNode));
		sort2->itemindex=drawitems.Size()-1;

		if (v1>0)
		{
			head->AddToLeft(sort2);
			head->AddToRight(sort);
		}
		else
		{
			head->AddToLeft(sort);
			head->AddToRight(sort2);
		}
	}
}


//==========================================================================
//
//
//
//==========================================================================

inline int GLDrawList::CompareSprites(SortNode * a,SortNode * b)
{
	GLSprite * s1=&sprites[drawitems[a->itemindex].index];
	GLSprite * s2=&sprites[drawitems[b->itemindex].index];

	int res = s1->depth - s2->depth;

	if (res != 0) return -res;
	else return (i_compatflags & COMPATF_SPRITESORT)? s1->index-s2->index : s2->index-s1->index;
}

//==========================================================================
//
//
//
//==========================================================================
static GLDrawList * gd;
int __cdecl CompareSprite(const void * a,const void * b)
{
	return gd->CompareSprites(*(SortNode**)a,*(SortNode**)b);
}

//==========================================================================
//
//
//
//==========================================================================
// The same order as CompareSprites, but with the values looked up only once.
// qsort was a merge sort so this has to be stable to give the same result.
struct FSpriteSortKey
{
	int depth;
	int index;
	union
	{
		SortNode *node;
		int item;
	};
};

struct FSpriteSortFarFirst
{
	bool oldorder;	// COMPATF_SPRITESORT

	bool operator()(const FSpriteSortKey &a, const FSpriteSortKey &b) const
	{
		if (a.depth != b.depth) return a.depth > b.depth;
		return oldorder ? a.index < b.index : a.index > b.index;
	}
};

struct FDepthKey
{
	unsigned int depth, item;

	void Set(int d, unsigned int i)
	{
		depth = ~((unsigned int)d ^ 0x80000000u);
		item = i;
	}
};

// [Karto] What's equally far away must stay in the same order. Returns where the result is.
static FDepthKey *SortByDepth(FDepthKey *from, FDepthKey *to, unsigned int n)
{
	const int BITS = 11, SIZE = 1 << BITS;
	unsigned int counts[3][SIZE];

	memset(counts, 0, sizeof(counts));
	for (unsigned int i = 0; i < n; i++)
	{
		for (int pass = 0; pass < 3; pass++) counts[pass][(from[i].depth >> (pass * BITS)) & (SIZE - 1)]++;
	}
	for (int pass = 0; pass < 3; pass++)
	{
		const int shift = pass * BITS;
		unsigned int sum = 0;
		if (counts[pass][(from[0].depth >> shift) & (SIZE - 1)] == n) continue;
		for (int i = 0; i < SIZE; i++)
		{
			const unsigned int count = counts[pass][i];
			counts[pass][i] = sum;
			sum += count;
		}
		for (unsigned int i = 0; i < n; i++) to[counts[pass][(from[i].depth >> shift) & (SIZE - 1)]++] = from[i];
		swapvalues(from, to);
	}
	return from;
}

// Gives the same order as std::stable_sort with FSpriteSortFarFirst. The sprites normally come in the order of their
// index, so only the depth is left to sort by. Returns false if they don't.
static bool SortSpriteKeys(TArray<FSpriteSortKey> &keys, bool oldorder)
{
	static TArray<FDepthKey> items, moreitems;
	static TArray<FSpriteSortKey> sorted;
	const unsigned int n = keys.Size();

	if (n < 256) return false;
	items.Resize(n);
	moreitems.Resize(n);
	sorted.Resize(n);
	for (unsigned int i = 0; i < n; i++)
	{
		if (i > 0 && keys[i].index <= keys[i - 1].index) return false;
		items[oldorder ? i : n - 1 - i].Set(keys[i].depth, i);
	}
	const FDepthKey *result = SortByDepth(&items[0], &moreitems[0], n);
	for (unsigned int i = 0; i < n; i++) sorted[i] = keys[result[i].item];
	memcpy(&keys[0], &sorted[0], n * sizeof(FSpriteSortKey));
	return true;
}

SortNode * GLDrawList::SortSpriteList(SortNode * head)
{
	SortNode * n;
	unsigned i;

	static TArray<FSpriteSortKey> sortspritelist;

	SortNode * parent=head->parent;

	sortspritelist.Clear();
	for(n=head;n;n=n->next)
	{
		const GLSprite *s = &sprites[drawitems[n->itemindex].index];
		FSpriteSortKey key = { s->depth, s->index, { n } };
		sortspritelist.Push(key);
	}
	FSpriteSortFarFirst order = { !!(i_compatflags & COMPATF_SPRITESORT) };
	if (!SortSpriteKeys(sortspritelist, order.oldorder))
	{
		std::stable_sort(&sortspritelist[0], &sortspritelist[0] + sortspritelist.Size(), order);
	}
	for(i=0;i<sortspritelist.Size();i++)
	{
		SortNode *node = sortspritelist[i].node;
		node->next=NULL;
		if (parent) parent->equal=node;
		parent=node;
	}
	return sortspritelist[0].node;
}

//==========================================================================
//
// Gives the same order for a list with nothing but sprites, without the
// nodes and in linear time. The result is indices into sprites. Returns true
// if none of them is a model.
//
//==========================================================================

struct FSpriteKeyJob
{
	struct FValues
	{
		int depth, index;
	};
	const GLDrawItem *items;
	const GLSprite *sprites;
	FValues *values;
	std::atomic<bool> models;
};

// With many sprites, most of the time goes into getting these from memory, so several threads do it.
static void GetSpriteKeys(void *context, unsigned from, unsigned to)
{
	FSpriteKeyJob &job = *(FSpriteKeyJob *)context;
	bool models = false;
	for (unsigned i = from; i < to; i++)
	{
		const GLSprite &sprite = job.sprites[job.items[i].index];
		job.values[i].depth = sprite.depth;
		job.values[i].index = sprite.index;
		models |= sprite.modelframe != NULL;
	}
	if (models) job.models.store(true, std::memory_order_relaxed);
}

bool GLDrawList::SortOnlySprites(TArray<int> &order)
{
	struct FKey
	{
		unsigned int depth;		// so that a larger one comes later
		int item;
	};
	static TArray<FKey> keys, temp;
	static TArray<FSpriteKeyJob::FValues> values;

	const unsigned int n = drawitems.Size();
	values.Resize(n);
	FSpriteKeyJob job;
	job.items = &drawitems[0];
	job.sprites = &sprites[0];
	job.values = &values[0];
	job.models.store(false);
	gl_RunParallel(n, 512, GetSpriteKeys, &job);
	const bool nomodels = !job.models.load();
	const bool oldorder = !!(i_compatflags & COMPATF_SPRITESORT);
	keys.Resize(n);
	temp.Resize(n);
	order.Resize(n);

	// Sprites with the same depth must be sorted by their index, which goes up in the list,
	// so all that's needed is to put them in that order first. Those with the same index
	// (parts of the same sprite) stay as they are.
	bool ascending = true;
	int lastindex = INT_MIN;
	unsigned int i = 0;
	while (i < n && ascending)
	{
		const int index = values[i].index;
		if (index < lastindex) ascending = false;
		lastindex = index;
		unsigned int end = i + 1;
		while (end < n && values[end].index == index) end++;
		unsigned int dest = oldorder ? i : n - end;
		for (; i < end; i++, dest++)
		{
			keys[dest].depth = ~((unsigned int)values[i].depth ^ 0x80000000u);
			keys[dest].item = drawitems[i].index;
		}
	}
	if (!ascending)
	{
		static TArray<FSpriteSortKey> sortkeys;
		sortkeys.Resize(n);
		for (i = 0; i < n; i++)
		{
			sortkeys[i].depth = values[i].depth;
			sortkeys[i].index = values[i].index;
			sortkeys[i].item = drawitems[i].index;
		}
		FSpriteSortFarFirst farfirst = { oldorder };
		std::stable_sort(&sortkeys[0], &sortkeys[0] + n, farfirst);
		for (i = 0; i < n; i++) order[i] = sortkeys[i].item;
		return nomodels;
	}

	enum { BITS = 11, SIZE = 1 << BITS };
	static unsigned int counts[3][SIZE];
	memset(counts, 0, sizeof(counts));
	for (i = 0; i < n; i++)
	{
		const unsigned int depth = keys[i].depth;
		counts[0][depth & (SIZE - 1)]++;
		counts[1][(depth >> BITS) & (SIZE - 1)]++;
		counts[2][depth >> (2 * BITS)]++;
	}
	FKey *from = &keys[0], *to = &temp[0];
	for (int pass = 0; pass < 3; pass++)
	{
		const int shift = pass * BITS;
		unsigned int sum = 0;
		for (i = 0; i < SIZE; i++)
		{
			const unsigned int c = counts[pass][i];
			counts[pass][i] = sum;
			sum += c;
		}
		for (i = 0; i < n; i++) to[counts[pass][(from[i].depth >> shift) & (SIZE - 1)]++] = from[i];
		std::swap(from, to);
	}
	for (i = 0; i < n; i++) order[i] = from[i].item;
	return nomodels;
}

//==========================================================================
//
//
//
//==========================================================================
SortNode * GLDrawList::DoSort(SortNode * head)
{
	SortNode * node, * sn, * next;

	sn=flats.Size() > 0? FindSortPlane(head) : NULL;
	if (sn)
	{
		if (sn==head) head=head->next;
		sn->UnlinkFromChain();
		node=head;
		head=sn;
		while (node)
		{
			next=node->next;
			switch(drawitems[node->itemindex].rendertype)
			{
			case GLDIT_FLAT:
				SortPlaneIntoPlane(head,node);
				break;

			case GLDIT_WALL:
				SortWallIntoPlane(head,node);
				break;

			case GLDIT_SPRITE:
				SortSpriteIntoPlane(head,node);
				break;
			case GLDIT_POLY: break;
			}
			node=next;
		}
	}
	else
	{
		sn=walls.Size() > 0? FindSortWall(head) : NULL;
		if (sn)
		{
			if (sn==head) head=head->next;
			sn->UnlinkFromChain();
			node=head;
			head=sn;
			while (node)
			{
				next=node->next;
				switch(drawitems[node->itemindex].rendertype)
				{
				case GLDIT_WALL:
					SortWallIntoWall(head,node);
					break;

				case GLDIT_SPRITE:
					SortSpriteIntoWall(head,node);
					break;
				case GLDIT_POLY: break;
				case GLDIT_FLAT: break;
				}
				node=next;
			}
		}
		else 
		{
			return SortSpriteList(head);
		}
	}
	if (head->left) head->left=DoSort(head->left);
	if (head->right) head->right=DoSort(head->right);
	return sn;
}


//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::DoDraw(int pass, int i)
{
	if (drawitems[i].rendertype >= GLDIT_PIECE)
	{
		gl_LevelCache.Draw(drawitems[i].index, pass, drawitems[i].rendertype == GLDIT_LITPIECE);
		return;
	}
	gl_LevelCache.ForgetClass();
	switch(drawitems[i].rendertype)
	{
	case GLDIT_FLAT:
		{
			GLFlat * f=&flats[drawitems[i].index];
			RenderFlat.Clock();
			f->Draw(pass);
			RenderFlat.Unclock();
		}
		break;

	case GLDIT_WALL:
		{
			GLWall * w=&walls[drawitems[i].index];
			RenderWall.Clock();
			w->Draw(pass);
			RenderWall.Unclock();
		}
		break;

	case GLDIT_SPRITE:
		{
			GLSprite * s=&sprites[drawitems[i].index];
			RenderSprite.Clock();
			s->Draw(pass);
			if (s->modelframe != NULL) gl_EndModels();
			RenderSprite.Unclock();
		}
		break;
	default: break;
	}
}

//==========================================================================
//
// Collects the sprites of a sorted list so that the ones which don't overlap
// each other can be grouped by texture.
//
//==========================================================================
static TArray<int> PendingSprites;
static FSpriteGrouper SpriteGrouper;
static FSpriteQuads SpriteQuads;

void GLDrawList::DrawSortedItem(int i)
{
	// The order may only be changed if this reduces the number of draw calls.
	if (gl_Batch.IsActive() && !GLRenderer->mStereoView && 
		drawitems[i].rendertype == GLDIT_SPRITE)
	{
		PendingSprites.Push(drawitems[i].index);
	}
	else
	{
		DrawPendingSprites();
		DoDraw(GLPASS_TRANSLUCENT, i);
	}
}

// The same for a sprite. This is an index into sprites.
void GLDrawList::DrawSortedSprite(int i)
{
	if (gl_Batch.IsActive() && !GLRenderer->mStereoView)
	{
		PendingSprites.Push(i);
	}
	else
	{
		DrawPendingSprites();
		RenderSprite.Clock();
		sprites[i].Draw(GLPASS_TRANSLUCENT);
		if (sprites[i].modelframe != NULL) gl_EndModels();
		RenderSprite.Unclock();
	}
}

void GLDrawList::DrawPendingSprites()
{
	if (PendingSprites.Size() == 0) return;

	RenderSprite.Clock();
	if (gl_SpriteCache.IsActive())
	{
		// [Karto] This is what fills the cache.
		SpriteGrouper.Reorder(PendingSprites, sprites, NULL);
		GLSprite::BeginRuns();
		const unsigned int count = PendingSprites.Size();
		for (unsigned int i = 0; i < count; i++)
		{
			GLSprite &sprite = sprites[PendingSprites[i]];
			if (i + 6 < count) sprites[PendingSprites[i + 6]].Prefetch();
			if (i + 3 < count) sprites[PendingSprites[i + 3]].PrefetchActor();
			if (sprite.modelframe == NULL) gl_EndModels();
			// The last one leaves the render state behind as if all had been drawn normally.
			if (i + 1 == count || !sprite.DrawInRun()) sprite.Draw(GLPASS_TRANSLUCENT);
		}
		gl_EndModels();
		PendingSprites.Clear();
		RenderSprite.Unclock();
		return;
	}
	const bool quads = SpriteQuads.Make(PendingSprites, sprites);
	SpriteOrder.Clock();
	const bool reordered = SpriteGrouper.Reorder(PendingSprites, sprites, quads ? &SpriteQuads.Infos() : NULL);
	SpriteOrder.Unclock();
	if (quads)
	{
		SpriteQuads.Draw(PendingSprites, reordered ? &SpriteGrouper.Order() : NULL, sprites);
	}
	else
	{
		SpriteSingle.Clock();
		for (unsigned int i = 0; i < PendingSprites.Size(); i++)
		{
			GLSprite &sprite = sprites[PendingSprites[i]];
			if (sprite.modelframe == NULL)
			{
				gl_EndModels();
				sprite_singles++;
				sprite_alone[SPRITEALONE_LIST]++;
			}
			else sprite_models++;
			sprite.Draw(GLPASS_TRANSLUCENT);
		}
		gl_EndModels();
		SpriteSingle.Unclock();
	}
	PendingSprites.Clear();
	RenderSprite.Unclock();
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::DoDrawSorted(SortNode * head)
{
	do
	{
		if (head->left) 
		{
			DoDrawSorted(head->left);
		}
		DrawSortedItem(head->itemindex);
		if (head->equal)
		{
			SortNode * ehead=head->equal;
			while (ehead)
			{
				DrawSortedItem(ehead->itemindex);
				ehead=ehead->equal;
			}
		}
	}
	while ((head=head->right));
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::DrawSorted()
{
	if (picks.Size() > 0)
	{
		gl_Batch.Begin();
		const bool done = DrawPicks();
		gl_Batch.End();
		if (done) return;
		for (unsigned int i = 0; i < picks.Size(); i++)
		{
			GLSprite sprite;
			gl_SpriteCache.GetSprite(picks[i], sprite);
			AddSprite(&sprite);
		}
	}
	if (drawitems.Size()==0) return;

	if (walls.Size() == 0 && flats.Size() == 0 && sprites.Size() == drawitems.Size())
	{
		// PendingSprites is always empty here.
		SpriteSort.Clock();
		SortOnlySprites(PendingSprites);
		SpriteSort.Unclock();
		gl_Batch.Begin();
		if (!gl_Batch.IsActive() || GLRenderer->mStereoView)
		{
			static TArray<int> order;
			order = PendingSprites;
			PendingSprites.Clear();
			for (unsigned int i = 0; i < order.Size(); i++) DrawSortedSprite(order[i]);
		}
		DrawPendingSprites();
		gl_Batch.End();
		return;
	}

	if (!sorted)
	{
		MakeSortList();
		sorted=DoSort(SortNodes[SortNodeStart]);
	}
	gl_Batch.Begin();
	DoDrawSorted(sorted);
	DrawPendingSprites();
	gl_Batch.End();
}

//==========================================================================

bool GLDrawList::DrawPicks()
{
	if (!gl_Batch.IsActive() || GLRenderer->mStereoView || walls.Size() > 0 || flats.Size() > 0) return false;

	static TArray<FDepthKey> items, moreitems;
	const unsigned int n = picks.Size() + sprites.Size();
	items.Resize(n);
	moreitems.Resize(n);
	const bool oldorder = !!(i_compatflags & COMPATF_SPRITESORT);
	for (unsigned int i = 0, pick = 0, sprite = 0; i < n; i++)
	{
		FDepthKey &key = items[oldorder ? i : n - 1 - i];
		if (sprite == sprites.Size() || (pick < picks.Size() && picks[pick].index < sprites[sprite].index))
		{
			key.Set(picks[pick].depth, pick);
			pick++;
		}
		else
		{
			if (sprites[sprite].modelframe != NULL || (sprite > 0 && sprites[sprite].index <= sprites[sprite - 1].index)) return false;
			key.Set(sprites[sprite].depth, picks.Size() + sprite);
			sprite++;
		}
	}
	const FDepthKey *result = SortByDepth(&items[0], &moreitems[0], n);

	// [Karto] The sprite grouper needs real sprites.
	unsigned int breaks = 0;
	for (unsigned int i = 0, last = ~0u; i < n; i++)
	{
		if (result[i].item >= picks.Size()) continue;
		const unsigned int renderclass = gl_SpriteCache.RenderClass(picks[result[i].item]);
		breaks += renderclass != last;
		last = renderclass;
	}
	if (breaks * FSpriteGrouper::MIN_RUN >= n && n >= FSpriteGrouper::MIN_SPRITES) return false;

	RenderSprite.Clock();
	GLSprite::BeginRuns();
	gl_SpriteCache.BeginDraw(picks.Size(), sprites.Size());
	for (unsigned int i = 0; i < n; i++)
	{
		const unsigned int item = result[i].item;
		// [Karto] The last one leaves the render state behind as if all had been drawn normally.
		if (i + 1 == n) gl_SpriteCache.EndDraw();
		if (item < picks.Size()) gl_SpriteCache.Draw(picks[item]);
		else
		{
			GLSprite &sprite = sprites[item - picks.Size()];
			if (i + 1 == n || !sprite.DrawInRun()) gl_SpriteCache.DrawNormally(sprite);
		}
	}
	RenderSprite.Unclock();
	return true;
}

//==========================================================================
//
// The list is sorted by texture, so the next item is rarely close in memory.
//
//==========================================================================
void GLDrawList::PrefetchItem(const GLDrawItem &item)
{
	const char *data;
	size_t size;
	if (item.rendertype == GLDIT_WALL)
	{
		data = (const char *)&walls[item.index];
		size = sizeof(GLWall);
	}
	else if (item.rendertype == GLDIT_FLAT)
	{
		data = (const char *)&flats[item.index];
		size = sizeof(GLFlat);
	}
	else if (item.rendertype >= GLDIT_PIECE)
	{
		data = (const char *)&gl_LevelCache.GetPiece(item.index);
		size = sizeof(FLevelPiece);
	}
	else return;
	for (size_t line = 0; line < size; line += 64) PREFETCH_MEMORY(data + line);
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::Draw(int pass)
{
	if (drawitems.Size()==0) return;

	gl_Batch.Begin();
	gl_LevelCache.ForgetClass();
	for(unsigned i=0;i<drawitems.Size();i++)
	{
		if (i + 6 < drawitems.Size()) PrefetchItem(drawitems[i + 6]);
		if (i + 3 < drawitems.Size() && drawitems[i + 3].rendertype == GLDIT_WALL) walls[drawitems[i + 3].index].PrefetchSlot();
		DoDraw(pass, i);
	}
	gl_Batch.End();
}

//==========================================================================
//
// Sorting the drawitems first by texture and then by light level.
//
//==========================================================================
// [Karto] By number, because the address differs from one start to the next and
// decides which one is seen if two surfaces are in the same place.
static inline bool IsTextureBefore(const FMaterial *a, const FMaterial *b)
{
	if (a == NULL || b == NULL) return a == NULL && b != NULL;
	const int ida = a->tex->id.GetIndex(), idb = b->tex->id.GetIndex();
	return ida != idb ? ida < idb : a < b;
}

struct FDrawItemSortKey
{
	FMaterial * tex;
	int clampmode;		// clamping forces different textures.
	int lightlevel;
	int index;

	bool operator< (const FDrawItemSortKey &other) const
	{
		if (tex != other.tex) return IsTextureBefore(tex, other.tex);
		if (clampmode != other.clampmode) return clampmode < other.clampmode;
		if (lightlevel != other.lightlevel) return lightlevel < other.lightlevel;
		return index < other.index;		// keep the order of everything else
	}
};

//==========================================================================
//
// Gives the same order as std::sort with FDrawItemSortKey::operator<, but in
// linear time: The keys are created in index order, so two stable counting
// sorts, first by clamp mode and light level and then by texture, result in
// exactly the same order. Returns false if a value doesn't fit.
//
//==========================================================================

static bool SortDrawItemKeys(TArray<FDrawItemSortKey> &keys)
{
	static TArray<FDrawItemSortKey> tmp;
	static TArray<unsigned int> counts;
	static TArray<FMaterial *> textures;
	static TArray<FMaterial *> hashkeys;
	static TArray<unsigned int> hashranks;

	const unsigned int n = keys.Size();

	// First pass: clamp mode and light level
	counts.Resize(8 * 256);
	memset(&counts[0], 0, counts.Size() * sizeof(unsigned int));
	for (unsigned int i = 0; i < n; i++)
	{
		const FDrawItemSortKey &k = keys[i];
		if ((unsigned)k.clampmode >= 8 || (unsigned)k.lightlevel >= 256) return false;
		counts[k.clampmode * 256 + k.lightlevel]++;
	}
	unsigned int sum = 0;
	for (unsigned int i = 0; i < counts.Size(); i++)
	{
		const unsigned int c = counts[i];
		counts[i] = sum;
		sum += c;
	}
	tmp.Resize(n);
	for (unsigned int i = 0; i < n; i++)
	{
		const FDrawItemSortKey &k = keys[i];
		tmp[counts[k.clampmode * 256 + k.lightlevel]++] = k;
	}

	// Second pass: texture. Give each texture its rank.
	unsigned int hashsize = 64;
	while (hashsize < n * 2) hashsize <<= 1;
	hashkeys.Resize(hashsize);
	hashranks.Resize(hashsize);
	memset(&hashkeys[0], 0, hashsize * sizeof(FMaterial *));
	const unsigned int mask = hashsize - 1;
	textures.Clear();
	bool hasnull = false;
	for (unsigned int i = 0; i < n; i++)
	{
		FMaterial *tex = tmp[i].tex;
		if (tex == NULL)
		{
			hasnull = true;
			continue;
		}
		unsigned int h = (unsigned int)(((size_t)tex >> 4) * 2654435761u) & mask;
		while (hashkeys[h] != NULL && hashkeys[h] != tex) h = (h + 1) & mask;
		if (hashkeys[h] == NULL)
		{
			hashkeys[h] = tex;
			textures.Push(tex);
		}
	}
	std::sort(&textures[0], &textures[0] + textures.Size(), IsTextureBefore);
	const unsigned int first = hasnull ? 1 : 0;	// NULL is always the lowest
	for (unsigned int i = 0; i < textures.Size(); i++)
	{
		FMaterial *tex = textures[i];
		unsigned int h = (unsigned int)(((size_t)tex >> 4) * 2654435761u) & mask;
		while (hashkeys[h] != tex) h = (h + 1) & mask;
		hashranks[h] = i + first;
	}

	const unsigned int numranks = textures.Size() + first;
	counts.Resize(numranks);
	memset(&counts[0], 0, numranks * sizeof(unsigned int));
	static TArray<unsigned int> ranks;
	ranks.Resize(n);
	for (unsigned int i = 0; i < n; i++)
	{
		FMaterial *tex = tmp[i].tex;
		unsigned int rank = 0;
		if (tex != NULL)
		{
			unsigned int h = (unsigned int)(((size_t)tex >> 4) * 2654435761u) & mask;
			while (hashkeys[h] != tex) h = (h + 1) & mask;
			rank = hashranks[h];
		}
		ranks[i] = rank;
		counts[rank]++;
	}
	sum = 0;
	for (unsigned int i = 0; i < numranks; i++)
	{
		const unsigned int c = counts[i];
		counts[i] = sum;
		sum += c;
	}
	for (unsigned int i = 0; i < n; i++)
	{
		keys[counts[ranks[i]]++] = tmp[i];
	}
	return true;
}

void GLDrawList::Sort()
{
	static TArray<FDrawItemSortKey> keys;
	static TArray<GLDrawItem> sorteditems;

	if (drawitems.Size() > 1 && gl_sort_textures)
	{
		// Get everything that's needed for sorting first. This is a lot faster
		// than having to look it up for each comparison.
		keys.Resize(drawitems.Size());
		for (unsigned int i = 0; i < drawitems.Size(); i++)
		{
			FDrawItemSortKey &key = keys[i];
			const int index = drawitems[i].index;

			key.tex = NULL;
			key.clampmode = key.lightlevel = 0;
			key.index = i;
			switch(drawitems[i].rendertype)
			{
			case GLDIT_FLAT:
				key.tex = flats[index].gltexture;
				key.lightlevel = flats[index].lightlevel;
				break;

			case GLDIT_WALL:
				key.tex = walls[index].gltexture;
				key.clampmode = walls[index].flags & 3;
				key.lightlevel = walls[index].lightlevel;
				break;

			case GLDIT_SPRITE:
				key.tex = sprites[index].gltexture;
				key.clampmode = 4;
				key.lightlevel = sprites[index].lightlevel;
				break;

			case GLDIT_PIECE:
			case GLDIT_LITPIECE:
				{
					const FLevelPiece &piece = gl_LevelCache.GetPiece(index);
					key.tex = piece.texture;
					key.clampmode = piece.clampmode;
					key.lightlevel = piece.lightlevel;
				}
				break;
			case GLDIT_POLY: break;
			}
		}
		if (!SortDrawItemKeys(keys)) std::sort(&keys[0], &keys[0] + keys.Size());

		sorteditems.Clear();
		for (unsigned int i = 0; i < keys.Size(); i++)
		{
			sorteditems.Push(drawitems[keys[i].index]);
		}
		memcpy(&drawitems[0], &sorteditems[0], drawitems.Size() * sizeof(drawitems[0]));
	}
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::AddWall(GLWall * wall)
{
	//@sync-drawinfo
	drawitems.Push(GLDrawItem(GLDIT_WALL,walls.Push(*wall)));
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::AddFlat(GLFlat * flat)
{
	//@sync-drawinfo
	drawitems.Push(GLDrawItem(GLDIT_FLAT,flats.Push(*flat)));
}

//==========================================================================
//
//
//
//==========================================================================
void GLDrawList::AddSprite(GLSprite * sprite)
{	
	//@sync-drawinfo
	drawitems.Push(GLDrawItem(GLDIT_SPRITE,sprites.Push(*sprite)));
}


//==========================================================================
//
// Try to reuse the lists as often as possible as they contain resources that
// are expensive to create and delete.
//
//==========================================================================

FDrawInfo *FDrawInfoList::GetNew()
{
	if (mList.Size() > 0)
	{
		FDrawInfo *di;
		mList.Pop(di);
		return di;
	}
	return new FDrawInfo;
}

void FDrawInfoList::Release(FDrawInfo * di)
{
	di->ClearBuffers();
	mList.Push(di);
}

static FDrawInfoList di_list;

//==========================================================================
//
//
//
//==========================================================================

FDrawInfo::FDrawInfo()
{
	next = NULL;
}

FDrawInfo::~FDrawInfo()
{
	ClearBuffers();
}


//==========================================================================
//
// Sets up a new drawinfo struct
//
//==========================================================================
void FDrawInfo::StartDrawInfo()
{
	FDrawInfo *di=di_list.GetNew();
	di->StartScene();
}

void FDrawInfo::StartScene()
{
	ClearBuffers();

	sectorrenderflags.Resize(numsectors);
	ss_renderflags.Resize(numsubsectors);
	no_renderflags.Resize(numsubsectors);

	memset(&sectorrenderflags[0], 0, numsectors*sizeof(sectorrenderflags[0]));
	memset(&ss_renderflags[0], 0, numsubsectors*sizeof(ss_renderflags[0]));
	memset(&no_renderflags[0], 0, numnodes*sizeof(no_renderflags[0]));

	next=gl_drawinfo;
	gl_drawinfo=this;
	for(int i=0;i<GLDL_TYPES;i++) drawlists[i].Reset();
}

//==========================================================================
//
//
//
//==========================================================================
void FDrawInfo::EndDrawInfo()
{
	FDrawInfo * di = gl_drawinfo;

	for(int i=0;i<GLDL_TYPES;i++) di->drawlists[i].Reset();
	gl_drawinfo=di->next;
	di_list.Release(di);
}


//==========================================================================
//
// Flood gaps with the back side's ceiling/floor texture
// This requires a stencil because the projected plane interferes with
// the depth buffer
//
//==========================================================================

void FDrawInfo::SetupFloodStencil(wallseg * ws)
{
	int recursion = GLPortal::GetRecursion();

	// Create stencil 
	gl_State.StencilFunc(GL_EQUAL, recursion);		// create stencil
	gl_State.StencilOp(GL_KEEP,GL_KEEP,GL_INCR);		// increment stencil of valid pixels
	gl_State.ColorMask(false);						// don't write to the graphics buffer
	gl_RenderState.EnableTexture(false);
	gl_Batch.Color(1,1,1);
	gl_State.Enable(GL_DEPTH_TEST);
	gl_State.DepthMask(true);

	gl_RenderState.Apply();
	gl_Batch.BeginPrimitive(GL_TRIANGLE_FAN);
	gl_Batch.Vertex(ws->x1, ws->z1, ws->y1);
	gl_Batch.Vertex(ws->x1, ws->z2, ws->y1);
	gl_Batch.Vertex(ws->x2, ws->z2, ws->y2);
	gl_Batch.Vertex(ws->x2, ws->z1, ws->y2);
	gl_Batch.EndPrimitive();

	gl_State.StencilFunc(GL_EQUAL, recursion+1);		// draw sky into stencil
	gl_State.StencilOp(GL_KEEP,GL_KEEP,GL_KEEP);		// this stage doesn't modify the stencil

	gl_State.ColorMask(true);						// don't write to the graphics buffer
	gl_RenderState.EnableTexture(true);
	gl_State.Disable(GL_DEPTH_TEST);
	gl_State.DepthMask(false);
}

void FDrawInfo::ClearFloodStencil(wallseg * ws)
{
	int recursion = GLPortal::GetRecursion();

	gl_State.StencilOp(GL_KEEP,GL_KEEP,GL_DECR);
	gl_RenderState.EnableTexture(false);
	gl_State.ColorMask(false);						// don't write to the graphics buffer
	gl_Batch.Color(1,1,1);

	gl_RenderState.Apply();
	gl_Batch.BeginPrimitive(GL_TRIANGLE_FAN);
	gl_Batch.Vertex(ws->x1, ws->z1, ws->y1);
	gl_Batch.Vertex(ws->x1, ws->z2, ws->y1);
	gl_Batch.Vertex(ws->x2, ws->z2, ws->y2);
	gl_Batch.Vertex(ws->x2, ws->z1, ws->y2);
	gl_Batch.EndPrimitive();

	// restore old stencil op.
	gl_State.StencilOp(GL_KEEP,GL_KEEP,GL_KEEP);
	gl_State.StencilFunc(GL_EQUAL, recursion);
	gl_RenderState.EnableTexture(true);
	gl_State.ColorMask(true);
	gl_State.Enable(GL_DEPTH_TEST);
	gl_State.DepthMask(true);
}

//==========================================================================
//
// Draw the plane segment into the gap
//
//==========================================================================
void FDrawInfo::DrawFloodedPlane(wallseg * ws, float planez, sector_t * sec, bool ceiling)
{
	GLSectorPlane plane;
	int lightlevel;
	FColormap Colormap;
	FMaterial * gltexture;

	plane.GetFromSector(sec, ceiling);

	gltexture=FMaterial::ValidateTexture(plane.texture, true);
	if (!gltexture) return;

	if (gl_fixedcolormap) 
	{
		Colormap.GetFixedColormap();
		lightlevel=255;
	}
	else
	{
		Colormap=sec->ColorMap;
		if (gltexture->tex->isFullbright())
		{
			Colormap.LightColor.r = Colormap.LightColor.g = Colormap.LightColor.b = 0xff;
			lightlevel=255;
		}
		else lightlevel=abs(ceiling? sec->GetCeilingLight() : sec->GetFloorLight());
	}

	int rel = getExtraLight();
	gl_SetColor(lightlevel, rel, &Colormap, 1.0f);
	gl_SetFog(lightlevel, rel, &Colormap, false);
	gltexture->Bind(Colormap.colormap);

	float fviewx = FIXED2FLOAT(viewx);
	float fviewy = FIXED2FLOAT(viewy);
	float fviewz = FIXED2FLOAT(viewz);

	gl_RenderState.Apply();

	bool pushed = gl_SetPlaneTextureRotation(&plane, gltexture);

	gl_Batch.BeginPrimitive(GL_TRIANGLE_FAN);
	float prj_fac1 = (planez-fviewz)/(ws->z1-fviewz);
	float prj_fac2 = (planez-fviewz)/(ws->z2-fviewz);

	float px1 = fviewx + prj_fac1 * (ws->x1-fviewx);
	float py1 = fviewy + prj_fac1 * (ws->y1-fviewy);

	float px2 = fviewx + prj_fac2 * (ws->x1-fviewx);
	float py2 = fviewy + prj_fac2 * (ws->y1-fviewy);

	float px3 = fviewx + prj_fac2 * (ws->x2-fviewx);
	float py3 = fviewy + prj_fac2 * (ws->y2-fviewy);

	float px4 = fviewx + prj_fac1 * (ws->x2-fviewx);
	float py4 = fviewy + prj_fac1 * (ws->y2-fviewy);

	gl_Batch.TexCoord(px1 / 64, -py1 / 64);
	gl_Batch.Vertex(px1, planez, py1);

	gl_Batch.TexCoord(px2 / 64, -py2 / 64);
	gl_Batch.Vertex(px2, planez, py2);

	gl_Batch.TexCoord(px3 / 64, -py3 / 64);
	gl_Batch.Vertex(px3, planez, py3);

	gl_Batch.TexCoord(px4 / 64, -py4 / 64);
	gl_Batch.Vertex(px4, planez, py4);

	gl_Batch.EndPrimitive();

	if (pushed)
	{
		gl_State.PopMatrix();
		gl_State.MatrixMode(GL_MODELVIEW);
	}
}

//==========================================================================
//
//
//
//==========================================================================

void FDrawInfo::FloodUpperGap(seg_t * seg)
{
	wallseg ws;
	sector_t ffake, bfake;
	sector_t * fakefsector = gl_FakeFlat(seg->frontsector, &ffake, true);
	sector_t * fakebsector = gl_FakeFlat(seg->backsector, &bfake, false);

	vertex_t * v1, * v2;

	// Although the plane can be sloped this code will only be called
	// when the edge itself is not.
	fixed_t backz = fakebsector->ceilingplane.ZatPoint(seg->v1);
	fixed_t frontz = fakefsector->ceilingplane.ZatPoint(seg->v1);

	if (fakebsector->GetTexture(sector_t::ceiling)==skyflatnum) return;
	if (backz < viewz) return;

	if (seg->sidedef == seg->linedef->sidedef[0])
	{
		v1=seg->linedef->v1;
		v2=seg->linedef->v2;
	}
	else
	{
		v1=seg->linedef->v2;
		v2=seg->linedef->v1;
	}

	ws.x1= FIXED2FLOAT(v1->x);
	ws.y1= FIXED2FLOAT(v1->y);
	ws.x2= FIXED2FLOAT(v2->x);
	ws.y2= FIXED2FLOAT(v2->y);

	ws.z1= FIXED2FLOAT(frontz);
	ws.z2= FIXED2FLOAT(backz);

	// Step1: Draw a stencil into the gap
	SetupFloodStencil(&ws);

	// Step2: Project the ceiling plane into the gap
	DrawFloodedPlane(&ws, ws.z2, fakebsector, true);

	// Step3: Delete the stencil
	ClearFloodStencil(&ws);
}

//==========================================================================
//
//
//
//==========================================================================

void FDrawInfo::FloodLowerGap(seg_t * seg)
{
	wallseg ws;
	sector_t ffake, bfake;
	sector_t * fakefsector = gl_FakeFlat(seg->frontsector, &ffake, true);
	sector_t * fakebsector = gl_FakeFlat(seg->backsector, &bfake, false);

	vertex_t * v1, * v2;

	// Although the plane can be sloped this code will only be called
	// when the edge itself is not.
	fixed_t backz = fakebsector->floorplane.ZatPoint(seg->v1);
	fixed_t frontz = fakefsector->floorplane.ZatPoint(seg->v1);


	if (fakebsector->GetTexture(sector_t::floor) == skyflatnum) return;
	if (fakebsector->GetPlaneTexZ(sector_t::floor) > viewz) return;

	if (seg->sidedef == seg->linedef->sidedef[0])
	{
		v1=seg->linedef->v1;
		v2=seg->linedef->v2;
	}
	else
	{
		v1=seg->linedef->v2;
		v2=seg->linedef->v1;
	}

	ws.x1= FIXED2FLOAT(v1->x);
	ws.y1= FIXED2FLOAT(v1->y);
	ws.x2= FIXED2FLOAT(v2->x);
	ws.y2= FIXED2FLOAT(v2->y);

	ws.z2= FIXED2FLOAT(frontz);
	ws.z1= FIXED2FLOAT(backz);

	// Step1: Draw a stencil into the gap
	SetupFloodStencil(&ws);

	// Step2: Project the ceiling plane into the gap
	DrawFloodedPlane(&ws, ws.z1, fakebsector, false);

	// Step3: Delete the stencil
	ClearFloodStencil(&ws);
}
