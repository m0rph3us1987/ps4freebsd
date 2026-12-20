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

/*
 * Marvell Avastar 88W8797 (SD8797) Bluetooth SDIO Function 2 driver for PS4.
 *
 * Shares the SDIO bus safely with mwifiex0 by executing all CMD52/CMD53
 * transactions inside mwifiex0's single SDIO worker thread.  Exposes a
 * packet-framed H4 HCI character device at /dev/ps4bt:
 *   - write(): send one H4 packet ([type, payload...], e.g. 0x01=CMD, 0x02=ACL)
 *   - read():  receive one H4 packet ([type, payload...], e.g. 0x04=EVT, 0x02=ACL)
 *   - poll():  POLLIN when an RX packet is ready, POLLOUT when TX queue has room
 */

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/selinfo.h>
#include <sys/uio.h>

#include <dev/ps4/ps4_sdio.h>

/* SDIO CCCR / FBR registers for Function 2 */
#define SDIO_CCCR_IOEX			0x02
#define SDIO_CCCR_IORX			0x03
#define SDIO_CCCR_IENX			0x04
#define SDIO_FBR2_BLKSZ_LO		0x210
#define SDIO_FBR2_BLKSZ_HI		0x211

/* Marvell SD8797 Bluetooth Function 2 registers (btmrvl_reg_87xx) */
#define BT_REG_CFG			0x00
#define BT_REG_HOST_INT_MASK		0x02
#define  BT_HIM_ENABLE			0x03	/* UP_LD | DN_LD */
#define BT_REG_HOST_INTSTATUS		0x03
#define  BT_INT_UP_LD			(1u << 0)
#define  BT_INT_DN_LD			(1u << 1)
#define BT_REG_CARD_STATUS		0x30
#define  BT_DN_LD_CARD_RDY		(1u << 0)
#define  BT_CARD_IO_READY		(1u << 3)
#define BT_REG_FW_STATUS0		0x60
#define BT_REG_FW_STATUS1		0x61
#define  BT_FW_READY			0xfedc
#define BT_REG_CARD_RX_LEN		0x62
#define BT_REG_CARD_RX_UNIT		0x63
#define BT_REG_IO_PORT_0		0x78
#define BT_REG_IO_PORT_1		0x79
#define BT_REG_IO_PORT_2		0x7a

#define BT_SDIO_BLKSZ			64
#define BT_SDIO_HDR_LEN			4
#define BT_MAX_PKT_LEN			1088
#define BT_QUEUE_DEPTH			32

struct ps4bt_pkt {
	uint16_t	len;
	uint8_t		data[BT_MAX_PKT_LEN];
};

struct ps4bt_softc {
	device_t	mmc_dev;
	void		(*wake_cb)(void *);
	void		*wake_arg;

	int		ready;
	uint32_t	ioport;
	uint8_t		rx_unit;
	int		tx_rdy;
	uint8_t		bdaddr[6];
	int		have_bdaddr;

	struct mtx	q_mtx;
	struct selinfo	rsel;
	struct cdev	*cdev;

	struct ps4bt_pkt rx_q[BT_QUEUE_DEPTH];
	int		rx_head;
	int		rx_tail;
	int		rx_count;

	struct ps4bt_pkt tx_q[BT_QUEUE_DEPTH];
	int		tx_head;
	int		tx_tail;
	int		tx_count;

	/* Worker-owned aligned transfer bounce buffer */
	uint8_t		io_buf[2048] __aligned(8);
};

static struct ps4bt_softc *ps4bt_global_sc = NULL;

static d_open_t		ps4bt_open;
static d_close_t	ps4bt_close;
static d_read_t		ps4bt_read;
static d_write_t	ps4bt_write;
static d_poll_t		ps4bt_poll;

static struct cdevsw ps4bt_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	ps4bt_open,
	.d_close =	ps4bt_close,
	.d_read =	ps4bt_read,
	.d_write =	ps4bt_write,
	.d_poll =	ps4bt_poll,
	.d_name =	"ps4bt",
};

static int
ps4bt_open(struct cdev *dev, int oflags, int devtype, struct thread *td)
{

	return (0);
}

static int
ps4bt_close(struct cdev *dev, int fflag, int devtype, struct thread *td)
{

	return (0);
}

