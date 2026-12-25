// [Karto] Comes before the fragment shaders that are written for OpenGL (see vk_shader.cpp).

layout(constant_id = 0) const int vk_AlphaTest = 0;

layout(set = 1, binding = 0, std430) readonly buffer Lights
{
	vec4 vk_LightData[];
};
layout(set = 2, binding = 0) uniform sampler2D tex;
layout(set = 3, binding = 0) uniform sampler2D texture2;

layout(location = 6) in vec4 vk_TexCoordIn;
layout(location = 7) in vec4 vk_Color;
layout(location = 0) out vec4 vk_FragColor;

vec4 vk_TexCoord[1];

#define texture2D texture
#define texture2DLod textureLod
#define texture2DProj textureProj
#define texelFetchBuffer(buf, i) vk_LightData[vk_LightBase + (i)]
#define LIGHTBUFFER

void vk_main();

void main()
{
	vk_TexCoord[0] = vk_TexCoordIn;
	vk_main();
	if (vk_AlphaTest == 1)
	{
		if (!(vk_FragColor.a >= vk_AlphaThreshold)) discard;
	}
	else if (vk_AlphaTest == 2)
	{
		if (!(vk_FragColor.a > vk_AlphaThreshold)) discard;
	}
}
