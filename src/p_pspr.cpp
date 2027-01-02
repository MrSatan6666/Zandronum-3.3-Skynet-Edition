
//**************************************************************************
//**
//** p_pspr.c : Heretic 2 : Raven Software, Corp.
//**
//** $RCSfile: p_pspr.c,v $
//** $Revision: 1.105 $
//** $Date: 96/01/06 03:23:35 $
//** $Author: bgokey $
//**
//**************************************************************************

// HEADER FILES ------------------------------------------------------------

#include <stdlib.h>

#include "doomdef.h"
#include "d_event.h"
#include "c_cvars.h"
#include "m_random.h"
#include "p_enemy.h"
#include "p_local.h"
#include "r_drawworld.h"
#include "s_sound.h"
#include "doomstat.h"
#include "gi.h"
#include "p_pspr.h"
#include "templates.h"
#include "thingdef/thingdef.h"
#include "g_level.h"
#include "farchive.h"
#include "d_player.h"
// [BB] New #includes.
#include "deathmatch.h"
#include "network.h"
#include "cl_demo.h"
#include "p_effect.h"
#include "sv_commands.h"
#include "unlagged.h"
#include "g_game.h"
#include "p_tick.h"
#include "cl_main.h"
#include "cl_commands.h"
#include "sv_main.h"


// MACROS ------------------------------------------------------------------

#define LOWERSPEED				FRACUNIT*6
#define RAISESPEED				FRACUNIT*6

// [CK] The minimum binary angle for autoaim to trigger against other players.
// This was determined by making a triangle from the max autoaim range (1024) by
// player radius (16) to get an angle of ~0.89 degrees. This below value is the
// binary value of this angle.
#define AUTOAIM_MINANGLE		0xA20500

// TYPES -------------------------------------------------------------------

// EXTERNAL FUNCTION PROTOTYPES --------------------------------------------

// PUBLIC FUNCTION PROTOTYPES ----------------------------------------------

// PRIVATE FUNCTION PROTOTYPES ---------------------------------------------

// EXTERNAL DATA DECLARATIONS ----------------------------------------------

// PUBLIC DATA DEFINITIONS -------------------------------------------------

// [SO] 1=Weapons states are all 1 tick
//		2=states with a function 1 tick, others 0 ticks.
// [AK] Added CVAR_GAMEPLAYSETTING.
CUSTOM_CVAR( Int, sv_fastweapons, 0, CVAR_SERVERINFO | CVAR_GAMEPLAYSETTING )
{
	if ( self >= 3 )
		self = 2;
	if ( self < 0 )
		self = 0;

	// [AK] Notify the clients about the change.
	SERVER_SettingChanged( self, false );
}

// [AK] Controls if whether weapon sprites are interpolated or not.
CVAR( Bool, cl_interpolateweapons, true, CVAR_ARCHIVE )

// [AK] CVars that control how the weapon bobs.
CVAR( Bool, cl_alwaysbob, false, CVAR_ARCHIVE )
CVAR( Bool, cl_usecustombob, false, CVAR_ARCHIVE )
CVAR( Float, cl_bobspeed, 1.0f, CVAR_ARCHIVE )
CVAR( Float, cl_bobrangex, 1.0f, CVAR_ARCHIVE )
CVAR( Float, cl_bobrangey, 1.0f, CVAR_ARCHIVE )
CVAR( Float, cl_stillbobspeed, 0.0f, CVAR_ARCHIVE )
CVAR( Float, cl_stillbobrange, 0.0f, CVAR_ARCHIVE )

// [AK] CVars that control how the weapon sways.
CVAR( Bool, cl_usecustomsway, false, CVAR_ARCHIVE )
CVAR( Float, cl_viewswayspeed, 0.0f, CVAR_ARCHIVE )
CVAR( Float, cl_motionswayspeed, 0.0f, CVAR_ARCHIVE )
CVAR( Float, cl_jumpswayspeed, 0.0f, CVAR_ARCHIVE )

// [AK] CVars that control how the weapon offsets based on the player's pitch.
CVAR( Bool, cl_usecustompitch, false, CVAR_ARCHIVE )
CVAR( Float, cl_viewpitchoffset, 0.0f, CVAR_ARCHIVE )

// [AK] Allows a different bob style to be used than what the weapon uses.
CUSTOM_CVAR( Int, cl_bobstyle, AWeapon::BobNormal, CVAR_ARCHIVE )
{
	if (self < AWeapon::BobNormal)
		self = AWeapon::BobNormal;
	else if ( self > AWeapon::BobQuake )
		self = AWeapon::BobQuake;
}

// [AK] Specifies how to sway the weapon depending on how the player looks around.
CUSTOM_CVAR( Int, cl_swaystyle, WEAPON_SWAY_NORMAL, CVAR_ARCHIVE )
{
	if (self < WEAPON_SWAY_NORMAL)
		self = WEAPON_SWAY_NORMAL;
	else if (self > WEAPON_SWAY_HORIZONTALONLY)
		self = WEAPON_SWAY_HORIZONTALONLY;
}

// [AK] Controls which parts of the player's pitch affect the offset of the weapon and how.
CUSTOM_CVAR( Int, cl_viewpitchstyle, WEAPON_PITCH_FULL, CVAR_ARCHIVE )
{
	if (self < WEAPON_PITCH_FULL)
		self = WEAPON_PITCH_FULL;
	else if (self > WEAPON_PITCH_CENTERED)
		self = WEAPON_PITCH_CENTERED;
}

// PRIVATE DATA DEFINITIONS ------------------------------------------------

static FRandom pr_wpnreadysnd ("WpnReadySnd");
static FRandom pr_gunshot ("GunShot");

// CODE --------------------------------------------------------------------

//---------------------------------------------------------------------------
//
// [AK] Returns a psprite's position on the screen when interpolated.
//
//---------------------------------------------------------------------------

TVector2<fixed_t> pspdef_t::HandleInterpolation (fixed_t bobSX, fixed_t bobSY)
{
	const int nowTick = R_DrawnTic();
	TVector2<fixed_t> result;

	if (cl_interpolateweapons)
	{
		if (nowTick > oldTick)
		{
			oldTick = nowTick;
			oldSX = nowSX;
			oldSY = nowSY;
		}

		nowSX = sx + bobSX;
		nowSY = sy + bobSY;

		result.X = oldSX + FixedMul(r_TicFrac, nowSX - oldSX);
		result.Y = oldSY + FixedMul(r_TicFrac, nowSY - oldSY);
	}
	else
	{
		result.X = sx + bobSX;
		result.Y = sy + bobSY;
	}

	return result;
}

//---------------------------------------------------------------------------
//
// Keeping the jumps of weapon states in sync
//
// A client doesn't wait for the server to fire its weapon, so it's always
// ahead of the server by the time that packets need. States that depend on
// random numbers (A_Jump) used to be up to the server alone: the client went
// on without the jump, did what the weapon doesn't do in this case, and was
// moved to the right state too late.
//
// Now both sides know the result at the same point:
// - The server handles the player's commands one by one, and moves the weapon
//   once for each. So "the client's tic" is the same number for both when
//   the weapon gets to a certain state, and random numbers are made from it.
// - The client does the jump at once and remembers it.
// - The server has the last word. It still tells the client about each jump.
//   Only if the client didn't do the same, its weapon is corrected.
// - If a packet with the player's commands is lost, the server's weapon is
//   late from then on. The server tells the client so that it can wait.
//
//---------------------------------------------------------------------------

void P_CheckWeaponFire (player_t *player);

struct FPredictedJump
{
	unsigned int Tic, Count, Changes;
	int Position;
	FState *Calling, *JumpTo;
};

// What the weapon of this client did in the last tics
struct FWeaponTic
{
	unsigned int Tic;
	const PClass *Weapon;
	FState *State[NUMPSPRITES];
	int Tics[NUMPSPRITES];
	DWORD Buttons;
	bool Ready;
};

// The states that were entered, and the items that the weapon gave or took (actions of weapons do that on both
// sides). If the client's weapon went the wrong way, these changes are taken back.
struct FWeaponCall
{
	unsigned int Tic, Changes;
	FState *State;
};

struct FWeaponItemChange
{
	unsigned int Tic;
	const PClass *Type;
	int Change;
};

struct FWeaponSync
{
	unsigned int Tic, Count;		// for random numbers: how many were made in this tic
	unsigned int LastTic;			// server: the last one that the weapon was moved in
	unsigned int CheckUntil;
	unsigned int NextAmounts;
	unsigned int SwitchTic;			// the last one that it was raised or lowered in
	bool Random, Changed;
	TArray<const PClass *> Items;	// server: the ones that the weapon gave or took
	TArray<const PClass *> Changes;	// server: the same, but only those that the client wasn't told about since then
	TMap<FState *, bool> Jumped;	// server: whether there was a jump the last time
};

#define WEAPON_TICS		128

static bool ServerSyncsJumps;						// The server knows about this
static TArray<FPredictedJump> PredictedJumps;		// Those that the server didn't confirm yet, oldest first
static TMap<FState *, int> JumpScores;				// How well the jumps from a state were predicted
static FWeaponTic WeaponTics[WEAPON_TICS];
static FWeaponSync WeaponSync[MAXPLAYERS];
static TArray<FWeaponCall> WeaponCalls;
static TArray<FWeaponItemChange> ItemChanges;
static unsigned int NumOldChanges;					// how many were already deleted from ItemChanges
static bool ReplayingWeapon;
static unsigned int ReplayTic;

