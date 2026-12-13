/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MT6323_BATTERY_H
#define _MT6323_BATTERY_H

#include <linux/array_size.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/types.h>

#include "mt6323-battery-profile.h"

#define MT6323_GAUGE_PERIOD_SEC	10
#define MT6323_D5_PERIOD_SEC	60
#define MT6323_EMPTY_MV		3400
#define MT6323_SLEEP_REBASE_SEC	3600
#define MT6323_OCV_MAX_DELTA_MV	90
#define MT6323_SLEEP_RELAX_SEC	300
#define MT6323_SLEEP_SPREAD_MV	30
#define MT6323_SLEEP_LOAD_MV	40
#define Z1_BATTERY_CAPACITY_MAH	1200

struct mt6323_gauge {
	struct mt6323_profile_point curve[MT6323_PROFILE_SIZE];
	time64_t sampled;
	time64_t tracked;
	time64_t ui_tracked;
	time64_t sleep_sec;
	s64 charge_01mas;
	int profile_temp;
	int qmax_mah;
	int initial_dod;
	int counter_mv;
	int compensated_mv;
	int sleep_ocv;
	int sleep_vbat;
	int d5;
	int capacity;
	bool sleep_relaxed;
	bool ready;
};

static int mt6323_gauge_lerp(int x, int x0, int x1, int y0, int y1)
{
	if (x0 == x1)
		return y0;
	return y0 + (x - x0) * (y1 - y0) / (x1 - x0);
}

#define MT6323_NTC_VREF_MV	1800
#define MT6323_NTC_PULL_UP_OHMS	16900
#define MT6323_NTC_PULL_DOWN_OHMS	27000

static bool mt6323_gauge_ntc_valid(int mv)
{
	/* An open NTC leaves only the board's pull-up and pull-down divider. */
	const int open_mv = MT6323_NTC_VREF_MV * MT6323_NTC_PULL_DOWN_OHMS /
			    (MT6323_NTC_PULL_UP_OHMS + MT6323_NTC_PULL_DOWN_OHMS);

	return mv > 0 && mv < open_mv;
}

