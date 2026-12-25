layout(set = 0, binding = 0, std140) uniform Matrices
{
	mat4 ModelViewProjectionMatrix;
	mat4 ModelViewMatrix;
	mat4 ModelMatrix;
	mat4 TextureMatrix;
	vec4 clipplanes[8];
};

layout(set = 0, binding = 1, std140) uniform Params
{
	vec4 fogcolor;
	vec4 topglowcolor;
	vec4 bottomglowcolor;
	vec4 texgennormal;
	vec3 camerapos;
	float desaturation_factor;
	vec3 dlightcolor;
	float timer;
	vec3 colormapstart;
	int fogenabled;
	vec3 colormaprange;
	int texturemode;
	float vk_AlphaThreshold;
	int vk_LightBase;
	int vk_Textured;
	vec2 viewvector;
};
