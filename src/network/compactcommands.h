//-----------------------------------------------------------------------------
//
// Skulltag Source
//
// Description: Compact encoding of the reliable commands (SVC_COMPACTCOMMANDS)
//
// When there are many monsters, nearly everything that the server sends is
// about where they and their projectiles go. Each of these commands has only
// a few bytes, so compressing each packet on its own doesn't help much.
//
// But reliable packets always arrive complete and in the right order. So both
// sides can remember what they contained, and use that for the next ones:
//
// - Each command is taken apart, and its numbers are compared to what the same
//   thing did before: where it was, which way it went, who moved after it...
// - What's left are small numbers. They are written with an arithmetic coder
//   that learns how often each value appears in each place. Something that
//   nearly always is the same needs much less than one bit.
//
// The other side gets back exactly the same bytes, so this doesn't change
// anything for the commands. There is only one function for both directions,
// this way they can't get different.
//
//-----------------------------------------------------------------------------

#ifndef __COMPACTCOMMANDS_H__
#define __COMPACTCOMMANDS_H__

#include <stdlib.h>
#include <string.h>
#include <vector>
#include "doomtype.h"
#include "network_enums.h"

class CompactCommands
{
public:
	// Commands that are bigger than this must be sent in the normal way.
	enum { MAX_COMMAND_SIZE = 2048 };

	CompactCommands( )
	{
		for ( int i = 0; i < NUM_PAGES; i++ )
			things[i] = NULL;
		Reset( );
	}

	~CompactCommands( )
	{
		FreeThings( );
	}

	void Reset( )
	{
		FreeThings( );
		chances.assign( NUM_CHANCES, Chance( ));
		lastThing = lastNewThing = 0;
		lastType = lastType2 = 0;
	}

	// Server: put commands in a packet.
	void StartPacket( )
	{
		encoding = true;
		output.clear( );
		low = 0;
		high = 0xffffffff;
	}

	void AddCommand( const BYTE *data, int size )
	{
		memcpy( command, data, size );
		CodeBit( CTX_END, 0 );
		CodeCommand( size );
	}

	int GetPacketSize( ) const
	{
		return static_cast<int>( output.size( )) + 4;
	}

	const std::vector<BYTE> &FinishPacket( )
	{
		CodeBit( CTX_END, 1 );

		// The other side continues with zeros when it's at the end. Find the shortest number that's in the range.
		for ( int bytes = 0; bytes <= 4; bytes++ )
		{
			const DWORD rest = ( bytes == 4 ) ? 0 : ( 0xffffffff >> ( bytes * 8 ));
			const DWORD value = ( low + rest ) & ~rest;
			if (( value >= low ) && ( value <= high ))
			{
				for ( int i = 0; i < bytes; i++ )
					output.push_back( static_cast<BYTE>( value >> ( 24 - i * 8 )));
				break;
			}
		}
		return output;
	}

	// Client: get the commands back. Returns their size, or -1 if there's something wrong.
	int ReadPacket( const BYTE *data, int size, BYTE *commands, int maxSize )
	{
		int written = 0;

		encoding = false;
		input = data;
		inputEnd = data + size;
		low = value = 0;
		high = 0xffffffff;
		for ( int i = 0; i < 4; i++ )
			value = ( value << 8 ) | NextByte( );

		while ( CodeBit( CTX_END, 0 ) == 0 )
		{
			const int commandSize = CodeCommand( 0 );
			if (( commandSize <= 0 ) || ( written + commandSize > maxSize ))
				return -1;
			memcpy( commands + written, command, commandSize );
			written += commandSize;
		}
		return written;
	}

private:
	enum
	{
		NUM_CHANCES = 1 << 18,
		NUM_PAGES = 256,
		PAGE_SIZE = 256,
		GROUP_SIZE = 16,
	};

