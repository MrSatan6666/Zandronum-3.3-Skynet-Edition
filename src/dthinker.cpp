/*
** dthinker.cpp
** Implements the base class for almost anything in a level that might think
**
**---------------------------------------------------------------------------
** Copyright 1998-2006 Randy Heit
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

// [BB] network.h has to be included before stats.h under Linux.
// The reason should be investigated.
#include "network.h"

#include "dthinker.h"
#include "prefetch.h"
#include "stats.h"
#include "p_local.h"
#include "statnums.h"
#include "i_system.h"
#include "doomerrors.h"
#include "farchive.h"
// [BB] New #includes.
#include "cl_demo.h"
#include "doomstat.h"
#include "c_dispatch.h"
#include "templates.h"
#include <chrono>
#include <unordered_map>
#include "p_acs.h"
#include "thingdef/thingdef.h"
#ifndef NO_GL
#include "gl/dynlights/gl_dynlight.h"
#endif


static cycle_t ThinkCycles;

IMPLEMENT_CLASS (DThinker)

DThinker *NextToThink;

FThinkerList DThinker::Thinkers[MAX_STATNUM+2];
FThinkerList DThinker::FreshThinkers[MAX_STATNUM+1];
bool DThinker::bSerialOverride = false;

static unsigned long long ThinkerListSeq;

void FThinkerList::AddTail(DThinker *thinker)
{
	assert(thinker->PrevThinker == NULL && thinker->NextThinker == NULL);
	{
		// See DThinker::ListOrder. The iterator goes from STAT_FIRST_THINKING
		// to MAX_STATNUM, each statnum's list first and then its fresh list.
		int stat = -1, fresh = 0;
		if (this >= &DThinker::Thinkers[0] && this < &DThinker::Thinkers[MAX_STATNUM + 2]) stat = int(this - DThinker::Thinkers);
		else if (this >= &DThinker::FreshThinkers[0] && this < &DThinker::FreshThinkers[MAX_STATNUM + 1]) stat = int(this - DThinker::FreshThinkers), fresh = 1;
		thinker->ListOrder = (stat >= STAT_FIRST_THINKING && stat <= MAX_STATNUM) ? (stat - STAT_FIRST_THINKING) * 2 + fresh : -1;
		thinker->ListSeq = ++ThinkerListSeq;
	}
	assert(!(thinker->ObjectFlags & OF_EuthanizeMe));
	if (Sentinel == NULL)
	{
		Sentinel = new DThinker(DThinker::NO_LINK);
		Sentinel->ObjectFlags |= OF_Sentinel;
		Sentinel->NextThinker = Sentinel;
		Sentinel->PrevThinker = Sentinel;
		GC::WriteBarrier(Sentinel);
	}
	DThinker *tail = Sentinel->PrevThinker;
	assert(tail->NextThinker == Sentinel);
	thinker->PrevThinker = tail;
	thinker->NextThinker = Sentinel;
	tail->NextThinker = thinker;
	Sentinel->PrevThinker = thinker;
	GC::WriteBarrier(thinker, tail);
	GC::WriteBarrier(thinker, Sentinel);
	GC::WriteBarrier(tail, thinker);
	GC::WriteBarrier(Sentinel, thinker);
}

DThinker *FThinkerList::GetHead() const
{
	if (Sentinel == NULL || Sentinel->NextThinker == Sentinel)
	{
		return NULL;
	}
	assert(Sentinel->NextThinker->PrevThinker == Sentinel);
	return Sentinel->NextThinker;
}

DThinker *FThinkerList::GetTail() const
{
	if (Sentinel == NULL || Sentinel->PrevThinker == Sentinel)
	{
		return NULL;
	}
	return Sentinel->PrevThinker;
}

bool FThinkerList::IsEmpty() const
{
	return Sentinel == NULL || Sentinel->NextThinker == NULL;
}

void DThinker::SaveList(FArchive &arc, DThinker *node)
{
	if (node != NULL)
	{
		while (!(node->ObjectFlags & OF_Sentinel))
		{
			assert(node->NextThinker != NULL && !(node->NextThinker->ObjectFlags & OF_EuthanizeMe));
			arc << node;
			node = node->NextThinker;
		}
	}
}

void DThinker::SerializeAll(FArchive &arc, bool hubLoad)
{
	DThinker *thinker;
	BYTE stat;
	int statcount;
	int i;

	// Save lists of thinkers, but not by storing the first one and letting
	// the archiver catch the rest. (Which leads to buttloads of recursion
	// and makes the file larger.) Instead, we explicitly save each thinker
	// in sequence. When restoring an archive, we also have to maintain
	// the thinker lists here instead of relying on the archiver to do it
	// for us.

	if (arc.IsStoring())
	{
		for (statcount = i = 0; i <= MAX_STATNUM; i++)
		{
			statcount += (!Thinkers[i].IsEmpty() || !FreshThinkers[i].IsEmpty());
		}
		arc << statcount;
		for (i = 0; i <= MAX_STATNUM; i++)
		{
			if (!Thinkers[i].IsEmpty() || !FreshThinkers[i].IsEmpty())
			{
				stat = i;
				arc << stat;
				SaveList(arc, Thinkers[i].GetHead());
				SaveList(arc, FreshThinkers[i].GetHead());
				thinker = NULL;
				arc << thinker;		// Save a final NULL for this list
			}
		}
	}
	else
	{
		if (hubLoad)
			DestroyMostThinkers();
		else
			DestroyAllThinkers();

		// Prevent the constructor from inserting thinkers into a list.
		bSerialOverride = true;

		try
		{
			arc << statcount;
			while (statcount > 0)
			{
				arc << stat << thinker;
				while (thinker != NULL)
				{
					// This may be a player stored in their ancillary list. Remove
					// them first before inserting them into the new list.
					if (thinker->NextThinker != NULL)
					{
						thinker->Remove();
					}
					// Thinkers with the OF_JustSpawned flag set go in the FreshThinkers
					// list. Anything else goes in the regular Thinkers list.
					if (thinker->ObjectFlags & OF_EuthanizeMe)
					{
						// This thinker was destroyed during the loading process. Do
						// not link it in to any list.
					}
					else if (thinker->ObjectFlags & OF_JustSpawned)
					{
						FreshThinkers[stat].AddTail(thinker);
					}
					else
					{
						Thinkers[stat].AddTail(thinker);
					}
					arc << thinker;
				}
				statcount--;
			}
		}
		catch (class CDoomError &)
		{
			bSerialOverride = false;
			DestroyAllThinkers();
			throw;
		}
		bSerialOverride = false;
	}
}

DThinker::DThinker (int statnum) throw()
{
	Asleep = false;
	NextThinker = NULL;
	PrevThinker = NULL;
	if (bSerialOverride)
	{ // The serializer will insert us into the right list
		return;
	}

	ObjectFlags |= OF_JustSpawned;
	if ((unsigned)statnum > MAX_STATNUM)
	{
		statnum = MAX_STATNUM;
	}
	FreshThinkers[statnum].AddTail (this);
}

DThinker::DThinker(no_link_type foo) throw()
{
	Asleep = false;
	foo;	// Avoid unused argument warnings.
}

DThinker::~DThinker ()
{
	assert(NextThinker == NULL && PrevThinker == NULL);
}

void DThinker::Destroy ()
{
	assert((NextThinker != NULL && PrevThinker != NULL) ||
		   (NextThinker == NULL && PrevThinker == NULL));
	if (NextThinker != NULL)
	{
		Remove();
	}
	Super::Destroy();
}

void DThinker::Remove()
{
	if (this == NextToThink)
	{
		NextToThink = NextThinker;
	}
	DThinker *prev = PrevThinker;
	DThinker *next = NextThinker;
	assert(prev != NULL && next != NULL);
	assert((ObjectFlags & OF_Sentinel) || (prev != this && next != this));
	assert(prev->NextThinker == this);
	assert(next->PrevThinker == this);
	prev->NextThinker = next;
	next->PrevThinker = prev;
	GC::WriteBarrier(prev, next);
	GC::WriteBarrier(next, prev);
	NextThinker = NULL;
	PrevThinker = NULL;
}

void DThinker::PostBeginPlay ()
{
}

DThinker *DThinker::FirstThinker (int statnum)
{
	DThinker *node;

	if ((unsigned)statnum > MAX_STATNUM)
	{
		statnum = MAX_STATNUM;
	}
	node = Thinkers[statnum].GetHead();
	if (node == NULL)
	{
		node = FreshThinkers[statnum].GetHead();
		if (node == NULL)
		{
			return NULL;
		}
	}
	return node;
}

void DThinker::ChangeStatNum (int statnum)
{
	FThinkerList *list;

	// This thinker should already be in a list; verify that.
	assert(NextThinker != NULL && PrevThinker != NULL);

	if ((unsigned)statnum > MAX_STATNUM)
	{
		statnum = MAX_STATNUM;
	}
	Remove();
	if ((ObjectFlags & OF_JustSpawned) && statnum >= STAT_FIRST_THINKING)
	{
		list = &FreshThinkers[statnum];
	}
	else
	{
		list = &Thinkers[statnum];
	}
	list->AddTail(this);
}

// Mark the first thinker of each list
void DThinker::MarkRoots()
{
	for (int i = 0; i <= MAX_STATNUM; ++i)
	{
		GC::Mark(Thinkers[i].Sentinel);
		GC::Mark(FreshThinkers[i].Sentinel);
	}
	GC::Mark(Thinkers[MAX_STATNUM+1].Sentinel);
}

// Destroy every thinker
void DThinker::DestroyAllThinkers ()
{
	int i;

	for (i = 0; i <= MAX_STATNUM; i++)
	{
		if (i != STAT_TRAVELLING)
		{
			DestroyThinkersInList (Thinkers[i]);
			DestroyThinkersInList (FreshThinkers[i]);
		}
	}
	DestroyThinkersInList (Thinkers[MAX_STATNUM+1]);
	GC::FullGC();
}

// Destroy all thinkers except for player-controlled actors
// Players are simply removed from the list of thinkers and
// will be added back after serialization is complete.
void DThinker::DestroyMostThinkers ()
{
	int i;

	for (i = 0; i <= MAX_STATNUM; i++)
	{
		if (i != STAT_TRAVELLING)
		{
			DestroyMostThinkersInList (Thinkers[i], i);
			DestroyMostThinkersInList (FreshThinkers[i], i);
		}
	}
	GC::FullGC();
}

void DThinker::DestroyThinkersInList (FThinkerList &list)
{
	if (list.Sentinel != NULL)
	{
		for (DThinker *node = list.Sentinel->NextThinker; node != list.Sentinel; node = list.Sentinel->NextThinker)
		{
			assert(node != NULL);
			node->Destroy();
		}
		list.Sentinel->Destroy();
		list.Sentinel = NULL;
	}
}

void DThinker::DestroyMostThinkersInList (FThinkerList &list, int stat)
{
	if (stat != STAT_PLAYER)
	{
		DestroyThinkersInList (list);
	}
	else if (list.Sentinel != NULL)
	{ // If it's a voodoo doll, destroy it. Otherwise, simply remove
	  // it from the list. G_FinishTravel() will find it later from
	  // a players[].mo link and destroy it then, after copying various
	  // information to a new player.
		for (DThinker *probe = list.Sentinel->NextThinker; probe != list.Sentinel; probe = list.Sentinel->NextThinker)
		{
			if (!probe->IsKindOf(RUNTIME_CLASS(APlayerPawn)) ||		// <- should not happen
				static_cast<AActor *>(probe)->player == NULL ||
				static_cast<AActor *>(probe)->player->mo != probe)
			{
				probe->Destroy();
			}
			else
			{
				probe->Remove();
				// Technically, this doesn't need to be in any list now, since
				// it's only going to be found later and destroyed before ever
				// needing to tick again, but by moving it to a separate list,
				// I can keep my debug assertions that all thinkers are either
				// euthanizing or in a list.
				Thinkers[MAX_STATNUM+1].AddTail(probe);
			}
		}
	}
}

// The thinkers of the last tic in the order they were ticked, to know which ones
// will most likely come next. They may be gone by now, so these must never be
// accessed. They're only good for asking for their memory ahead of time, and it
// doesn't matter if that's wrong.
static TArray<size_t> ThinkerOrder[2];	// this tic's and last tic's, plus one of these:
enum
{
	THINKER_ASLEEP = 1,
	THINKER_QUICK = 2,		// it ticked, but had next to nothing to do
	THINKER_BITS = 3
};
bool DThinker::TickedQuickly;
static int ThisOrder;
static unsigned int LastOrderPos;

//==========================================================================
//
// See FThinkProfile
//
//==========================================================================

bool ThinkProfiling;

struct FThinkCost
{
	long long Time = 0;		// ns
	unsigned Count = 0;
};
enum { THINKPROFILE_TICS = 35 };

static std::unordered_map<const void *, FThinkCost> ThinkCosts[3];		// by FThinkProfile::EKind
static long long ThinkNested;	// what the current scope must not count, because it was in another one
static int ThinkProfileTics, ThinkProfileThinkers;
static double ThinkProfileTotal, ThinkProfileMax, ThinkProfileGC;
static FString ThinkProfileText;

static long long ThinkProfileTime()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void FThinkProfile::FScope::Start()
{
	OuterNested = ThinkNested;
	ThinkNested = 0;
	StartTime = ThinkProfileTime();
}

void FThinkProfile::FScope::End()
{
	const long long time = ThinkProfileTime() - StartTime;
	FThinkCost &cost = ThinkCosts[Kind][Key];
	cost.Count++;
	if (Kind == THING)
	{
		cost.Time += time;
		ThinkNested = OuterNested;
	}
	else
	{
		cost.Time += time - ThinkNested;
		ThinkNested = OuterNested + time;
	}
}

void P_CallProfiled(actionf_p func, AActor *self, AActor *stateowner, FState *state, int parameters, StateCallData *statecall)
{
	FThinkProfile::FScope profile (FThinkProfile::FUNCTION, (const void *)func);
	func(self, stateowner, state, parameters, statecall);
}

static void ClearThinkProfile()
{
	for (int i = 0; i < 3; i++) ThinkCosts[i].clear();
	ThinkNested = 0;
	ThinkProfileTics = ThinkProfileThinkers = 0;
	ThinkProfileTotal = ThinkProfileMax = ThinkProfileGC = 0;
}

static void AppendThinkCosts(FString &out, int kind, unsigned max)
{
	struct FItem
	{
		const void *key;
		FThinkCost cost;
		static int Compare(const void *a, const void *b)
		{
			const long long x = ((const FItem *)a)->cost.Time, y = ((const FItem *)b)->cost.Time;
			return x < y ? 1 : x > y ? -1 : 0;
		}
	};
	TArray<FItem> items;
	for (auto &it : ThinkCosts[kind])
	{
		FItem item = { it.first, it.second };
		items.Push(item);
	}
	if (items.Size() == 0) return;
	qsort(&items[0], items.Size(), sizeof(FItem), FItem::Compare);
	for (unsigned i = 0; i < items.Size() && i < max; i++)
	{
		FString name;
		if (kind == FThinkProfile::THING) name = ((const PClass *)items[i].key)->TypeName.GetChars();
		else if (kind == FThinkProfile::FUNCTION) name = FindFunctionName((actionf_p)items[i].key);
		else name = ACS_GetScriptName((int)(intptr_t)items[i].key);
		out.AppendFormat("  %6.2f ms %6.0f x  %s\n", items[i].cost.Time * 1e-6 / ThinkProfileTics, (double)items[i].cost.Count / ThinkProfileTics, name.GetChars());
	}
}

static void MakeThinkProfileText(FString &out, unsigned max)
{
	if (ThinkProfileTics == 0) return;
	out.Format("Think times per tic: %.1f ms (longest %.1f), %d thinkers, cleaning up memory %.2f ms\n",
		ThinkProfileTotal / ThinkProfileTics, ThinkProfileMax, ThinkProfileThinkers / ThinkProfileTics, ThinkProfileGC / ThinkProfileTics);
	out += "All that these things do:\n";
	AppendThinkCosts(out, FThinkProfile::THING, max);
	out += "Functions (part of the above):\n";
	AppendThinkCosts(out, FThinkProfile::FUNCTION, max);
	if (ThinkCosts[FThinkProfile::SCRIPT].size() > 0)
	{
		out += "Scripts:\n";
		AppendThinkCosts(out, FThinkProfile::SCRIPT, max);
	}
}

static FString ThinkProfileLongText;

ADD_STAT (thinktimes)
{
	return ThinkProfileText;
}

// The same as text that can be copied, with more lines.
CCMD (dumpthinktimes)
{
	if (ThinkProfileLongText.Len() == 0) Printf("Turn on \"stat thinktimes\" first and wait a second.\n");
	else Printf("%s", ThinkProfileLongText.GetChars());
}

void DThinker::RunThinkers ()
{
	int i, count;

	static FStat *const profilestat = FStat::FindStat("thinktimes");
	ThinkProfiling = profilestat != NULL && profilestat->IsActive();
	if (!ThinkProfiling && ThinkProfileTics > 0) ClearThinkProfile();

	ThisOrder ^= 1;
	ThinkerOrder[ThisOrder].Clear ();
	LastOrderPos = 0;

	ThinkCycles.Reset();

	ThinkCycles.Clock();
	GC::StartTic ();

	// Tick every thinker left from last time
	for (i = STAT_FIRST_THINKING; i <= MAX_STATNUM; ++i)
	{
#ifndef NO_GL
		if (i == STAT_DLIGHT && Thinkers[i].GetHead () != NULL)
		{
			TickLights (&Thinkers[i]);
			continue;
		}
#endif
		TickThinkers (&Thinkers[i], NULL);
	}

	// Keep ticking the fresh thinkers until there are no new ones.
	do
	{
		count = 0;
		for (i = STAT_FIRST_THINKING; i <= MAX_STATNUM; ++i)
		{
			count += TickThinkers (&FreshThinkers[i], &Thinkers[i]);
		}
	} while (count != 0);

	ThinkCycles.Unclock();

	if (ThinkProfiling)
	{
		ThinkProfiling = false;
		const double time = ThinkCycles.TimeMS();
		ThinkProfileTotal += time;
		ThinkProfileMax = MAX(ThinkProfileMax, time);
		if (++ThinkProfileTics >= THINKPROFILE_TICS)
		{
			MakeThinkProfileText(ThinkProfileText, 8);
			MakeThinkProfileText(ThinkProfileLongText, 30);
			ClearThinkProfile();
		}
	}
}

// How much of an actor Tick() usually reads
enum { THINKER_PREFETCH = 576 };
// How much of it is enough for those with next to nothing to do (see AActor::TickQuickly)
enum { THINKER_PREFETCH_REST = 256 };
// How many thinkers to look ahead for that
enum { THINKER_LOOKAHEAD = 6 };
enum { THINKER_LOOKAHEAD_ASLEEP = 24 };

static inline void PrefetchThinkers (const void *node, bool asleep)
{
	enum { SEARCH = 16 };
	const TArray<size_t> &LastOrder = ThinkerOrder[ThisOrder ^ 1];
	const unsigned int size = LastOrder.Size ();

	ThinkerOrder[ThisOrder].Push ((size_t)node | (asleep ? 1 : 0));
	// Skip those that are gone. If this one is new, stay here.
	for (unsigned int i = LastOrderPos; i < size && i < LastOrderPos + SEARCH; i++)
	{
		if ((LastOrder[i] & ~(size_t)THINKER_BITS) == (size_t)node)
		{
			LastOrderPos = i + 1;
			if (i + THINKER_LOOKAHEAD < size && !(LastOrder[i + THINKER_LOOKAHEAD] & THINKER_ASLEEP))
			{
				for (size_t line = 0; line < THINKER_PREFETCH_REST; line += 64)
				{
					PREFETCH_MEMORY ((const char *)(LastOrder[i + THINKER_LOOKAHEAD] & ~(size_t)THINKER_BITS) + line);
				}
			}
			// For one that's asleep, only its DThinker part is needed. That goes much faster,
			// so it must be sooner.
			if (i + THINKER_LOOKAHEAD_ASLEEP < size && (LastOrder[i + THINKER_LOOKAHEAD_ASLEEP] & THINKER_ASLEEP))
			{
				PREFETCH_MEMORY ((const char *)(LastOrder[i + THINKER_LOOKAHEAD_ASLEEP] & ~(size_t)THINKER_BITS));
				PREFETCH_MEMORY ((const char *)(LastOrder[i + THINKER_LOOKAHEAD_ASLEEP] & ~(size_t)THINKER_BITS) + sizeof(DThinker) - 1);
			}
			break;
		}
	}
}

// If this comes next and was asleep last tic or had next to nothing to do. Then what PrefetchThinkers
// has asked for is enough.
static inline bool WasQuick (const void *node)
{
	const TArray<size_t> &LastOrder = ThinkerOrder[ThisOrder ^ 1];
	return LastOrderPos < LastOrder.Size () && LastOrder[LastOrderPos] - (size_t)node - 1 < THINKER_BITS;
}

int DThinker::TickThinkers (FThinkerList *list, FThinkerList *dest)
{
	int count = 0;
	DThinker *node = list->GetHead();

	if (node == NULL)
	{
		return 0;
	}

	while (node != list->Sentinel)
	{
		++count;
		NextToThink = node->NextThinker;
		const bool asleep = node->Asleep && dest == NULL && !(node->ObjectFlags & (OF_JustSpawned | OF_EuthanizeMe));
		const unsigned int place = ThinkerOrder[ThisOrder].Size ();
		PrefetchThinkers (node, asleep);
		if (asleep)
		{
			GC::CheckGCInTic();
			node = NextToThink;
			continue;
		}
		// Most of the time here is spent on waiting for the next thinker's
		// memory, so ask for it now. That's only a hint: it doesn't matter
		// if it's something smaller than an actor.
		if (!WasQuick (NextToThink)) for (size_t line = 0; line < THINKER_PREFETCH; line += 64)
		{
			PREFETCH_MEMORY((const char *)NextToThink + line);
		}
		if (node->ObjectFlags & OF_JustSpawned)
		{
			// Leave OF_JustSpawn set until after Tick() so the ticker can check it.
			if (dest != NULL)
			{ // Move thinker from this list to the destination list
				node->Remove();
				dest->AddTail(node);
			}
			node->PostBeginPlay();
		}
		else if (dest != NULL)
		{
			I_Error("There is a thinker in the fresh list that has already ticked.\n");
		}

		if (!(node->ObjectFlags & OF_EuthanizeMe))
		{ // Only tick thinkers not scheduled for destruction
			// [BC] Don't tick the consoleplayer's actor in client
			// mode, because that's done in the main prediction function
			if (( NETWORK_InClientMode() == false ) ||
				( node != static_cast<DThinker *>( players[consoleplayer].mo )))
			{
				FThinkProfile::FScope profile (FThinkProfile::THING, ThinkProfiling ? node->GetClass () : NULL);
				TickedQuickly = false;
				node->Tick();
				if (TickedQuickly) ThinkerOrder[ThisOrder][place] |= THINKER_QUICK;
			}
			node->ObjectFlags &= ~OF_JustSpawned;
			if (ThinkProfiling)
			{
				// Reading the clock isn't free, so only do it if there's something to measure.
				if (GC::NeedStepInTic())
				{
					const long long start = ThinkProfileTime ();
					GC::CheckGCInTic();
					ThinkProfileGC += (ThinkProfileTime () - start) * 1e-6;
				}
				ThinkProfileThinkers++;
			}
			else GC::CheckGCInTic();
		}
		node = NextToThink;
	}
	return count;
}

#ifndef NO_GL
// The same as TickThinkers for the dynamic lights. There's one for each fireball, puff and so
// on, which can be tens of thousands. Unlike other thinkers, one of them never removes or adds
// another one, so it's known in advance which ones come next.
void DThinker::TickLights (FThinkerList *list)
{
	enum { LOOKAHEAD_NODE = 32, LOOKAHEAD_LIGHT = 12, LOOKAHEAD_TARGET = 5, SEARCH = 16 };
	static TArray<DThinker *> Lists[2];
	static int This;

	const TArray<DThinker *> &last = Lists[This];
	This ^= 1;
	TArray<DThinker *> &lights = Lists[This];
	unsigned int lastpos = 0;

	lights.Clear ();
	for (DThinker *node = list->GetHead (); node != list->Sentinel; node = node->NextThinker)
	{
		// Most of them were there last tic, too, in the same order.
		if (lastpos + LOOKAHEAD_NODE < last.Size ())
		{
			PREFETCH_MEMORY (&last[lastpos + LOOKAHEAD_NODE]->NextThinker);
		}
		for (unsigned int i = lastpos; i < last.Size () && i < lastpos + SEARCH; i++)
		{
			if (last[i] == node)
			{
				lastpos = i + 1;
				break;
			}
		}
		// Should there ever be something else in this list, leave all of it to TickThinkers.
		if (!node->IsKindOf (RUNTIME_CLASS (ADynamicLight)))
		{
			lights.Clear ();
			TickThinkers (list, NULL);
			return;
		}
		lights.Push (node);
	}

	const unsigned int count = lights.Size ();
	if (count == 0) return;
	// They're measured as a whole. Doing that for each would take longer than ticking them.
	const long long start = ThinkProfiling ? ThinkProfileTime () : 0;
	for (unsigned int i = 0; i < count; i++)
	{
		if (i + LOOKAHEAD_LIGHT < count) static_cast<ADynamicLight *> (lights[i + LOOKAHEAD_LIGHT])->PrefetchLight ();
		if (i + LOOKAHEAD_TARGET < count) static_cast<ADynamicLight *> (lights[i + LOOKAHEAD_TARGET])->PrefetchTarget ();

		DThinker *node = lights[i];
		NextToThink = node->NextThinker;
		if (node->ObjectFlags & OF_JustSpawned) node->PostBeginPlay ();
		if (!(node->ObjectFlags & OF_EuthanizeMe))
		{
			node->Tick ();
			node->ObjectFlags &= ~OF_JustSpawned;
			GC::CheckGCInTic ();
		}
	}
	if (ThinkProfiling)
	{
		FThinkCost &cost = ThinkCosts[FThinkProfile::THING][RUNTIME_CLASS (ADynamicLight)];
		cost.Time += ThinkProfileTime () - start;
		cost.Count += count;
		ThinkProfileThinkers += count;
	}
}
#endif

void DThinker::Tick ()
{
}

size_t DThinker::PropagateMark()
{
	assert(NextThinker != NULL && !(NextThinker->ObjectFlags & OF_EuthanizeMe));
	assert(PrevThinker != NULL && !(PrevThinker->ObjectFlags & OF_EuthanizeMe));
	GC::Mark(NextThinker);
	GC::Mark(PrevThinker);
	return Super::PropagateMark();
}

FThinkerIterator::FThinkerIterator (const PClass *type, int statnum)
{
	if ((unsigned)statnum > MAX_STATNUM)
	{
		m_Stat = STAT_FIRST_THINKING;
		m_SearchStats = true;
	}
	else
	{
		m_Stat = statnum;
		m_SearchStats = false;
	}
	m_ParentType = type;
	m_CurrThinker = DThinker::Thinkers[m_Stat].GetHead();
	m_SearchingFresh = false;
}

FThinkerIterator::FThinkerIterator (const PClass *type, int statnum, DThinker *prev)
{
	if ((unsigned)statnum > MAX_STATNUM)
	{
		m_Stat = STAT_FIRST_THINKING;
		m_SearchStats = true;
	}
	else
	{
		m_Stat = statnum;
		m_SearchStats = false;
	}
	m_ParentType = type;
	if (prev == NULL || (prev->NextThinker->ObjectFlags & OF_Sentinel))
	{
		Reinit();
	}
	else
	{
		m_CurrThinker = prev->NextThinker;
		m_SearchingFresh = false;
	}
}

void FThinkerIterator::Reinit ()
{
	m_CurrThinker = DThinker::Thinkers[m_Stat].GetHead();
	m_SearchingFresh = false;
}

DThinker *FThinkerIterator::Next ()
{
	if (m_ParentType == NULL)
	{
		return NULL;
	}
	do
	{
		do
		{
			if (m_CurrThinker != NULL)
			{
				while (!(m_CurrThinker->ObjectFlags & OF_Sentinel))
				{
					DThinker *thinker = m_CurrThinker;
					m_CurrThinker = thinker->NextThinker;
					if (thinker->IsKindOf(m_ParentType))
					{
						return thinker;
					}
				}
			}
			if ((m_SearchingFresh = !m_SearchingFresh))
			{
				m_CurrThinker = DThinker::FreshThinkers[m_Stat].GetHead();
			}
		} while (m_SearchingFresh);
		if (m_SearchStats)
		{
			m_Stat++;
			if (m_Stat > MAX_STATNUM)
			{
				m_Stat = STAT_FIRST_THINKING;
			}
		}
		m_CurrThinker = DThinker::Thinkers[m_Stat].GetHead();
		m_SearchingFresh = false;
	} while (m_SearchStats && m_Stat != STAT_FIRST_THINKING);
	return NULL;
}

ADD_STAT (think)
{
	FString out;
	out.Format ("Think time = %04.1f ms", ThinkCycles.TimeMS());
	return out;
}
