#define SOURCE %d
#define EFFECTS %d

#define SOURCE_TEXTURE_RGBA 1
#define SOURCE_TEXTURE_RGBX 2
#define SOURCE_TEXTURE_EXTERNAL 3
#define SOURCE_BLUR 4

#if !defined(SOURCE) || !defined(EFFECTS)
#error Missing shader preamble
#endif

#if SOURCE == SOURCE_TEXTURE_EXTERNAL
#extension GL_OES_EGL_image_external : require
#endif

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec2 v_texcoord;

#if SOURCE == SOURCE_TEXTURE_EXTERNAL
uniform samplerExternalOES tex;
#elif SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_RGBX || SOURCE == SOURCE_BLUR
uniform sampler2D tex;
#endif

#if SOURCE == SOURCE_BLUR
// Its noise, brightness, contrast and saturation
uniform vec4 blur;
#endif

uniform float alpha;

#if EFFECTS
uniform vec2 size;
uniform vec2 position;
uniform float radius_top_left;
uniform float radius_top_right;
uniform float radius_bottom_left;
uniform float radius_bottom_right;

uniform vec2 clip_size;
uniform vec2 clip_position;
uniform float clip_radius_top_left;
uniform float clip_radius_top_right;
uniform float clip_radius_bottom_left;
uniform float clip_radius_bottom_right;

// The lens's depth, 0 for no lens, strength, dispersion and rim, as in fx_lens
uniform vec4 lens;
uniform vec4 lens_tint;
// The way to the light
uniform vec2 lens_light;
#endif

uniform bool discard_transparent;
uniform float ignore_alpha_threshold;
uniform vec4 tint;

vec4 sample_texture(vec2 coord) {
#if SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_EXTERNAL
	return texture2D(tex, coord);
#elif SOURCE == SOURCE_TEXTURE_RGBX
	return vec4(texture2D(tex, coord).rgb, 1.0);
#elif SOURCE == SOURCE_BLUR
	vec4 color = texture2D(tex, coord);
	float gray = dot(color.rgb, vec3(0.3086, 0.6094, 0.0820));
	color.rgb = mix(vec3(gray), color.rgb, blur.w) * blur.z
		+ ((1.0 - blur.z) / 2.0 + blur.y - 1.0) * color.a;

	vec3 p = fract(gl_FragCoord.xyx * 0.1031);
	p += dot(p, p.yzx + 33.33);
	color.rgb += (fract((p.x + p.y) * p.z) - 0.5) * blur.x;
	// As it would be in a buffer, before what it is mixed with
	return clamp(color, 0.0, 1.0);
#endif
}

#if EFFECTS
float corner_alpha(vec2 size, vec2 position, bool is_cutout,
		float radius_tl, float radius_tr, float radius_bl, float radius_br);
float get_dist(vec2 q, float radius);

// The way to the box's nearest edge in xy, and the distance past it in z
vec3 box_edge(float least_radius) {
	vec2 p = gl_FragCoord.xy - position - size * 0.5;
	float radius = max(least_radius, p.y < 0.0
		? (p.x < 0.0 ? radius_top_left : radius_top_right)
		: (p.x < 0.0 ? radius_bottom_left : radius_bottom_right));
	vec2 d = abs(p) - size * 0.5 + radius;
	vec2 way = min(d.x, d.y) > 0.0 ? normalize(d) : vec2(d.x > d.y, d.x <= d.y);
	return vec3(way * sign(p), get_dist(d, radius));
}

vec4 sample_lens() {
	// Bent around corners at least as round as the lens is deep, so that it has
	// no crease in them
	vec3 edge = box_edge(lens.x);
	float steep = clamp(1.0 + edge.z / lens.x, 0.0, 1.0);
	// The slope of a rim as round as a circle. The texture covers the buffer
	vec2 offset = -edge.xy * lens.y * (1.0 - sqrt(1.0 - steep * steep))
		* v_texcoord / gl_FragCoord.xy;
	vec4 color = sample_texture(v_texcoord + offset);
	color.r = sample_texture(v_texcoord + offset * (1.0 + lens.z)).r;
	color.b = sample_texture(v_texcoord + offset * (1.0 - lens.z)).b;
	color = lens_tint + color * (1.0 - lens_tint.a);

	// The edges facing the light catch the most of it, then those opposite, from
	// inside: in a line at the edge, and fading in from it
	vec3 rim = box_edge(0.0);
	float facing = dot(rim.xy, normalize(lens_light));
	float lit = lens.w * (0.25 + 0.75 * facing * facing) * (0.8 + 0.2 * facing)
		* (smoothstep(-2.0, -0.5, rim.z) + 0.4 * steep * steep);
	return vec4(mix(color.rgb, vec3(color.a), min(lit, 1.0)), color.a);
}
#endif

void main() {
	vec4 color = sample_texture(v_texcoord);

#if EFFECTS
	if (lens.x > 0.0) {
		color = sample_lens();
	}

	float quad_corner_alpha = corner_alpha(
		size - 0.5,
		position + 0.25,
		false,
		radius_top_left,
		radius_top_right,
		radius_bottom_left,
		radius_bottom_right
	);

	// Clipping
	float clip_corner_alpha = corner_alpha(
		clip_size - 1.0,
		clip_position + 0.5,
		true,
		clip_radius_top_left,
		clip_radius_top_right,
		clip_radius_bottom_left,
		clip_radius_bottom_right
	);

	gl_FragColor = color * alpha * quad_corner_alpha * clip_corner_alpha;
#else
	gl_FragColor = color * alpha;
#endif
	gl_FragColor = tint + gl_FragColor * (1.0 - tint.a);

	if (discard_transparent && color.a <= ignore_alpha_threshold) {
		discard;
	}
}
