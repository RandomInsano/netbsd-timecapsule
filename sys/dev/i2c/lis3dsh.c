/*	$NetBSD$	*/

/*-
 * Copyright (c) 2026 Edwin Amsler <EdwinGuy@Gmail.com>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * ST LIS3DSH 3-axis accelerometer: X, Y, Z and the chip temperature
 * through envsys, and free-fall and motion detection by ST's example
 * programs in the chip's state machines, on INT1 as an optional
 * interrupt.
 *
 * Specification: timecapsule/docs/features/accelerometer.md
 *
 * Sources, ST's public documents only:
 *   [DS]  LIS3DSH datasheet, Doc ID 022405 Rev 1
 *   [AN]  AN3393 "LIS3DSH: 3-axis digital output accelerometer",
 *         Doc ID 018750 Rev 2
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#ifdef _KERNEL_OPT
#include "opt_fdt.h"
#endif

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/atomic.h>
#include <sys/callout.h>
#include <sys/evcnt.h>
#include <sys/workqueue.h>
#include <sys/intr.h>
#include <sys/syslog.h>
#include <sys/time.h>
#include <sys/endian.h>

#include <dev/i2c/i2cvar.h>
#include <dev/sysmon/sysmonvar.h>

#ifdef FDT
#include <dev/fdt/fdtvar.h>
#endif

/* Registers ([DS] table 16) */
#define	LIS_OUT_T	0x0c
#define	LIS_INFO1	0x0d	/* 0x21 */
#define	LIS_WHO_AM_I	0x0f	/* 0x3f */
#define	LIS_STAT	0x18
#define	 LIS_STAT_INT_SM1	0x08
#define	 LIS_STAT_INT_SM2	0x04
#define	LIS_CTRL4	0x20	/* ODR, BDU, axis enables */
#define	 LIS_CTRL4_ODR		__BITS(7, 4)
#define	  LIS_CTRL4_ODR_400HZ	7
#define	 LIS_CTRL4_BDU		0x08	/* axis bytes from one sample */
#define	 LIS_CTRL4_ZEN		0x04
#define	 LIS_CTRL4_YEN		0x02
#define	 LIS_CTRL4_XEN		0x01
#define	LIS_CTRL1	0x21	/* SM1 control: HYST, SM1_PIN, SM1_EN */
#define	LIS_CTRL2	0x22	/* SM2 control */
#define	 LIS_CTRLx_SM_PIN	0x08	/* clear = INT1 */
#define	 LIS_CTRLx_SM_EN	0x01
#define	LIS_CTRL3	0x23	/* interrupt pins */
#define	 LIS_CTRL3_IEA		0x40	/* active high */
#define	 LIS_CTRL3_IEL		0x20	/* pulsed; clear = latched */
#define	 LIS_CTRL3_INT1_EN	0x08
#define	LIS_CTRL5	0x24	/* bandwidth, full scale */
#define	 LIS_CTRL5_BW		__BITS(7, 6)
#define	  LIS_CTRL5_BW_800HZ	0
#define	 LIS_CTRL5_FSCALE	__BITS(5, 3)
#define	  LIS_CTRL5_FSCALE_2G	0
#define	  LIS_CTRL5_NFSCALE	8
#define	LIS_CTRL6	0x25	/* BOOT, FIFO, ADD_INC */
#define	 LIS_CTRL6_ADD_INC	0x10	/* address auto-increment */
#define	LIS_OUT_X_L	0x28	/* X/Y/Z, 16 bit little endian */
#define	LIS_OUT_AXIS_LEN	2
#define	LIS_OUT_T_ZERO	25	/* degC at OUT_T = 0 ([AN] 4.2) */

