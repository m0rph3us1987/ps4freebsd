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

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/kernel.h>
#include <sys/condvar.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/module.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/intr_machdep.h>
#include <machine/psl.h>
#include <machine/resource.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>
#include <dev/usb/usb_core.h>
#include <dev/usb/usb_busdma.h>
#include <dev/usb/usb_process.h>
#include <dev/usb/usb_controller.h>
#include <dev/usb/usb_bus.h>
#include <dev/usb/controller/xhci.h>

#include <dev/ps4/aeolia_pcie.h>

/*
 * Aeolia PCIe glue registers (Function 4, BAR 4).
 */
#define	APCIE_RGN_PCIE_BASE		0x1c8000
#define	APCIE_REG_MSI(x)		(APCIE_RGN_PCIE_BASE + 0x400 + (x))
#define	APCIE_REG_MSI_CONTROL		APCIE_REG_MSI(0x0)
#define	APCIE_REG_MSI_MASK(func)	APCIE_REG_MSI(0x4c + ((func) << 2))
#define	APCIE_REG_MSI_DATA_HI(func)	APCIE_REG_MSI(0x8c + ((func) << 2))
#define	APCIE_REG_MSI_ADDR(func)	APCIE_REG_MSI(0xac + ((func) << 2))
#define	APCIE_REG_MSI_DATA_LO(off)	APCIE_REG_MSI(0x100 + (off))

#define	APCIE_REG_MSI_CONTROL_ENABLE	0x05
#define	APCIE_REG_MSI_MASK_FUNC		0x01000000
#define	APCIE_REG_MSI_MASK_FUNC4	0x80000000

/*
 * Aeolia ICC (Inter-Component Communication to Syscon).
 */
#define	APCIE_RGN_ICC_BASE		0x184000
#define	APCIE_REG_ICC_DOORBELL		(APCIE_RGN_ICC_BASE + 0x804)
#define	APCIE_REG_ICC_STATUS		(APCIE_RGN_ICC_BASE + 0x814)
#define	APCIE_REG_ICC_IRQ_MASK		(APCIE_RGN_ICC_BASE + 0x824)
#define	APCIE_ICC_SEND			0x01
#define	APCIE_ICC_ACK			0x02

#define	APCIE_SPM_ICC_BASE		0x2c000
#define	APCIE_SPM_ICC_SIZE		0x1000
#define	APCIE_SPM_ICC_REQUEST		0x000
#define	APCIE_SPM_ICC_REPLY		0x800
#define	APCIE_ICC_BUF_FULL		0x7f0
#define	APCIE_ICC_BUF_EMPTY		0x7f4

#define	ICC_MAGIC			0x42
#define	ICC_EVENT_MAGIC			0x24
#define	ICC_REPLY			0x4000
#define	ICC_EVENT			0x8000
#define	ICC_MIN_SIZE			0x20
#define	ICC_MAX_SIZE			0x7f0
#define	ICC_HDR_SIZE			12
#define	ICC_MAX_PAYLOAD			(ICC_MAX_SIZE - ICC_HDR_SIZE)

struct icc_message_hdr {
	uint8_t		magic;
	uint8_t		major;
	uint16_t	minor;
	uint16_t	unknown;
	uint16_t	cookie;
	uint16_t	length;
	uint16_t	checksum;
} __packed;

static const int subfuncs_per_func[AEOLIA_NUM_FUNCS] = {
	4, 4, 4, 4, 31, 2, 2, 4
};

struct apcie_softc {
	device_t	dev;
	struct resource	*bar4_res;
	int		bar4_rid;
	int		func_irq[AEOLIA_NUM_FUNCS];
	volatile uint8_t *icc_spm;
	uint16_t	icc_cookie;
	struct mtx	icc_mtx;
};

static struct apcie_softc *apcie_global_sc;

static __inline uint32_t
apcie_read4(struct apcie_softc *sc, bus_size_t off)
{

	return (bus_read_4(sc->bar4_res, off));
}

