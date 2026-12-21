// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * winglm-batteryd - state of charge for the LG Wing's fuel gauge
 *
 * The PM7250B "QG" fuel gauge only measures voltage and current. Its 4.19
 * driver (qpnp-qg) hands the samples to userspace through /dev/qg and waits
 * for the state of charge in return; on Android a closed Qualcomm daemon does
 * that. Without one the percentage stays where it was at power-on.
 *
 * This daemon counts the charge that flows in and out and pulls the result
 * slowly towards the value the voltage gives, with the open circuit voltage
 * table of the phone's battery (in the kernel, /dev/qg_battery).
 *
 * usage: winglm-batteryd [-n] [-v]
 *   -n  only watch: calculate, but do not hand anything to the kernel
 *   -v  print every sample
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- kernel interface: include/uapi/linux/qg.h, qg-profile.h ---- */
#define MAX_FIFO_LENGTH 16
enum {
	QG_SOC, QG_OCV_UV, QG_RBAT_MOHM, QG_PON_OCV_UV, QG_GOOD_OCV_UV, QG_ESR,
	QG_CHARGE_COUNTER, QG_FIFO_TIME_DELTA, QG_BATT_SOC, QG_CC_SOC,
	QG_ESR_CHARGE_DELTA, QG_ESR_DISCHARGE_DELTA, QG_ESR_CHARGE_SF,
	QG_ESR_DISCHARGE_SF, QG_FULL_SOC, QG_CLEAR_LEARNT_DATA, QG_SYS_SOC,
	QG_V_IBAT, QG_MAX,
};
struct fifo_data { uint32_t v, i, count, interval; };
struct qg_param { uint32_t data; bool valid; };
struct qg_kernel_data {
	uint32_t seq_no, fifo_time, fifo_length;
	struct fifo_data fifo[MAX_FIFO_LENGTH];
	struct qg_param param[QG_MAX];
};
struct qg_user_data { struct qg_param param[QG_MAX]; };

enum { TABLE_SOC_OCV1 /* charging */, TABLE_SOC_OCV2 /* discharging */ };
struct battery_params {
	int soc, ocv_uv, fcc_mah, slope, var, batt_temp, table_index;
};
#define BPIOCXSOC _IOWR('B', 0x01, struct battery_params)

/* ---- the battery (LGE BL-T52, 4000 mAh) ---- */
#define FLOAT_UV	4430000	/* end of charging: this voltage ... */
#define ITERM_UA	800000	/* ... and the current fallen to this */
#define CUTOFF_UV	3400000	/* the driver's vbatt_cutoff: 0 % */
#define CUTOFF_UA	300000	/* load assumed at that point */
#define DEFAULT_FCC_UAH	3969000
/* Voltage drop under load, fitted to load steps on the phone (0.4 A in, 0.9 A
 * out, 33 C; 2 mV rms): R0 at once, R1 more within about a minute. At high
 * current it is less: 0.14 ohm in total at 2.5 A. */
#define R0_OHM		0.175
#define R1_OHM		0.060
#define R1_SECS		60.0
#define R_HIGH_SCALE	0.6
#define R_LOW_UA	900000
#define R_HIGH_UA	2500000

#define SOC_MAX		10000.0	/* the kernel's unit: 0.01 % */
#define SNAP		1000.0	/* start value this far off: take the voltage's */
#define SNAP_SECS	120.0

#define PSY "/sys/class/power_supply/"

static int qg, prof;
static bool verbose;

static long read_long(const char *path, long def)
{
	char b[32];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return def;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0)
		return def;
	b[n] = 0;
	return strtol(b, NULL, 10);
}