	// What the values belong to
	enum
	{
		CTX_END, CTX_TYPE, CTX_KNOWN, CTX_SIZE, CTX_BYTE, CTX_NEXTTHING, CTX_THING, CTX_NEWTHING, CTX_MOVEBITS1, CTX_MOVEBITS2, CTX_X, CTX_Y, CTX_Z,
		CTX_LASTPOS, CTX_ANGLE, CTX_ANGLELOW, CTX_VEL, CTX_PITCH, CTX_MOVEDIR, CTX_STATE, CTX_CLASS1, CTX_CLASS2, CTX_ORIGIN, CTX_FIRSTAXIS, CTX_OTHERAXIS,
		CTX_LINE1, CTX_LINE2,
	};

	// How likely the next bit is 1: "fast" only cares about the last few times, "slow" about all of them. The
	// lower 4 bits of "fast" are for how often it was used, up to 15.
	struct Chance
	{
		WORD slow, fast;
		Chance( ) : slow( 0x8000 ), fast( 0x8000 ) { }
	};

	// What this side knows about a thing. The position is the last one that was sent.
	struct Thing
	{
		int pos[3], vel[3];
		int step[2];
		int angle, pitch;
		WORD next, bits, type;
		BYTE movedir, state;
	};

	Thing *things[NUM_PAGES];
	std::vector<Chance> chances;
	std::vector<BYTE> output;
	BYTE command[8192];
	const BYTE *input, *inputEnd;
	DWORD low, high, value;
	bool encoding;
	int lastThing, lastNewThing, lastType, lastType2;

	CompactCommands( const CompactCommands & );
	CompactCommands &operator=( const CompactCommands & );

	void FreeThings( )
	{
		for ( int i = 0; i < NUM_PAGES; i++ )
		{
			delete[] things[i];
			things[i] = NULL;
		}
	}

	Thing &GetThing( int id )
	{
		Thing *&page = things[( id >> 8 ) & 255];
		if ( page == NULL )
		{
			page = new Thing[PAGE_SIZE];
			memset( page, 0, sizeof( Thing ) * PAGE_SIZE );
		}
		return page[id & 255];
	}

	int NextByte( )
	{
		return ( input < inputEnd ) ? *input++ : 0;
	}

	//*************************************************************************
	// Each of these writes the value, or ignores it and returns the one that it read.

	int CodeBit( DWORD context, int bit )
	{
		return CodeBit( chances[context & ( NUM_CHANCES - 1 )], bit );
	}

	int CodeBit( Chance &chance, int bit )
	{
		// How much "slow" changes, in 1/256
		static const BYTE rates[16] = { 128, 85, 64, 51, 43, 37, 32, 26, 21, 16, 13, 10, 8, 6, 5, 3 };

		// 1/2048 is the lowest.
		DWORD one = ( static_cast<DWORD>( chance.slow ) + ( chance.fast & 0xfff0 )) >> 1;
		one = one < 32 ? 32 : one > 65504 ? 65504 : one;
		const DWORD middle = low + static_cast<DWORD>(( static_cast<QWORD>( high - low ) * one ) >> 16 );

		if ( encoding == false )
			bit = value <= middle;

		const int times = chance.fast & 15;
		int slow = chance.slow, fast = chance.fast & 0xfff0;
		if ( bit )
		{
			high = middle;
			slow += (( 0xffff - slow ) * rates[times] ) >> 8;
			fast += ( 0xffff - fast ) >> 4;
		}
		else
		{
			low = middle + 1;
			slow -= ( slow * rates[times] ) >> 8;
			fast -= fast >> 4;
		}
		chance.slow = static_cast<WORD>( slow );
		chance.fast = static_cast<WORD>(( fast & 0xfff0 ) | ( times < 15 ? times + 1 : times ));

		while ((( low ^ high ) & 0xff000000 ) == 0 )
		{
			if ( encoding )
				output.push_back( static_cast<BYTE>( high >> 24 ));
			else
				value = ( value << 8 ) | NextByte( );
			low <<= 8;
			high = ( high << 8 ) | 255;
		}
		return bit;
	}