static int
ps4bt_read(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct ps4bt_softc *sc = dev->si_drv1;
	struct ps4bt_pkt *pkt;
	uint8_t tmp[BT_MAX_PKT_LEN];
	size_t len;
	int err = 0;

	mtx_lock(&sc->q_mtx);
	while (sc->rx_count == 0) {
		if (ioflag & O_NONBLOCK) {
			mtx_unlock(&sc->q_mtx);
			return (EWOULDBLOCK);
		}
		err = mtx_sleep(&sc->rx_count, &sc->q_mtx, PCATCH, "ps4btr", 0);
		if (err != 0) {
			mtx_unlock(&sc->q_mtx);
			return (err);
		}
	}
	pkt = &sc->rx_q[sc->rx_head];
	len = pkt->len;
	if (len > sizeof(tmp))
		len = sizeof(tmp);
	memcpy(tmp, pkt->data, len);
	sc->rx_head = (sc->rx_head + 1) % BT_QUEUE_DEPTH;
	sc->rx_count--;
	mtx_unlock(&sc->q_mtx);

	if (len > (size_t)uio->uio_resid)
		len = (size_t)uio->uio_resid;
	return (uiomove(tmp, (int)len, uio));
}

static int
ps4bt_write(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct ps4bt_softc *sc = dev->si_drv1;
	uint8_t tmp[BT_MAX_PKT_LEN];
	size_t len;
	int err;

	len = (size_t)uio->uio_resid;
	if (len < 2 || len > BT_MAX_PKT_LEN)
		return (EINVAL);

	err = uiomove(tmp, (int)len, uio);
	if (err != 0)
		return (err);

	mtx_lock(&sc->q_mtx);
	while (sc->tx_count >= BT_QUEUE_DEPTH) {
		if (ioflag & O_NONBLOCK) {
			mtx_unlock(&sc->q_mtx);
			return (EWOULDBLOCK);
		}
		err = mtx_sleep(&sc->tx_count, &sc->q_mtx, PCATCH, "ps4btw", 0);
		if (err != 0) {
			mtx_unlock(&sc->q_mtx);
			return (err);
		}
	}
	sc->tx_q[sc->tx_tail].len = (uint16_t)len;
	memcpy(sc->tx_q[sc->tx_tail].data, tmp, len);
	sc->tx_tail = (sc->tx_tail + 1) % BT_QUEUE_DEPTH;
	sc->tx_count++;
	mtx_unlock(&sc->q_mtx);

	if (sc->wake_cb != NULL)
		sc->wake_cb(sc->wake_arg);

	return (0);
}

static int
ps4bt_poll(struct cdev *dev, int events, struct thread *td)
{
	struct ps4bt_softc *sc = dev->si_drv1;
	int revents = 0;

	mtx_lock(&sc->q_mtx);
	if (events & (POLLIN | POLLRDNORM)) {
		if (sc->rx_count > 0)
			revents |= events & (POLLIN | POLLRDNORM);
		else
			selrecord(td, &sc->rsel);
	}
	if (events & (POLLOUT | POLLWRNORM)) {
		if (sc->tx_count < BT_QUEUE_DEPTH)
			revents |= events & (POLLOUT | POLLWRNORM);
	}
	mtx_unlock(&sc->q_mtx);

	return (revents);
}

static void
ps4bt_enqueue_rx(struct ps4bt_softc *sc, uint8_t type,
    const uint8_t *payload, size_t paylen)
{
	struct ps4bt_pkt *pkt;

	if (paylen + 1 > BT_MAX_PKT_LEN)
		return;

	mtx_lock(&sc->q_mtx);
	if (sc->rx_count >= BT_QUEUE_DEPTH) {
		/* Drop oldest packet to keep queue fresh. */
		sc->rx_head = (sc->rx_head + 1) % BT_QUEUE_DEPTH;
		sc->rx_count--;
	}
	pkt = &sc->rx_q[sc->rx_tail];
	pkt->len = (uint16_t)(paylen + 1);
	pkt->data[0] = type;
	memcpy(pkt->data + 1, payload, paylen);
	sc->rx_tail = (sc->rx_tail + 1) % BT_QUEUE_DEPTH;
	sc->rx_count++;
	wakeup(&sc->rx_count);
	selwakeup(&sc->rsel);
	mtx_unlock(&sc->q_mtx);
}