static double clamp(double x, double lo, double hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

static double r_scale(double i_ua)
{
	double x = (fabs(i_ua) - R_LOW_UA) / (R_HIGH_UA - R_LOW_UA);

	return 1 - (1 - R_HIGH_SCALE) * clamp(x, 0, 1);
}

/* voltage drop once the current has been flowing for a while */
static double drop(double i_ua)
{
	return i_ua * (R0_OHM + R1_OHM) * r_scale(i_ua);
}

/* State of charge at this open circuit voltage, < 0: no answer. The tables
 * for charging and discharging are up to 5 % apart (hysteresis); around zero
 * current take something in between instead of jumping. */
static double soc_at(double ocv_uv, int temp, double i_ua)
{
	struct battery_params p = { .ocv_uv = (int)ocv_uv, .batt_temp = temp };
	double w = clamp(0.5 - i_ua / 400000, 0, 1), chg;

	p.table_index = TABLE_SOC_OCV1;
	if (ioctl(prof, BPIOCXSOC, &p) < 0)
		return -1;
	chg = p.soc;
	p.table_index = TABLE_SOC_OCV2;
	if (ioctl(prof, BPIOCXSOC, &p) < 0)
		return -1;
	return w * chg + (1 - w) * p.soc;
}

/* 100 % on the screen is where the charger stops, 0 % is the voltage at which
 * the phone switches off */
static void limits(int temp, double *full, double *empty)
{
	*full = soc_at(FLOAT_UV - drop(ITERM_UA), temp, -ITERM_UA);
	*empty = soc_at(CUTOFF_UV + drop(CUTOFF_UA), temp, CUTOFF_UA);
	if (*full < 5000 || *empty < 0 || *empty > 2000) {
		*full = SOC_MAX;
		*empty = 0;
	}
}

/* How long the voltage takes to win over the counted charge. The more
 * current flows, the less the voltage says about the charge. */
static double tau(double i_ua)
{
	double a = fabs(i_ua);

	return a < 100000 ? 1800 : a < 600000 ? 3600 : a < 1500000 ? 7200 : 21600;
}

static double soc = -1;		/* state of charge */
static double cc = -1;		/* counted only while charging: capacity learning */
static double start_secs, start_sum;
static bool started;
static double ocv_uv;
static double v1 = NAN;	/* the slow part of the voltage drop */

static void sample(const struct fifo_data *f, int temp, double fcc)
{
	double i = (int32_t)f->i, v = f->v;	/* i > 0: discharging */
	double dt = (double)f->interval * f->count / 1000;
	double d, sv, r1 = i * R1_OHM * r_scale(i);

	if (dt <= 0 || dt > 3600 || v < 2500000 || v > 4700000)
		return;
	d = i * dt / 3600 / fcc * SOC_MAX;
	v1 = isnan(v1) ? r1 : v1 + (r1 - v1) * (1 - exp(-dt / R1_SECS));
	ocv_uv = v + i * R0_OHM * r_scale(i) + v1;
	sv = soc_at(ocv_uv, temp, i);

	soc -= d;
	if (i < 0)
		cc = clamp(cc - d, 0, SOC_MAX);
	if (sv >= 0) {
		if (!started) {
			/* The first value is the kernel's: what was stored at
			 * the last shutdown or a voltage under load. */
			start_secs += dt;
			start_sum += sv * dt;
			if (start_secs >= SNAP_SECS) {
				double m = start_sum / start_secs;

				if (fabs(m - soc) > SNAP) {
					printf("start value %.1f %%, voltage says %.1f %%: using that\n",
					       soc / 100, m / 100);
					soc = cc = m;
				}
				started = true;
			}
		}
		soc += (sv - soc) * (1 - exp(-dt / tau(i)));
	}
	soc = clamp(soc, 0, SOC_MAX);
	if (i >= 0)
		cc = soc;
	if (verbose)
		printf("  v=%.0f mV i=%.0f mA dt=%.1f s ocv=%.0f mV voltage-soc=%.2f soc=%.2f\n",
		       v / 1000, i / 1000, dt, ocv_uv / 1000, sv / 100, soc / 100);
}

static void set(struct qg_user_data *u, int id, double val)
{
	u->param[id].data = (uint32_t)lround(val);
	u->param[id].valid = true;
}

int main(int argc, char **argv)
{
	bool dry = false;
	double full, empty;
	int c, last = -1;

	while ((c = getopt(argc, argv, "nv")) != -1) {
		if (c == 'n')
			dry = true;
		else if (c == 'v')
			verbose = true;
		else
			return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	prof = open("/dev/qg_battery", O_RDONLY | O_CLOEXEC);
	qg = open("/dev/qg", (dry ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	if (qg < 0 || prof < 0) {
		perror("/dev/qg, /dev/qg_battery");
		return 1;
	}

	limits(read_long(PSY "bms/temp", 250), &full, &empty);
	soc = clamp(read_long(PSY "bms/real_capacity", 50), 0, 100);
	printf("start at %.0f %%%s\n", soc, dry ? ", only watching" : "");
	soc = cc = empty + soc / 100 * (full - empty);

	for (;;) {
		struct pollfd p = { .fd = qg, .events = POLLIN };
		struct qg_kernel_data k;
		struct qg_user_data u;
		double fcc, sys;
		int temp;
		bool done;

		if (poll(&p, 1, -1) < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			return 1;
		}
		if (read(qg, &k, sizeof(k)) != (ssize_t)sizeof(k)) {
			if (errno == EINTR || errno == EFAULT) {
				usleep(100000);	/* false wakeup */
				continue;
			}
			perror("read /dev/qg");
			return 1;
		}

		temp = read_long(PSY "bms/temp", 250);
		fcc = read_long(PSY "bms/charge_full", DEFAULT_FCC_UAH);
		if (fcc < DEFAULT_FCC_UAH / 2 || fcc > DEFAULT_FCC_UAH * 1.2)
			fcc = DEFAULT_FCC_UAH;

		/* a voltage measured at rest, after sleep */
		if (k.param[QG_GOOD_OCV_UV].valid) {
			double s = soc_at(k.param[QG_GOOD_OCV_UV].data, temp, 0);

			if (s >= 0) {
				soc = cc = s;
				ocv_uv = k.param[QG_GOOD_OCV_UV].data;
				v1 = 0;
				started = true;
			}
		}
		if (k.fifo_length > MAX_FIFO_LENGTH)
			k.fifo_length = MAX_FIFO_LENGTH;
		for (uint32_t n = 0; n < k.fifo_length; n++)
			sample(&k.fifo[n], temp, fcc);

		limits(temp, &full, &empty);
		done = read_long(PSY "battery/charge_done", 0) == 1;
		if (done && soc < full)
			soc = full;
		/* just under 100 % is shown as 99 % until the charger is done */
		sys = done ? SOC_MAX :
		      clamp((soc - empty) / (full - empty) * SOC_MAX, 0, SOC_MAX - 1);

		if (verbose || (int)(sys / 100) != last)
			printf("seq %u: %.2f %% (cell %.2f %%, full %.1f, empty %.1f), %.0f mV, %.1f C%s\n",
			       k.seq_no, sys / 100, soc / 100, full / 100, empty / 100,
			       ocv_uv / 1000, temp / 10.0, done ? ", charged" : "");
		last = (int)(sys / 100);

		if (dry || ocv_uv <= 0)
			continue;
		memset(&u, 0, sizeof(u));
		set(&u, QG_SYS_SOC, sys);
		set(&u, QG_BATT_SOC, soc);
		set(&u, QG_CC_SOC, cc);
		set(&u, QG_OCV_UV, ocv_uv);
		set(&u, QG_RBAT_MOHM, (R0_OHM + R1_OHM) * 1000);
		if (write(qg, &u, sizeof(u)) != (ssize_t)sizeof(u)) {
			perror("write /dev/qg");
			return 1;
		}
	}
}
