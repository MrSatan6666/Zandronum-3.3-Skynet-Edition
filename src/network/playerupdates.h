//-----------------------------------------------------------------------------
//
// Skulltag Source
//
// Description: Compact updates of the players' positions (SVC_PLAYERUPDATES)
//
// Several times as much is needed for the positions of the players than for
// everything else in a normal game, because all clients get those of all
// players in each tic. This sends only what changed.
//
// - All players are in one command, together with the client's own position.
// - The client tells the server which of these updates it got last. The next
//   ones only have the differences to that one. It doesn't matter if some
//   are lost: the server never counts on anything the client didn't confirm.
// - A moving player is somewhere else in each tic, but usually where his speed
//   takes him. Both sides calculate that, and only the difference is sent.
//
// The client's own player and all heights are exact. The rest is in steps
// of 1/256 map unit.
//
// Clients and servers of other versions still use SVC_MOVEPLAYER and
// SVC_MOVELOCALPLAYER, see ZACOMPATF_SERVER_COMPACT_UPDATES.
//
//-----------------------------------------------------------------------------

#ifndef __PLAYERUPDATES_H__
#define __PLAYERUPDATES_H__

#include "doomdef.h"
#include "network.h"
#include "networkshared.h"

// How many tics both sides remember.
#define PLAYERUPDATE_TICS		64
#define PLAYERUPDATE_MAXAGE		60

// The first byte of the command: the age of the update that this one is based on (or 0), and this.
#define PLAYERUPDATE_OWN		0x80

// The first byte for each player: his number, and these. Both together mark the end.
#define PLAYERUPDATE_CHANGED	0x40
#define PLAYERUPDATE_HIDDEN		0x80
#define PLAYERUPDATE_END		0xff

// These can be found out from the velocity.
#define PLAYERUPDATE_VELFLAGS	( PLAYER_SENDVELX | PLAYER_SENDVELY | PLAYER_SENDVELZ )

struct PlayerUpdate_s
{
	int		x, y, z;
	int		velx, vely, velz;
	DWORD	angle;
	BYTE	flags;

	PlayerUpdate_s( ) : x( 0 ), y( 0 ), z( 0 ), velx( 0 ), vely( 0 ), velz( 0 ), angle( 0 ), flags( 0 ) { }

	void ToSteps( )
	{
		x = ( x >> 8 ) + (( x >> 7 ) & 1 );
		y = ( y >> 8 ) + (( y >> 7 ) & 1 );
		velx = ( velx >> 8 ) + (( velx >> 7 ) & 1 );
		vely = ( vely >> 8 ) + (( vely >> 7 ) & 1 );
	}

	// Where he should be if nothing special happened since then. "vel" is the current velocity, which was already
	// slowed down by the floor after he moved with it.
	static int Expect( int oldPos, int oldVel, int vel, int age, bool friction )
	{
		SQWORD move = static_cast<SQWORD>( age ) * ( static_cast<SQWORD>( oldVel ) + vel ) / 2;
		if ( friction )
			move = move * 0x10000 / 0xE800;
		return static_cast<int>( static_cast<DWORD>( static_cast<QWORD>( oldPos + move )));
	}
};

// Numbers near 0 need the least space, 7 bits fit in each byte.
template <class T> void PLAYERUPDATE_Write( T &out, SQWORD value )
{
	QWORD bits = ( static_cast<QWORD>( value ) << 1 ) ^ ( value < 0 ? ~static_cast<QWORD>( 0 ) : 0 );
	while ( bits >= 0x80 )
	{
		out.addByte( static_cast<int>( bits & 0x7f ) | 0x80 );
		bits >>= 7;
	}
	out.addByte( static_cast<int>( bits ));
}

inline SQWORD PLAYERUPDATE_Read( BYTESTREAM_s *stream )
{
	QWORD bits = 0;
	for ( int shift = 0; shift < 63; shift += 7 )
	{
		const int value = stream->ReadByte( );
		if ( value < 0 )
			break;
		bits |= static_cast<QWORD>( value & 0x7f ) << shift;
		if (( value & 0x80 ) == 0 )
			break;
	}
	return static_cast<SQWORD>( bits >> 1 ) ^ ( bits & 1 ? ~static_cast<SQWORD>( 0 ) : 0 );
}

