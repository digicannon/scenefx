#ifndef SCENEFX_TYPES_FX_LENS_H
#define SCENEFX_TYPES_FX_LENS_H

#include <math.h>

/**
 * Bends what is seen through a box along its edges, tints it and lights the
 * edges, as a thick piece of glass with a rounded rim does. Lengths are in
 * layout pixels.
 */
struct fx_lens {
	/* How far in from the edges it bends. If 0, there is no lens. */
	float depth;
	/* How far in what is seen at the very edge is pulled from, at most from the
	 * opposite edge. */
	float strength;
	/* How much further red is pulled than green, and blue less, from 0 to 1. */
	float dispersion;
	/* How brightly the edges that face the light, and those opposite, catch
	 * it, from 0 to 1. */
	float rim;
	/* The glass's own color, premultiplied. */
	float tint[4];
};

/** How far past a point the lens reads what is seen there from, rounded up. */
static inline int fx_lens_reach(const struct fx_lens *lens) {
	return lens->depth > 0.0f ? ceilf(lens->strength * (1.0f + lens->dispersion)) + 1 : 0;
}

#endif // !SCENEFX_TYPES_FX_LENS_H
