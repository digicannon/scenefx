#define SOURCE %d
#define EFFECTS %d

#define SOURCE_TEXTURE_RGBA 1
#define SOURCE_TEXTURE_RGBX 2
#define SOURCE_TEXTURE_EXTERNAL 3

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
#elif SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_RGBX
uniform sampler2D tex;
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
// The boxes it is made of, each its corner and size. Without a bulge, its body is all of it
uniform vec4 lens_body;
uniform vec4 lens_bulge;
uniform float lens_fillet;
#endif

uniform bool discard_transparent;
uniform float ignore_alpha_threshold;

vec4 sample_texture(vec2 coord) {
#if SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_EXTERNAL
	return texture2D(tex, coord);
#elif SOURCE == SOURCE_TEXTURE_RGBX
	return vec4(texture2D(tex, coord).rgb, 1.0);
#endif
}

#if EFFECTS
float corner_alpha(vec2 size, vec2 position, bool is_cutout,
		float radius_tl, float radius_tr, float radius_bl, float radius_br);
float get_dist(vec2 q, float radius);

// The way to the box's nearest edge in xy, and the distance past it in z
vec3 box_edge(vec4 box, float least_radius) {
	vec2 size = box.zw;
	vec2 p = gl_FragCoord.xy - box.xy - size * 0.5;
	float radius = max(least_radius, p.y < 0.0
		? (p.x < 0.0 ? radius_top_left : radius_top_right)
		: (p.x < 0.0 ? radius_bottom_left : radius_bottom_right));
	vec2 d = abs(p) - size * 0.5 + radius;
	vec2 way = min(d.x, d.y) > 0.0 ? normalize(d) : vec2(d.x > d.y, d.x <= d.y);
	return vec3(way * sign(p), get_dist(d, radius));
}

// The same for what rounds the inside corner where box b comes out of the side of
// box a. Both edges it is between are longer than it by a corner's radius
vec3 fillet_edge(vec4 a, vec4 b, float least_radius) {
	vec2 a_middle = a.xy + a.zw * 0.5;
	vec2 b_middle = b.xy + b.zw * 0.5;
	vec2 p = gl_FragCoord.xy;
	vec2 side = vec2(p.x < a_middle.x ? -1.0 : 1.0, p.y < b_middle.y ? -1.0 : 1.0);
	vec2 a_edge = a_middle * side + a.zw * 0.5;
	vec2 b_edge = b_middle * side + b.zw * 0.5;
	float radius = min(lens_fillet, min(b_edge.x - a_edge.x, a_edge.y - b_edge.y)
		- max(least_radius, radius_top_left));
	// From the middle of its circle, outside the glass, toward the corner
	vec2 q = vec2(a_edge.x, b_edge.y) + radius - p * side;
	if (radius <= 0.0 || min(q.x, q.y) <= 0.0 || max(q.x, q.y) > radius + lens.x) {
		return vec3(0.0, 0.0, 1.0e4);
	}
	return vec3(normalize(q) * side, radius - length(q));
}

// The same for the whole lens
vec3 lens_edge(float least_radius) {
	vec3 edge = box_edge(lens_body, least_radius);
	if (lens_bulge.z > 0.0) {
		vec3 others[3];
		others[0] = box_edge(lens_bulge, least_radius);
		others[1] = fillet_edge(lens_body, lens_bulge, least_radius);
		others[2] = fillet_edge(lens_bulge, lens_body, least_radius);
		for (int i = 0; i < 3; i++) {
			edge = others[i].z < edge.z ? others[i] : edge;
		}
	}
	return edge;
}

vec4 sample_lens() {
	// Bent around corners at least as round as the lens is deep, so that it has
	// no crease in them
	vec3 edge = lens_edge(lens.x);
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
	vec3 rim = lens_edge(0.0);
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

	float quad_corner_alpha = lens.x > 0.0 && lens_bulge.z > 0.0
		? 1.0 - smoothstep(-0.5, 0.5, lens_edge(0.0).z)
		: corner_alpha(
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

	if (discard_transparent && color.a <= ignore_alpha_threshold) {
		discard;
	}
}