	// Bits that can't be predicted
	int CodeRawBits( int number, int bits )
	{
		int result = 0;
		while ( bits-- > 0 )
		{
			const DWORD middle = low + (( high - low ) >> 1 );
			const int bit = encoding ? (( number >> bits ) & 1 ) : ( value <= middle );
			if ( bit )
				high = middle;
			else
				low = middle + 1;
			result = ( result << 1 ) | bit;

			while ((( low ^ high ) & 0xff000000 ) == 0 )
			{
				if ( encoding )
					output.push_back( static_cast<BYTE>( high >> 24 ));
				else
					value = ( value << 8 ) | NextByte( );
				low <<= 8;
				high = ( high << 8 ) | 255;
			}
		}
		return result;
	}

	static DWORD Context( int what, DWORD a = 0, DWORD b = 0 )
	{
		const DWORD hash = ((( static_cast<DWORD>( what ) * 0x2F0B4C47 ) ^ a ) * 0x6C8E9CF5 + b ) * 0x5851F42D;
		return ( hash ^ ( hash >> 15 )) * GROUP_SIZE;
	}

	// The next 4 bits. Their chances are next to each other in memory, which is a lot faster.
	int CodeFourBits( DWORD context, int number )
	{
		Chance *group = &chances[context & ( NUM_CHANCES - GROUP_SIZE )];
		int known = 1;
		for ( int i = 3; i >= 0; i-- )
			known = ( known << 1 ) | CodeBit( group[known], ( number >> i ) & 1 );
		return known & 15;
	}

	int CodeByte( DWORD context, int number )
	{
		const int upper = CodeFourBits( context, number >> 4 );
		return ( upper << 4 ) | CodeFourBits( context + ( static_cast<DWORD>( upper ) * 0x9E3779 + 0x3C6EF3 ) * GROUP_SIZE, number );
	}

	// Numbers near 0 need the least space.
	int CodeNumber( DWORD context, int number )
	{
		const DWORD bits = ( static_cast<DWORD>( number ) << 1 ) ^ ( number < 0 ? 0xffffffff : 0 );
		int length = 0;
		while (( length < 32 ) && ( bits >> length ))
			length++;

		// 15 means that there's more.
		const int actualLength = length;
		length = CodeFourBits( context, actualLength < 15 ? actualLength : 15 );
		if ( length == 15 )
			length += CodeByte( context + 0x51ED27 * GROUP_SIZE, actualLength - 15 );
		if ( length > 32 )
			length = 32;

		DWORD result = length > 0;
		if ( length > 1 )
		{
			int left = length - 1;
			Chance *group = &chances[( context + ( static_cast<DWORD>( length ) * 0x1F35B + 0x7A3D ) * GROUP_SIZE ) & ( NUM_CHANCES - GROUP_SIZE )];
			for ( int i = 0; ( i < 3 ) && ( left > 0 ); i++ )
			{
				left--;
				result = ( result << 1 ) | CodeBit( group[result], ( bits >> left ) & 1 );
			}
			while ( left > 0 )
			{
				const int part = left > 16 ? 16 : left;
				left -= part;
				result = ( result << part ) | static_cast<DWORD>( CodeRawBits(( bits >> left ) & (( 1 << part ) - 1 ), part ));
			}
		}
		return static_cast<int>(( result >> 1 ) ^ ( result & 1 ? 0xffffffff : 0 ));
	}

	// The number should be near another one.
	int CodeNear( DWORD context, int number, int expected )
	{
		return static_cast<int>( static_cast<DWORD>( expected ) + static_cast<DWORD>( CodeNumber( context, static_cast<int>( static_cast<DWORD>( number ) - static_cast<DWORD>( expected )))));
	}

	//*************************************************************************
	// Parts of the command

