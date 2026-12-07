/* Shake detection for "shake to find the pointer" (A1). */
#include <math.h>
#include <string.h>

#include "mango/input/shake_detect.h"

void shake_detect_reset(struct shake_detector *d) { memset(d, 0, sizeof(*d)); }

/* Legs along one axis in the window: consecutive motion in one direction.
 * Tiny jitter (under half a pixel) neither ends nor grows a leg. */
static bool axis_shakes(const struct shake_detector *d, int32_t first,
						int32_t n, bool use_x) {
	double leg = 0.0, travel = 0.0;
	int32_t sign = 0, reversals = 0;
	bool last_leg_long = false;

	for (int32_t i = 0; i < n; i++) {
		const struct shake_sample *s =
			&d->s[(first + i) % SHAKE_SAMPLES];
		double v = use_x ? s->dx : s->dy;
		if (fabs(v) < 0.5)
			continue;
		int32_t sg = v > 0 ? 1 : -1;
		travel += fabs(v);
		if (sign == 0 || sg == sign) {
			leg += fabs(v);
		} else {
			bool this_long = leg >= SHAKE_MIN_LEG;
			if (this_long && last_leg_long)
				reversals++;
			last_leg_long = this_long;
			leg = fabs(v);
		}
		sign = sg;
	}
	/* The leg still going counts once it's long enough. */
	if (leg >= SHAKE_MIN_LEG && last_leg_long)
		reversals++;
	return reversals >= SHAKE_REVERSALS && travel >= SHAKE_MIN_TRAVEL;
}

bool shake_detect_add(struct shake_detector *d, uint32_t t, double dx,
					  double dy) {
	/* Motion within SHAKE_BUCKET_MS of the last sample (and the same way
	 * on both axes) joins it, so a 1000 Hz mouse keeps as much history as
	 * a 125 Hz one and each event costs the same. */
	if (d->count > 0) {
		struct shake_sample *last =
			&d->s[(d->head - 1 + SHAKE_SAMPLES) % SHAKE_SAMPLES];
		bool same_x = (last->dx >= 0) == (dx >= 0) || fabs(dx) < 0.5;
		bool same_y = (last->dy >= 0) == (dy >= 0) || fabs(dy) < 0.5;
		if ((uint32_t)(t - last->t) < SHAKE_BUCKET_MS && same_x && same_y) {
			last->dx += dx;
			last->dy += dy;
			goto check;
		}
	}
	d->s[d->head] = (struct shake_sample){.t = t, .dx = dx, .dy = dy};
	d->head = (d->head + 1) % SHAKE_SAMPLES;
	if (d->count < SHAKE_SAMPLES)
		d->count++;
check:;

	/* Only the samples inside the window, oldest first. */
	int32_t n = 0;
	for (int32_t i = 0; i < d->count; i++) {
		int32_t idx = (d->head - 1 - i + 2 * SHAKE_SAMPLES) % SHAKE_SAMPLES;
		if ((uint32_t)(t - d->s[idx].t) > SHAKE_WINDOW_MS)
			break;
		n++;
	}
	int32_t first = (d->head - n + SHAKE_SAMPLES) % SHAKE_SAMPLES;
	return axis_shakes(d, first, n, true) || axis_shakes(d, first, n, false);
}