static int mt6323_gauge_temp(int mv)
{
	static const int ntc[] = {
		68237, 53650, 42506, 33892, 27219, 22021, 17926, 14674, 12081,
		10000, 8315, 6948, 5834, 4917, 4161, 3535, 3014,
	};
	int parallel, ohms, i;

	/* BSP 10 kOhm NTC with 16.9 kOhm pull-up and 27 kOhm pull-down. */
	parallel = MT6323_NTC_PULL_UP_OHMS * mv / (MT6323_NTC_VREF_MV - mv);
	if (parallel >= MT6323_NTC_PULL_DOWN_OHMS)
		return -200;
	ohms = parallel * MT6323_NTC_PULL_DOWN_OHMS / (MT6323_NTC_PULL_DOWN_OHMS - parallel);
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
	if (!gauge->ready) {
		int qmax = mt6323_gauge_lerp(temp, t0, t1, mt6323_profile_qmax[upper - 1],
					   mt6323_profile_qmax[upper]);

		/* Keep the BSP's temperature dependence, scaled to the Z1 cell. */
		gauge->qmax_mah = DIV_ROUND_CLOSEST(qmax * Z1_BATTERY_CAPACITY_MAH,
						   mt6323_profile_qmax[2]);
	}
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

static void mt6323_gauge_reset(struct mt6323_gauge *gauge, int dod)
{
	gauge->initial_dod = dod;
	gauge->counter_mv = mt6323_gauge_ocv(gauge, dod);
	gauge->compensated_mv = gauge->counter_mv;
	gauge->charge_01mas = 0;
}

static void mt6323_gauge_seed(struct mt6323_gauge *gauge, time64_t now, time64_t boot_now,
			      int mv, int ocv, int temp, int rtc_soc)
{
	int dod, live_dod, resistance;

	gauge->ready = false;
	mt6323_gauge_build_curve(gauge, temp / 10);
	mt6323_gauge_lookup(gauge, mv, &live_dod, &resistance);
	mt6323_gauge_lookup(gauge, ocv, &dod, &resistance);
	/* Reject the PMIC's stale wakeup reading and false 100% readings. */
	if (abs(ocv - mv) > MT6323_OCV_MAX_DELTA_MV || abs(dod - live_dod) > 30 ||
	    (!dod && live_dod > 10))
		dod = live_dod;
	if (rtc_soc > 0 && rtc_soc <= 100 && mv > MT6323_EMPTY_MV &&
	    abs(100 - rtc_soc - dod) < 40 && (rtc_soc < 100 || live_dod <= 10))
		dod = 100 - rtc_soc;

	mt6323_gauge_reset(gauge, dod);
	gauge->d5 = dod;
	gauge->capacity = clamp(100 - dod, 1, rtc_soc == 100 && !dod ? 100 : 99);
	gauge->tracked = boot_now;
	gauge->ui_tracked = boot_now;
	gauge->sampled = now;
	gauge->sleep_sec = 0;
	gauge->sleep_ocv = 0;
	gauge->sleep_vbat = 0;
	gauge->sleep_relaxed = false;
	gauge->ready = true;
}

static void mt6323_gauge_integrate(struct mt6323_gauge *gauge, s64 charge_01mas)
{
	int dod;

	/* Keep fractional charge across polls and short suspends. */
	gauge->charge_01mas += charge_01mas;
	gauge->charge_01mas = clamp_t(s64, gauge->charge_01mas,
				      (s64)-gauge->initial_dod * gauge->qmax_mah * 360,
				      (s64)(100 - gauge->initial_dod) * gauge->qmax_mah * 360);
	dod = gauge->initial_dod + div_s64(gauge->charge_01mas, gauge->qmax_mah * 360);
	gauge->counter_mv = mt6323_gauge_ocv(gauge, dod);
}

static int mt6323_gauge_reconcile_sleep(struct mt6323_gauge *gauge, int mv, int spread,
				       bool online, bool charging)
{
	bool relaxed = gauge->sleep_relaxed;
	int previous_mv = gauge->sleep_vbat;
	int dod, resistance, ocv = gauge->sleep_ocv;

	gauge->sleep_ocv = 0;
	gauge->sleep_relaxed = false;
	if (online)
		gauge->sleep_vbat = 0;
	if (charging || gauge->sleep_sec < MT6323_SLEEP_REBASE_SEC)
		return 0;

	if (!ocv || ocv < mv || ocv - mv > MT6323_OCV_MAX_DELTA_MV) {
		/* If ADC8 does not refresh, use two consistent, uncharged VBAT
		 * samples from separate long sleeps.
		 */
		if (online || !relaxed)
			return 0;
		gauge->sleep_vbat = 0;
		if (spread > MT6323_SLEEP_SPREAD_MV)
			return 0;
		gauge->sleep_vbat = mv;
		if (!previous_mv || abs(previous_mv - mv) > MT6323_SLEEP_SPREAD_MV)
			return 0;
		/* VBAT still includes wakeup load; use the higher reading and
		 * leave headroom for voltage sag before looking up the BSP curve.
		 */
		ocv = max(previous_mv, mv) + MT6323_SLEEP_LOAD_MV;
	}
	if (ocv >= gauge->counter_mv)
		return 0;

	mt6323_gauge_lookup(gauge, ocv, &dod, &resistance);
	mt6323_gauge_reset(gauge, dod);
	/* Set the discharge target and let normal UI smoothing catch up. */
	gauge->d5 = max(gauge->d5, dod);
	gauge->sleep_sec = 0;
	gauge->sleep_vbat = 0;
	return ocv;
}

static void mt6323_gauge_update(struct mt6323_gauge *gauge, time64_t now, time64_t boot_now,
			       int mv, bool online, bool charging, bool full)
{
	time64_t elapsed = min_t(time64_t, now - gauge->sampled, 60);
	int dod, resistance, counter_current, compensated_current, current_01ma, target, i;

	gauge->sampled = now;
	if (full) {
		if (boot_now - gauge->ui_tracked >= MT6323_GAUGE_PERIOD_SEC) {
			gauge->ui_tracked = boot_now;
			gauge->capacity = min(gauge->capacity + 1, 100);
			gauge->d5 = 100 - gauge->capacity;
			mt6323_gauge_reset(gauge, gauge->d5);
		}
		return;
	}

	/* D2 integrates the inferred current. D3 compensates the loaded VBAT
	 * using that current, and feeds back a second current estimate for D5.
	 */
	mt6323_gauge_lookup(gauge, gauge->counter_mv, &dod, &resistance);
	counter_current = (gauge->counter_mv - mv) * 10000 / resistance;
	mt6323_gauge_lookup(gauge, gauge->compensated_mv, &dod, &resistance);
	compensated_current = (gauge->compensated_mv - mv) * 10000 / resistance;
	current_01ma = charging ? counter_current : max(counter_current, 0);
	mt6323_gauge_integrate(gauge, (s64)current_01ma * elapsed);
	gauge->compensated_mv = mv;
	for (i = 0; i < 6; i++) {
		mt6323_gauge_lookup(gauge, gauge->compensated_mv, &dod, &resistance);
		gauge->compensated_mv = mv + DIV_ROUND_CLOSEST(counter_current * resistance, 10000);
	}
	mt6323_gauge_lookup(gauge, gauge->compensated_mv, &dod, &resistance);
	if (boot_now - gauge->tracked >= MT6323_D5_PERIOD_SEC) {
		gauge->tracked = boot_now;
		if (charging && (counter_current < 0 || compensated_current < 0)) {
			if (gauge->d5 > dod)
				gauge->d5--;
		} else if (gauge->d5 < dod) {
			gauge->d5++;
		}
	}

	if (!online && mv <= MT6323_EMPTY_MV) {
		if (boot_now - gauge->ui_tracked >= MT6323_GAUGE_PERIOD_SEC) {
			gauge->ui_tracked = boot_now;
			gauge->capacity = max(gauge->capacity - 1, 0);
		}
		return;
	}
	target = clamp(100 - gauge->d5, 1, 99);
	if (boot_now - gauge->ui_tracked >= MT6323_D5_PERIOD_SEC) {
		gauge->ui_tracked = boot_now;
		if (charging && gauge->capacity < target)
			gauge->capacity++;
		else if (gauge->capacity > target)
			gauge->capacity--;
	}
}

static void mt6323_gauge_resume(struct mt6323_gauge *gauge, time64_t elapsed,
			       int old_ocv, int ocv)
{
	time64_t short_sleep;

	if (!gauge->ready || elapsed <= 0)
		return;
	/* Accumulate across brief wakes, as the BSP does. Rates are in 0.1 mA. */
	short_sleep = clamp_t(time64_t, MT6323_SLEEP_REBASE_SEC - gauge->sleep_sec, 0, elapsed);
	mt6323_gauge_integrate(gauge, short_sleep * 20 + (elapsed - short_sleep) * 40);

	gauge->sleep_sec += elapsed;
	gauge->sleep_ocv = 0;
	gauge->sleep_relaxed = elapsed >= MT6323_SLEEP_RELAX_SEC;
	if (gauge->sleep_sec >= MT6323_SLEEP_REBASE_SEC && ocv != old_ocv)
		gauge->sleep_ocv = ocv;
}

#endif
