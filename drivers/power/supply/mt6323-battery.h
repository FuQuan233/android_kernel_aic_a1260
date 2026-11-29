/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MT6323_BATTERY_H
#define _MT6323_BATTERY_H

#include <linux/array_size.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/types.h>

#include "mt6323-battery-profile.h"

struct mt6323_gauge {
	struct mt6323_profile_point curve[MT6323_PROFILE_SIZE];
	time64_t sampled;
	time64_t tracked;
	s64 charge_01mas;
	int profile_temp;
	int qmax_mah;
	int initial_dod;
	int observer_mv;
	int capacity;
	bool ready;
};

static int mt6323_gauge_lerp(int x, int x0, int x1, int y0, int y1)
{
	if (x0 == x1)
		return y0;
	return y0 + (x - x0) * (y1 - y0) / (x1 - x0);
}

static int mt6323_gauge_temp(int mv)
{
	static const int ntc[] = {
		68237, 53650, 42506, 33892, 27219, 22021, 17926, 14674, 12081,
		10000, 8315, 6948, 5834, 4917, 4161, 3535, 3014,
	};
	int parallel, ohms, i;

	/* BSP 10 kOhm NTC with 16.9 kOhm pull-up and 27 kOhm pull-down. */
	parallel = 16900 * mv / (1800 - mv);
	if (parallel >= 27000)
		return -200;
	ohms = parallel * 27000 / (27000 - parallel);
	if (ohms >= ntc[0])
		return -200;
	for (i = 1; i < ARRAY_SIZE(ntc); i++) {
		if (ohms >= ntc[i])
			return mt6323_gauge_lerp(ohms, ntc[i - 1], ntc[i],
						 -200 + (i - 1) * 50, -200 + i * 50);
	}
	return 600;
}

static void mt6323_gauge_build_curve(struct mt6323_gauge *gauge, int temp)
{
	const struct mt6323_profile_point *lo, *hi;
	int upper = 1, i, t0, t1;

	temp = clamp(temp, mt6323_profile_temps[0], mt6323_profile_temps[3]);
	if (gauge->ready && gauge->profile_temp == temp)
		return;
	while (upper < 3 && temp > mt6323_profile_temps[upper])
		upper++;
	t0 = mt6323_profile_temps[upper - 1];
	t1 = mt6323_profile_temps[upper];
	lo = mt6323_reference_profile[upper - 1];
	hi = mt6323_reference_profile[upper];
	for (i = 0; i < MT6323_PROFILE_SIZE; i++) {
		gauge->curve[i].dod = hi[i].dod;
		gauge->curve[i].mv = mt6323_gauge_lerp(temp, t0, t1, lo[i].mv, hi[i].mv);
		gauge->curve[i].mohms = mt6323_gauge_lerp(temp, t0, t1, lo[i].mohms, hi[i].mohms);
	}
	gauge->profile_temp = temp;
	if (!gauge->ready)
		gauge->qmax_mah = mt6323_gauge_lerp(temp, t0, t1,
						 mt6323_profile_qmax[upper - 1],
						 mt6323_profile_qmax[upper]);
}

static void mt6323_gauge_lookup(const struct mt6323_gauge *gauge, int mv,
				int *dod, int *mohms)
{
	const struct mt6323_profile_point *p = gauge->curve;
	int i;

	mv = clamp(mv, (int)p[MT6323_PROFILE_SIZE - 1].mv, (int)p[0].mv);
	for (i = 0; i < MT6323_PROFILE_SIZE - 1; i++) {
		if (mv > p[i].mv || mv < p[i + 1].mv)
			continue;
		*dod = mt6323_gauge_lerp(mv, p[i].mv, p[i + 1].mv, p[i].dod, p[i + 1].dod);
		*mohms = mt6323_gauge_lerp(mv, p[i].mv, p[i + 1].mv, p[i].mohms, p[i + 1].mohms);
		return;
	}
	*dod = p[MT6323_PROFILE_SIZE - 1].dod;
	*mohms = p[MT6323_PROFILE_SIZE - 1].mohms;
}

static int mt6323_gauge_ocv(const struct mt6323_gauge *gauge, int dod)
{
	const struct mt6323_profile_point *p = gauge->curve;
	int i;

	for (i = 0; i < MT6323_PROFILE_SIZE - 1; i++) {
		if (dod >= p[i].dod && dod <= p[i + 1].dod)
			return mt6323_gauge_lerp(dod, p[i].dod, p[i + 1].dod, p[i].mv, p[i + 1].mv);
	}
	return p[MT6323_PROFILE_SIZE - 1].mv;
}

static void mt6323_gauge_update(struct mt6323_gauge *gauge, time64_t now,
				int mv, int ocv, int temp, bool charging, bool full)
{
	int dod, resistance, current_01ma, corrected_mv, i;

	mt6323_gauge_build_curve(gauge, temp / 10);
	if (!gauge->ready) {
		/* Discard a retained OCV that disagrees with the live cell voltage. */
		mt6323_gauge_lookup(gauge, abs(ocv - mv) <= 90 ? ocv : mv, &dod, &resistance);
		gauge->initial_dod = dod;
		gauge->observer_mv = mt6323_gauge_ocv(gauge, gauge->initial_dod);
		gauge->capacity = clamp(100 - dod, 1, 99);
		gauge->tracked = now;
		gauge->charge_01mas = 0;
		gauge->sampled = now;
		gauge->ready = true;
		return;
	}
	if (full) {
		gauge->sampled = now;
		/* Follow the BSP's 10-second full-charge UI tracking. */
		if (now - gauge->tracked < 10)
			return;
		gauge->tracked = now;
		gauge->capacity = min(gauge->capacity + 1, 100);
		gauge->initial_dod = 100 - gauge->capacity;
		gauge->observer_mv = mt6323_gauge_ocv(gauge, gauge->initial_dod);
		gauge->charge_01mas = 0;
		return;
	}

	/* The BSP's D2 observer integrates (OCV - VBAT) / R. Keep fractional
	 * charge across samples so a low load does not round down to zero.
	 */
	mt6323_gauge_lookup(gauge, gauge->observer_mv, &dod, &resistance);
	current_01ma = (gauge->observer_mv - mv) * 10000 / resistance;
	gauge->charge_01mas += (s64)current_01ma * min_t(time64_t, now - gauge->sampled, 60);
	gauge->charge_01mas = clamp_t(s64, gauge->charge_01mas,
				      (s64)-gauge->initial_dod * gauge->qmax_mah * 360,
				      (s64)(100 - gauge->initial_dod) * gauge->qmax_mah * 360);
	gauge->sampled = now;
	dod = gauge->initial_dod + div_s64(gauge->charge_01mas, gauge->qmax_mah * 360);
	gauge->observer_mv = mt6323_gauge_ocv(gauge, dod);

	/* Use the BSP's iterative impedance correction and D5 rate limit. */
	corrected_mv = mv;
	for (i = 0; i < 6; i++) {
		mt6323_gauge_lookup(gauge, corrected_mv, &dod, &resistance);
		corrected_mv = mv + DIV_ROUND_CLOSEST(current_01ma * resistance, 10000);
	}
	mt6323_gauge_lookup(gauge, corrected_mv, &dod, &resistance);
	if (now - gauge->tracked < 60)
		return;
	gauge->tracked = now;
	if (charging && current_01ma < 0 && gauge->capacity < min(100 - dod, 99))
		gauge->capacity++;
	else if (!charging && current_01ma >= 0 && gauge->capacity > max(100 - dod, 1))
		gauge->capacity--;
}

#endif