static int
ps4bt_sdio_tx_one(struct ps4bt_softc *sc, const uint8_t *h4, size_t h4_len)
{
	size_t paylen, total, nblocks, xfer;
	int err;

	if (h4_len < 2 || h4_len > BT_MAX_PKT_LEN)
		return (EINVAL);

	paylen = h4_len - 1;
	total = BT_SDIO_HDR_LEN + paylen;
	nblocks = (total + BT_SDIO_BLKSZ - 1) / BT_SDIO_BLKSZ;
	xfer = nblocks * BT_SDIO_BLKSZ;
	if (xfer > sizeof(sc->io_buf))
		return (EMSGSIZE);

	memset(sc->io_buf, 0, xfer);
	sc->io_buf[0] = (uint8_t)(total & 0xff);
	sc->io_buf[1] = (uint8_t)((total >> 8) & 0xff);
	sc->io_buf[2] = (uint8_t)((total >> 16) & 0xff);
	sc->io_buf[3] = h4[0];		/* H4 packet type (1=CMD, 2=ACL, 3=SCO) */
	memcpy(sc->io_buf + BT_SDIO_HDR_LEN, h4 + 1, paylen);

	err = ps4_sdio_cmd53(sc->mmc_dev, 1, 2, sc->ioport, 0, 1,
	    sc->io_buf, BT_SDIO_BLKSZ, nblocks);
	if (err == 0)
		sc->tx_rdy = 0;
	return (err);
}

static int
ps4bt_sdio_rx_one(struct ps4bt_softc *sc, int deliver_to_user)
{
	uint8_t len_reg = 0;
	uint32_t buf_len, pkt_len, nblocks, xfer;
	uint8_t type;
	int err;

	err = ps4_sdio_cmd52_read(sc->mmc_dev, 2, BT_REG_CARD_RX_LEN, &len_reg);
	if (err != 0)
		return (err);

	buf_len = (uint32_t)len_reg << sc->rx_unit;
	if (buf_len <= BT_SDIO_HDR_LEN)
		return (EINVAL);

	nblocks = (buf_len + BT_SDIO_BLKSZ - 1) / BT_SDIO_BLKSZ;
	xfer = nblocks * BT_SDIO_BLKSZ;
	if (xfer > sizeof(sc->io_buf))
		return (EMSGSIZE);

	err = ps4_sdio_cmd53(sc->mmc_dev, 0, 2, sc->ioport, 0, 1,
	    sc->io_buf, BT_SDIO_BLKSZ, nblocks);
	if (err != 0)
		return (err);

	pkt_len = (uint32_t)sc->io_buf[0] |
	    ((uint32_t)sc->io_buf[1] << 8) |
	    ((uint32_t)sc->io_buf[2] << 16);
	type = sc->io_buf[3];

	if (pkt_len <= BT_SDIO_HDR_LEN || pkt_len > xfer)
		return (EIO);

	/* Capture BD_ADDR from Read_BD_ADDR Command Complete (0x1009) */
	if (type == 0x04 && pkt_len >= BT_SDIO_HDR_LEN + 12 &&
	    sc->io_buf[BT_SDIO_HDR_LEN + 0] == 0x0e &&
	    sc->io_buf[BT_SDIO_HDR_LEN + 3] == 0x09 &&
	    sc->io_buf[BT_SDIO_HDR_LEN + 4] == 0x10 &&
	    sc->io_buf[BT_SDIO_HDR_LEN + 5] == 0x00) {
		memcpy(sc->bdaddr, sc->io_buf + BT_SDIO_HDR_LEN + 6, 6);
		sc->have_bdaddr = 1;
	}

	if (deliver_to_user && (type == 0x02 || type == 0x03 || type == 0x04))
		ps4bt_enqueue_rx(sc, type, sc->io_buf + BT_SDIO_HDR_LEN,
		    pkt_len - BT_SDIO_HDR_LEN);

	return (0);
}

static int
ps4bt_wait_card_tx_rdy(struct ps4bt_softc *sc, int ms)
{
	uint8_t st = 0;
	int i;

	for (i = 0; i < ms * 10; i++) {
		if (ps4_sdio_cmd52_read(sc->mmc_dev, 2, BT_REG_CARD_STATUS, &st) == 0 &&
		    (st & (BT_CARD_IO_READY | BT_DN_LD_CARD_RDY)) ==
		    (BT_CARD_IO_READY | BT_DN_LD_CARD_RDY))
			return (0);
		DELAY(100);
	}
	return (ETIMEDOUT);
}