/* State machine y register blocks: SM1 at 0x40-0x5f, SM2 at 0x60-0x7f */
#define	LIS_SM1		0x40
#define	LIS_SM2		0x60
#define	LIS_ST(sm, n)	((sm) + (n))
#define	LIS_SM_NSTEPS	16			/* program steps */
#define	LIS_TIM1_L(sm)	((sm) + 0x14)
#define	LIS_TIM1_H(sm)	((sm) + 0x15)
#define	LIS_THRS2(sm)	((sm) + 0x16)
#define	LIS_THRS1(sm)	((sm) + 0x17)
#define	LIS_MASK_B(sm)	((sm) + 0x19)
#define	LIS_MASK_A(sm)	((sm) + 0x1a)
#define	LIS_SETT(sm)	((sm) + 0x1b)
#define	LIS_OUTS(sm)	((sm) + 0x1f)		/* read releases the interrupt */

#define	LIS_WHO_AM_I_VAL	0x3f

/* SETTy bits ([AN] 4.34) */
#define	LIS_SETT_R_TAM		0x02
#define	LIS_SETT_SITR		0x01
/* MASKy / OUTSy bits */
#define	LIS_M_PX	0x80
#define	LIS_M_NX	0x40
#define	LIS_M_PY	0x20
#define	LIS_M_NY	0x10
#define	LIS_M_PZ	0x08
#define	LIS_M_NZ	0x04
#define	LIS_M_ALL	(LIS_M_PX | LIS_M_NX | LIS_M_PY | LIS_M_NY | \
			 LIS_M_PZ | LIS_M_NZ)

/* Operation codes ([AN] 6.1 conditions, 6.2 commands) */
#define	LIS_NOP		0x0
#define	LIS_TI1		0x1
#define	LIS_GNTH1	0x5	/* any/triggered axis > THRS1 */
#define	LIS_GNTH2	0x6	/* any/triggered axis > THRS2 */
#define	LIS_LLTH2	0xa	/* all axes <= THRS2 */
/* a program step: reset condition in the high nibble, next condition low */
#define	LIS_STATE(reset, next)						\
	((uint8_t)(__SHIFTIN((reset), __BITS(7, 4)) |			\
	    __SHIFTIN((next), __BITS(3, 0))))
#define	LIS_CONT	0x11

#define	LIS_MOTION_HOLDOFF_MS	1000
#define	LIS_LOG_INTERVAL_S	1	/* s between event messages */

/*
 * Program parameters, as published in [AN] Tables 89 and 90.  Thresholds:
 * 1 LSB = full scale / 2^7 = 15.625 mg at +-2 g.  Timers: 1 LSB = 1/ODR.
 */
#define	LIS_FF_TIM1	0x28	/* 40 samples at 400 Hz = 100 ms */
#define	LIS_FF_THRS2	0x18	/* 24 LSB = 375 mg */
#define	LIS_MOTION_THRS1	0x55	/* 85 LSB = 1.33 g */

/* 400 Hz ([AN] 9.3), block data update, Z/Y/X on */
#define	LIS_CTRL4_CFG							\
	(__SHIFTIN(LIS_CTRL4_ODR_400HZ, LIS_CTRL4_ODR) |		\
	 LIS_CTRL4_BDU |						\
	 LIS_CTRL4_ZEN | LIS_CTRL4_YEN | LIS_CTRL4_XEN)
/* 800 Hz anti-alias filter, +-2 g */
#define	LIS_CTRL5_CFG							\
	(__SHIFTIN(LIS_CTRL5_BW_800HZ, LIS_CTRL5_BW) |			\
	 __SHIFTIN(LIS_CTRL5_FSCALE_2G, LIS_CTRL5_FSCALE))

/* envsys units */
#define	UK_PER_DEGC	1000000		/* microkelvin */
#define	UK_AT_0DEGC	273150000
#define	UG_PER_MG	1000

/* [AN] 9.3 free fall: wait for low g, keep it for TIM1, interrupt */
static const uint8_t lis_freefall_prog[] = {
	LIS_STATE(LIS_NOP, LIS_LLTH2),
	LIS_STATE(LIS_GNTH2, LIS_TI1),
	LIS_CONT,
};

/* [AN] 9.2 wake-up: any axis over THRS1, interrupt */
static const uint8_t lis_motion_prog[] = {
	LIS_STATE(LIS_NOP, LIS_GNTH1),
	LIS_CONT,
};

