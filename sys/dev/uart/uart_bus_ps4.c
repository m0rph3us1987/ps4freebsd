/*-
 * Copyright (c) 2026 The FreeBSD Foundation
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * $FreeBSD$
 */

/*
 * Bus glue and console driver for the PS4's memory mapped UART.
 *
 * The PS4 (AEOLIA) and the PS4 Pro (BAIKAL) implement a 16550 compatible
 * UART in memory space.  The register file is not byte addressed like a
 * PC COM port: every register occupies a 32 bit slot, so the 16550 driver
 * has to be used with a register shift of two.  The layout is
 *
 *	base + 0x00	receive/transmit data
 *	base + 0x04	interrupt enable
 *	base + 0x08	interrupt identification
 *	base + 0x0c	line control
 *	base + 0x10	modem control
 *	base + 0x14	line status
 *	base + 0x18	modem status
 *
 * and is identical to the layout used by SCE's own FreeBSD kernel, which
 * drives the very same device (see docs/ps4-kernel-facts.md).
 *
 * The PS4 has no interrupt fabric that the kernel can use for the UART,
 * and the handover that hands control to a new kernel resets the
 * interrupt state, so the port is driven in polled mode.
 */

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/cons.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/systm.h>
#include <sys/tty.h>

#include <machine/bus.h>
#include <machine/ps4_console.h>
#include <machine/resource.h>
#include <machine/vmparam.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <dev/uart/uart.h>
#include <dev/uart/uart_bus.h>
#include <dev/uart/uart_cpu.h>

#define	PS4_UART_SIZE	0x20
#define	PS4_UART_REGSHFT	2
#define	PS4_UART_BAUD	115200
#define	PS4_UART_RCLK	58500000

/*
 * The PS4 bus.
 *
 * The SoC exposes no standard bus topology: the devices sit behind SCE's
 * interrupt fabric and are not enumerable by the kernel.  This bus only
 * exists to own the memory mapped UART window and to route its resource
 * requests to the root nexus, which provides the kernel mapping for
 * SYS_RES_MEMORY resources.
 */

static struct rman ps4_uart_rman;

static void	ps4bus_identify(driver_t *, device_t);
static int	ps4bus_probe(device_t);
static int	ps4bus_attach(device_t);
static struct resource *ps4bus_alloc_resource(device_t, device_t, int, int *,
		    u_long, u_long, u_long, u_int);
static int	ps4bus_release_resource(device_t, device_t, int, int,
		    struct resource *);
static int	ps4bus_activate_resource(device_t, device_t, int, int,
		    struct resource *);
static int	ps4bus_deactivate_resource(device_t, device_t, int, int,
		    struct resource *);

static device_method_t ps4bus_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	ps4bus_identify),
	DEVMETHOD(device_probe,		ps4bus_probe),
	DEVMETHOD(device_attach,	ps4bus_attach),
	DEVMETHOD(device_detach,	bus_generic_detach),
	DEVMETHOD(device_shutdown,	bus_generic_shutdown),
	DEVMETHOD(device_suspend,	bus_generic_suspend),
	DEVMETHOD(device_resume,	bus_generic_resume),

	/* Bus interface */
	DEVMETHOD(bus_add_child,	bus_generic_add_child),
	DEVMETHOD(bus_print_child,	bus_generic_print_child),
	DEVMETHOD(bus_alloc_resource,	ps4bus_alloc_resource),
	DEVMETHOD(bus_release_resource,	ps4bus_release_resource),
	DEVMETHOD(bus_activate_resource, ps4bus_activate_resource),
	DEVMETHOD(bus_deactivate_resource, ps4bus_deactivate_resource),
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),

	{ 0, 0 }
};

static driver_t ps4bus_driver = {
	"ps4bus",
	ps4bus_methods,
	0,
};

static devclass_t ps4bus_devclass;

DRIVER_MODULE(ps4bus, nexus, ps4bus_driver, ps4bus_devclass, 0, 0);

