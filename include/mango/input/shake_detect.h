/* Shake detection for "shake to find the pointer" (A1): pure, no wlroots,
 * so tests can feed it motion. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SHAKE_SAMPLES 128

/* A quick back-and-forth along one axis within SHAKE_WINDOW_MS: at least
 * SHAKE_REVERSALS turns between legs of SHAKE_MIN_LEG logical pixels or
 * more, and SHAKE_MIN_TRAVEL in all. Tuned so aiming, sweeps and circles
 * don't count (tests/shake_detect_test.c). */
#define SHAKE_WINDOW_MS 500
#define SHAKE_REVERSALS 4
#define SHAKE_MIN_LEG 40.0
#define SHAKE_MIN_TRAVEL 600.0
/* Motion closer together than this is one sample. */
#define SHAKE_BUCKET_MS 8

struct shake_sample {
	uint32_t t;
	double dx, dy;
};

struct shake_detector {
	struct shake_sample s[SHAKE_SAMPLES];
	int32_t head;  /* next slot */
	int32_t count; /* valid samples */
};

void shake_detect_reset(struct shake_detector *d);
/* Adds one motion sample (time in ms, delta in logical pixels) and says
 * whether the recent motion is a shake. */
bool shake_detect_add(struct shake_detector *d, uint32_t t, double dx,
					  double dy);