inline int PLAYERUPDATE_Difference( int value, int expected )
{
	return static_cast<int>( static_cast<DWORD>( value ) - static_cast<DWORD>( expected ));
}

inline int PLAYERUPDATE_Sum( int difference, int expected )
{
	return static_cast<int>( static_cast<DWORD>( difference ) + static_cast<DWORD>( expected ));
}

// Returns which values are different.
template <class T> int PLAYERUPDATE_WriteChanges( T &out, const PlayerUpdate_s &now, const PlayerUpdate_s &old, int age, bool onlyCheck )
{
	int changed = 0, dif[8];

	dif[0] = now.flags != old.flags;
	dif[1] = PLAYERUPDATE_Difference( now.velx, old.velx );
	dif[2] = PLAYERUPDATE_Difference( now.vely, old.vely );
	dif[3] = PLAYERUPDATE_Difference( now.velz, old.velz );
	dif[4] = PLAYERUPDATE_Difference( now.x, PlayerUpdate_s::Expect( old.x, old.velx, now.velx, age, true ));
	dif[5] = PLAYERUPDATE_Difference( now.y, PlayerUpdate_s::Expect( old.y, old.vely, now.vely, age, true ));
	dif[6] = PLAYERUPDATE_Difference( now.z, PlayerUpdate_s::Expect( old.z, old.velz, now.velz, age, false ));
	dif[7] = PLAYERUPDATE_Difference( now.angle, old.angle );
	for ( int i = 0; i < 8; i++ )
	{
		if ( dif[i] )
			changed |= 1 << i;
	}

	if ( onlyCheck == false )
	{
		out.addByte( changed );
		if ( dif[0] )
			out.addByte( now.flags );
		for ( int i = 1; i < 7; i++ )
		{
			if ( dif[i] )
				PLAYERUPDATE_Write( out, dif[i] );
		}
		// Most of the time only the upper half of the angle is used.
		if ( dif[7] )
			PLAYERUPDATE_Write( out, ( dif[7] & 0xffff ) ? static_cast<SQWORD>( dif[7] ) * 2 + 1 : static_cast<SQWORD>( dif[7] / 0x10000 ) * 2 );
	}
	return changed;
}

inline void PLAYERUPDATE_ReadChanges( BYTESTREAM_s *stream, PlayerUpdate_s &now, const PlayerUpdate_s &old, int age, bool anyChanged )
{
	int changed = anyChanged ? stream->ReadByte( ) : 0;
	int dif[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

	if ( changed < 0 )
		changed = 0;

	now.flags = ( changed & 1 ) ? stream->ReadByte( ) : old.flags;
	for ( int i = 1; i < 7; i++ )
	{
		if ( changed & ( 1 << i ))
			dif[i] = static_cast<int>( PLAYERUPDATE_Read( stream ));
	}
	if ( changed & 0x80 )
	{
		const SQWORD value = PLAYERUPDATE_Read( stream );
		dif[7] = ( value & 1 ) ? static_cast<int>(( value - 1 ) / 2 ) : static_cast<int>( value / 2 * 0x10000 );
	}

	now.velx = PLAYERUPDATE_Sum( dif[1], old.velx );
	now.vely = PLAYERUPDATE_Sum( dif[2], old.vely );
	now.velz = PLAYERUPDATE_Sum( dif[3], old.velz );
	now.x = PLAYERUPDATE_Sum( dif[4], PlayerUpdate_s::Expect( old.x, old.velx, now.velx, age, true ));
	now.y = PLAYERUPDATE_Sum( dif[5], PlayerUpdate_s::Expect( old.y, old.vely, now.vely, age, true ));
	now.z = PLAYERUPDATE_Sum( dif[6], PlayerUpdate_s::Expect( old.z, old.velz, now.velz, age, false ));
	now.angle = PLAYERUPDATE_Sum( dif[7], old.angle );
}

#endif // __PLAYERUPDATES_H__
