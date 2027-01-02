uniform sampler2D texture2;

vec4 Process(vec4 color)
{
	vec4 brightpix = desaturate(texture2D(texture2, gl_TexCoord[0].st));
	vec4 texel = getTexel(gl_TexCoord[0].st);
#ifdef PREMULTIPLY
	// Sprites without a brightmap can be drawn together with those that have one. nobrightmap:
	// this does the same as func_normal.fp, which doesn't limit the light.
	bool nobrightmap = blendparm.y > 3.5;
	if (nobrightmap) return texel * color;
#endif
	return vec4(texel.rgb * min (color.rgb + brightpix.rgb, 1.0), texel.a*color.a);
}