static __inline void
apcie_write4(struct apcie_softc *sc, bus_size_t off, uint32_t val)
{

	bus_write_4(sc->bar4_res, off, val);
}

static void
apcie_program_func_msi(struct apcie_softc *sc, int func,
    uint32_t addr, uint32_t data)
{
	register_t flags;
	uint32_t offset, val;
	int subfunc;

	flags = intr_disable();
	val = apcie_read4(sc, APCIE_REG_MSI_CONTROL);
	apcie_write4(sc, APCIE_REG_MSI_CONTROL,
	    val & ~APCIE_REG_MSI_CONTROL_ENABLE);

	apcie_write4(sc, APCIE_REG_MSI(0x8), 0xffffffffU);
	apcie_write4(sc, APCIE_REG_MSI(0xc + (func << 2)),
	    0xb7ffff00U + func * 16);
	apcie_write4(sc, APCIE_REG_MSI_ADDR(func), addr);
	apcie_write4(sc, APCIE_REG_MSI(0xcc + (func << 2)), 0);
	apcie_write4(sc, APCIE_REG_MSI_DATA_HI(func), data & 0xffe0U);

	for (subfunc = 0; subfunc < subfuncs_per_func[func]; subfunc++) {
		if (func < 4)
			offset = (func << 4) | (subfunc << 2);
		else if (func == 4) {
			if (subfunc < 24)
				offset = 0x40 + (subfunc << 2);
			else
				offset = 0xe0 + ((subfunc - 24) << 2);
		} else {
			offset = 0xa0 + ((func - 5) << 4) + (subfunc << 2);
		}
		apcie_write4(sc, APCIE_REG_MSI_DATA_LO(offset), data & 0x1fU);
	}

	val = apcie_read4(sc, APCIE_REG_MSI_CONTROL);
	apcie_write4(sc, APCIE_REG_MSI_CONTROL,
	    val | APCIE_REG_MSI_CONTROL_ENABLE);
	(void)apcie_read4(sc, APCIE_REG_MSI_CONTROL);
	intr_restore(flags);
}

bool
apcie_remap_msi(u_int irq, uint64_t addr, uint32_t data)
{
	struct apcie_softc *sc = apcie_global_sc;
	uint32_t mask;
	int func;

	if (sc == NULL)
		return (false);

	for (func = 0; func < AEOLIA_NUM_FUNCS; func++) {
		if (sc->func_irq[func] == (int)irq) {
			mask = apcie_read4(sc, APCIE_REG_MSI_MASK(func));
			apcie_write4(sc, APCIE_REG_MSI_MASK(func), 0);
			(void)apcie_read4(sc, APCIE_REG_MSI_MASK(func));
			apcie_program_func_msi(sc, func, (uint32_t)addr, data);
			apcie_write4(sc, APCIE_REG_MSI_MASK(func), mask);
			(void)apcie_read4(sc, APCIE_REG_MSI_MASK(func));
			if (bootverbose)
				device_printf(sc->dev,
				    "Aeolia MSI remap func=%d irq=%u addr=0x%08x data=0x%08x\n",
				    func, irq, (uint32_t)addr, data);
			return (true);
		}
	}
	return (false);
}

void
apcie_unmask_msi(int func)
{
	struct apcie_softc *sc = apcie_global_sc;
	uint32_t val;

	if (sc == NULL || func < 0 || func >= AEOLIA_NUM_FUNCS)
		return;

	val = (func == AEOLIA_FUNC_ID_PCIE) ?
	    APCIE_REG_MSI_MASK_FUNC4 : APCIE_REG_MSI_MASK_FUNC;
	if (subfuncs_per_func[func] >= 31)
		val |= 0x7fffffffU;
	else
		val |= (1U << subfuncs_per_func[func]) - 1U;
	apcie_write4(sc, APCIE_REG_MSI_MASK(func), val);
}