/* ug per digit by CTRL5 FSCALE ([DS] table 3, So) */
static const uint16_t lis_ug_per_lsb[LIS_CTRL5_NFSCALE] = {
	60, 120, 180, 240, 730, 60, 60, 60
};

enum { LIS_X, LIS_Y, LIS_Z, LIS_TEMP, LIS_NSENS };
static const char *lis_desc[LIS_NSENS] = {
	"X-axis", "Y-axis", "Z-axis", "temperature"
};

struct lis3dsh_softc {
	device_t		sc_dev;
	i2c_tag_t		sc_tag;
	i2c_addr_t		sc_addr;
	u_int			sc_ug_per_lsb;
	struct sysmon_envsys	*sc_sme;
	envsys_data_t		sc_sens[LIS_NSENS];

	/* INT1 */
	void			*sc_ih;
	struct workqueue	*sc_wq;
	struct work		sc_work;
	volatile u_int		sc_work_pending;
	volatile u_int		sc_sm2_restart;	/* hold-off over: re-enable SM2 */
	volatile u_int		sc_initial_check; /* attach-time look, not an interrupt */
	callout_t		sc_holdoff;
	struct evcnt		sc_ev_freefall;
	struct evcnt		sc_ev_motion;
	struct evcnt		sc_ev_other;
	struct timeval		sc_lastlog;
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "st,lis3dsh-accel" },
	{ .compat = "st,lis3dsh" },
	DEVICE_COMPAT_EOL
};

static int	lis3dsh_match(device_t, cfdata_t, void *);
static void	lis3dsh_attach(device_t, device_t, void *);

CFATTACH_DECL_NEW(lis3dsh, sizeof(struct lis3dsh_softc),
    lis3dsh_match, lis3dsh_attach, NULL, NULL);

static int
lis3dsh_read(struct lis3dsh_softc *sc, uint8_t reg, uint8_t *val)
{
	return iic_smbus_read_byte(sc->sc_tag, sc->sc_addr, reg, val, 0);
}

static int
lis3dsh_write(struct lis3dsh_softc *sc, uint8_t reg, uint8_t val)
{
	return iic_smbus_write_byte(sc->sc_tag, sc->sc_addr, reg, val, 0);
}

static int
lis3dsh_match(device_t parent, cfdata_t cf, void *aux)
{
	struct i2c_attach_args *ia = aux;
	int match_result;
	uint8_t id = 0;

	if (!iic_use_direct_match(ia, cf, compat_data, &match_result))
		return 0;	/* no indirect probing */
	if (match_result <= 0)
		return match_result;

	/*
	 * One DT may serve board variants with and without the chip:
	 * attach only if it answers with the right ID.
	 */
	if (iic_acquire_bus(ia->ia_tag, 0))
		return 0;
	if (iic_smbus_read_byte(ia->ia_tag, ia->ia_addr, LIS_WHO_AM_I, &id, 0))
		id = 0;
	iic_release_bus(ia->ia_tag, 0);

	return id == LIS_WHO_AM_I_VAL ? match_result : 0;
}

static int
lis3dsh_load_prog(struct lis3dsh_softc *sc, uint8_t sm, const uint8_t *prog,
    size_t len)
{
	size_t i;
	int error;

	for (i = 0; i < LIS_SM_NSTEPS; i++)
		if ((error = lis3dsh_write(sc, LIS_ST(sm, i),
		    i < len ? prog[i] : 0)) != 0)
			return error;
	return 0;
}