#define JUMP_MIN_SCORE			-6
#define JUMP_MAX_SCORE			6

static unsigned int P_GetClientTic (player_t *player)
{
	if (NETWORK_GetState() == NETSTATE_SERVER)
		return SERVER_GetClient(player - players)->ulClientGameTic;

	return ReplayingWeapon ? ReplayTic : gametic - CLIENTDEMO_GetGameticOffset();
}

void P_SetServerSyncsJumps (bool on)
{
	// This comes again whenever the server changes a flag.
	if (!on || !ServerSyncsJumps || CLIENT_GetConnectionState() != CTS_ACTIVE)
	{
		PredictedJumps.Clear();
		JumpScores.Clear();
		WeaponCalls.Clear();
		ItemChanges.Clear();
		memset(WeaponTics, 0, sizeof(WeaponTics));
	}
	ServerSyncsJumps = on;
}

bool P_SyncsWeaponJumps (player_t *player)
{
	if (NETWORK_GetState() == NETSTATE_SERVER)
	{
		const ULONG client = player - players;
		return player->bIsBot == false && SERVER_IsValidClient(client) && SERVER_GetClient(client)->bSyncsJumps;
	}
	return ServerSyncsJumps && NETWORK_InClientMode() && player - players == consoleplayer && !CLIENT_PREDICT_IsPredicting();
}

// Some jumps depend on things that this client doesn't know. It's better not to guess these.
bool P_CanPredictWeaponJump (player_t *player, FState *calling)
{
	if (!P_SyncsWeaponJumps(player)) return false;
	const int *score = JumpScores.CheckKey(calling);
	return score == NULL || *score > JUMP_MIN_SCORE;
}

static void P_ScoreWeaponJump (const FPredictedJump &jump, int change)
{
	// Random numbers are only wrong if something else was wrong before.
	if (jump.Count > 0) return;

	int *const known = JumpScores.CheckKey(jump.Calling);
	const int score = known != NULL ? *known : 0;
	if (score > JUMP_MIN_SCORE) JumpScores[jump.Calling] = clamp(score + change, JUMP_MIN_SCORE, JUMP_MAX_SCORE);
}

static void P_StartWeaponTic (FWeaponSync &sync, unsigned int tic)
{
	if (sync.Tic != tic)
	{
		sync.Tic = tic;
		sync.Count = 0;
		sync.Random = false;
	}
}

// The same on the client and on the server if the weapon is in the same state.
unsigned int P_WeaponJumpRandom (player_t *player, FState *calling)
{
	const unsigned int playernum = (unsigned int)(player - players);
	const unsigned int tic = P_GetClientTic(player);
	FWeaponSync &sync = WeaponSync[playernum];

	P_StartWeaponTic(sync, tic);
	sync.Random = true;

	unsigned int state = 0;
	if (player->ReadyWeapon != NULL)
	{
		FActorInfo *info = player->ReadyWeapon->GetClass()->ActorInfo;
		if (info->OwnsState(calling)) state = (unsigned int)(calling - info->OwnedStates) + 1;
	}

	// These steps (from MurmurHash3) make sure that nearby tics have nothing in common.
	unsigned int h = 0x9747b28c;
	const unsigned int values[3] = { tic, (state << 16) | (sync.Count++ & 0xffff), playernum };
	for (int i = 0; i < 3; i++)
	{
		unsigned int k = values[i] * 0xcc9e2d51;
		k = (k << 15) | (k >> 17);
		h ^= k * 0x1b873593;
		h = (h << 13) | (h >> 19);
		h = h * 5 + 0xe6546b64;
	}
	h ^= h >> 16;
	h *= 0x85ebca6b;
	h ^= h >> 13;
	h *= 0xc2b2ae35;
	h ^= h >> 16;
	return h;
}

// How many random numbers this player's weapon used in this tic
int P_WeaponJumpCount (player_t *player)
{
	const FWeaponSync &sync = WeaponSync[player - players];
	return sync.Tic == P_GetClientTic(player) ? MIN<unsigned int>(sync.Count, 255) : 0;
}

void P_PredictedWeaponJump (player_t *player, int position, FState *calling, FState *jumpto)
{
	FPredictedJump jump = { P_GetClientTic(player), (unsigned int)P_WeaponJumpCount(player), NumOldChanges + ItemChanges.Size(), position, calling, jumpto };
	PredictedJumps.Push(jump);
	if (PredictedJumps.Size() > 256) PredictedJumps.Delete(0);
}

void P_ResetWeaponSync (player_t *player)
{
	FWeaponSync &sync = WeaponSync[player - players];
	sync.LastTic = 0;
	sync.CheckUntil = 0;
	sync.Changed = false;
	sync.Items.Clear();
	sync.Changes.Clear();
	sync.Jumped.Clear();
}

int P_GetWeaponItemAmount (player_t *player, const PClass *type)
{
	const AInventory *item = player->mo != NULL && type != NULL ? player->mo->FindInventory(type) : NULL;
	return item != NULL ? item->Amount : 0;
}

static void P_SetWeaponItemAmount (player_t *player, const PClass *type, int amount)
{
	AInventory *item = player->mo->FindInventory(type);
	if (amount <= 0)
	{
		if (item == NULL) return;
		if (item->ItemFlags & IF_KEEPDEPLETED) item->Amount = 0;
		else item->Destroy();
	}
	else
	{
		if (item == NULL) item = player->mo->GiveInventoryType(type);
		if (item != NULL) item->Amount = amount;
	}
}

// Called after an action of the weapon gave or took something, or used ammo.
void P_WeaponItemChanged (player_t *player, const PClass *type, int before)
{
	const int change = P_GetWeaponItemAmount(player, type) - before;
	if (change == 0 || !P_SyncsWeaponJumps(player)) return;

	// Only plain items and ammo. The others do something when they are given or removed.
	const PClass *native = type;
	while (native->bRuntimeClass) native = native->ParentClass;
	if (native != RUNTIME_CLASS(AInventory) && native != RUNTIME_CLASS(AAmmo)) return;

	if (NETWORK_GetState() == NETSTATE_SERVER)
	{
		FWeaponSync &sync = WeaponSync[player - players];
		unsigned int i;

		for (i = 0; i < sync.Changes.Size() && sync.Changes[i] != type; i++) { }
		if (i == sync.Changes.Size()) sync.Changes.Push(type);
		for (i = 0; i < sync.Items.Size() && sync.Items[i] != type; i++) { }
		if (i == sync.Items.Size()) sync.Items.Push(type);
	}
	else
	{
		FWeaponItemChange entry = { P_GetClientTic(player), type, change };
		ItemChanges.Push(entry);
	}
}

// Takes back all but the first ones.
static void P_UndoItemChanges (player_t *player, unsigned int keep)
{
	while (ItemChanges.Size() > 0 && (int)(NumOldChanges + ItemChanges.Size() - keep) > 0)
	{
		FWeaponItemChange entry;
		ItemChanges.Pop(entry);
		P_SetWeaponItemAmount(player, entry.Type, P_GetWeaponItemAmount(player, entry.Type) - entry.Change);
	}
}

// How many item changes there were up to the end of a tic, or up to a certain state in it
static unsigned int P_CountItemChanges (unsigned int tic, FState *calling)
{
	if (calling != NULL)
	{
		for (unsigned int i = WeaponCalls.Size(); i-- > 0; )
		{
			if (WeaponCalls[i].Tic == tic && WeaponCalls[i].State == calling) return WeaponCalls[i].Changes;
		}
	}
	unsigned int count = ItemChanges.Size();
	while (count > 0 && (int)(ItemChanges[count - 1].Tic - tic) > 0) count--;
	return NumOldChanges + count;
}

static FWeaponTic *P_GetWeaponTic (unsigned int tic)
{
	FWeaponTic *entry = &WeaponTics[tic % WEAPON_TICS];
	return entry->Tic == tic && entry->Weapon != NULL ? entry : NULL;
}

// Called for each state of the weapon that does something.
static void P_BeforeWeaponAction (player_t *player, FState *calling)
{
	if (NETWORK_GetState() == NETSTATE_SERVER) return;

	FWeaponCall call = { P_GetClientTic(player), NumOldChanges + ItemChanges.Size(), calling };
	WeaponCalls.Push(call);
	if (WeaponCalls.Size() > 1024) WeaponCalls.Delete(0, 512);
	if (ItemChanges.Size() > 1024)
	{
		ItemChanges.Delete(0, 512);
		NumOldChanges += 512;
	}
}

static void P_AfterWeaponAction (player_t *player, FState *calling, bool jumped, bool random)
{
	if (NETWORK_GetState() != NETSTATE_SERVER || random) return;

	// Many jumps depend on something that both sides know, but the client can get to know it later. Such
	// jumps are often done again and again with the same result. It's enough to check when it's another one.
	FWeaponSync &sync = WeaponSync[player - players];
	const bool *const before = sync.Jumped.CheckKey(calling);
	if (before != NULL ? *before != jumped : jumped)
	{
		sync.Jumped[calling] = jumped;
		sync.Changed = true;
	}
}

static void P_SwitchingWeapon (player_t *player)
{
	if (player != NULL && P_SyncsWeaponJumps(player)) WeaponSync[player - players].SwitchTic = P_GetClientTic(player);
}

