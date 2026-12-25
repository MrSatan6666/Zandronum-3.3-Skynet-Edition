// [Karto] What OpenGL does without a shader: 2D graphics and screen wipes.

varying vec4 fogparm;
varying vec2 blendparm;

void main()
{
	vec4 texel = vk_Textured != 0 ? texture(tex, gl_TexCoord[0].st) : vec4(1.0);
#ifdef BURN
	// [Karto] The coordinates of the second texture are where the fog normally is.
	gl_FragColor = vec4(texture(texture2, fogparm.xy).rgb, texel.a * gl_Color.a);
#else
	if ((texturemode & 4) != 0) texel.rgb = 1.0 - texel.rgb;
	if ((texturemode & 1) != 0) texel.rgb = vec3(1.0);
	if ((texturemode & 2) != 0) texel.a = 1.0;
	gl_FragColor = texel * gl_Color;
#endif
}
