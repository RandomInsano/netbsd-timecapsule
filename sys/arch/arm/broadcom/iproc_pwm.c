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
 * Written from that specification.  Its register facts come from Linux's
 * pwm-bcm-iproc.c, read as documentation only, and were confirmed on a
 * BCM53018.  A new period, duty, prescale or polarity takes effect only
 * when the channel's enable bit goes from 0 to 1.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/mutex.h>
#include <sys/systm.h>

#include <dev/pwm/pwmvar.h>

#include <dev/fdt/fdtvar.h>

#define	IPWM_NCHAN		4

#define	IPWM_CTRL		0x00
#define	 IPWM_CTRL_ENABLE(c)	__BIT(c)
#define	 IPWM_CTRL_NORMAL(c)	__BIT(8 + (c))	/* clear = inverted */
#define	IPWM_PERIOD(c)		(0x04 + 8 * (c))
#define	IPWM_DUTY(c)		(0x08 + 8 * (c))
#define	IPWM_PRESCALE		0x24
#define	 IPWM_PRESCALE_FIELD(c)	(0x3fU << (6 * (3 - (c))))

#define	IPWM_COUNT_MIN		2	/* shortest period, counts */
#define	IPWM_COUNT_MAX		0xffff
#define	IPWM_DIV_MAX		64	/* prescale field + 1 */
#define	IPWM_EDGE_US		1	/* >= 400 ns between enable changes */

#define	NS_PER_S		1000000000ULL

struct ipwm_chan {
	struct pwm_controller	ch_pwm;
	struct pwm_config	ch_conf;	/* last set, or from the DT */
	u_int			ch_num;
};

struct ipwm_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	kmutex_t		sc_lock;	/* CTRL and PRESCALE */
	u_int			sc_rate;	/* clock, Hz */
	struct ipwm_chan	sc_chan[IPWM_NCHAN];
};

static int	ipwm_match(device_t, cfdata_t, void *);
static void	ipwm_attach(device_t, device_t, void *);

CFATTACH_DECL_NEW(iproc_pwm, sizeof(struct ipwm_softc),
    ipwm_match, ipwm_attach, NULL, NULL);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "brcm,iproc-pwm" },
	DEVICE_COMPAT_EOL
};

static inline uint32_t
ipwm_rd(struct ipwm_softc *sc, bus_size_t o)
{
	return bus_space_read_4(sc->sc_bst, sc->sc_bsh, o);
}

static inline void
ipwm_wr(struct ipwm_softc *sc, bus_size_t o, uint32_t v)
{
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, o, v);
}

static struct ipwm_chan *
ipwm_chan(pwm_tag_t pwm)
{
	return pwm->pwm_priv;
}

/* Clock counts in ns nanoseconds with the clock divided by div. */
static uint64_t
ipwm_counts(const struct ipwm_softc *sc, u_int ns, uint64_t div)
{
	return (uint64_t)ns * sc->sc_rate / (div * NS_PER_S);
}

/*
 * Write CTRL, then wait long enough for the next change of an enable bit
 * to count as a separate edge.
 */
static void
ipwm_ctrl_write(struct ipwm_softc *sc, uint32_t ctrl)
{
	KASSERT(mutex_owned(&sc->sc_lock));
	ipwm_wr(sc, IPWM_CTRL, ctrl);
	delay(IPWM_EDGE_US);
}

static int
ipwm_set_config(pwm_tag_t pwm, const struct pwm_config *conf)
{
	struct ipwm_softc * const sc = device_private(pwm->pwm_dev);
	struct ipwm_chan * const ch = ipwm_chan(pwm);
	const u_int c = ch->ch_num;
	uint64_t div, period, duty;
	uint32_t ctrl, ps;

	if (sc->sc_rate == 0 || conf->duty_cycle > conf->period)
		return EINVAL;

	/*
	 * The divider is the smallest that brings the period within 16
	 * bits: ceil(counts at full rate / 0xffff).
	 */
	div = howmany(ipwm_counts(sc, conf->period, 1), IPWM_COUNT_MAX);
	if (div == 0)
		div = 1;
	if (div > IPWM_DIV_MAX)
		return EINVAL;
	period = ipwm_counts(sc, conf->period, div);
	duty = ipwm_counts(sc, conf->duty_cycle, div);
	if (period < IPWM_COUNT_MIN || period > IPWM_COUNT_MAX)
		return EINVAL;

	mutex_enter(&sc->sc_lock);
	ctrl = ipwm_rd(sc, IPWM_CTRL);

	/* Stop the channel: the new values load on the next enable edge. */
	ipwm_ctrl_write(sc, ctrl & ~IPWM_CTRL_ENABLE(c));

	ps = ipwm_rd(sc, IPWM_PRESCALE) & ~IPWM_PRESCALE_FIELD(c);
	ps |= __SHIFTIN((uint32_t)(div - 1), IPWM_PRESCALE_FIELD(c));
	ipwm_wr(sc, IPWM_PRESCALE, ps);
	ipwm_wr(sc, IPWM_PERIOD(c), (uint32_t)period);
	ipwm_wr(sc, IPWM_DUTY(c), (uint32_t)duty);

	/* Polarity and the old enable state go back in one write. */
	ctrl &= ~IPWM_CTRL_NORMAL(c);
	if (conf->polarity == PWM_ACTIVE_HIGH)
		ctrl |= IPWM_CTRL_NORMAL(c);
	ipwm_ctrl_write(sc, ctrl);

	ch->ch_conf = *conf;
	mutex_exit(&sc->sc_lock);

	return 0;
}

