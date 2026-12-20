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
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 *
 * $FreeBSD$
 */

/*
 * ps4_console.c - the early console of the PS4
 *
 * The UART of the console is memory mapped (see dev/uart/uart_bus_ps4.c)
 * and the driver that drives it only attaches once the kernel runs on its
 * own page tables.  Everything that the kernel prints before that - the
 * memory test, a panic in the early boot - is therefore lost, and the
 * boot of the kernel cannot be followed.
 *
 * This file writes the characters to the UART directly.  It is hooked into
 * the output of the kernel (sys/kern/subr_prf.c) and it stays quiet once
 * the console of the kernel is attached.
 *
 * The address of the UART depends on where the kernel is in its boot:
 *
 *   - before the kernel builds its own page tables, the handover's
 *     identity map is in use, so the physical address of the registers is
 *     the address to write to,
 *   - afterwards, the direct map of the kernel maps the physical memory,
 *     so the registers are at PHYS_TO_DMAP(PS4_UART_BASE).
 */

#include <sys/param.h>
#include <sys/types.h>
#include <sys/systm.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>

#include <machine/pmap.h>
#include <machine/vmparam.h>
#include <machine/ps4_console.h>

/* the registers of the UART (they are 32 bits wide) */
#define	PS4_UART_DATA	0x00
#define	PS4_UART_LSR	0x14

/* the bit of the line status register that says that the transmitter is
 * ready for a byte */
#define	PS4_UART_LSR_THRE	0x20

/* how long the writer waits for the transmitter */
#define	PS4_UART_SPIN		100000

/*
 * The address of the register file.  It is the physical address until the
 * kernel changes its page tables and the direct map afterwards.
 */
static uint64_t ps4_uart_base = PS4_UART_BASE;

/* set when the console of the kernel is attached */
static int ps4_console_disabled;

/* set when the early console has announced itself */
static int ps4_console_announced;

static inline uint32_t
ps4_uart_read(int reg)
{

	return (*(volatile uint32_t *)(uintptr_t)(ps4_uart_base + reg));
}

static inline void
ps4_uart_write(int reg, uint32_t value)
{

	*(volatile uint32_t *)(uintptr_t)(ps4_uart_base + reg) = value;
}

void
ps4_console_putc(int c)
{
	int spin;

	if (ps4_console_disabled)
		return;

	if (!ps4_console_announced) {
		ps4_console_announced = 1;
		ps4_console_puts("[ps4] the early console of the kernel is up\n");
	}

	if (c == '\n')
		ps4_console_putc('\r');

	/* wait for the transmitter, but not forever */
	spin = PS4_UART_SPIN;
	while ((ps4_uart_read(PS4_UART_LSR) & PS4_UART_LSR_THRE) == 0 &&
	    --spin)
		continue;

	ps4_uart_write(PS4_UART_DATA, (uint32_t)c);
}

/*
 * ps4_console_puts() - write a string to the UART of the console.
 */
void
ps4_console_puts(const char *s)
{

	while (*s)
		ps4_console_putc(*s++);
}

void
ps4_console_remap(void)
{

	ps4_uart_base = PHYS_TO_DMAP(PS4_UART_BASE);
}

void
ps4_console_disable(void)
{

	ps4_console_disabled = 1;
}