	int GetShort( int pos ) const { return static_cast<short>( command[pos] | ( command[pos + 1] << 8 )); }
	int GetLong( int pos ) const { return static_cast<int>( static_cast<DWORD>( command[pos] ) | ( static_cast<DWORD>( command[pos + 1] ) << 8 ) | ( static_cast<DWORD>( command[pos + 2] ) << 16 ) | ( static_cast<DWORD>( command[pos + 3] ) << 24 )); }
	void SetShort( int pos, int number ) { command[pos] = static_cast<BYTE>( number ); command[pos + 1] = static_cast<BYTE>( number >> 8 ); }
	void SetLong( int pos, int number ) { SetShort( pos, number ); SetShort( pos + 2, number >> 16 ); }

	void CodeByteAt( int pos, DWORD context )
	{
		command[pos] = static_cast<BYTE>( CodeByte( context, command[pos] ));
	}

	// A thing that was already mentioned. Things often appear in the same order again.
	int CodeThing( int pos, int context, bool inOrder )
	{
		int id = static_cast<WORD>( GetShort( pos ));
		Thing &last = GetThing( lastThing );

		if ( inOrder && CodeBit( Context( CTX_NEXTTHING, context, lastType2 ), id == last.next ))
			id = last.next;
		else
			id = static_cast<WORD>( CodeNear( Context( CTX_THING, context ), static_cast<short>( id - lastThing ), 0 ) + lastThing );

		if ( inOrder )
			last.next = static_cast<WORD>( id );
		lastThing = id;
		SetShort( pos, id );
		return id;
	}

	int CodeNewThing( int pos )
	{
		int id = static_cast<WORD>( GetShort( pos ));
		id = static_cast<WORD>( CodeNumber( Context( CTX_NEWTHING ), static_cast<short>( id - lastNewThing )) + lastNewThing );
		lastNewThing = id;
		SetShort( pos, id );
		return id;
	}

	int CodeClass( int pos, int expected )
	{
		CodeByteAt( pos, Context( CTX_CLASS1, expected ));
		CodeByteAt( pos + 1, Context( CTX_CLASS2, command[pos] ));
		return static_cast<WORD>( GetShort( pos ));
	}

	// Coordinates are either exact or in whole map units, but always remembered like exact ones.
	int CodeCoordinate( int pos, bool exact, DWORD context, int expected )
	{
		if ( exact )
		{
			SetLong( pos, CodeNear( context, GetLong( pos ), expected ));
			return GetLong( pos );
		}
		SetShort( pos, CodeNear( context, GetShort( pos ), expected >> 16 ));
		return static_cast<int>( static_cast<DWORD>( GetShort( pos )) << 16 );
	}

	static int Clamp( int number, int limit )
	{
		return number < -limit ? -limit : number > limit ? limit : number;
	}

	static int Size( int number )
	{
		int size = 0;
		DWORD bits = number < 0 ? 0 - static_cast<DWORD>( number ) : number;
		while ( bits ) { size++; bits >>= 1; }
		return number < 0 ? -size : size;
	}

	// Something that flies in a straight line: as soon as one coordinate is known, the others are, too.
	void CodeFlightPosition( int pos, bool exact, Thing &thing, int context )
	{
		const int size = exact ? 4 : 2;
		int axes[3] = { 0, 1, 2 };
		if ( abs( thing.vel[1] >> 1 ) > abs( thing.vel[0] >> 1 ))
		{
			axes[0] = 1;
			axes[1] = 0;
		}

		const int first = axes[0];
		const int old = thing.pos[first];
		const int now = CodeCoordinate( pos + first * size, exact, Context( CTX_FIRSTAXIS, context, Size( thing.vel[first] >> 14 )), old );
		for ( int i = 1; i < 3; i++ )
		{
			const int axis = axes[i];
			SQWORD expected = thing.pos[axis];
			if ( thing.vel[first] != 0 )
				expected += ( static_cast<SQWORD>( now ) - old ) * thing.vel[axis] / thing.vel[first];
			thing.pos[axis] = CodeCoordinate( pos + axis * size, exact, Context( CTX_OTHERAXIS, context, axis ), static_cast<int>( expected ));
		}
		thing.pos[first] = now;
	}