static int
ipwm_get_config(pwm_tag_t pwm, struct pwm_config *conf)
{
	struct ipwm_softc * const sc = device_private(pwm->pwm_dev);

	mutex_enter(&sc->sc_lock);
	*conf = ipwm_chan(pwm)->ch_conf;
	mutex_exit(&sc->sc_lock);

	return 0;
}

static int
ipwm_enable(pwm_tag_t pwm, bool on)
{
	struct ipwm_softc * const sc = device_private(pwm->pwm_dev);
	const uint32_t bit = IPWM_CTRL_ENABLE(ipwm_chan(pwm)->ch_num);
	uint32_t ctrl;

	mutex_enter(&sc->sc_lock);
	ctrl = ipwm_rd(sc, IPWM_CTRL);
	if (((ctrl & bit) != 0) != on)
		ipwm_ctrl_write(sc, on ? (ctrl | bit) : (ctrl & ~bit));
	mutex_exit(&sc->sc_lock);

	return 0;
}

/*
 * A consumer's specifier: channel, period in nanoseconds, flags (bit 0:
 * inverted).  The period and polarity are kept as the channel's starting
 * configuration; the duty stays 0 until the consumer sets one.
 */
static pwm_tag_t
ipwm_get_tag(device_t dev, const void *data, size_t len)
{
	struct ipwm_softc * const sc = device_private(dev);
	const uint32_t *cells = data;
	struct ipwm_chan *ch;
	u_int c;

	if (len != 4 * sizeof(uint32_t))	/* phandle + 3 cells */
		return NULL;
	c = be32toh(cells[1]);
	if (c >= IPWM_NCHAN)
		return NULL;

	ch = &sc->sc_chan[c];
	mutex_enter(&sc->sc_lock);
	ch->ch_conf.period = be32toh(cells[2]);
	ch->ch_conf.polarity = (be32toh(cells[3]) & 1) != 0 ?
	    PWM_ACTIVE_LOW : PWM_ACTIVE_HIGH;
	mutex_exit(&sc->sc_lock);

	return &ch->ch_pwm;
}

static const struct fdtbus_pwm_controller_func ipwm_funcs = {
	.get_tag = ipwm_get_tag,
};

static int
ipwm_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
ipwm_attach(device_t parent, device_t self, void *aux)
{
	struct ipwm_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	struct clk *clk;
	bus_addr_t addr;
	bus_size_t size;
	u_int c;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if ((clk = fdtbus_clock_get_index(phandle, 0)) == NULL ||
	    clk_enable(clk) != 0) {
		aprint_error(": couldn't enable clock\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_rate = clk_get_rate(clk);
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NONE);

	aprint_naive("\n");
	aprint_normal(": PWM (%u Hz clock)\n", sc->sc_rate);

	/* No register is touched: the boot loader's settings stay. */
	for (c = 0; c < IPWM_NCHAN; c++) {
		struct ipwm_chan * const ch = &sc->sc_chan[c];

		ch->ch_num = c;
		ch->ch_pwm.pwm_dev = self;
		ch->ch_pwm.pwm_priv = ch;
		ch->ch_pwm.pwm_enable = ipwm_enable;
		ch->ch_pwm.pwm_get_config = ipwm_get_config;
		ch->ch_pwm.pwm_set_config = ipwm_set_config;
	}

	fdtbus_register_pwm_controller(self, phandle, &ipwm_funcs);
}