int
apcie_assign_msi(device_t dev, int func, int *rid)
{
	struct apcie_softc *sc = apcie_global_sc;
	uint64_t addr;
	uint32_t data;
	int err, irq;

	if (sc == NULL) {
		device_t apcie_dev;

		apcie_dev = pci_find_dbsf(0, 0, 0, AEOLIA_FUNC_ID_PCIE);
		if (apcie_dev != NULL)
			device_probe_and_attach(apcie_dev);
		sc = apcie_global_sc;
	}
	if (sc == NULL || func < 0 || func >= AEOLIA_NUM_FUNCS)
		return (ENXIO);

	err = msi_alloc(dev, 1, 1, &irq);
	if (err != 0)
		return (err);

	err = msi_map(irq, &addr, &data);
	if (err == 0) {
		*rid = 0;
		err = bus_set_resource(dev, SYS_RES_IRQ, *rid, irq, 1);
	}
	if (err != 0) {
		msi_release(&irq, 1);
		return (err);
	}
	sc->func_irq[func] = irq;
	apcie_program_func_msi(sc, func, (uint32_t)addr, data);

	if (bootverbose)
		device_printf(dev,
		    "Aeolia MSI func=%d irq=%d addr=0x%08x data=0x%08x\n",
		    func, irq, (uint32_t)addr, data);

	return (0);
}

void
apcie_release_msi(device_t dev, int func)
{
	struct apcie_softc *sc = apcie_global_sc;
	int irq;

	if (sc == NULL || func < 0 || func >= AEOLIA_NUM_FUNCS)
		return;
	irq = sc->func_irq[func];
	if (irq < 0)
		return;
	apcie_write4(sc, APCIE_REG_MSI_MASK(func), 0);
	(void)apcie_read4(sc, APCIE_REG_MSI_MASK(func));
	sc->func_irq[func] = -1;
	bus_delete_resource(dev, SYS_RES_IRQ, 0);
	msi_release(&irq, 1);
}

static __inline uint32_t
apcie_spm_read4(struct apcie_softc *sc, bus_size_t off)
{

	return (*(volatile uint32_t *)(sc->icc_spm + off));
}

static __inline void
apcie_spm_write4(struct apcie_softc *sc, bus_size_t off, uint32_t val)
{

	*(volatile uint32_t *)(sc->icc_spm + off) = val;
}

static uint16_t
icc_checksum(const void *p, int len)
{
	const uint8_t *b = p;
	uint16_t sum = 0;

	while (len-- > 0)
		sum += *b++;
	return (sum);
}