static void P_RecordWeaponTic (player_t *player, bool overwrite)
{
	const unsigned int tic = P_GetClientTic(player);
	FWeaponTic &entry = WeaponTics[tic % WEAPON_TICS];

	if (entry.Tic == tic && entry.Weapon != NULL && !overwrite) return;	// see P_DelayWeapon
	entry.Tic = tic;
	entry.Weapon = player->ReadyWeapon != NULL ? player->ReadyWeapon->GetClass() : NULL;
	for (int i = 0; i < NUMPSPRITES; i++)
	{
		entry.State[i] = player->psprites[i].state;
		entry.Tics[i] = player->psprites[i].tics;
	}
	entry.Buttons = player->cmd.ucmd.buttons;
	entry.Ready = !!(player->WeaponState & (WF_WEAPONREADY | WF_WEAPONREADYALT));
}

// The newest tic in which the weapon was moved
static unsigned int P_GetLastWeaponTic (player_t *player)
{
	const unsigned int now = P_GetClientTic(player);
	return WeaponSync[player - players].LastTic == now ? now : now - 1;
}

static void P_ForgetPredictedJumps (int position)
{
	for (unsigned int i = PredictedJumps.Size(); i-- > 0; )
	{
		if (PredictedJumps[i].Position == position) PredictedJumps.Delete(i);
	}
}

// The weapon just got the state that it had on the server in an earlier tic. Now do what the server does
// (or already did) with it up to the current tic, so that it doesn't stay behind.
static void P_ReplayWeapon (player_t *player, int position, unsigned int tic, unsigned int last)
{
	const DWORD buttons = player->cmd.ucmd.buttons;
	bool active[NUMPSPRITES] = { false };
	active[position] = true;

	for (;;)
	{
		if (position == ps_weapon && (player->WeaponState & (WF_WEAPONREADY | WF_WEAPONREADYALT))) P_CheckWeaponFire(player);
		P_RecordWeaponTic(player, true);
		if ((int)(last - tic) <= 0) break;

		ReplayTic = ++tic;
		if (const FWeaponTic *entry = P_GetWeaponTic(tic)) player->cmd.ucmd.buttons = entry->Buttons;
		for (int i = 0; i < NUMPSPRITES; i++)
		{
			pspdef_t *psp = &player->psprites[i];
			if (!psp->processPending) active[i] = true;		// started by the weapon
			psp->processPending = true;
		}
		for (int i = 0; i < NUMPSPRITES; i++)
		{
			pspdef_t *psp = &player->psprites[i];
			if (!active[i] || !psp->processPending || psp->state == NULL || psp->tics == -1) continue;

			psp->tics--;
			if (psp->tics && (player->cheats & CF_DOUBLEFIRINGSPEED)) psp->tics--;
			if (!psp->tics) P_SetPsprite(player, i, psp->state->GetNextState());
		}
	}
	player->cmd.ucmd.buttons = buttons;
}

// Puts the weapon in a state that it had on the server in an earlier tic. The state is just starting if tics is 0.
static void P_CorrectWeapon (player_t *player, int position, unsigned int tic, FState *state, int tics, int count, unsigned int changes)
{
	const unsigned int last = P_GetLastWeaponTic(player);
	const bool replay = (int)(last - tic) >= 0 && (int)(last - tic) <= 2*TICRATE;
	bool pending[NUMPSPRITES];

	P_ForgetPredictedJumps(position);
	if (replay) P_UndoItemChanges(player, changes);

	for (int i = 0; i < NUMPSPRITES; i++)
	{
		pending[i] = player->psprites[i].processPending;
		player->psprites[i].processPending = true;
	}
	if (replay)
	{
		ReplayingWeapon = true;
		ReplayTic = tic;
	}
	if (tics == 0)
	{
		P_StartWeaponTic(WeaponSync[player - players], P_GetClientTic(player));
		WeaponSync[player - players].Count = count;
		P_SetPsprite(player, position, state);
	}
	else
	{
		P_SetPsprite(player, position, state, true);
		player->psprites[position].tics = tics;
		if (position == ps_weapon) player->WeaponState = count;
	}
	if (replay) P_ReplayWeapon(player, position, tic, last);
	ReplayingWeapon = false;

	for (int i = 0; i < NUMPSPRITES; i++) player->psprites[i].processPending = pending[i];
}

// The weapon does the same on the server, but some tics later (because a packet with the player's
// commands was lost). Just wait for it.
static void P_DelayWeapon (player_t *player, unsigned int tic, unsigned int last, unsigned int delay)
{
	for (unsigned int t = last + delay; (int)(t - tic) >= 0; t--)
	{
		const FWeaponTic *from = P_GetWeaponTic(t - delay);
		FWeaponTic &to = WeaponTics[t % WEAPON_TICS];
		if (from == NULL)
		{
			to.Weapon = NULL;
			continue;
		}
		const DWORD buttons = to.Tic == t ? to.Buttons : from->Buttons;
		to = *from;
		to.Tic = t;
		to.Buttons = buttons;
	}
	for (unsigned int i = PredictedJumps.Size(); i-- > 0; )
	{
		if ((int)(PredictedJumps[i].Tic + delay - tic) > 0) PredictedJumps[i].Tic += delay;
		else PredictedJumps.Delete(i);
	}
	for (unsigned int i = ItemChanges.Size(); i-- > 0 && (int)(ItemChanges[i].Tic + delay - tic) > 0; ) ItemChanges[i].Tic += delay;
	for (unsigned int i = WeaponCalls.Size(); i-- > 0 && (int)(WeaponCalls[i].Tic + delay - tic) > 0; ) WeaponCalls[i].Tic += delay;
	player->psprites[ps_weapon].tics += delay;
}

// Called each tic, before the weapon is moved.
static void P_CheckPredictedWeaponJumps (player_t *player)
{
	// If the message about a jump was lost it's sent again, and that takes a while.
	const int wait = 5 + MIN<int>(player->ulPing * TICRATE / 1000, TICRATE);

	if ((int)(CLIENT_GetLastConsolePlayerUpdateTick() - PredictedJumps[0].Tic) <= wait) return;

	// The server didn't jump. Go on from there as it did, unless the weapon is already doing something else.
	const FPredictedJump jump = PredictedJumps[0];
	const FWeaponTic *entry = P_GetWeaponTic(jump.Tic);
	PredictedJumps.Delete(0);
	P_ScoreWeaponJump(jump, -3);

	if (entry != NULL && player->ReadyWeapon != NULL && entry->Weapon == player->ReadyWeapon->GetClass() &&
		!(player->WeaponState & (WF_WEAPONREADY | WF_WEAPONREADYALT)) && player->PendingWeapon == WP_NOCHANGE)
	{
		if (jump.Calling->GetTics() != 0)
			P_CorrectWeapon(player, jump.Position, jump.Tic, jump.Calling, jump.Calling->GetTics(), 0, jump.Changes);
		else if (jump.Calling->GetNextState() != NULL)
			P_CorrectWeapon(player, jump.Position, jump.Tic, jump.Calling->GetNextState(), 0, jump.Count, jump.Changes);
	}
}

// Called each tic, after the weapon was moved.
static void P_FinishWeaponTic (player_t *player)
{
	const unsigned int tic = P_GetClientTic(player);
	FWeaponSync &sync = WeaponSync[player - players];

	if (NETWORK_GetState() == NETSTATE_SERVER)
	{
		// If some of the player's commands were lost, the weapon is behind of what the client has. Tell the
		// client where it is, and also for a while when it could have jumped, but didn't.
		const pspdef_t &psp = player->psprites[ps_weapon];
		const unsigned int lost = MIN<unsigned int>(tic - sync.LastTic - 1, 255);

		P_StartWeaponTic(sync, tic);
		if (lost > 0)
		{
			sync.CheckUntil = tic + 2*TICRATE;
			sync.Changes = sync.Items;
		}
		if ((lost > 0 || sync.Changed || (sync.Random && (int)(sync.CheckUntil - tic) > 0)) &&
			psp.state != NULL && psp.tics > 0 && sync.SwitchTic != tic && player->PendingWeapon == WP_NOCHANGE)
		{
			SERVERCOMMANDS_WeaponJump(player - players, psp.state, ps_weapon, NULL, lost, psp.tics, player->WeaponState & 255);
		}
		sync.Changed = false;

		// Make sure that the numbers of the items don't get different over time.
		if (sync.Changes.Size() > 0 && (int)(tic - sync.NextAmounts) >= 0)
		{
			for (unsigned int i = 0; i < sync.Changes.Size(); i++)
				SERVERCOMMANDS_WeaponItemAmount(player - players, sync.Changes[i], P_GetWeaponItemAmount(player, sync.Changes[i]));
			sync.Changes.Clear();
			sync.NextAmounts = tic + TICRATE;
		}
	}
	else P_RecordWeaponTic(player, false);
	sync.LastTic = tic;
}

