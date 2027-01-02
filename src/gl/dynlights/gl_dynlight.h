#ifndef __GLC_DYNLIGHT_H
#define __GLC_DYNLIGHT_H

#include "c_cvars.h"
#include "gl/utility/gl_geometric.h"
#include "gl/utility/gl_cycler.h"


EXTERN_CVAR(Bool, gl_lights)

bool gl_LinkQueuedLights();	// true if any list changed
void gl_UpdateSpriteLights(bool relinked);
unsigned gl_SpriteLightFrame();
EXTERN_CVAR(Bool, gl_attachedlights)

class ADynamicLight;


class FArchive;



enum
{
   LIGHT_RED = 0,
   LIGHT_GREEN = 1,
   LIGHT_BLUE = 2,
   LIGHT_INTENSITY = 3,
   LIGHT_SECONDARY_INTENSITY = 4,
   LIGHT_SCALE = 3,
};

// This is as good as something new - and it can be set directly in the ActorInfo!
#define MF4_SUBTRACTIVE MF4_MISSILEEVENMORE
#define MF4_ADDITIVE MF4_MISSILEMORE
#define MF4_DONTLIGHTSELF MF4_SEESDAGGERS

enum ELightType
{
	PointLight,
	PulseLight,
	FlickerLight,
	RandomFlickerLight,
	SectorLight,
	SpotLight,
	ColorPulseLight,
	ColorFlickerLight, 
	RandomColorFlickerLight
};


// A light in the list of a subsector or sidedef. Each list is one array with
// the newest light last; lighthead points to that one, and nextLight always
// goes to the array element before it (see a_dynlight.cpp).
struct FLightNode
{
	ADynamicLight * lightsource;
	FLightNode * nextLight;
	unsigned slot;		// number of the light, less than gl_NumLightSlots()

	inline ADynamicLight *GetLight() const;
};

unsigned gl_NumLightSlots();

// What's drawn if the world is a copy: the light for each slot, or else NULL (see r_drawworld.cpp)
extern ADynamicLight **gl_DrawnLights;
extern unsigned gl_NumDrawnLights;
extern ADynamicLight *gl_NoLight;		// never lights anything

// The subsectors and sidedefs that are drawn are others now, so give them the lists.
void gl_ShowLightLists();

// Number of light nodes in all lighthead[1] (additive) lists.
extern int gl_numadditivelightnodes;


//
// Base class
//
// [CO] I merged everything together in this one class so that I don't have
// to create and re-create an excessive amount of objects
//

class ADynamicLight : public AActor
{
	DECLARE_CLASS (ADynamicLight, AActor)
public:
	virtual void Tick();
	void Serialize(FArchive &arc);
	BYTE GetRed() const { return args[LIGHT_RED]; }
	BYTE GetGreen() const { return args[LIGHT_GREEN]; }
	BYTE GetBlue() const { return args[LIGHT_BLUE]; }
	float GetIntensity() const { return m_currentIntensity; }
	float GetRadius() const { return (IsActive() ? GetIntensity() * 2.f : 0.f); }
	void LinkLight();
	void UnlinkLight();
	size_t PointerSubstitution (DObject *old, DObject *notOld);

	virtual void BeginPlay();
	void PostBeginPlay();
	void Destroy();
	void Activate(AActor *activator);
	void Deactivate(AActor *activator);
	void SetOffset(fixed_t x, fixed_t y, fixed_t z);
	void UpdateLocation();
	// Creates a light for gl_AttachLight. Its position always comes from the owner.
	static ADynamicLight *SpawnAttached(AActor *owner);
	// Ask for the memory that Tick needs. The light's must be there for PrefetchTarget.
	void PrefetchLight() const;
	void PrefetchTarget() const;
	bool IsOwned() const { return owned; }
	bool IsActive() const { return !(flags2&MF2_DORMANT); }
	bool IsSubtractive() { return !!(flags4&MF4_SUBTRACTIVE); }
	bool IsAdditive() { return !!(flags4&MF4_ADDITIVE); }
	FState *targetState;
	fixed_t m_linkedRadius;		// the radius that was used by the last LinkLight call
	unsigned m_relinkSlot;		// place in the relink queue + 1, 0 if not in it
	unsigned m_lightSlot;		// number of the light in the light lists + 1, 0 if it has none