static void
ps4bt_boot_probe_hci(struct ps4bt_softc *sc)
{
	static const uint8_t hci_reset[4] = { 0x01, 0x03, 0x0c, 0x00 };
	static const uint8_t hci_read_bdaddr[4] = { 0x01, 0x09, 0x10, 0x00 };
	uint8_t ireg;
	int tries;

	if (ps4bt_wait_card_tx_rdy(sc, 200) != 0)
		return;
	if (ps4bt_sdio_tx_one(sc, hci_reset, sizeof(hci_reset)) != 0)
		return;

	for (tries = 0; tries < 50; tries++) {
		ireg = 0;
		if (ps4_sdio_cmd52_read(sc->mmc_dev, 2, BT_REG_HOST_INTSTATUS, &ireg) == 0 &&
		    ireg != 0) {
			(void)ps4_sdio_cmd52_write(sc->mmc_dev, 2,
			    BT_REG_HOST_INTSTATUS, (~ireg) & BT_HIM_ENABLE);
			if (ireg & BT_INT_DN_LD)
				sc->tx_rdy = 1;
			if (ireg & BT_INT_UP_LD) {
				(void)ps4bt_sdio_rx_one(sc, 0);
				break;
			}
		}
		pause("btinit", max(1, hz / 100));
	}

	if (ps4bt_wait_card_tx_rdy(sc, 200) != 0)
		return;
	if (ps4bt_sdio_tx_one(sc, hci_read_bdaddr, sizeof(hci_read_bdaddr)) != 0)
		return;

	for (tries = 0; tries < 50; tries++) {
		ireg = 0;
		if (ps4_sdio_cmd52_read(sc->mmc_dev, 2, BT_REG_HOST_INTSTATUS, &ireg) == 0 &&
		    ireg != 0) {
			(void)ps4_sdio_cmd52_write(sc->mmc_dev, 2,
			    BT_REG_HOST_INTSTATUS, (~ireg) & BT_HIM_ENABLE);
			if (ireg & BT_INT_DN_LD)
				sc->tx_rdy = 1;
			if (ireg & BT_INT_UP_LD) {
				(void)ps4bt_sdio_rx_one(sc, 0);
				if (sc->have_bdaddr)
					break;
			}
		}
		pause("btinit", max(1, hz / 100));
	}
}

void
ps4_bt_init(device_t mmc_dev, void (*wake_cb)(void *), void *wake_arg)
{
	struct ps4bt_softc *sc;
	uint8_t ioex = 0, iorx = 0, ienx = 0;
	uint8_t p0 = 0, p1 = 0, p2 = 0, fws0 = 0, fws1 = 0;
	uint16_t fwstat = 0;
	int i;

	if (ps4bt_global_sc != NULL)
		return;

	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->mmc_dev = mmc_dev;
	sc->wake_cb = wake_cb;
	sc->wake_arg = wake_arg;
	sc->tx_rdy = 1;
	mtx_init(&sc->q_mtx, "ps4bt_q", NULL, MTX_DEF);

	/* Enable SDIO Function 2 (Bluetooth). */
	if (ps4_sdio_cmd52_read(mmc_dev, 0, SDIO_CCCR_IOEX, &ioex) != 0)
		goto fail;
	if (ps4_sdio_cmd52_write(mmc_dev, 0, SDIO_CCCR_IOEX, ioex | 0x04) != 0)
		goto fail;

	for (i = 0; i < 100; i++) {
		if (ps4_sdio_cmd52_read(mmc_dev, 0, SDIO_CCCR_IORX, &iorx) == 0 &&
		    (iorx & 0x04))
			break;
		pause("btf2", max(1, hz / 100));
	}
	if ((iorx & 0x04) == 0) {
		printf("ps4bt0: SDIO Func 2 not ready (iorx=0x%02x)\n", iorx);
		goto fail;
	}

	/* Set Function 2 block size = 64 bytes (Marvell BT limit). */
	(void)ps4_sdio_cmd52_write(mmc_dev, 0, SDIO_FBR2_BLKSZ_LO, BT_SDIO_BLKSZ);
	(void)ps4_sdio_cmd52_write(mmc_dev, 0, SDIO_FBR2_BLKSZ_HI, 0);

	/* Enable Function 2 SDIO interrupt in CCCR IENx. */
	if (ps4_sdio_cmd52_read(mmc_dev, 0, SDIO_CCCR_IENX, &ienx) == 0)
		(void)ps4_sdio_cmd52_write(mmc_dev, 0, SDIO_CCCR_IENX,
		    ienx | 0x05);

	/* Verify combo firmware reports ready on Function 2. */
	for (i = 0; i < 30; i++) {
		(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_FW_STATUS0, &fws0);
		(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_FW_STATUS1, &fws1);
		fwstat = (uint16_t)fws0 | ((uint16_t)fws1 << 8);
		if (fwstat == BT_FW_READY)
			break;
		pause("btfw", max(1, hz / 20));
	}
	if (fwstat != BT_FW_READY) {
		printf("ps4bt0: BT firmware not ready (stat=0x%04x)\n", fwstat);
		goto fail;
	}

	(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_IO_PORT_0, &p0);
	(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_IO_PORT_1, &p1);
	(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_IO_PORT_2, &p2);
	sc->ioport = (uint32_t)p0 | ((uint32_t)p1 << 8) | ((uint32_t)p2 << 16);
	(void)ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_CARD_RX_UNIT, &sc->rx_unit);

	/* Enable Function 2 host interrupts (UP_LD | DN_LD). */
	(void)ps4_sdio_cmd52_write(mmc_dev, 2, BT_REG_HOST_INT_MASK, BT_HIM_ENABLE);

	/* Probe controller via HCI_Reset + HCI_Read_BD_ADDR. */
	ps4bt_boot_probe_hci(sc);

	sc->cdev = make_dev(&ps4bt_cdevsw, 0, UID_ROOT, GID_WHEEL,
	    0600, "ps4bt");
	if (sc->cdev != NULL)
		sc->cdev->si_drv1 = sc;

	sc->ready = 1;
	ps4bt_global_sc = sc;

	if (sc->have_bdaddr) {
		printf("ps4bt0: Marvell SD8797 Bluetooth ready (/dev/ps4bt, ioport=0x%x, bdaddr=%02x:%02x:%02x:%02x:%02x:%02x)\n",
		    sc->ioport,
		    sc->bdaddr[5], sc->bdaddr[4], sc->bdaddr[3],
		    sc->bdaddr[2], sc->bdaddr[1], sc->bdaddr[0]);
	} else {
		printf("ps4bt0: Marvell SD8797 Bluetooth ready (/dev/ps4bt, ioport=0x%x)\n",
		    sc->ioport);
	}
	return;