void P_ServerWeaponJump (int clientTic, int position, const PClass *stateOwner, FState *state, FState *calling, int lost, int tics, int count, int ammo1, int ammo2)
{
	player_t *player = &players[consoleplayer];

	if (position < 0 || position >= NUMPSPRITES || !P_SyncsWeaponJumps(player)) return;

	// Only the lower 16 bits were sent.
	const unsigned int now = P_GetClientTic(player);
	const unsigned int tic = now - ((now - clientTic) & 0xffff);
	const unsigned int last = P_GetLastWeaponTic(player);

	// The weapon may have been changed since then.
	AWeapon *weapon = player->ReadyWeapon;
	const FWeaponTic *entry = P_GetWeaponTic(tic);
	if (weapon == NULL || !weapon->GetClass()->IsDescendantOf(stateOwner) || (entry != NULL && entry->Weapon != weapon->GetClass()))
	{
		P_ForgetPredictedJumps(position);
		return;
	}

	if (tics == 0)
	{
		for (unsigned int i = 0; i < PredictedJumps.Size(); )
		{
			const FPredictedJump jump = PredictedJumps[i];
			if (jump.Position != position || (int)(jump.Tic - tic) > 0)
			{
				i++;
				continue;
			}
			PredictedJumps.Delete(i);
			if (jump.Tic == tic && jump.JumpTo == state)
			{
				P_ScoreWeaponJump(jump, 1);
				return;		// just as predicted
			}
			// The server didn't do this one, or it went to another state.
			P_ScoreWeaponJump(jump, -1);
			if (jump.Tic == tic) break;
		}
	}
	else
	{
		if (entry == NULL || (int)(last - tic) < 0) return;

		// These don't have a fixed position. It's in sync again as soon as the weapon is ready.
		if ((int)(WeaponSync[consoleplayer].SwitchTic - tic) >= 0) return;

		if (entry->State[position] == state && entry->Tics[position] == tics)
		{
			for (unsigned int i = PredictedJumps.Size(); i-- > 0; )
			{
				if (PredictedJumps[i].Position == position && (int)(PredictedJumps[i].Tic - tic) <= 0) PredictedJumps.Delete(i);
			}
			return;		// all right
		}

		// It's ready to fire again, and on the server it will be soon.
		if ((player->WeaponState & (WF_WEAPONREADY | WF_WEAPONREADYALT)) || player->PendingWeapon != WP_NOCHANGE) return;

		bool ready = false;
		for (unsigned int t = tic; (int)(last - t) >= 0; t++)
		{
			const FWeaponTic *check = P_GetWeaponTic(t);
			if (check == NULL || check->Ready) ready = true;
		}
		if (!ready && lost > 0 && lost <= TICRATE/2 && player->psprites[position].tics > 0)
		{
			const FWeaponTic *check = P_GetWeaponTic(tic - lost);
			if (check != NULL && !check->Ready && check->Weapon == entry->Weapon && check->State[position] == state && check->Tics[position] == tics)
			{
				P_DelayWeapon(player, tic, last, lost);
				return;
			}
		}
	}

	const unsigned int changes = P_CountItemChanges(tic, calling);
	if ((int)(last - tic) >= 0) P_UndoItemChanges(player, changes);
	if (weapon->Ammo1 != NULL) weapon->Ammo1->Amount = ammo1;
	if (weapon->Ammo2 != NULL) weapon->Ammo2->Amount = ammo2;
	P_CorrectWeapon(player, position, tic, state, tics, count, changes);
}

void P_ServerWeaponItemAmount (int clientTic, const PClass *type, int amount)
{
	player_t *player = &players[consoleplayer];

	if (player->mo == NULL || !P_SyncsWeaponJumps(player)) return;

	const unsigned int now = P_GetClientTic(player);
	const unsigned int tic = now - ((now - clientTic) & 0xffff);

	// The server will do these later.
	for (unsigned int i = ItemChanges.Size(); i-- > 0 && (int)(ItemChanges[i].Tic - tic) > 0; )
	{
		if (ItemChanges[i].Type == type) amount += ItemChanges[i].Change;
	}
	if (amount != P_GetWeaponItemAmount(player, type)) P_SetWeaponItemAmount(player, type, amount);
}

//---------------------------------------------------------------------------
//
// PROC P_NewPspriteTick
//
//---------------------------------------------------------------------------

// [EP] Added player parameter.
void P_NewPspriteTick(player_t *player) 
{
	// This function should be called after the beginning of a tick, before any possible
	// prprite-event, or near the end, after any possible psprite event.
	// Because data is reset for every tick (which it must be) this has no impact on savegames.
	for (int i = 0; i<MAXPLAYERS; i++)
	{
		// [EP] if player is not NULL, only this player's psprite settings are changed.
		if (playeringame[i] && ( player == NULL || player-players == i ))
		{
			pspdef_t *pspdef = players[i].psprites;
			for (int j = 0;j < NUMPSPRITES; j++)
			{
				pspdef[j].processPending = true;
			}
		}
	}
}

//---------------------------------------------------------------------------
//
// PROC P_SetPsprite
//
//---------------------------------------------------------------------------

void P_SetPsprite (player_t *player, int position, FState *state, bool nofunction)
{
	pspdef_t *psp;

	if (position == ps_weapon && !nofunction)
	{ // A_WeaponReady will re-set these as needed
		player->WeaponState &= ~(WF_WEAPONREADY | WF_WEAPONREADYALT | WF_WEAPONBOBBING | WF_WEAPONSWITCHOK | WF_WEAPONRELOADOK | WF_WEAPONZOOMOK);
	}

	psp = &player->psprites[position];
	psp->processPending = false; // Do not subsequently perform periodic processing within the same tick.

	do
	{
		if (state == NULL)
		{ // Object removed itself.
			psp->state = NULL;
			break;
		}
		psp->state = state;

		if (state->sprite != SPR_FIXED)
		{ // okay to change sprite and/or frame
			if (!state->GetSameFrame())
			{ // okay to change frame
				psp->frame = state->GetFrame();
			}
			if (state->sprite != SPR_NOCHANGE)
			{ // okay to change sprite
				psp->sprite = state->sprite;
			}
		}


		if (sv_fastweapons >= 2 && position == ps_weapon)
			psp->tics = state->ActionFunc == NULL? 0 : 1;
		else if (sv_fastweapons)
			psp->tics = 1;		// great for producing decals :)
		else
			psp->tics = state->GetTics(); // could be 0

		if (state->GetMisc1())
		{ // Set coordinates.
			psp->sx = state->GetMisc1()<<FRACBITS;
		}
		if (state->GetMisc2())
		{
			psp->sy = state->GetMisc2()<<FRACBITS;
		}

		// [BB] Some action functions rely on the fact that ReadyWeapon is not NULL.
		if (!nofunction && player->mo != NULL && player->ReadyWeapon)
		{
			const bool sync = state->ActionFunc != NULL && P_SyncsWeaponJumps(player);
			const int random = sync ? P_WeaponJumpCount(player) : 0;
			FState *const calling = state;
			if (sync) P_BeforeWeaponAction(player, calling);

			if (state->CallAction(player->mo, player->ReadyWeapon))
			{
				if (sync) P_AfterWeaponAction(player, calling, psp->state != calling, P_WeaponJumpCount(player) != random);
				if (!psp->state)
				{
					break;
				}
			}
		}

		state = psp->state->GetNextState();
	} while (!psp->tics); // An initial state of 0 could cycle through.
}

//---------------------------------------------------------------------------
//
// PROC P_BringUpWeapon
//
// Starts bringing the pending weapon up from the bottom of the screen.
// This is only called to start the rising, not throughout it.
//
//---------------------------------------------------------------------------

void P_BringUpWeapon (player_t *player)
{
	FState *newstate;
	AWeapon *weapon;

	if (player->PendingWeapon == WP_NOCHANGE)
	{
		if (player->ReadyWeapon != NULL)
		{
			player->psprites[ps_weapon].sy = WEAPONTOP;
			P_SetPsprite (player, ps_weapon, player->ReadyWeapon->GetReadyState());
		}
		return;
	}

	weapon = player->PendingWeapon;

	// If the player has a tome of power, use this weapon's powered up
	// version, if one is available.
	if (weapon != NULL &&
		weapon->SisterWeapon &&
		weapon->SisterWeapon->WeaponFlags & WIF_POWERED_UP &&
		player->mo->FindInventory (RUNTIME_CLASS(APowerWeaponLevel2), true))
	{
		weapon = weapon->SisterWeapon;
	}

	if (weapon != NULL)
	{
		if (weapon->UpSound)
		{
			S_Sound (player->mo, CHAN_WEAPON, weapon->UpSound, 1, ATTN_NORM);
		}
		newstate = weapon->GetUpState ();
		player->refire = 0;
	}
	else
	{
		newstate = NULL;
	}

	// [AK] Save the last weapon the player was using before selecting the pending weapon.
	if (( NETWORK_GetState() != NETSTATE_SERVER ) && ( player->ReadyWeapon != NULL ))
		LastWeaponUsed = player->ReadyWeapon->GetClass();

	player->PendingWeapon = WP_NOCHANGE;
	player->ReadyWeapon = weapon;
	player->psprites[ps_weapon].sy = player->cheats & CF_INSTANTWEAPSWITCH
		? WEAPONTOP : WEAPONBOTTOM;
	P_SetPsprite (player, ps_weapon, newstate);
}


//---------------------------------------------------------------------------
//
// PROC P_FireWeapon
//
//---------------------------------------------------------------------------