/* INT1 is enabled separately, once the handler is in place */
static int
lis3dsh_configure(struct lis3dsh_softc *sc)
{
	static const struct { uint8_t reg, val; } seq[] = {
		{ LIS_CTRL4,		LIS_CTRL4_CFG },
		{ LIS_CTRL5,		LIS_CTRL5_CFG },
		{ LIS_CTRL6,		LIS_CTRL6_ADD_INC },	/* X/Y/Z reads */
		{ LIS_CTRL3,		LIS_CTRL3_IEA },	/* latched */
		/* SM1: free fall, [AN] Table 90 */
		{ LIS_TIM1_L(LIS_SM1),	LIS_FF_TIM1 & 0xff },
		{ LIS_TIM1_H(LIS_SM1),	LIS_FF_TIM1 >> 8 },
		{ LIS_THRS2(LIS_SM1),	LIS_FF_THRS2 },
		{ LIS_MASK_B(LIS_SM1),	LIS_M_PX | LIS_M_PY | LIS_M_PZ },
		{ LIS_MASK_A(LIS_SM1),	LIS_M_PX | LIS_M_PY | LIS_M_PZ },
		{ LIS_SETT(LIS_SM1),	LIS_SETT_R_TAM | LIS_SETT_SITR },
		/* SM2: motion, [AN] Table 89 (masks and SITR added) */
		{ LIS_THRS1(LIS_SM2),	LIS_MOTION_THRS1 },
		{ LIS_MASK_B(LIS_SM2),	LIS_M_ALL },
		{ LIS_MASK_A(LIS_SM2),	LIS_M_ALL },
		{ LIS_SETT(LIS_SM2),	LIS_SETT_SITR },
	};
	uint8_t v;
	u_int i;
	int error;

	/* stop both state machines and drop anything latched */
	if ((error = lis3dsh_write(sc, LIS_CTRL1, 0)) != 0 ||
	    (error = lis3dsh_write(sc, LIS_CTRL2, 0)) != 0)
		return error;
	lis3dsh_read(sc, LIS_OUTS(LIS_SM1), &v);
	lis3dsh_read(sc, LIS_OUTS(LIS_SM2), &v);

	for (i = 0; i < __arraycount(seq); i++)
		if ((error = lis3dsh_write(sc, seq[i].reg, seq[i].val)) != 0)
			return error;
	if ((error = lis3dsh_load_prog(sc, LIS_SM1, lis_freefall_prog,
	    sizeof(lis_freefall_prog))) != 0 ||
	    (error = lis3dsh_load_prog(sc, LIS_SM2, lis_motion_prog,
	    sizeof(lis_motion_prog))) != 0)
		return error;

	if ((error = lis3dsh_write(sc, LIS_CTRL1, LIS_CTRLx_SM_EN)) != 0)
		return error;
	return lis3dsh_write(sc, LIS_CTRL2, LIS_CTRLx_SM_EN);
}

static void
lis3dsh_refresh(struct sysmon_envsys *sme, envsys_data_t *edata)
{
	struct lis3dsh_softc *sc = sme->sme_cookie;
	const int i = edata->sensor;
	uint8_t reg, buf[LIS_OUT_AXIS_LEN];
	int error;

	if (iic_acquire_bus(sc->sc_tag, 0)) {
		edata->state = ENVSYS_SINVALID;
		return;
	}
	if (i == LIS_TEMP) {
		error = lis3dsh_read(sc, LIS_OUT_T, &buf[0]);
	} else {
		reg = LIS_OUT_X_L + LIS_OUT_AXIS_LEN * i;
		error = iic_exec(sc->sc_tag, I2C_OP_READ_WITH_STOP, sc->sc_addr,
		    &reg, sizeof(reg), buf, sizeof(buf), 0);
	}
	iic_release_bus(sc->sc_tag, 0);
	if (error) {
		edata->state = ENVSYS_SINVALID;
		return;
	}

	if (i == LIS_TEMP) {
		edata->value_cur =
		    (LIS_OUT_T_ZERO + (int8_t)buf[0]) * UK_PER_DEGC +
		    UK_AT_0DEGC;
	} else {
		const int16_t raw = (int16_t)le16dec(buf);
		edata->value_cur = (int32_t)raw * (int32_t)sc->sc_ug_per_lsb
		    / UG_PER_MG;
	}
	edata->state = ENVSYS_SVALID;
}

