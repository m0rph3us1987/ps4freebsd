/*-
 * Copyright (c) 2026 The FreeBSD Foundation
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * $FreeBSD$
 */

#ifndef _DEV_PS4_AEOLIA_PCIE_H_
#define _DEV_PS4_AEOLIA_PCIE_H_

#define	PCI_VENDOR_SONY		0x104d
#define	PCI_DEVICE_AEOLIA_AGBE	0x909e
#define	PCI_DEVICE_AEOLIA_AAHCI	0x909f
#define	PCI_DEVICE_AEOLIA_SDHCI	0x90a0
#define	PCI_DEVICE_AEOLIA_APCIE	0x90a1
#define	PCI_DEVICE_AEOLIA_AXHCI	0x90a4

#define	PCI_DEVID_AEOLIA_AGBE	0x909e104dU
#define	PCI_DEVID_AEOLIA_AAHCI	0x909f104dU
#define	PCI_DEVID_AEOLIA_SDHCI	0x90a0104dU
#define	PCI_DEVID_AEOLIA_APCIE	0x90a1104dU
#define	PCI_DEVID_AEOLIA_AXHCI	0x90a4104dU

enum aeolia_func_id {
	AEOLIA_FUNC_ID_ACPI = 0,
	AEOLIA_FUNC_ID_GBE,
	AEOLIA_FUNC_ID_AHCI,
	AEOLIA_FUNC_ID_SDHCI,
	AEOLIA_FUNC_ID_PCIE,
	AEOLIA_FUNC_ID_DMAC,
	AEOLIA_FUNC_ID_MEM,
	AEOLIA_FUNC_ID_XHCI,
	AEOLIA_NUM_FUNCS
};

int	apcie_assign_msi(device_t dev, int func, int *rid);
void	apcie_unmask_msi(int func);
void	apcie_release_msi(device_t dev, int func);
bool	apcie_remap_msi(u_int irq, uint64_t addr, uint32_t data);
int	apcie_icc_cmd(uint8_t major, uint16_t minor, const void *data,
	    uint16_t length, void *reply, uint16_t reply_length);
void	apcie_icc_reboot(void);

#endif /* _DEV_PS4_AEOLIA_PCIE_H_ */