void P_FireWeapon (player_t *player, FState *state)
{
	AWeapon *weapon;

	// [SO] 9/2/02: People were able to do an awful lot of damage
	// when they were observers...
/* [BB] Zandronum doesn't use ZDoom's bot code.
	if (!player->isbot && bot_observer)
	{
		return;
	}
*/

	weapon = player->ReadyWeapon;
	if (weapon == NULL || !weapon->CheckAmmo (AWeapon::PrimaryFire, true))
	{
		// [BC] We need to do this, otherwise with the BFG10K, you can fire,
		// run out of ammo, find new ammo, switch back, and fire without
		// charging back up.
		player->refire = false;
		return;
	}

	// [BC] If we're the server, tell clients to update this player's state.
	if ( NETWORK_GetState( ) == NETSTATE_SERVER )
		SERVERCOMMANDS_SetPlayerState( ULONG( player - players ), STATE_PLAYER_ATTACK, ULONG( player - players ), SVCF_SKIPTHISCLIENT );

	// [BB] Except for the consoleplayer, the server handles this.
	if (( NETWORK_InClientMode() == false ) ||
		(( player - players ) == consoleplayer ))
	{
		player->mo->PlayAttacking ();
	}

	weapon->bAltFire = false;
	if (state == NULL)
	{
		state = weapon->GetAtkState(!!player->refire);
	}
	P_SetPsprite (player, ps_weapon, state);
	if (!(weapon->WeaponFlags & WIF_NOALERT))
	{
		P_NoiseAlert (player->mo, player->mo, false);
	}
}

//---------------------------------------------------------------------------
//
// PROC P_FireWeaponAlt
//
//---------------------------------------------------------------------------

void P_FireWeaponAlt (player_t *player, FState *state)
{
	AWeapon *weapon;

/* [BB] Zandronum doesn't use ZDoom's bot code.
	// [SO] 9/2/02: People were able to do an awful lot of damage
	// when they were observers...
	if (!player->isbot && bot_observer)
	{
		return;
	}
*/

	weapon = player->ReadyWeapon;
	if (weapon == NULL || weapon->FindState(NAME_AltFire) == NULL || !weapon->CheckAmmo (AWeapon::AltFire, true))
	{
		return;
	}

	// [BB] If we're the server, tell clients to update this player's state.
	if ( NETWORK_GetState( ) == NETSTATE_SERVER )
		SERVERCOMMANDS_SetPlayerState( ULONG( player - players ), STATE_PLAYER_ATTACK_ALTFIRE, ULONG( player - players ), SVCF_SKIPTHISCLIENT );

	// [BB] Except for the consoleplayer, the server handles this.
	if (( NETWORK_InClientMode() == false ) ||
		(( player - players ) == consoleplayer ))
	{
		player->mo->PlayAttacking ();
	}
	weapon->bAltFire = true;

	if (state == NULL)
	{
		state = weapon->GetAltAtkState(!!player->refire);
	}

	P_SetPsprite (player, ps_weapon, state);
	if (!(weapon->WeaponFlags & WIF_NOALERT))
	{
		P_NoiseAlert (player->mo, player->mo, false);
	}
}

//---------------------------------------------------------------------------
//
// PROC P_ReloadWeapon
//
//---------------------------------------------------------------------------

void P_ReloadWeapon (player_t *player, FState *state)
{
	AWeapon *weapon;
	/* [BB] Zandronum doesn't use ZDoom's bot code.
	if (!player->isbot && bot_observer)
	{
		return;
	}
	*/

	weapon = player->ReadyWeapon;
	if (weapon == NULL)
	{
		return;
	}

	if (state == NULL)
	{
		state = weapon->GetRelState();
	}
	// [XA] don't change state if still null, so if the modder sets 
	// WRF_RELOAD to true but forgets to define the Reload state, the weapon
	// won't disappear. ;)
	if (state != NULL)
		P_SetPsprite (player, ps_weapon, state);
}

//---------------------------------------------------------------------------
//
// PROC P_ZoomWeapon
//
//---------------------------------------------------------------------------

void P_ZoomWeapon (player_t *player, FState *state)
{
	AWeapon *weapon;
	/* [BB] Zandronum doesn't use ZDoom's bot code.
	if (!player->isbot && bot_observer)
	{
		return;
	}
	*/

	weapon = player->ReadyWeapon;
	if (weapon == NULL)
	{
		return;
	}

	if (state == NULL)
	{
		state = weapon->GetZoomState();
	}
	// [XA] don't change state if still null. Same reasons as above.
	if (state != NULL)
		P_SetPsprite (player, ps_weapon, state);
}

//---------------------------------------------------------------------------
//
// PROC P_DropWeapon
//
// The player died, so put the weapon away.
//
//---------------------------------------------------------------------------

void P_DropWeapon (player_t *player)
{
	if (player == NULL)
	{
		return;
	}
	// Since the weapon is dropping, stop blocking switching.
	player->WeaponState &= ~WF_DISABLESWITCH;
	if (player->ReadyWeapon != NULL)
	{
		P_SetPsprite (player, ps_weapon, player->ReadyWeapon->GetDownState());
	}
}

//============================================================================
//
// P_BobWeapon
//
// [RH] Moved this out of A_WeaponReady so that the weapon can bob every
// tic and not just when A_WeaponReady is called. Not all weapons execute
// A_WeaponReady every tic, and it looks bad if they don't bob smoothly.
//
// [XA] Added new bob styles and exposed bob properties. Thanks, Ryan Cordell!
//
//============================================================================

