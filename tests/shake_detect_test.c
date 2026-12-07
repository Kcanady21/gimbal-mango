/* Tests for the shake detector (A1). Build and run:
 *   cc -Iinclude tests/shake_detect_test.c src/input/shake_detect.c -lm -o /tmp/shake-test && /tmp/shake-test
 * (also `meson test` as shake-detect). Motion arrives as a mouse sends it:
 * one sample every 8 ms (125 Hz) unless said. */
#include <math.h>
#include <stdio.h>

#include "mango/input/shake_detect.h"

static int failures;

#define CHECK(cond, what)                                                     \
	do {                                                                      \
		if (!(cond)) {                                                        \
			printf("FAIL: %s\n", what);                                       \
			failures++;                                                       \
		} else {                                                              \
			printf("ok: %s\n", what);                                         \
		}                                                                     \
	} while (0)

/* Moves `legs` legs of `len` px back and forth along x (or y), `ms` per
 * leg, in 8 ms steps. Returns whether any sample said "shake". */
static bool wave(struct shake_detector *d, uint32_t *t, int legs, double len,
				 uint32_t ms, bool vertical) {
	bool hit = false;
	int steps = (int)(ms / 8);
	for (int l = 0; l < legs; l++) {
		double dir = (l % 2) ? -1.0 : 1.0;
		for (int s = 0; s < steps; s++) {
			double v = dir * len / steps;
			*t += 8;
			hit |= vertical ? shake_detect_add(d, *t, 0.3, v)
							: shake_detect_add(d, *t, v, 0.3);
		}
	}
	return hit;
}

int main(void) {
	struct shake_detector d;
	uint32_t t = 1000;

	shake_detect_reset(&d);
	CHECK(wave(&d, &t, 6, 160, 80, false), "a shake (6 legs of 160 px, 80 ms each)");

	shake_detect_reset(&d);
	CHECK(wave(&d, &t, 6, 160, 80, true), "a vertical shake");

	shake_detect_reset(&d);
	CHECK(!wave(&d, &t, 1, 2500, 300, false), "a fast straight move across the screen");

	shake_detect_reset(&d);
	CHECK(!wave(&d, &t, 6, 160, 400, false), "slow sweeps back and forth (400 ms legs)");

	shake_detect_reset(&d);
	CHECK(!wave(&d, &t, 8, 20, 40, false), "small jitter while aiming (20 px legs)");

	shake_detect_reset(&d);
	CHECK(!wave(&d, &t, 3, 200, 80, false), "only two turns");

	/* Circles: x and y each turn, but slowly (500 ms a circle, r = 100). */
	shake_detect_reset(&d);
	bool hit = false;
	double px = 100, py = 0;
	for (int i = 1; i <= 250; i++) {
		double a = 2 * M_PI * i / 62.5;
		double nx = 100 * cos(a), ny = 100 * sin(a);
		t += 8;
		hit |= shake_detect_add(&d, t, nx - px, ny - py);
		px = nx;
		py = ny;
	}
	CHECK(!hit, "circles");

	/* A drag-like move: one way, a stop, back once. */
	shake_detect_reset(&d);
	CHECK(!wave(&d, &t, 2, 400, 150, false), "a drag there and back");

	/* A 1000 Hz gaming mouse shaking: same detection. */
	shake_detect_reset(&d);
	hit = false;
	for (int l = 0; l < 6; l++) {
		double dir = (l % 2) ? -1.0 : 1.0;
		for (int s = 0; s < 80; s++) {
			t += 1;
			hit |= shake_detect_add(&d, t, dir * 2.0, 0);
		}
	}
	CHECK(hit, "a shake from a 1000 Hz mouse (6 legs of 160 px)");

	/* An old shake no longer counts after the window. */
	shake_detect_reset(&d);
	wave(&d, &t, 6, 160, 80, false);
	t += 2000;
	CHECK(!shake_detect_add(&d, t, 5, 0), "nothing a while after a shake");

	printf("%d failure(s)\n", failures);
	return failures ? 1 : 0;
}