	//*************************************************************************
	// Returns the size.

	static int GetMoveSize( int bits, bool exact )
	{
		const int size = exact ? 4 : 2;
		int total = 5;
		for ( int bit = 0; bit < 3; bit++ )
			total += ((( bits >> bit ) & 1 ) + (( bits >> ( bit + 4 )) & 1 ) + (( bits >> ( bit + 12 )) & 1 )) * size;
		return total + ( bits & 8 ? 4 : 0 ) + ( bits & 0x80 ? 4 : 0 ) + ( bits & 0x100 ? 1 : 0 );
	}

	// These are the bits in network.h: position 0-2, angle 3, velocity 4-6, pitch 7, direction 8, last position 12-14.
	int CodeMove( bool exact )
	{
		Thing &thing = GetThing( CodeThing( 1, exact, true ));
		const int size = exact ? 4 : 2;

		CodeByteAt( 3, Context( CTX_MOVEBITS1, exact, thing.bits ));
		CodeByteAt( 4, Context( CTX_MOVEBITS2, exact + command[3] * 2, thing.bits >> 8 ));
		const int bits = static_cast<WORD>( GetShort( 3 ));
		thing.bits = static_cast<WORD>( bits );

		// Where is what?
		int pos = 5, posAt[3], lastAt[3], velAt[3], angleAt, pitchAt, dirAt;
		for ( int i = 0; i < 3; i++ ) { posAt[i] = pos; if ( bits & ( 1 << i )) pos += size; }
		for ( int i = 0; i < 3; i++ ) { lastAt[i] = pos; if ( bits & ( 0x1000 << i )) pos += size; }
		angleAt = pos; if ( bits & 8 ) pos += 4;
		for ( int i = 0; i < 3; i++ ) { velAt[i] = pos; if ( bits & ( 16 << i )) pos += size; }
		pitchAt = pos; if ( bits & 0x80 ) pos += 4;
		dirAt = pos; if ( bits & 0x100 ) pos++;

		int direction = 16;
		if ( bits & 0x100 )
		{
			CodeByteAt( dirAt, Context( CTX_MOVEDIR, thing.movedir ));
			thing.movedir = command[dirAt];
		}
		direction = thing.movedir;

		for ( int i = 0; i < 3; i++ )
		{
			if ( bits & ( 16 << i ))
				thing.vel[i] = CodeCoordinate( velAt[i], exact, Context( CTX_VEL, exact * 4 + i, Size( thing.vel[i] >> 14 )), thing.vel[i] );
		}

		if (( bits & 7 ) == 7 && ( bits & 0x70 ) && exact )
			CodeFlightPosition( 5, true, thing, 1 );
		else
		{
			const int oldStep[2] = { thing.step[0], thing.step[1] };
			for ( int i = 0; i < 3; i++ )
			{
				if (( bits & ( 1 << i )) == 0 )
					continue;

				const int old = thing.pos[i];
				DWORD context;
				if ( exact )
					context = Context( CTX_X + i, 1000 );
				else if ( i == 2 )
					context = Context( CTX_Z, 0 );
				else
					context = Context( CTX_X + i, direction, ( Clamp( oldStep[0], 31 ) + 32 ) * 64 + Clamp( oldStep[1], 31 ) + 32 );
				thing.pos[i] = CodeCoordinate( posAt[i], exact, context, old );
				if ( i < 2 )
					thing.step[i] = ( thing.pos[i] >> 16 ) - ( old >> 16 );
			}
		}
		for ( int i = 0; i < 3; i++ )
		{
			if ( bits & ( 0x1000 << i ))
				thing.pos[i] = CodeCoordinate( lastAt[i], exact, Context( CTX_LASTPOS, exact, i ), thing.pos[i] );
		}
		if ( bits & 8 )
			CodeAngle( angleAt, thing );
		if ( bits & 0x80 )
		{
			SetLong( pitchAt, CodeNear( Context( CTX_PITCH ), GetLong( pitchAt ), thing.pitch ));
			thing.pitch = GetLong( pitchAt );
		}
		return pos;
	}