int
apcie_icc_cmd(uint8_t major, uint16_t minor, const void *data,
    uint16_t length, void *reply, uint16_t reply_length)
{
	struct apcie_softc *sc = apcie_global_sc;
	struct icc_message_hdr req, rep;
	const uint8_t *src = data;
	uint8_t *dst = reply;
	uint32_t status, empty, full;
	uint16_t cksum;
	int i, tries, copy_len, ret = -EIO, locked = 0;

	if (sc == NULL || sc->icc_spm == NULL)
		return (-ENXIO);
	if (length > ICC_MAX_PAYLOAD)
		return (-E2BIG);

	if (panicstr == NULL && (read_rflags() & PSL_I) != 0) {
		mtx_lock(&sc->icc_mtx);
		locked = 1;
	}

	/* Drain any pending unsolicited reply/event first. */
	if (apcie_spm_read4(sc, APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL) != 0) {
		apcie_spm_write4(sc, APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL, 0);
		apcie_spm_write4(sc, APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_EMPTY, 1);
		apcie_write4(sc, APCIE_REG_ICC_DOORBELL, APCIE_ICC_ACK);
	}
	apcie_write4(sc, APCIE_REG_ICC_STATUS, APCIE_ICC_SEND | APCIE_ICC_ACK);

	empty = apcie_spm_read4(sc, APCIE_SPM_ICC_REQUEST + APCIE_ICC_BUF_EMPTY);
	full = apcie_spm_read4(sc, APCIE_SPM_ICC_REQUEST + APCIE_ICC_BUF_FULL);
	if (empty != 1 || full != 0) {
		device_printf(sc->dev, "icc: req buf busy (empty=%u full=%u)\n",
		    empty, full);
		if (locked)
			mtx_unlock(&sc->icc_mtx);
		return (-EBUSY);
	}

	memset(&req, 0, sizeof(req));
	req.magic = ICC_MAGIC;
	req.major = major;
	req.minor = minor;
	req.cookie = ++sc->icc_cookie;
	req.length = ICC_HDR_SIZE + length;
	if (req.length < ICC_MIN_SIZE)
		req.length = ICC_MIN_SIZE;
	req.checksum = icc_checksum(&req, ICC_HDR_SIZE);
	if (data != NULL && length > 0)
		req.checksum += icc_checksum(data, length);

	apcie_spm_write4(sc, APCIE_SPM_ICC_REQUEST + APCIE_ICC_BUF_EMPTY, 0);
	for (i = 0; i < ICC_HDR_SIZE; i++)
		sc->icc_spm[APCIE_SPM_ICC_REQUEST + i] = ((const uint8_t *)&req)[i];
	for (i = 0; i < length; i++)
		sc->icc_spm[APCIE_SPM_ICC_REQUEST + ICC_HDR_SIZE + i] = src[i];
	for (i = ICC_HDR_SIZE + length; i < req.length; i++)
		sc->icc_spm[APCIE_SPM_ICC_REQUEST + i] = 0;
	apcie_spm_write4(sc, APCIE_SPM_ICC_REQUEST + APCIE_ICC_BUF_FULL, 1);
	apcie_write4(sc, APCIE_REG_ICC_DOORBELL, APCIE_ICC_SEND);

	for (tries = 0; tries < 20000; tries++) {
		status = apcie_read4(sc, APCIE_REG_ICC_STATUS);
		if (status & APCIE_ICC_ACK)
			apcie_write4(sc, APCIE_REG_ICC_STATUS, APCIE_ICC_ACK);
		if (status & APCIE_ICC_SEND) {
			apcie_write4(sc, APCIE_REG_ICC_STATUS, APCIE_ICC_SEND);
			full = apcie_spm_read4(sc,
			    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL);
			empty = apcie_spm_read4(sc,
			    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_EMPTY);
			if (full == 1 && empty == 0) {
				for (i = 0; i < ICC_HDR_SIZE; i++)
					((uint8_t *)&rep)[i] =
					    sc->icc_spm[APCIE_SPM_ICC_REPLY + i];
				if (rep.minor & ICC_EVENT) {
					apcie_spm_write4(sc,
					    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL, 0);
					apcie_spm_write4(sc,
					    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_EMPTY, 1);
					apcie_write4(sc, APCIE_REG_ICC_DOORBELL,
					    APCIE_ICC_ACK);
					continue;
				}
				if (rep.magic == ICC_MAGIC &&
				    rep.major == major &&
				    rep.minor == (minor | ICC_REPLY) &&
				    rep.cookie == req.cookie &&
				    rep.length >= ICC_HDR_SIZE &&
				    rep.length <= ICC_MAX_SIZE) {
					int paylen = rep.length - ICC_HDR_SIZE;
					copy_len = (reply != NULL && reply_length < paylen) ?
					    reply_length : (reply != NULL ? paylen : 0);
					cksum = rep.checksum;
					rep.checksum = 0;
					cksum -= icc_checksum(&rep, ICC_HDR_SIZE);
					for (i = 0; i < paylen; i++) {
						uint8_t b = sc->icc_spm[
						    APCIE_SPM_ICC_REPLY + ICC_HDR_SIZE + i];
						cksum -= b;
						if (i < copy_len)
							dst[i] = b;
					}
					apcie_spm_write4(sc,
					    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL, 0);
					apcie_spm_write4(sc,
					    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_EMPTY, 1);
					apcie_write4(sc, APCIE_REG_ICC_DOORBELL,
					    APCIE_ICC_ACK);
					ret = (cksum == 0) ? paylen : -EIO;
					break;
				}
				apcie_spm_write4(sc,
				    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_FULL, 0);
				apcie_spm_write4(sc,
				    APCIE_SPM_ICC_REPLY + APCIE_ICC_BUF_EMPTY, 1);
				apcie_write4(sc, APCIE_REG_ICC_DOORBELL,
				    APCIE_ICC_ACK);
			}
		}
		DELAY(100);
	}
	if (tries >= 20000)
		ret = -ETIMEDOUT;

	if (locked)
		mtx_unlock(&sc->icc_mtx);
	return (ret);
}