static void
ps4bus_identify(driver_t *driver, device_t parent)
{

	if (device_find_child(parent, "ps4bus", 0) == NULL)
		BUS_ADD_CHILD(parent, 0, "ps4bus", 0);
}

static int
ps4bus_probe(device_t dev)
{

	device_set_desc(dev, "PS4 bus");
	return (BUS_PROBE_DEFAULT);
}

static int
ps4bus_attach(device_t dev)
{

	ps4_uart_rman.rm_type = RMAN_ARRAY;
	ps4_uart_rman.rm_descr = "PS4 UART memory";
	if (rman_init(&ps4_uart_rman) != 0 ||
	    rman_manage_region(&ps4_uart_rman, PS4_UART_BASE,
	    PS4_UART_BASE + PS4_UART_SIZE - 1) != 0)
		return (ENOMEM);

	bus_generic_probe(dev);
	return (bus_generic_attach(dev));
}

static int
ps4bus_activate_resource(device_t bus, device_t child, int type, int rid,
    struct resource *r)
{
	void *vaddr;

	if (type != SYS_RES_MEMORY)
		return (EINVAL);
	vaddr = pmap_mapdev(rman_get_start(r), rman_get_size(r));
	if (vaddr == NULL)
		return (ENOMEM);
	rman_set_virtual(r, vaddr);
	rman_set_bustag(r, X86_BUS_SPACE_MEM);
	rman_set_bushandle(r, (bus_space_handle_t)vaddr);
	return (rman_activate_resource(r));
}

static int
ps4bus_deactivate_resource(device_t bus, device_t child, int type, int rid,
    struct resource *r)
{

	if (rman_get_virtual(r) != NULL) {
		pmap_unmapdev((vm_offset_t)rman_get_virtual(r),
		    rman_get_size(r));
		rman_set_virtual(r, NULL);
	}
	return (rman_deactivate_resource(r));
}

static int
ps4bus_release_resource(device_t bus, device_t child, int type, int rid,
    struct resource *r)
{

	if (rman_get_flags(r) & RF_ACTIVE)
		ps4bus_deactivate_resource(bus, child, type, rid, r);
	return (rman_release_resource(r));
}

/*
 * The PS4 has no I/O port or interrupt resources that the kernel can
 * use, so only the memory mapped UART window is handed out.  The address
 * is fixed by the hardware and lives inside Aeolia BAR4, so we manage it
 * in a private rman rather than reserving it from nexus0's mem_rman.
 */
static struct resource *
ps4bus_alloc_resource(device_t bus, device_t child, int type, int *rid,
    u_long start, u_long end, u_long count, u_int flags)
{
	struct resource *r;

	if (type != SYS_RES_MEMORY)
		return (NULL);
	if (start == 0UL && end == ~0UL) {
		start = PS4_UART_BASE;
		end = PS4_UART_BASE + PS4_UART_SIZE - 1;
		count = PS4_UART_SIZE;
	}
	r = rman_reserve_resource(&ps4_uart_rman, start, end, count,
	    flags & ~RF_ACTIVE, child);
	if (r == NULL)
		return (NULL);
	rman_set_rid(r, *rid);
	if (flags & RF_ACTIVE) {
		if (ps4bus_activate_resource(bus, child, type, *rid, r) != 0) {
			rman_release_resource(r);
			return (NULL);
		}
	}
	return (r);
}

/*
 * The UART.
 */

static struct uart_devinfo ps4uart_devinfo;
static struct consdev ps4uart_consdev;

static void	uart_ps4_identify(driver_t *, device_t);
static int	uart_ps4_probe(device_t);
static int	uart_ps4_attach(device_t);

static device_method_t uart_ps4_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	uart_ps4_identify),
	DEVMETHOD(device_probe,		uart_ps4_probe),
	DEVMETHOD(device_attach,	uart_ps4_attach),
	DEVMETHOD(device_detach,	uart_bus_detach),
	DEVMETHOD(device_resume,	uart_bus_resume),

	{ 0, 0 }
};

