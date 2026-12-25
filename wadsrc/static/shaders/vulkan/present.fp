layout(set = 0, binding = 0) uniform sampler2D tex;
layout(push_constant) uniform Constants
{
	int windowheight;
};
layout(location = 0) out vec4 FragColor;

void main()
{
	// [Karto] The picture is stored like OpenGL does it, with the lowest line first.
	ivec2 size = textureSize(tex, 0);
	ivec2 pos = ivec2(gl_FragCoord.xy);
	pos.y = windowheight - 1 - pos.y;
	if (pos.x < size.x && pos.y < size.y) FragColor = vec4(texelFetch(tex, pos, 0).rgb, 1.0);
	else FragColor = vec4(0.0, 0.0, 0.0, 1.0);
}