fail:
	mtx_destroy(&sc->q_mtx);
	free(sc, M_DEVBUF);
}

int
ps4_bt_has_tx(void)
{
	struct ps4bt_softc *sc = ps4bt_global_sc;
	int cnt;

	if (sc == NULL || !sc->ready)
		return (0);
	mtx_lock(&sc->q_mtx);
	cnt = sc->tx_count;
	mtx_unlock(&sc->q_mtx);
	return (cnt > 0);
}

void
ps4_bt_service(device_t mmc_dev)
{
	struct ps4bt_softc *sc = ps4bt_global_sc;
	uint8_t ireg = 0, st = 0;
	uint8_t tx_tmp[BT_MAX_PKT_LEN];
	size_t tx_len;
	int loop;

	if (sc == NULL || !sc->ready)
		return;

	/* Service pending Function 2 SDIO interrupts (RX / TX done). */
	for (loop = 0; loop < 8; loop++) {
		ireg = 0;
		if (ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_HOST_INTSTATUS, &ireg) != 0)
			break;
		if ((ireg & BT_HIM_ENABLE) == 0)
			break;
		(void)ps4_sdio_cmd52_write(mmc_dev, 2, BT_REG_HOST_INTSTATUS,
		    (~ireg) & BT_HIM_ENABLE);

		if (ireg & BT_INT_DN_LD)
			sc->tx_rdy = 1;
		if (ireg & BT_INT_UP_LD)
			(void)ps4bt_sdio_rx_one(sc, 1);
	}

	/* Drain queued TX H4 packets when card is ready. */
	while (ps4_bt_has_tx()) {
		if (!sc->tx_rdy) {
			if (ps4_sdio_cmd52_read(mmc_dev, 2, BT_REG_CARD_STATUS, &st) != 0 ||
			    (st & (BT_CARD_IO_READY | BT_DN_LD_CARD_RDY)) !=
			    (BT_CARD_IO_READY | BT_DN_LD_CARD_RDY))
				break;
			sc->tx_rdy = 1;
		}

		mtx_lock(&sc->q_mtx);
		if (sc->tx_count == 0) {
			mtx_unlock(&sc->q_mtx);
			break;
		}
		tx_len = sc->tx_q[sc->tx_head].len;
		memcpy(tx_tmp, sc->tx_q[sc->tx_head].data, tx_len);
		sc->tx_head = (sc->tx_head + 1) % BT_QUEUE_DEPTH;
		sc->tx_count--;
		wakeup(&sc->tx_count);
		mtx_unlock(&sc->q_mtx);

		(void)ps4bt_sdio_tx_one(sc, tx_tmp, tx_len);
	}
}