	void QueueRelink();
	void DequeueRelink();
	unsigned GetSlot();			// gets one if it has none

protected:
	fixed_t m_offX, m_offY, m_offZ;
	float m_currentIntensity;
	int m_tickCount;
	unsigned int m_lastUpdate;
	FCycler m_cycler;
	subsector_t * subsector;

public:
	int m_intensity[2];
	BYTE lightflags;
	BYTE lighttype;
	bool owned;
	bool halo;
	BYTE color2[3];
	int bufferindex;

	// intermediate texture coordinate data
	// this is stored in the light object to avoid recalculating it
	// several times during rendering of a flat
	Vector nearPt, up, right;
	float scale;

};

inline ADynamicLight *FLightNode::GetLight() const
{
	if (gl_DrawnLights == NULL) return lightsource;
	return slot < gl_NumDrawnLights ? gl_DrawnLights[slot] : gl_NoLight;
}

class AVavoomLight : public ADynamicLight
{
   DECLARE_CLASS (AVavoomLight, ADynamicLight)
public:
   virtual void BeginPlay();
};

class AVavoomLightWhite : public AVavoomLight
{
   DECLARE_CLASS (AVavoomLightWhite, AVavoomLight)
public:
   virtual void BeginPlay();
};

class AVavoomLightColor : public AVavoomLight
{
   DECLARE_CLASS (AVavoomLightColor, AVavoomLight)
public:
	void BeginPlay();
};


enum
{
	STAT_DLIGHT=64
};

struct FDynLightData
{
	TArray<float> arrays[3];

	void Clear()
	{
		arrays[0].Clear();
		arrays[1].Clear();
		arrays[2].Clear();
	}

	void Combine(int *siz, int max)
	{
		siz[0] = arrays[0].Size();
		siz[1] = siz[0] + arrays[1].Size();
		siz[2] = siz[1] + arrays[2].Size();
		arrays[0].Resize(arrays[0].Size() + arrays[1].Size() + arrays[2].Size());
		memcpy(&arrays[0][siz[0]], &arrays[1][0], arrays[1].Size() * sizeof(float));
		memcpy(&arrays[0][siz[1]], &arrays[2][0], arrays[2].Size() * sizeof(float));
		siz[0]>>=2;
		siz[1]>>=2;
		siz[2]>>=2;
		if (siz[0] > max) siz[0] = max;
		if (siz[1] > max) siz[1] = max;
		if (siz[2] > max) siz[2] = max;
	}
};

// [AK] Override gl_lights_size in the same way as gl_fogmode.
#define OVERRIDE_LIGHTS_SIZE_IF_NECESSARY \
	const float gl_lights_size_CVAR_value = gl_lights_size; \
	const float gl_lights_size = ( zadmflags & ZADF_FORCE_VIDEO_DEFAULTS ) ? 1.0f : gl_lights_size_CVAR_value;

bool gl_GetLight(Plane & p, ADynamicLight * light, int desaturation, bool checkside, bool forceadditive, FDynLightData &data);

// Shader lights are on and the hardware can do them.
bool gl_UseShaderLights();
// ... and they go through the light buffer (one shader for everything, no batch breaks).
bool gl_UseLightBuffer();
bool gl_SetupLight(Plane & p, ADynamicLight * light, Vector & nearPt, Vector & up, Vector & right, float & scale, int desaturation, bool checkside=true, bool forceadditive=true);

// What gl_SetupLight calculates. A flat's light pass needs this for each of its
// subsectors, but the result only depends on the plane and the light.
struct FLightSetup
{
	Vector nearPt, up, right;
	float scale;
	float r, g, b;
	int blendequation;

	void Apply() const;
};
bool gl_CalcLight(Plane & p, ADynamicLight * light, FLightSetup &out, int desaturation, bool checkside, bool forceadditive);
bool gl_SetupLightTexture();


#endif