void
apcie_icc_reboot(void)
{
	static const uint8_t cmd[] = { 0, 1, 2, 0, 1, 0 };

	if (apcie_global_sc == NULL || apcie_global_sc->icc_spm == NULL)
		return;
	(void)apcie_icc_cmd(4, 1, cmd, sizeof(cmd), NULL, 0);
	DELAY(3000000);
}

static void
apcie_icc_init(struct apcie_softc *sc)
{
	device_t mem_dev;
	uint32_t bar5;
	uint8_t reply[0x30], arg;
	int ret;

	mtx_init(&sc->icc_mtx, "apcie_icc", NULL, MTX_DEF);
	mem_dev = pci_find_dbsf(0, 0, 0, AEOLIA_FUNC_ID_MEM);
	if (mem_dev == NULL) {
		device_printf(sc->dev, "icc: func6 mem device not found\n");
		return;
	}
	bar5 = pci_read_config(mem_dev, PCIR_BAR(5), 4) & PCIM_BAR_MEM_BASE;
	if (bar5 == 0) {
		device_printf(sc->dev, "icc: func6 BAR5 is 0\n");
		return;
	}
	sc->icc_spm = pmap_mapdev((vm_paddr_t)bar5 + APCIE_SPM_ICC_BASE,
	    APCIE_SPM_ICC_SIZE);
	if (sc->icc_spm == NULL) {
		device_printf(sc->dev, "icc: pmap_mapdev failed\n");
		return;
	}

	/* Keep ICC IRQs masked (we poll APCIE_REG_ICC_STATUS). */
	apcie_write4(sc, APCIE_REG_ICC_IRQ_MASK, 0);
	apcie_write4(sc, APCIE_REG_ICC_STATUS, APCIE_ICC_SEND | APCIE_ICC_ACK);

	memset(reply, 0, sizeof(reply));
	ret = apcie_icc_cmd(2, 6, NULL, 0, reply, sizeof(reply));
	device_printf(sc->dev,
	    "icc: fwver ret=%d [%02x %02x %02x %02x %02x %02x %02x %02x]\n",
	    ret, reply[0], reply[1], reply[2], reply[3],
	    reply[4], reply[5], reply[6], reply[7]);
	if (ret < 0)
		return;

	uint8_t svc = 0x10;

	/* Enable ICC service notifications (matches ps4-linux do_icc_init). */
	memset(reply, 0, sizeof(reply));
	ret = apcie_icc_cmd(1, 0, &svc, 1, reply, sizeof(reply));
	device_printf(sc->dev,
	    "icc: init(0x10) ret=%d [%02x %02x %02x %02x]\n",
	    ret, reply[0], reply[1], reply[2], reply[3]);

	/* Power on internal WLAN/BT module (major=5, minor=0, arg=0x03). */
	arg = 0x03;
	memset(reply, 0, sizeof(reply));
	ret = apcie_icc_cmd(5, 0, &arg, 1, reply, sizeof(reply));
	device_printf(sc->dev,
	    "icc: wlanbt(0x03) ret=%d st=%02x%02x\n",
	    ret, reply[1], reply[0]);
	DELAY(300000);

	memset(reply, 0, sizeof(reply));
	ret = apcie_icc_cmd(5, 1, NULL, 0, reply, sizeof(reply));
	device_printf(sc->dev,
	    "icc: wlanbt state ret=%d st=%02x%02x val=0x%02x\n",
	    ret, reply[1], reply[0], reply[2]);
}