#ifdef FDT
static void
lis3dsh_holdoff_done(void *arg)
{
	struct lis3dsh_softc *sc = arg;

	atomic_swap_uint(&sc->sc_sm2_restart, 1);
	if (atomic_swap_uint(&sc->sc_work_pending, 1) == 0)
		workqueue_enqueue(sc->sc_wq, &sc->sc_work, NULL);
}

static void
lis3dsh_work(struct work *wk, void *arg)
{
	static const struct timeval lograte = { LIS_LOG_INTERVAL_S, 0 };
	struct lis3dsh_softc *sc = arg;
	uint8_t stat = 0, outs1 = 0, outs2 = 0, v;
	bool freefall = false, motion = false, restart, initial;

	atomic_swap_uint(&sc->sc_work_pending, 0);
	restart = atomic_swap_uint(&sc->sc_sm2_restart, 0) != 0;
	initial = atomic_swap_uint(&sc->sc_initial_check, 0) != 0;

	if (iic_acquire_bus(sc->sc_tag, 0))
		return;
	if (lis3dsh_read(sc, LIS_STAT, &stat) == 0) {
		if (stat & LIS_STAT_INT_SM1) {
			lis3dsh_read(sc, LIS_OUTS(LIS_SM1), &outs1);
			freefall = true;
		}
		if (stat & LIS_STAT_INT_SM2) {
			lis3dsh_read(sc, LIS_OUTS(LIS_SM2), &outs2);
			motion = true;
			/*
			 * Pause SM2 while the unit is being moved; drop an
			 * interrupt it latched in between (reading OUTS2 clears
			 * it, so not into outs2).
			 */
			lis3dsh_write(sc, LIS_CTRL2, 0);
			lis3dsh_read(sc, LIS_OUTS(LIS_SM2), &v);
		}
	}
	if (restart && !motion)
		lis3dsh_write(sc, LIS_CTRL2, LIS_CTRLx_SM_EN);
	iic_release_bus(sc->sc_tag, 0);

	if (motion)
		callout_schedule(&sc->sc_holdoff,
		    mstohz(LIS_MOTION_HOLDOFF_MS));
	if (freefall)
		sc->sc_ev_freefall.ev_count++;
	if (motion)
		sc->sc_ev_motion.ev_count++;
	if (!freefall && !motion && !restart && !initial)
		sc->sc_ev_other.ev_count++;

	if ((freefall || motion) && ratecheck(&sc->sc_lastlog, &lograte))
		log(LOG_NOTICE, "%s: %s%s%s (OUTS1 0x%02x, OUTS2 0x%02x)\n",
		    device_xname(sc->sc_dev), freefall ? "free fall" : "",
		    freefall && motion ? ", " : "", motion ? "motion" : "",
		    outs1, outs2);
}

static int
lis3dsh_intr(void *arg)
{
	struct lis3dsh_softc *sc = arg;

	if (atomic_swap_uint(&sc->sc_work_pending, 1) == 0)
		workqueue_enqueue(sc->sc_wq, &sc->sc_work, NULL);
	return 1;
}
#endif /* FDT */