	// Most angles are multiples of 45 degrees or don't use the lower half.
	void CodeAngle( int pos, Thing &thing )
	{
		const int high16 = static_cast<short>( CodeNumber( Context( CTX_ANGLE, thing.movedir ), static_cast<short>( GetShort( pos + 2 ) - ( thing.angle >> 16 )))) + ( thing.angle >> 16 );
		SetShort( pos + 2, high16 );
		if ( CodeBit( Context( CTX_ANGLELOW ), GetShort( pos ) != 0 ))
			SetShort( pos, CodeRawBits( static_cast<WORD>( GetShort( pos )), 16 ));
		else
			SetShort( pos, 0 );
		thing.angle = GetLong( pos );
	}

	int CodeMissile( bool exact )
	{
		const int size = exact ? 4 : 2;
		const int velAt = 1 + 3 * size, classAt = velAt + 12;
		Thing &shooter = GetThing( CodeThing( classAt + 4, 10, false ));
		const int type = CodeClass( classAt, shooter.type );
		shooter.type = static_cast<WORD>( type );

		Thing &missile = GetThing( CodeNewThing( classAt + 2 ));
		memset( &missile, 0, sizeof( Thing ));
		missile.type = static_cast<WORD>( type );
		for ( int i = 0; i < 3; i++ )
			missile.pos[i] = CodeCoordinate( 1 + i * size, exact, Context( CTX_ORIGIN, exact * 4 + i, type ), shooter.pos[i] );
		for ( int i = 0; i < 3; i++ )
		{
			SetLong( velAt + i * 4, CodeNumber( Context( CTX_VEL, 100 + i, i == 1 ? Size( missile.vel[0] ) : 0 ), GetLong( velAt + i * 4 )));
			missile.vel[i] = GetLong( velAt + i * 4 );
		}
		return classAt + 6;
	}

	int CodeExplosion( )
	{
		Thing &missile = GetThing( CodeThing( 1, 11, false ));
		CodeByteAt( 3, Context( CTX_LINE1 ));
		CodeByteAt( 4, Context( CTX_LINE2, command[3] ));
		CodeFlightPosition( 5, false, missile, 2 );
		return 11;
	}

	int CodeSpawn( bool exact )
	{
		const int size = exact ? 4 : 2;
		const int classAt = 1 + 3 * size;
		Thing &previous = GetThing( lastNewThing );
		const int type = CodeClass( classAt, previous.type );
		Thing &thing = GetThing( CodeNewThing( classAt + 2 ));
		int from[3] = { previous.pos[0], previous.pos[1], previous.pos[2] };

		memset( &thing, 0, sizeof( Thing ));
		thing.type = static_cast<WORD>( type );
		for ( int i = 0; i < 3; i++ )
			thing.pos[i] = CodeCoordinate( 1 + i * size, exact, Context( CTX_ORIGIN, 8 + exact * 4 + i ), from[i] );
		return classAt + 4;
	}

	int CodeBlood( )
	{
		const Thing &thing = GetThing( CodeThing( 10, 12, false ));
		for ( int i = 0; i < 3; i++ )
			CodeCoordinate( 1 + i * 2, false, Context( CTX_ORIGIN, 16 + i ), thing.pos[i] );
		CodeByteAt( 8, Context( CTX_BYTE, command[0], 8 ));
		CodeByteAt( 7, Context( CTX_BYTE, command[0], 7 ));
		CodeByteAt( 9, Context( CTX_BYTE, command[0], 9 ));
		return 12;
	}