static int
apcie_probe(device_t dev)
{

	if (pci_get_devid(dev) == PCI_DEVID_AEOLIA_APCIE &&
	    pci_get_slot(dev) == 0 && apcie_global_sc == NULL) {
		device_set_desc(dev, "Sony Aeolia PCIe glue");
		return (BUS_PROBE_SPECIFIC);
	}
	return (ENXIO);
}

static int
apcie_attach(device_t dev)
{
	struct apcie_softc *sc = device_get_softc(dev);
	int i;

	sc->dev = dev;
	sc->bar4_rid = PCIR_BAR(4);
	sc->bar4_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->bar4_rid, RF_ACTIVE);
	if (sc->bar4_res == NULL) {
		device_printf(dev, "could not allocate BAR4\n");
		return (ENXIO);
	}

	/* Mask and clear all Aeolia MSIs before drivers attach. */
	for (i = 0; i < AEOLIA_NUM_FUNCS; i++) {
		sc->func_irq[i] = -1;
		apcie_write4(sc, APCIE_REG_MSI_MASK(i), 0);
		apcie_write4(sc, APCIE_REG_MSI_ADDR(i), 0);
		apcie_write4(sc, APCIE_REG_MSI_DATA_HI(i), 0);
	}
	for (i = 0; i < 0xfc; i += 4)
		apcie_write4(sc, APCIE_REG_MSI_DATA_LO(i), 0);

	apcie_global_sc = sc;
	apcie_icc_init(sc);
	return (0);
}

static device_method_t apcie_methods[] = {
	DEVMETHOD(device_probe,		apcie_probe),
	DEVMETHOD(device_attach,	apcie_attach),
	DEVMETHOD_END
};

static driver_t apcie_driver = {
	"aeolia_pcie",
	apcie_methods,
	sizeof(struct apcie_softc),
};

EARLY_DRIVER_MODULE(aeolia_pcie, pci, apcie_driver,
    NULL, NULL, BUS_PASS_BUS);

/*
 * Aeolia xHCI driver (Function 7: 3 xHCI controllers at BAR0, BAR2, BAR4).
 */
#define	AEOLIA_XHCI_COUNT	3

struct aeolia_xhci_softc {
	struct xhci_softc	sc[AEOLIA_XHCI_COUNT];
	struct resource		*irq_res;
	int			irq_rid;
	bool			initialized[AEOLIA_XHCI_COUNT];
};

static int
aeolia_xhci_probe(device_t dev)
{

	if (pci_get_devid(dev) == PCI_DEVID_AEOLIA_AXHCI &&
	    pci_get_slot(dev) == 0) {
		device_set_desc(dev, "Sony Aeolia xHCI USB 3.0 controller");
		return (BUS_PROBE_SPECIFIC);
	}
	return (ENXIO);
}

static void
aeolia_xhci_release_slot(device_t dev, struct aeolia_xhci_softc *ax, int i)
{
	struct xhci_softc *sc = &ax->sc[i];

	if (sc->sc_bus.bdev != NULL) {
		device_delete_child(dev, sc->sc_bus.bdev);
		sc->sc_bus.bdev = NULL;
	}
	if (ax->initialized[i]) {
		usb_callout_drain(&sc->sc_callout);
		xhci_halt_controller(sc);
		if (sc->sc_intr_hdl != NULL) {
			bus_teardown_intr(dev, ax->irq_res, sc->sc_intr_hdl);
			sc->sc_intr_hdl = NULL;
		}
		xhci_uninit(sc);
		ax->initialized[i] = false;
	}
	if (sc->sc_io_res != NULL) {
		bus_release_resource(dev, sc->sc_io_res);
		sc->sc_io_res = NULL;
	}
}

static int
aeolia_xhci_detach(device_t dev)
{
	struct aeolia_xhci_softc *ax = device_get_softc(dev);
	int error;

	error = bus_generic_detach(dev);
	if (error != 0)
		return (error);
	for (int i = 0; i < AEOLIA_XHCI_COUNT; i++)
		aeolia_xhci_release_slot(dev, ax, i);
	if (ax->irq_res != NULL) {
		bus_release_resource(dev, ax->irq_res);
		ax->irq_res = NULL;
	}
	apcie_release_msi(dev, AEOLIA_FUNC_ID_XHCI);
	pci_disable_busmaster(dev);
	return (0);
}

