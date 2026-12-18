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
 * Broadcom iProc PWM controller: four channels, each a 16-bit period and
 * duty count of a prescaled clock.
 *
 * Specification: timecapsule/docs/features/pwm-controller.md
 *
 * Sources: register layout and update sequence as documented by Linux's
 * pwm-bcm-iproc.c (read as documentation only), confirmed
 * on a BCM53018 by register reads and a fan's speed: a new period, duty
 * or polarity takes effect only when the channel's enable bit goes from
 * 0 to 1.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/pwm/pwmvar.h>

#include <dev/fdt/fdtvar.h>

#define	IPROC_PWM_NCHAN		4

#define	IPROC_PWM_CTRL		0x00
#define	 CTRL_EN(ch)		__BIT(ch)
#define	 CTRL_POLARITY(ch)	__BIT(8 + (ch))	/* 1 = active high */
#define	IPROC_PWM_PERIOD(ch)	(0x04 + 8 * (ch))
#define	IPROC_PWM_DUTY(ch)	(0x08 + 8 * (ch))
#define	 CNT_MAX		0xffff
#define	 PERIOD_MIN		2
#define	IPROC_PWM_PRESCALE	0x24
#define	 PRESCALE(ch)		__BITS((3 - (ch)) * 6 + 5, (3 - (ch)) * 6)
#define	 PRESCALE_MAX		63

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "brcm,iproc-pwm" },
	DEVICE_COMPAT_EOL
};

struct iproc_pwm_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	kmutex_t		sc_lock;

	struct pwm_controller	sc_pwm[IPROC_PWM_NCHAN];
	struct pwm_config	sc_conf[IPROC_PWM_NCHAN];

	u_int			sc_clkfreq;
};

#define	PWM_READ(sc, reg)		\
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	PWM_WRITE(sc, reg, val)		\
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

#define	PWM_CHAN(pwm)	((u_int)(uintptr_t)(pwm)->pwm_priv)

static pwm_tag_t
iproc_pwm_get_tag(device_t dev, const void *data, size_t len)
{
	struct iproc_pwm_softc * const sc = device_private(dev);
	const u_int *pwm = data;

	if (len != 16)
		return NULL;

	const u_int index = be32toh(pwm[1]);
	if (index >= IPROC_PWM_NCHAN)
		return NULL;

	const u_int period = be32toh(pwm[2]);
	const u_int polarity = be32toh(pwm[3]);

	sc->sc_conf[index].period = period;
	sc->sc_conf[index].polarity =
	    polarity ? PWM_ACTIVE_LOW : PWM_ACTIVE_HIGH;

	return &sc->sc_pwm[index];
}

static struct fdtbus_pwm_controller_func iproc_pwm_funcs = {
	.get_tag = iproc_pwm_get_tag
};

static int
iproc_pwm_enable(pwm_tag_t pwm, bool enable)
{
	struct iproc_pwm_softc * const sc = device_private(pwm->pwm_dev);
	const u_int ch = PWM_CHAN(pwm);
	uint32_t ctrl, octrl;

	mutex_enter(&sc->sc_lock);
	octrl = ctrl = PWM_READ(sc, IPROC_PWM_CTRL);
	if (enable)
		ctrl |= CTRL_EN(ch);
	else
		ctrl &= ~CTRL_EN(ch);

	if (ctrl != octrl) {
		PWM_WRITE(sc, IPROC_PWM_CTRL, ctrl);
		/* settings take effect on the enable edge; >= 400 ns apart */
		delay(1);
	}
	mutex_exit(&sc->sc_lock);

	return 0;
}

static int
iproc_pwm_get_config(pwm_tag_t pwm, struct pwm_config *conf)
{
	struct iproc_pwm_softc * const sc = device_private(pwm->pwm_dev);

	*conf = sc->sc_conf[PWM_CHAN(pwm)];

	return 0;
}