	int CodeCommand( int size )
	{
		int type = CodeByte( Context( CTX_TYPE, lastType, lastType2 ), command[0] );
		lastType2 = lastType;
		lastType = type;
		command[0] = static_cast<BYTE>( type );

		// Is it one of those that this knows, and does it have the expected size?
		int expected = 0;
		if ( encoding )
		{
			switch ( type )
			{
			case SVC_MOVETHING:
			case SVC_MOVETHINGEXACT:	expected = ( size >= 5 ) ? GetMoveSize( static_cast<WORD>( GetShort( 3 )), type == SVC_MOVETHINGEXACT ) : 0; break;
			case SVC_SPAWNMISSILE:		expected = 25; break;
			case SVC_SPAWNMISSILEEXACT:	expected = 31; break;
			case SVC_MISSILEEXPLODE:	expected = 11; break;
			case SVC_SPAWNTHING:		expected = 11; break;
			case SVC_SPAWNTHINGEXACT:	expected = 17; break;
			case SVC_SPAWNBLOOD:		expected = 12; break;
			case SVC_SETTHINGSTATE:		expected = 4; break;
			case SVC_SETTHINGANGLE:		expected = 5; break;
			}
		}

		if ( CodeBit( Context( CTX_KNOWN, type ), size == expected ))
		{
			switch ( type )
			{
			case SVC_MOVETHING:			return CodeMove( false );
			case SVC_MOVETHINGEXACT:	return CodeMove( true );
			case SVC_SPAWNMISSILE:		return CodeMissile( false );
			case SVC_SPAWNMISSILEEXACT:	return CodeMissile( true );
			case SVC_MISSILEEXPLODE:	return CodeExplosion( );
			case SVC_SPAWNTHING:		return CodeSpawn( false );
			case SVC_SPAWNTHINGEXACT:	return CodeSpawn( true );
			case SVC_SPAWNBLOOD:		return CodeBlood( );
			case SVC_SETTHINGSTATE:
				{
					Thing &thing = GetThing( CodeThing( 1, 13, true ));
					CodeByteAt( 3, Context( CTX_STATE, thing.state ));
					thing.state = command[3];
					return 4;
				}
			case SVC_SETTHINGANGLE:
				{
					Thing &thing = GetThing( CodeThing( 1, 14, true ));
					SetShort( 3, static_cast<short>( CodeNumber( Context( CTX_ANGLE, 100 ), static_cast<short>( GetShort( 3 ) - ( thing.angle >> 16 )))) + ( thing.angle >> 16 ));
					thing.angle = static_cast<int>( static_cast<DWORD>( GetShort( 3 )) << 16 );
					return 5;
				}
			}
			return -1;
		}

		// Any other command. Many start with a thing. The same byte often comes after the same bytes.
		// (In two steps, because compilers can choose any order within one.)
		const int lowByte = CodeByte( Context( CTX_SIZE, type ), size & 255 );
		size = lowByte | ( CodeByte( Context( CTX_SIZE, type, 1 ), size >> 8 ) << 8 );
		if (( size < 1 ) || ( size > MAX_COMMAND_SIZE ))
			return -1;

		int pos = 1;
		if (( type >= SVC_KILLTHING ) && ( type <= SVC_SETTHINGFRAMENF ) && ( size >= 3 ) || (( type == SVC_SOUNDACTOR ) && ( size >= 3 )))
		{
			CodeThing( 1, type, false );
			pos = 3;
		}
		for ( ; pos < size; pos++ )
			CodeByteAt( pos, Context( CTX_BYTE, type | ( pos < 60 ? pos : 60 ) << 8, command[pos - 1] | ( pos > 1 ? command[pos - 2] : 0 ) << 8 ));
		return size;
	}
};

#endif // __COMPACTCOMMANDS_H__