static int
aeolia_xhci_attach(device_t dev)
{
	struct aeolia_xhci_softc *ax = device_get_softc(dev);
	int err, i, attached = 0;

	pci_enable_busmaster(dev);

	ax->irq_rid = 0;
	if (apcie_assign_msi(dev, AEOLIA_FUNC_ID_XHCI, &ax->irq_rid) == 0) {
		ax->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ,
		    &ax->irq_rid, RF_ACTIVE | RF_SHAREABLE);
	}
	if (ax->irq_res == NULL) {
		device_printf(dev, "could not allocate Aeolia xHCI MSI\n");
		aeolia_xhci_detach(dev);
		return (ENXIO);
	}

	for (i = 0; i < AEOLIA_XHCI_COUNT; i++) {
		struct xhci_softc *sc = &ax->sc[i];
		int rid = PCIR_BAR(2 * i);

		sc->sc_io_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		    &rid, RF_ACTIVE);
		if (sc->sc_io_res == NULL)
			continue;

		sc->sc_io_tag = rman_get_bustag(sc->sc_io_res);
		sc->sc_io_hdl = rman_get_bushandle(sc->sc_io_res);
		sc->sc_io_size = rman_get_size(sc->sc_io_res);

		/* Sony Aeolia PCIe DMA is limited to 31-bit physical addresses (< 2 GiB). */
		if (xhci_init(sc, dev, 31) != 0) {
			bus_release_resource(dev, SYS_RES_MEMORY, rid,
			    sc->sc_io_res);
			sc->sc_io_res = NULL;
			continue;
		}

		usb_callout_init_mtx(&sc->sc_callout, &sc->sc_bus.bus_mtx, 0);
		ax->initialized[i] = true;
		sc->sc_bus.bdev = device_add_child(dev, "usbus", -1);
		if (sc->sc_bus.bdev == NULL) {
			aeolia_xhci_release_slot(dev, ax, i);
			continue;
		}
		device_set_ivars(sc->sc_bus.bdev, &sc->sc_bus);
		snprintf(sc->sc_vendor, sizeof(sc->sc_vendor), "Sony");

		err = bus_setup_intr(dev, ax->irq_res,
		    INTR_TYPE_BIO | INTR_MPSAFE, NULL,
		    (driver_intr_t *)xhci_interrupt, sc, &sc->sc_intr_hdl);
		if (err != 0) {
			device_printf(dev, "xhci[%d] bus_setup_intr err=%d\n",
			    i, err);
			aeolia_xhci_release_slot(dev, ax, i);
			continue;
		}

		err = xhci_halt_controller(sc);
		if (err == 0)
			err = xhci_start_controller(sc);
		if (err == 0)
			err = device_probe_and_attach(sc->sc_bus.bdev);
		if (err == 0)
			attached++;
		else {
			device_printf(dev, "xhci[%d] start/probe err=%d\n",
			    i, err);
			aeolia_xhci_release_slot(dev, ax, i);
		}
	}

	if (attached == 0) {
		aeolia_xhci_detach(dev);
		return (ENXIO);
	}
	apcie_unmask_msi(AEOLIA_FUNC_ID_XHCI);
	return (0);
}

static device_method_t aeolia_xhci_methods[] = {
	DEVMETHOD(device_probe,		aeolia_xhci_probe),
	DEVMETHOD(device_attach,	aeolia_xhci_attach),
	DEVMETHOD(device_detach,	aeolia_xhci_detach),
	DEVMETHOD_END
};

static driver_t aeolia_xhci_driver = {
	"aeolia_xhci",
	aeolia_xhci_methods,
	sizeof(struct aeolia_xhci_softc),
};

DRIVER_MODULE(aeolia_xhci, pci, aeolia_xhci_driver, NULL, NULL);
