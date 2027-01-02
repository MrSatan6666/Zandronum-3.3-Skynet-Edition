#ifndef __GL_LIGHTBUFFER_H
#define __GL_LIGHTBUFFER_H

#include "tarray.h"

//==========================================================================
//
// All lights of the surfaces of one view, for shader lights.
// See gl_lightbuffer.cpp.
//
//==========================================================================

class FLightBuffer
{
	enum
	{
		MIN_CAPACITY = 65536,			// texels (vec4). Every GL 3.1 driver allows at least this.
		START_CAPACITY = 65536,			// 1 MB
		MAX_CAPACITY = 4*1024*1024		// 64 MB
	};

	unsigned int mBuffer;
	unsigned int mTexture;
	unsigned int mCapacity;			// texels in the GL buffer
	unsigned int mMaxCapacity;
	unsigned int mCount;			// texels used in this view
	unsigned int mUploaded;			// texels already sent to the GL buffer
	unsigned int mRejected;			// texels that didn't fit in this view
	bool mOverflow;
	TArray<float> mData;
	float *mMap;

	void DoUpload();

public:
	FLightBuffer();
	~FLightBuffer();

	void Begin();
	int Add(const int *numlights, const float *data);

	void Upload()
	{
		if (mUploaded < mCount) DoUpload();
	}
};

#endif