void P_BobWeapon (player_t *player, pspdef_t *psp, fixed_t *x, fixed_t *y)
{
	static fixed_t curbob;

	AWeapon *weapon;
	fixed_t bobtarget;

	// [BC] Don't bob weapon if the player is spectating.
	if ( player->bSpectating )
		return;

	weapon = player->ReadyWeapon;

	if (weapon == NULL || weapon->WeaponFlags & WIF_DONTBOB)
	{
		*x = *y = 0;
		return;
	}

	// [XA] Get the current weapon's bob properties.
	int bobstyle = weapon->BobStyle;
	// [AK] Adjust the bob speed to the client's preference if cl_usecustombob is enabled.
	int bobspeed = ((cl_usecustombob ? FLOAT2FIXED(cl_bobspeed) : weapon->BobSpeed) * 128) >> 16;
	fixed_t rangex = weapon->BobRangeX;
	fixed_t rangey = weapon->BobRangeY;

	// [AK] Adjust the bob style and range if custom bobbing is used too.
	if (cl_usecustombob)
	{
		bobstyle = cl_bobstyle;
		rangex = FLOAT2FIXED(cl_bobrangex);
		rangey = FLOAT2FIXED(cl_bobrangey);
	}

	// Bob the weapon based on movement speed.
	int angle = (bobspeed*35/TICRATE*R_DrawnLevelTime ())&FINEMASK;

	// [RH] Smooth transitions between bobbing and not-bobbing frames.
	// This also fixes the bug where you can "stick" a weapon off-center by
	// shooting it when it's at the peak of its swing.
	// [AK] Keep bobbing the weapon while firing if cl_alwaysbob is enabled.
	bobtarget = ((player->WeaponState & WF_WEAPONBOBBING) || (cl_alwaysbob)) ? player->bob : 0;
	if (curbob != bobtarget)
	{
		if (abs (bobtarget - curbob) <= 1*FRACUNIT)
		{
			curbob = bobtarget;
		}
		else
		{
			fixed_t zoom = MAX<fixed_t> (1*FRACUNIT, abs (curbob - bobtarget) / 40);
			if (curbob > bobtarget)
			{
				curbob -= zoom;
			}
			else
			{
				curbob += zoom;
			}
		}
	}

	if (curbob != 0)
	{
		fixed_t bobx = FixedMul(player->bob, rangex);
		fixed_t boby = FixedMul(player->bob, rangey);
		switch (bobstyle)
		{
		case AWeapon::BobNormal:
			*x = FixedMul(bobx, finecosine[angle]);
			*y = FixedMul(boby, finesine[angle & (FINEANGLES/2-1)]);
			break;
			
		case AWeapon::BobInverse:
			*x = FixedMul(bobx, finecosine[angle]);
			*y = boby - FixedMul(boby, finesine[angle & (FINEANGLES/2-1)]);
			break;
			
		case AWeapon::BobAlpha:
			*x = FixedMul(bobx, finesine[angle]);
			*y = FixedMul(boby, finesine[angle & (FINEANGLES/2-1)]);
			break;
			
		case AWeapon::BobInverseAlpha:
			*x = FixedMul(bobx, finesine[angle]);
			*y = boby - FixedMul(boby, finesine[angle & (FINEANGLES/2-1)]);
			break;
			
		case AWeapon::BobSmooth:
			*x = FixedMul(bobx, finecosine[angle]);
			*y = (boby - FixedMul(boby, finecosine[angle*2 & (FINEANGLES-1)])) / 2;
			break;

		case AWeapon::BobInverseSmooth:
			*x = FixedMul(bobx, finecosine[angle]);
			*y = (FixedMul(boby, finecosine[angle*2 & (FINEANGLES-1)]) + boby) / 2;
			break;

		// [AK] Quake-styled bobbing originally made by Dark-Assassin.
		case AWeapon::BobQuake:
			*x = 0;
			*y = FixedMul(boby, finesine[angle & (FINEANGLES/2-1)]);
			break;
		}
	}
	else
	{
		*x = 0;
		*y = 0;
	}

	const fixed_t stillBobRange = (cl_usecustombob ? FLOAT2FIXED(cl_stillbobrange) : weapon->StillBobRange) - bobtarget;

	// [AK] Also bob the weapon up and down while the player's standing still.
	// Make the transition between "still" and "regular" bobbing smooth.
	if (((player->WeaponState & WF_WEAPONBOBBING) || (cl_alwaysbob)) && (stillBobRange > 0))
	{
		const fixed_t stillBobSpeed = ((cl_usecustombob ? FLOAT2FIXED(cl_stillbobspeed) : weapon->StillBobSpeed) * 128) >> FRACBITS;
		const fixed_t stillBobAngle = (stillBobSpeed * R_DrawnLevelTime()) & FINEMASK;

		*y += FixedMul(stillBobRange, finesine[stillBobAngle & (FINEANGLES / 2 - 1)]);
	}

	float viewSwaySpeed = 0.0f;
	fixed_t motionSwaySpeed = 0;
	fixed_t jumpSwaySpeed = 0;

	// [AK] Choose between the client's settings or the weapon's properties.
	if (cl_usecustomsway)
	{
		viewSwaySpeed = cl_viewswayspeed;
		motionSwaySpeed = FLOAT2FIXED(cl_motionswayspeed);
		jumpSwaySpeed = FLOAT2FIXED(cl_jumpswayspeed);
	}
	else
	{
		viewSwaySpeed = FIXED2FLOAT(weapon->ViewSwaySpeed);
		motionSwaySpeed = weapon->MotionSwaySpeed;
		jumpSwaySpeed = weapon->JumpSwaySpeed;
	}

	// [AK] Sway the weapon if any of the multipliers are non-zero values.
	if ((viewSwaySpeed != 0.0f) || (motionSwaySpeed != 0) || (jumpSwaySpeed != 0))
	{
		static fixed_t swaypos[2];
		static int lastSwayTime = 0;
		const int swayStyle = cl_usecustomsway ? cl_swaystyle : weapon->SwayStyle;

		// [AK] Don't reposition the sprite while the ticker is paused or while the server is lagging.
		if ((lastSwayTime != R_DrawnLevelTime()) && (paused == false) && (P_CheckTickerPaused() == false) && (CLIENT_GetServerLagging() == false))
		{
			fixed_t nswaypos[2] = {0, 0};

			if (viewSwaySpeed != 0.0f)
			{
				nswaypos[0] += FLOAT2FIXED(FIXED2FLOAT(player->mo->AngleDelta) * viewSwaySpeed / 256.0f);
				nswaypos[1] += FLOAT2FIXED(FIXED2FLOAT(player->mo->PitchDelta) * viewSwaySpeed / 256.0f);
			}

			// [AK] Add additional vertical sway when the player jumps in the air. Don't do this after
			// the player's speed in the z-axis is greater than their jump speed.
			if ((jumpSwaySpeed != 0) && (player->onground == false) && (player->jumpTics != 0) && (abs(player->mo->velz) <= player->mo->CalcJumpVelz()))
			{
				nswaypos[1] += FixedMul(player->mo->velz, jumpSwaySpeed);
			}
			// [AK] Add additional vertical sway when the player moves and/or crouches up or down.
			else if (motionSwaySpeed != 0)
			{
				const fixed_t zDiffMax = FixedMul(10 << FRACBITS, motionSwaySpeed);
				const fixed_t zDiff = clamp<fixed_t>(player->mo->z - player->mo->PrevZ, -zDiffMax, zDiffMax);

				nswaypos[1] += FixedMul(zDiff + player->crouchviewdelta / 2, motionSwaySpeed);
			}

			for (int i = 0; i <= 1; i++)
			{
				if (abs(nswaypos[i] - swaypos[i]) <= 256)
				{
					swaypos[i] = nswaypos[i];
				}
				else
				{
					fixed_t zoom = MAX<fixed_t>(256, abs(swaypos[i] - nswaypos[i]) / 10);
					swaypos[i] += zoom * (swaypos[i] > nswaypos[i] ? -1 : 1);
				}
			}

			lastSwayTime = R_DrawnLevelTime();
		}

		*x += swaypos[0];

		switch (swayStyle)
		{
		case WEAPON_SWAY_NORMAL:
			*y += swaypos[1];
			break;

		case WEAPON_SWAY_DOWNONLY:
			*y += MAX<fixed_t>(0, swaypos[1]);
			break;

		case WEAPON_SWAY_UPONLY:
			*y += MIN<fixed_t>(0, swaypos[1]);
			break;
		}
	}

	int viewpitchstyle = cl_usecustompitch ? cl_viewpitchstyle : weapon->ViewPitchStyle;
	float viewpitchoffset = cl_usecustompitch ? cl_viewpitchoffset : FIXED2FLOAT(weapon->ViewPitchOffset);

	// [AK] Offset the weapon based on the player's pitch if the multiplier is a non-zero value.
	if (viewpitchoffset != 0.0f)
	{
		fixed_t halfmin = FIXED_MIN >> 1;
		fixed_t value = 0;

		switch (viewpitchstyle)
		{
		case WEAPON_PITCH_FULL:
			value = FixedDiv(halfmin + player->mo->pitch, FIXED_MIN);
			break;

		case WEAPON_PITCH_UPONLY:
			value = FixedDiv(MIN<fixed_t>(0, player->mo->pitch), halfmin);
			break;

		case WEAPON_PITCH_DOWNONLY:
			value = -FixedDiv(MAX<fixed_t>(0, player->mo->pitch), halfmin);
			break;

		case WEAPON_PITCH_DOWNANDUP:
			value = -FixedDiv(abs(player->mo->pitch), halfmin);
			break;

		case WEAPON_PITCH_CENTERED: // [JM] Dark Forces style, where facing forward is no offset.
			value = -FixedDiv(player->mo->pitch, halfmin);
			break;
		}

		*y -= FixedMul(value, FLOAT2FIXED(viewpitchoffset)) + MIN<fixed_t>(0, FLOAT2FIXED(viewpitchoffset));
	}
}

//============================================================================
//
// PROC A_WeaponReady
//
// Readies a weapon for firing or bobbing with its three ancillary functions,
// DoReadyWeaponToSwitch(), DoReadyWeaponToFire() and DoReadyWeaponToBob().
// [XA] Added DoReadyWeaponToReload() and DoReadyWeaponToZoom()
//
//============================================================================

void DoReadyWeaponToSwitch (AActor *self, bool switchable)
{
	// Prepare for switching action.
	player_t *player;
	if (self && (player = self->player))
	{
		if (switchable)
		{
			player->WeaponState |= WF_WEAPONSWITCHOK | WF_REFIRESWITCHOK;
		}
		else
		{
			// WF_WEAPONSWITCHOK is automatically cleared every tic by P_SetPsprite().
			player->WeaponState &= ~WF_REFIRESWITCHOK;
		}
	}
}

void DoReadyWeaponDisableSwitch (AActor *self, INTBOOL disable)
{
	// Discard all switch attempts?
	player_t *player;
	if (self && (player = self->player))
	{
		if (disable)
		{
			player->WeaponState |= WF_DISABLESWITCH;
			player->WeaponState &= ~WF_REFIRESWITCHOK;
		}
		else
		{
			player->WeaponState &= ~WF_DISABLESWITCH;
		}
	}
}

void DoReadyWeaponToFire (AActor *self, bool prim, bool alt)
{
	player_t *player;
	AWeapon *weapon;

	if (!self || !(player = self->player) || !(weapon = player->ReadyWeapon))
	{
		return;
	}

	// Change player from attack state
	if (self->InStateSequence(self->state, self->MissileState) ||
		self->InStateSequence(self->state, self->MeleeState))
	{
		static_cast<APlayerPawn *>(self)->PlayIdle ();
	}

	// Play ready sound, if any.
	if (weapon->ReadySound && player->psprites[ps_weapon].state == weapon->FindState(NAME_Ready))
	{
		if (!(weapon->WeaponFlags & WIF_READYSNDHALF) || pr_wpnreadysnd() < 128)
		{
			S_Sound (self, CHAN_WEAPON, weapon->ReadySound, 1, ATTN_NORM);

			// [BC] If we're the server, tell other clients to play the sound.
			if ( NETWORK_GetState( ) == NETSTATE_SERVER )
				SERVERCOMMANDS_SoundActor( self, CHAN_WEAPON, S_GetName( weapon->ReadySound ), 1, ATTN_NORM, ULONG( player - players ), SVCF_SKIPTHISCLIENT );
		}
	}

	// Prepare for firing action.
	player->WeaponState |= ((prim ? WF_WEAPONREADY : 0) | (alt ? WF_WEAPONREADYALT : 0));
	return;
}

void DoReadyWeaponToBob (AActor *self)
{
	if (self && self->player && self->player->ReadyWeapon)
	{
		// Prepare for bobbing action.
		self->player->WeaponState |= WF_WEAPONBOBBING;
		self->player->psprites[ps_weapon].sx = 0;
		self->player->psprites[ps_weapon].sy = WEAPONTOP;
	}
}

void DoReadyWeaponToReload (AActor *self)
{
	// Prepare for reload action.
	player_t *player;
	if (self && (player = self->player))
		player->WeaponState |= WF_WEAPONRELOADOK;
	return;
}

void DoReadyWeaponToZoom (AActor *self)
{
	// Prepare for reload action.
	player_t *player;
	if (self && (player = self->player))
		player->WeaponState |= WF_WEAPONZOOMOK;
	return;
}

// This function replaces calls to A_WeaponReady in other codepointers.
void DoReadyWeapon(AActor *self)
{
	DoReadyWeaponToBob(self);
	DoReadyWeaponToFire(self);
	DoReadyWeaponToSwitch(self);
	DoReadyWeaponToReload(self);
	DoReadyWeaponToZoom(self);
}

enum EWRF_Options
{
	WRF_NoBob = 1,
	WRF_NoSwitch = 2,
	WRF_NoPrimary = 4,
	WRF_NoSecondary = 8,
	WRF_NoFire = WRF_NoPrimary + WRF_NoSecondary,
	WRF_AllowReload = 16,
	WRF_AllowZoom = 32,
	WRF_DisableSwitch = 64,
};