static void
lis3dsh_intr_init(struct lis3dsh_softc *sc, int phandle)
{
	const char *xname = device_xname(sc->sc_dev);

	evcnt_attach_dynamic(&sc->sc_ev_freefall, EVCNT_TYPE_MISC, NULL,
	    xname, "free fall");
	evcnt_attach_dynamic(&sc->sc_ev_motion, EVCNT_TYPE_MISC, NULL,
	    xname, "motion");
	evcnt_attach_dynamic(&sc->sc_ev_other, EVCNT_TYPE_MISC, NULL,
	    xname, "other interrupt");

#ifdef FDT
	char intrstr[128];
	uint8_t ctrl3;

	if (phandle <= 0 || (!of_hasprop(phandle, "interrupts") &&
	    !of_hasprop(phandle, "interrupts-extended")))
		return;
	if (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr)))
		strlcpy(intrstr, "?", sizeof(intrstr));

	if (workqueue_create(&sc->sc_wq, xname, lis3dsh_work, sc, PRI_NONE,
	    IPL_VM, WQ_MPSAFE) != 0) {
		aprint_error_dev(sc->sc_dev, "couldn't create workqueue\n");
		return;
	}
	callout_init(&sc->sc_holdoff, CALLOUT_MPSAFE);
	callout_setfunc(&sc->sc_holdoff, lis3dsh_holdoff_done, sc);

	sc->sc_ih = fdtbus_intr_establish_xname(phandle, 0, IPL_VM,
	    FDT_INTR_MPSAFE, lis3dsh_intr, sc, xname);
	if (sc->sc_ih == NULL) {
		aprint_error_dev(sc->sc_dev,
		    "couldn't establish INT1 interrupt on %s\n", intrstr);
		return;
	}

	if (iic_acquire_bus(sc->sc_tag, 0) != 0)
		return;
	if (lis3dsh_read(sc, LIS_CTRL3, &ctrl3) == 0)
		lis3dsh_write(sc, LIS_CTRL3, ctrl3 | LIS_CTRL3_INT1_EN);
	iic_release_bus(sc->sc_tag, 0);
	aprint_normal_dev(sc->sc_dev, "free fall and motion on INT1, %s\n",
	    intrstr);

	/* an event latched between configure and here gave no edge */
	atomic_swap_uint(&sc->sc_initial_check, 1);
	lis3dsh_intr(sc);
#endif /* FDT */
}

static void
lis3dsh_attach(device_t parent, device_t self, void *aux)
{
	struct lis3dsh_softc *sc = device_private(self);
	struct i2c_attach_args *ia = aux;
	uint8_t info1 = 0, ctrl5 = 0;
	int error, i;

	sc->sc_dev = self;
	sc->sc_tag = ia->ia_tag;
	sc->sc_addr = ia->ia_addr;

	aprint_naive("\n");
	if ((error = iic_acquire_bus(sc->sc_tag, 0)) == 0) {
		lis3dsh_read(sc, LIS_INFO1, &info1);
		error = lis3dsh_configure(sc);
		if (error == 0)
			error = lis3dsh_read(sc, LIS_CTRL5, &ctrl5);
		iic_release_bus(sc->sc_tag, 0);
	}
	aprint_normal(": LIS3DSH accelerometer (INFO1 0x%02x)\n", info1);
	if (error) {
		aprint_error_dev(self, "configuration failed, error %d\n",
		    error);
		return;
	}
	sc->sc_ug_per_lsb = lis_ug_per_lsb[__SHIFTOUT(ctrl5, LIS_CTRL5_FSCALE)];

	sc->sc_sme = sysmon_envsys_create();
	sc->sc_sme->sme_name = device_xname(self);
	sc->sc_sme->sme_cookie = sc;
	sc->sc_sme->sme_refresh = lis3dsh_refresh;
	for (i = 0; i < LIS_NSENS; i++) {
		/* envsys has no acceleration unit: plain integers, milli-g */
		sc->sc_sens[i].units = i == LIS_TEMP ? ENVSYS_STEMP :
		    ENVSYS_INTEGER;
		sc->sc_sens[i].state = ENVSYS_SINVALID;
		strlcpy(sc->sc_sens[i].desc, lis_desc[i],
		    sizeof(sc->sc_sens[i].desc));
		if (sysmon_envsys_sensor_attach(sc->sc_sme, &sc->sc_sens[i]))
			goto fail;
	}
	if (sysmon_envsys_register(sc->sc_sme)) {
		aprint_error_dev(self, "unable to register with sysmon\n");
		goto fail;
	}

#ifdef FDT
	lis3dsh_intr_init(sc,
	    ia->ia_cookietype == I2C_COOKIE_OF ? (int)ia->ia_cookie : -1);
#else
	lis3dsh_intr_init(sc, -1);
#endif
	return;
fail:
	sysmon_envsys_destroy(sc->sc_sme);
	sc->sc_sme = NULL;
}