static driver_t uart_ps4_driver = {
	uart_driver_name,
	uart_ps4_methods,
	sizeof(struct uart_softc),
};

DRIVER_MODULE(uart, ps4bus, uart_ps4_driver, uart_devclass, 0, 0);

static void
uart_ps4_identify(driver_t *driver, device_t parent)
{

	if (device_find_child(parent, "uart", 0) == NULL)
		BUS_ADD_CHILD(parent, 0, "uart", 0);
}

static int
uart_ps4_probe(device_t dev)
{
	struct uart_softc *sc;
	int error;

	sc = device_get_softc(dev);
	sc->sc_txfifosz = 1;
	sc->sc_class = &uart_ns8250_class;
	device_set_desc(dev, "PS4 16550 UART");

	error = uart_bus_probe(dev, PS4_UART_REGSHFT, PS4_UART_RCLK, 0, 0);
	if (error)
		return (error);

	return (0);
}

/*
 * Console support.
 *
 * The console cannot be selected by the generic console initialization:
 * that runs before the virtual memory system is up, so the register
 * window cannot be mapped yet.  The console is therefore published from
 * the UART attachment, which happens once the kernel is running on its
 * own page tables.
 */

static void
ps4uart_cnterm(struct consdev *cp)
{

	uart_term(cp->cn_arg);
}

static int
ps4uart_cngetc(struct consdev *cp)
{

	return (uart_poll(cp->cn_arg));
}

static void
ps4uart_cnputc(struct consdev *cp, int c)
{

	uart_putc(cp->cn_arg, c);
}

static void
ps4uart_cngrab(struct consdev *cp)
{
}

static void
ps4uart_cnungrab(struct consdev *cp)
{
}

static const struct consdev_ops ps4uart_consdev_ops = {
	.cn_probe = NULL,
	.cn_init = NULL,
	.cn_term = ps4uart_cnterm,
	.cn_getc = ps4uart_cngetc,
	.cn_putc = ps4uart_cnputc,
	.cn_grab = ps4uart_cngrab,
	.cn_ungrab = ps4uart_cnungrab,
};

static int
uart_ps4_attach(device_t dev)
{
	struct uart_softc *sc;
	int error;

	error = uart_bus_attach(dev);
	if (error)
		return (error);

	sc = device_get_softc(dev);
	sc->sc_txfifosz = 1;

	/*
	 * The port is the console.  The generic console initialization
	 * runs before the virtual memory system is up, so the register
	 * window cannot be mapped yet and the console is published here
	 * instead, with the mapping the attachment ended up with.
	 */
	ps4uart_devinfo.ops = uart_getops(sc->sc_class);
	ps4uart_devinfo.bas = sc->sc_bas;
	ps4uart_devinfo.baudrate = PS4_UART_BAUD;
	ps4uart_devinfo.databits = 8;
	ps4uart_devinfo.stopbits = 1;
	ps4uart_devinfo.parity = UART_PARITY_NONE;
	ps4uart_devinfo.type = UART_DEV_CONSOLE;
	ps4uart_devinfo.cookie = &ps4uart_consdev;
	uart_init(&ps4uart_devinfo);

	sprintf(ps4uart_consdev.cn_name, "ttyu%d", device_get_unit(dev));
	tty_init_console(sc->sc_u.u_tty.tp, PS4_UART_BAUD);

	ps4uart_consdev.cn_ops = &ps4uart_consdev_ops;
	ps4uart_consdev.cn_pri = CN_NORMAL;
	ps4uart_consdev.cn_arg = &ps4uart_devinfo;
	cnadd(&ps4uart_consdev);
	ttyconsdev_select(ps4uart_consdev.cn_name);

	/*
	 * The console of the kernel is there now: the early console has to
	 * stay quiet so that the output is not duplicated.
	 */
	ps4_console_disable();

	return (0);
}
