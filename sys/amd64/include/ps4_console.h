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

#ifndef _MACHINE_PS4_CONSOLE_H_
#define _MACHINE_PS4_CONSOLE_H_

/*
 * The physical address of the register file of the UART of the console.
 *
 * The register file is not byte addressed like a PC COM port: every
 * register occupies a 32 bit slot, so the 16550 driver has to be used with
 * a register shift of two (see dev/uart/uart_bus_ps4.c).
 */
#ifndef PS4_UART_BASE
#define	PS4_UART_BASE	0xD0340000UL	/* AEOLIA */
#endif

/*
 * ps4_console_putc() - write one character to the UART of the console.
 *
 * The console of the kernel (the UART driver) only attaches once the
 * kernel runs on its own page tables, so everything that the kernel prints
 * before that is lost.  This writes to the UART directly, so that the boot
 * of the kernel can be followed and so that a panic in the early boot is
 * not lost.
 */
void ps4_console_putc(int c);

/*
 * ps4_console_puts() - write a string to the UART of the console.
 */
void ps4_console_puts(const char *s);

/*
 * ps4_console_remap() - the identity map of the handover is gone: the UART
 * is now reached through the direct map of the kernel.  It has to be called
 * right after the change of the CR3.
 */
void ps4_console_remap(void);

/*
 * ps4_console_disable() - the console of the kernel is attached, the early
 * console has to stay quiet so that the output is not duplicated.
 */
void ps4_console_disable(void);

#endif /* _MACHINE_PS4_CONSOLE_H_ */
