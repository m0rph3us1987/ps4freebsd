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

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/systm.h>

#include <machine/bus.h>
#include <machine/ps4_console.h>
#include <machine/resource.h>

#include <dev/uart/uart.h>
#include <dev/uart/uart_bus.h>

static void
ps4bus_identify(driver_t *driver, device_t parent)
{
	if (vm_guest == VM_GUEST_NO &&
	    device_find_child(parent, "ps4bus", -1) == NULL)
		BUS_ADD_CHILD(parent, 0, "ps4bus", -1);
}

static int
ps4bus_probe(device_t dev)
{
	device_set_desc(dev, "PS4 UART bus");
	return (BUS_PROBE_DEFAULT);
}

static int
ps4bus_attach(device_t dev)
{
	struct rman *rm = device_get_softc(dev);
	int error;

	/* The UART window is within Aeolia BAR4, already owned by PCI. */
	rm->rm_type = RMAN_ARRAY;
	rm->rm_descr = "PS4 UART registers";
	error = rman_init(rm);
	if (error != 0)
		return (error);
	error = rman_manage_region(rm, PS4_UART_BASE,
	    PS4_UART_BASE + PS4_UART_SIZE - 1);
	if (error == 0 && device_add_child(dev, "uart", -1) == NULL)
		error = ENXIO;
	if (error != 0) {
		rman_fini(rm);
		return (error);
	}
	bus_attach_children(dev);
	return (0);
}

static int
ps4bus_activate_resource(device_t dev, device_t child, struct resource *res)
{
	bus_space_handle_t handle;
	int error;

	error = rman_activate_resource(res);
	if (error != 0)
		return (error);
	error = bus_space_map(X86_BUS_SPACE_MEM, rman_get_start(res),
	    rman_get_size(res), 0, &handle);
	if (error != 0) {
		rman_deactivate_resource(res);
		return (error);
	}
	rman_set_bustag(res, X86_BUS_SPACE_MEM);
	rman_set_bushandle(res, handle);
	return (0);
}

static int
ps4bus_deactivate_resource(device_t dev, device_t child, struct resource *res)
{
	int error;

	error = rman_deactivate_resource(res);
	if (error == 0)
		bus_space_unmap(rman_get_bustag(res), rman_get_bushandle(res),
		    rman_get_size(res));
	return (error);
}

static struct resource *
ps4bus_alloc_resource(device_t dev, device_t child, int type, int *rid,
    rman_res_t start, rman_res_t end, rman_res_t count, u_int flags)
{
	struct resource *res;

	if (type != SYS_RES_MEMORY || *rid != 0)
		return (NULL);
	res = rman_reserve_resource(device_get_softc(dev), PS4_UART_BASE,
	    PS4_UART_BASE + PS4_UART_SIZE - 1, PS4_UART_SIZE,
	    flags & ~RF_ACTIVE, child);
	if (res == NULL)
		return (NULL);
	rman_set_rid(res, *rid);
	rman_set_type(res, type);
	if ((flags & RF_ACTIVE) != 0 &&
	    ps4bus_activate_resource(dev, child, res) != 0) {
		rman_release_resource(res);
		return (NULL);
	}
	return (res);
}

static int
ps4bus_release_resource(device_t dev, device_t child, struct resource *res)
{
	int error;

	if ((rman_get_flags(res) & RF_ACTIVE) != 0) {
		error = ps4bus_deactivate_resource(dev, child, res);
		if (error != 0)
			return (error);
	}
	return (rman_release_resource(res));
}

static device_method_t ps4bus_methods[] = {
	DEVMETHOD(device_identify, ps4bus_identify),
	DEVMETHOD(device_probe, ps4bus_probe),
	DEVMETHOD(device_attach, ps4bus_attach),
	DEVMETHOD(bus_alloc_resource, ps4bus_alloc_resource),
	DEVMETHOD(bus_release_resource, ps4bus_release_resource),
	DEVMETHOD(bus_activate_resource, ps4bus_activate_resource),
	DEVMETHOD(bus_deactivate_resource, ps4bus_deactivate_resource),
	DEVMETHOD_END
};
static driver_t ps4bus_driver = {
	"ps4bus", ps4bus_methods, sizeof(struct rman)
};
DRIVER_MODULE(ps4bus, nexus, ps4bus_driver, NULL, NULL);

static int
uart_ps4_probe(device_t dev)
{
	struct uart_softc *sc = device_get_softc(dev);
	int error;

	sc->sc_class = &uart_ns8250_class;
	device_set_desc(dev, "PS4 16550 UART");
	error = uart_bus_probe(dev, PS4_UART_REGSHFT, PS4_UART_REGIOWIDTH,
	    PS4_UART_RCLK, 0, 0, UART_F_FORCE_POLL);
	return (error);
}

static device_method_t uart_ps4_methods[] = {
	DEVMETHOD(device_probe, uart_ps4_probe),
	DEVMETHOD(device_attach, uart_bus_attach),
	DEVMETHOD(device_detach, uart_bus_detach),
	DEVMETHOD(device_resume, uart_bus_resume),
	DEVMETHOD_END
};
static driver_t uart_ps4_driver = {
	uart_driver_name, uart_ps4_methods, sizeof(struct uart_softc)
};
DRIVER_MODULE(uart, ps4bus, uart_ps4_driver, NULL, NULL);