DEFINE_ACTION_FUNCTION_PARAMS(AInventory, A_WeaponReady)
{
	ACTION_PARAM_START(1);
	ACTION_PARAM_INT(paramflags, 0);

													DoReadyWeaponToSwitch(self, !(paramflags & WRF_NoSwitch));
	if ((paramflags & WRF_NoFire) != WRF_NoFire)	DoReadyWeaponToFire(self, !(paramflags & WRF_NoPrimary), !(paramflags & WRF_NoSecondary));
	if (!(paramflags & WRF_NoBob))					DoReadyWeaponToBob(self);
	if ((paramflags & WRF_AllowReload))				DoReadyWeaponToReload(self);
	if ((paramflags & WRF_AllowZoom))				DoReadyWeaponToZoom(self);

	DoReadyWeaponDisableSwitch(self, paramflags & WRF_DisableSwitch);
}

//---------------------------------------------------------------------------
//
// PROC P_CheckWeaponFire
//
// The player can fire the weapon.
// [RH] This was in A_WeaponReady before, but that only works well when the
// weapon's ready frames have a one tic delay.
//
//---------------------------------------------------------------------------

void P_CheckWeaponFire (player_t *player)
{
	AWeapon *weapon = player->ReadyWeapon;

	if (weapon == NULL)
		return;

	// Check for fire. Some weapons do not auto fire.
	if ((player->WeaponState & WF_WEAPONREADY) && (player->cmd.ucmd.buttons & BT_ATTACK))
	{
		if (!player->attackdown || !(weapon->WeaponFlags & WIF_NOAUTOFIRE))
		{
			player->attackdown = true;
			P_FireWeapon (player, NULL);
			return;
		}
	}
	else if ((player->WeaponState & WF_WEAPONREADYALT) && (player->cmd.ucmd.buttons & BT_ALTATTACK))
	{
		if (!player->attackdown || !(weapon->WeaponFlags & WIF_NOAUTOFIRE))
		{
			player->attackdown = true;
			P_FireWeaponAlt (player, NULL);
			return;
		}
	}
	else
	{
		player->attackdown = false;
	}
}

//---------------------------------------------------------------------------
//
// PROC P_CheckWeaponSwitch
//
// The player can change to another weapon at this time.
// [GZ] This was cut from P_CheckWeaponFire.
//
//---------------------------------------------------------------------------

void P_CheckWeaponSwitch (player_t *player)
{
	if (player == NULL)
	{
		return;
	}
	if ((player->WeaponState & WF_DISABLESWITCH) || // Weapon changing has been disabled.
		( player->morphTics != 0 && // Morphed classes cannot change weapons.
		!( player->mo && (player->mo->PlayerFlags & PPF_NOMORPHLIMITATIONS) ) )) // [geNia] unless +NOMORPHLIMITATIONS is used
	{ // ...so throw away any pending weapon requests.
		player->PendingWeapon = WP_NOCHANGE;
	}

	// Put the weapon away if the player has a pending weapon or has died, and
	// we're at a place in the state sequence where dropping the weapon is okay.
	if ((player->PendingWeapon != WP_NOCHANGE || player->health <= 0) &&
		player->WeaponState & WF_WEAPONSWITCHOK)
	{
		P_DropWeapon(player);
	}
}

//---------------------------------------------------------------------------
//
// PROC P_CheckWeaponReload
//
// The player can reload the weapon.
//
//---------------------------------------------------------------------------

void P_CheckWeaponReload (player_t *player)
{
	AWeapon *weapon = player->ReadyWeapon;

	if (weapon == NULL)
		return;

	// Check for reload.
	if ((player->WeaponState & WF_WEAPONRELOADOK) && (player->cmd.ucmd.buttons & BT_RELOAD))
	{
		P_ReloadWeapon (player, NULL);
	}
}

//---------------------------------------------------------------------------
//
// PROC P_CheckWeaponZoom
//
// The player can use the weapon's zoom function.
//
//---------------------------------------------------------------------------

void P_CheckWeaponZoom (player_t *player)
{
	AWeapon *weapon = player->ReadyWeapon;

	if (weapon == NULL)
		return;

	// Check for zoom.
	if ((player->WeaponState & WF_WEAPONZOOMOK) && (player->cmd.ucmd.buttons & BT_ZOOM))
	{
		P_ZoomWeapon (player, NULL);
	}
}

//---------------------------------------------------------------------------
//
// PROC A_ReFire
//
// The player can re-fire the weapon without lowering it entirely.
//
//---------------------------------------------------------------------------

DEFINE_ACTION_FUNCTION_PARAMS(AInventory, A_ReFire)
{
	ACTION_PARAM_START(1)
	ACTION_PARAM_STATE(state, 0);

	A_ReFire(self, state);
}

void A_ReFire(AActor *self, FState *state)
{
	player_t *player = self->player;
	bool pending;

	if (NULL == player)
	{
		return;
	}
	pending = player->PendingWeapon != WP_NOCHANGE && (player->WeaponState & WF_REFIRESWITCHOK);
	if ((player->cmd.ucmd.buttons & BT_ATTACK)
		&& !player->ReadyWeapon->bAltFire && !pending && player->health > 0)
	{
		player->refire++;
		P_FireWeapon (player, state);
	}
	else if ((player->cmd.ucmd.buttons & BT_ALTATTACK)
		&& player->ReadyWeapon->bAltFire && !pending && player->health > 0)
	{
		player->refire++;
		P_FireWeaponAlt (player, state);
	}
	else
	{
		player->refire = 0;
		player->ReadyWeapon->CheckAmmo (player->ReadyWeapon->bAltFire
			? AWeapon::AltFire : AWeapon::PrimaryFire, true);
	}
}

DEFINE_ACTION_FUNCTION(AInventory, A_ClearReFire)
{
	player_t *player = self->player;

	if (NULL != player)
	{
		player->refire = 0;
	}
}

//---------------------------------------------------------------------------
//
// PROC A_CheckReload
//
// Present in Doom, but unused. Also present in Strife, and actually used.
// This and what I call A_XBowReFire are actually the same thing in Strife,
// not two separate functions as I have them here.
//
//---------------------------------------------------------------------------

DEFINE_ACTION_FUNCTION(AInventory, A_CheckReload)
{
	if (self->player != NULL)
	{
		self->player->ReadyWeapon->CheckAmmo (
			self->player->ReadyWeapon->bAltFire ? AWeapon::AltFire
			: AWeapon::PrimaryFire, true);
	}
}

//---------------------------------------------------------------------------
//
// PROC A_Lower
//
//---------------------------------------------------------------------------

DEFINE_ACTION_FUNCTION(AInventory, A_Lower)
{
	player_t *player = self->player;
	pspdef_t *psp;

	if (NULL == player)
	{
		return;
	}
	P_SwitchingWeapon(self->player);
	psp = &player->psprites[ps_weapon];

	// [BC] If we're a spectator, lower weapon completely and do not raise it.
	if ( player->bSpectating )
	{
		psp->sy = WEAPONBOTTOM;
		return;
	}

	// [Binary] Allow morphs to switch weapons if +NOMORPHLIMITATIONS is used.
	if ( ( player->morphTics && !( player->mo && (player->mo->PlayerFlags & PPF_NOMORPHLIMITATIONS) ) ) || player->cheats & CF_INSTANTWEAPSWITCH)
	{
		psp->sy = WEAPONBOTTOM;
	}
	else
	{
		psp->sy += LOWERSPEED;
	}
	if (psp->sy < WEAPONBOTTOM)
	{ // Not lowered all the way yet
		return;
	}
	if (player->playerstate == PST_DEAD)
	{ // Player is dead, so don't bring up a pending weapon
		psp->sy = WEAPONBOTTOM;
	
		// Player is dead, so keep the weapon off screen
		P_SetPsprite (player,  ps_weapon, NULL);
		return;
	}
	// [RH] Clear the flash state. Only needed for Strife.
	P_SetPsprite (player, ps_flash, NULL);
	P_BringUpWeapon (player);
}

//---------------------------------------------------------------------------
//
// PROC A_Raise
//
//---------------------------------------------------------------------------

DEFINE_ACTION_FUNCTION(AInventory, A_Raise)
{
	if (self == NULL)
	{
		return;
	}
	P_SwitchingWeapon(self->player);
	player_t *player = self->player;
	pspdef_t *psp;

	if (NULL == player)
	{
		return;
	}
	// [BB] ZACOMPATF_OLD_WEAPON_SWITCH also restores the original weapon switch cancellation behavior.
	// [CK] Changed to now be separate from ZACOMPATF_OLD_WEAPON_SWITCH
	if (player->PendingWeapon != WP_NOCHANGE && !( zacompatflags & ZACOMPATF_FULL_WEAPON_LOWER ))
	{
		P_DropWeapon(player);
		return;
	}
	psp = &player->psprites[ps_weapon];
	psp->sy -= RAISESPEED;
	if (psp->sy > WEAPONTOP)
	{ // Not raised all the way yet
		return;
	}
	psp->sy = WEAPONTOP;
	if (player->ReadyWeapon != NULL)
	{
		P_SetPsprite (player, ps_weapon, player->ReadyWeapon->GetReadyState());
	}
	else
	{
		player->psprites[ps_weapon].state = NULL;
	}

	// [BC] If this player has respawn invulnerability, disable it if they're done raising
	// a weapon that isn't the pistol or their fist.
	if ((player->mo) && (NETWORK_InClientMode() == false))
	{
		APowerRespawnInvulnerable *invul = static_cast<APowerRespawnInvulnerable *>(player->mo->FindInventory (RUNTIME_CLASS(APowerRespawnInvulnerable)));

		if ((invul) && (player->ReadyWeapon) && ((player->ReadyWeapon->WeaponFlags & WIF_ALLOW_WITH_RESPAWN_INVUL) == false))
		{
			invul->Destroy();

			// If we're the server, tell clients to take this player's powerup away.
			if (NETWORK_GetState() == NETSTATE_SERVER)
				SERVERCOMMANDS_TakeInventory (static_cast<unsigned>(player - players), RUNTIME_CLASS(APowerRespawnInvulnerable), 0);
		}
	}
}