static int
iproc_pwm_set_config(pwm_tag_t pwm, const struct pwm_config *conf)
{
	struct iproc_pwm_softc * const sc = device_private(pwm->pwm_dev);
	const u_int ch = PWM_CHAN(pwm);
	uint64_t period = 0, duty = 0;
	uint32_t ctrl, prescale;
	u_int div;

	if (sc->sc_clkfreq == 0 || conf->duty_cycle > conf->period)
		return EINVAL;

	/* Smallest prescaler that fits the period in 16 bits */
	for (div = 0; div <= PRESCALE_MAX; div++) {
		const uint64_t rate = sc->sc_clkfreq / (div + 1);

		period = ((uint64_t)conf->period * rate) / 1000000000;
		duty = ((uint64_t)conf->duty_cycle * rate) / 1000000000;
		if (period <= CNT_MAX)
			break;
	}
	if (div > PRESCALE_MAX || period < PERIOD_MIN)
		return EINVAL;

	mutex_enter(&sc->sc_lock);

	/* Preserve the enable flag; stop the channel while reprogramming */
	ctrl = PWM_READ(sc, IPROC_PWM_CTRL);
	const bool enabled = (ctrl & CTRL_EN(ch)) != 0;
	ctrl &= ~CTRL_EN(ch);
	PWM_WRITE(sc, IPROC_PWM_CTRL, ctrl);
	delay(1);

	prescale = PWM_READ(sc, IPROC_PWM_PRESCALE);
	prescale &= ~PRESCALE(ch);
	prescale |= __SHIFTIN(div, PRESCALE(ch));
	PWM_WRITE(sc, IPROC_PWM_PRESCALE, prescale);
	PWM_WRITE(sc, IPROC_PWM_PERIOD(ch), (uint32_t)period);
	PWM_WRITE(sc, IPROC_PWM_DUTY(ch), (uint32_t)duty);

	if (conf->polarity == PWM_ACTIVE_HIGH)
		ctrl |= CTRL_POLARITY(ch);
	else
		ctrl &= ~CTRL_POLARITY(ch);
	if (enabled)
		ctrl |= CTRL_EN(ch);
	PWM_WRITE(sc, IPROC_PWM_CTRL, ctrl);
	delay(1);

	sc->sc_conf[ch] = *conf;

	mutex_exit(&sc->sc_lock);

	return 0;
}

static int
iproc_pwm_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
iproc_pwm_attach(device_t parent, device_t self, void *aux)
{
	struct iproc_pwm_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	struct clk *clk;
	bus_addr_t addr;
	bus_size_t size;
	u_int ch;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	clk = fdtbus_clock_get_index(phandle, 0);
	if (clk == NULL || clk_enable(clk) != 0) {
		aprint_error(": couldn't enable clock\n");
		return;
	}

	sc->sc_dev = self;
	sc->sc_clkfreq = clk_get_rate(clk);
	sc->sc_bst = faa->faa_bst;
	error = bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh);
	if (error) {
		aprint_error(": couldn't map %#" PRIxBUSADDR ": %d\n",
		    addr, error);
		return;
	}
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NONE);

	aprint_naive("\n");
	aprint_normal(": PWM (%u Hz clock)\n", sc->sc_clkfreq);

	for (ch = 0; ch < IPROC_PWM_NCHAN; ch++) {
		sc->sc_pwm[ch].pwm_enable = iproc_pwm_enable;
		sc->sc_pwm[ch].pwm_get_config = iproc_pwm_get_config;
		sc->sc_pwm[ch].pwm_set_config = iproc_pwm_set_config;
		sc->sc_pwm[ch].pwm_dev = self;
		sc->sc_pwm[ch].pwm_priv = (void *)(uintptr_t)ch;
	}

	fdtbus_register_pwm_controller(self, phandle, &iproc_pwm_funcs);
}

CFATTACH_DECL_NEW(iproc_pwm, sizeof(struct iproc_pwm_softc),
	iproc_pwm_match, iproc_pwm_attach, NULL, NULL);