//
// A_GunFlash
//
enum GF_Flags
{
	GFF_NOEXTCHANGE = 1,
};

DEFINE_ACTION_FUNCTION_PARAMS(AInventory, A_GunFlash)
{
	ACTION_PARAM_START(2)
	ACTION_PARAM_STATE(flash, 0);
	ACTION_PARAM_INT(Flags, 1);

	// [BB] Zandronum needs A_GunFlash in a_doomweaps, so I moved the code into a function.
	A_GunFlash(self, flash, Flags);
}

void A_GunFlash(AActor *self, FState *flash, const int Flags)
{
	player_t *player = self->player;

	if (NULL == player)
	{
		return;
	}
	if(!(Flags & GFF_NOEXTCHANGE))
	{
		// [BC] Since the player can be dead at this point as a result of shooting a player with
		// the reflection rune, we need to make sure the player is alive before playing the
		// attacking animation.
		if ( player->mo->health > 0 )
		{
			// [BB] If we're the server, tell clients to update this player's state.
			if ( NETWORK_GetState( ) == NETSTATE_SERVER )
				SERVERCOMMANDS_SetPlayerState( ULONG( player - players ), STATE_PLAYER_ATTACK2, ULONG( player - players ), SVCF_SKIPTHISCLIENT );

			// [BB] Clients only do this for "their" player.
			if ( NETWORK_IsConsolePlayerOrNotInClientMode( player ) )
				player->mo->PlayAttacking2 ();
		}
	}

	// [BB] In a crash log, client_GiveInventory was calling this with ReadyWeapon == NULL when giving some CustomInventory. 
	if (flash == NULL && player->ReadyWeapon)
	{
		if (player->ReadyWeapon->bAltFire) flash = player->ReadyWeapon->FindState(NAME_AltFlash);
		if (flash == NULL) flash = player->ReadyWeapon->FindState(NAME_Flash);
	}
	P_SetPsprite (player, ps_flash, flash);
}



//
// WEAPON ATTACKS
//

//
// P_BulletSlope
// Sets a slope so a near miss is at aproximately
// the height of the intended target
//

angle_t P_BulletSlope (AActor *mo, AActor **pLineTarget)
{
	static const int angdiff[15] = {
		AUTOAIM_MINANGLE * -1, AUTOAIM_MINANGLE * 1, AUTOAIM_MINANGLE * -2, AUTOAIM_MINANGLE * 2,
		AUTOAIM_MINANGLE * -3, AUTOAIM_MINANGLE * 3, AUTOAIM_MINANGLE * -4, AUTOAIM_MINANGLE * 4,
		AUTOAIM_MINANGLE * -5, AUTOAIM_MINANGLE * 5, AUTOAIM_MINANGLE * -6, AUTOAIM_MINANGLE * 6,
		-( 1<<26 ), 1<<26, 0 }; // [CK] New angles
	int i;
	angle_t an;
	angle_t pitch;
	AActor *linetarget;
	int endIndex = zacompatflags & ZACOMPATF_AUTOAIM ? 12 : 0; // [CK/TP] Our ending index depends on compatflags.

	// [Spleen]
	UNLAGGED_Reconcile( mo );
	UNLAGGED_AddReconciliationBlocker( );

	// see which target is to be aimed at
	i = 14; // [TP/CK] Now 14
	do
	{
		an = mo->angle + angdiff[i];
		pitch = P_AimLineAttack (mo, an, 16*64*FRACUNIT, &linetarget);

		if (mo->player != NULL &&
			level.IsFreelookAllowed() &&
			mo->player->userinfo.GetAimDist() <= ANGLE_1/2)
		{
			break;
		}
	} while (linetarget == NULL && --i >= endIndex); // [TP] 0 changed to endIndex
	if (pLineTarget != NULL)
	{
		*pLineTarget = linetarget;
	}

	// [Spleen]
	UNLAGGED_RemoveReconciliationBlocker( );
	UNLAGGED_Restore( mo );

	return pitch;
}


//
// P_GunShot
//
void P_GunShot (AActor *mo, bool accurate, const PClass *pufftype, angle_t pitch)
{
	angle_t 	angle;
	int 		damage;
		
	damage = 5*(pr_gunshot()%3+1);
	angle = mo->angle;

	if (!accurate)
	{
		angle += pr_gunshot.Random2 () << 18;
	}

	P_LineAttack (mo, angle, PLAYERMISSILERANGE, pitch, damage, NAME_Hitscan, pufftype);
}

DEFINE_ACTION_FUNCTION(AInventory, A_Light0)
{
	if (self->player != NULL)
	{
		self->player->extralight = 0;
	}
}

DEFINE_ACTION_FUNCTION(AInventory, A_Light1)
{
	if (self->player != NULL)
	{
		self->player->extralight = 1;
	}
}

DEFINE_ACTION_FUNCTION(AInventory, A_Light2)
{
	if (self->player != NULL)
	{
		self->player->extralight = 2;
	}
}

DEFINE_ACTION_FUNCTION_PARAMS(AInventory, A_Light)
{
	ACTION_PARAM_START(1);
	ACTION_PARAM_INT(light, 0);

	if (self->player != NULL)
	{
		self->player->extralight = clamp<int>(light, -20, 20);
	}
}

//------------------------------------------------------------------------
//
// PROC P_SetupPsprites
//
// Called at start of level for each player
//
//------------------------------------------------------------------------

void P_SetupPsprites(player_t *player, bool startweaponup)
{
	int i;

	// Remove all psprites
	for (i = 0; i < NUMPSPRITES; i++)
	{
		player->psprites[i].state = NULL;
	}
	// Spawn the ready weapon
	player->PendingWeapon = !startweaponup ? player->ReadyWeapon : WP_NOCHANGE;
	P_BringUpWeapon (player);
	// [AK] After bringing up the weapon, reset each psprite's interpolation data.
	for (i = 0; i < NUMPSPRITES; i++)
	{
		player->psprites[i].oldSX = player->psprites[i].nowSX = player->psprites[i].sx;
		player->psprites[i].oldSY = player->psprites[i].nowSY = player->psprites[i].sy;
	}
}

//------------------------------------------------------------------------
//
// PROC P_MovePsprites
//
// Called every tic by player thinking routine
//
//------------------------------------------------------------------------

static void P_DoMovePsprites (player_t *player);

void P_MovePsprites (player_t *player)
{
	const bool sync = P_SyncsWeaponJumps(player);

	if (sync && PredictedJumps.Size() > 0) P_CheckPredictedWeaponJumps(player);
	P_DoMovePsprites(player);
	if (sync) P_FinishWeaponTic(player);
}

static void P_DoMovePsprites (player_t *player)
{
	int i;
	pspdef_t *psp;
	FState *state;

	// [RH] If you don't have a weapon, then the psprites should be NULL.
	if (player->ReadyWeapon == NULL && (player->health > 0 || player->mo->DamageType != NAME_Fire))
	{
		P_SetPsprite (player, ps_weapon, NULL);
		P_SetPsprite (player, ps_flash, NULL);
		if (player->PendingWeapon != WP_NOCHANGE)
		{
			P_BringUpWeapon (player);
		}
	}
	else
	{
		psp = &player->psprites[0];
		for (i = 0; i < NUMPSPRITES; i++, psp++)
		{
			if ((state = psp->state) != NULL && psp->processPending) // a null state means not active
			{
				// drop tic count and possibly change state
				if (psp->tics != -1)	// a -1 tic count never changes
				{
					psp->tics--;

					// [BC] Apply double firing speed.
					if ( psp->tics && (player->cheats & CF_DOUBLEFIRINGSPEED))
						psp->tics--;

					if(!psp->tics)
					{
						P_SetPsprite (player, i, psp->state->GetNextState());
					}
				}
			}
		}
		player->psprites[ps_flash].sx = player->psprites[ps_weapon].sx;
		player->psprites[ps_flash].sy = player->psprites[ps_weapon].sy;
		P_CheckWeaponSwitch (player);
		if (player->WeaponState & (WF_WEAPONREADY | WF_WEAPONREADYALT))
		{
			P_CheckWeaponFire (player);
		}
		if (player->WeaponState & WF_WEAPONRELOADOK)
		{
			P_CheckWeaponReload (player);
		}
		if (player->WeaponState & WF_WEAPONZOOMOK)
		{
			P_CheckWeaponZoom (player);
		}
	}
}

FArchive &operator<< (FArchive &arc, pspdef_t &def)
{
	arc << def.state << def.tics << def.sx << def.sy
		<< def.sprite << def.frame;
	return arc;
}
