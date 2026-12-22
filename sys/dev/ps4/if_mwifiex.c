/*-
 * Marvell Avastar 88W8797 (SD8797) SDIO WiFi driver for PlayStation 4.
 *
 * Full-MAC Ethernet interface (mwifiex0) with:
 *   - SDIO 4-bit 25 MHz bus + CMD53 block/byte transport + Card IRQ
 *   - Embedded sd8797_uapsta.bin firmware download & boot
 *   - HostCmd support: FUNC_INIT, GET_HW_SPEC, MAC_CONTROL, SCAN (2.4/5 GHz),
 *     ASSOCIATE (open & WPA2-PSK RSN IE), KEY_MATERIAL (V1 & V2), DEAUTH
 *   - Full interrupt-driven RX (RxPD + RFC1042->EthII) & TX (TxPD) data path
 *   - SIOCGDRVSPEC / SIOCSDRVSPEC control API for /usr/sbin/ps4wifi
 */

#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/priv.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sx.h>

#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_arp.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>

#include <dev/mmc/mmcreg.h>
#include <dev/ps4/ps4_sdio.h>
#include <dev/ps4/mwifiex_ioctl.h>

extern const uint8_t sd8797_fw_start[];
extern const uint8_t sd8797_fw_end[];

/* SDIO CCCR / FBR1 registers (Function 0). */
#define	SDIO_CCCR_IOEx			0x02
#define	SDIO_CCCR_IORx			0x03
#define	SDIO_CCCR_IENx			0x04
#define	SDIO_CCCR_IF			0x07
#define	SDIO_FBR1_BLKSIZE_0		0x110
#define	SDIO_FBR1_BLKSIZE_1		0x111

/* Marvell SD87xx Function 1 registers. */
#define	MWIFIEX_SDIO_BLOCK_SIZE		256
#define	MWIFIEX_UPLD_SIZE		2312
#define	MWIFIEX_MAX_MP_REGS		64
#define	MWIFIEX_INTF_HDR_LEN		4

#define	SD87XX_REG_CFG			0x00
#define	SD87XX_REG_HOST_INT_RSR		0x01
#define	SD87XX_REG_HOST_INT_MASK	0x02
#define	SD87XX_REG_HOST_INT_STATUS	0x03
#define	SD87XX_REG_RD_BITMAP_L		0x04
#define	SD87XX_REG_RD_BITMAP_U		0x05
#define	SD87XX_REG_WR_BITMAP_L		0x06
#define	SD87XX_REG_WR_BITMAP_U		0x07
#define	SD87XX_REG_RD_LEN_P0_L		0x08
#define	SD87XX_REG_RD_LEN_P0_U		0x09
#define	SD87XX_REG_POLL			0x30
#define	SD87XX_REG_BASE_0		0x40
#define	SD87XX_REG_BASE_1		0x41
#define	SD87XX_REG_STATUS_0		0x60
#define	SD87XX_REG_STATUS_1		0x61
#define	SD87XX_REG_CARD_MISC_CFG	0x6c
#define	SD87XX_REG_IO_PORT_0		0x78
#define	SD87XX_REG_IO_PORT_1		0x79
#define	SD87XX_REG_IO_PORT_2		0x7a

#define	SD87XX_CARD_IO_READY		(1u << 3)
#define	SD87XX_DN_LD_CARD_RDY		(1u << 0)
#define	SD87XX_UP_LD_HOST_INT		(1u << 0)
#define	SD87XX_DN_LD_HOST_INT		(1u << 1)
#define	SD87XX_AUTO_RE_ENABLE_INT	(1u << 4)
#define	SD87XX_SDIO_INT_MASK		0x3f
#define	SD87XX_FW_READY			0xfedc
#define	SD87XX_CTRL_PORT		0
#define	SD87XX_CTRL_PORT_MASK		0x0001

/* SDIO packet types. */
#define	MWIFIEX_TYPE_DATA		0
#define	MWIFIEX_TYPE_CMD		1
#define	MWIFIEX_TYPE_EVENT		3

/* Host commands. */
#define	HOSTCMD_GET_HW_SPEC		0x0003
#define	HOSTCMD_802_11_SCAN		0x0006
#define	HOSTCMD_802_11_ASSOCIATE	0x0012
#define	HOSTCMD_802_11_DEAUTHENTICATE	0x0024
#define	HOSTCMD_MAC_CONTROL		0x0028
#define	HOSTCMD_802_11_KEY_MATERIAL	0x005e
#define	HOSTCMD_FUNC_INIT		0x00a9
#define	HOSTCMD_RET_BIT			0x8000

#define	HOSTCMD_ACT_GEN_GET		0x0000
#define	HOSTCMD_ACT_GEN_SET		0x0001

#define	HOSTCMD_ACT_MAC_RX_ON		0x0001
#define	HOSTCMD_ACT_MAC_TX_ON		0x0002
#define	HOSTCMD_ACT_MAC_ETHII_EN	0x0010
#define	HOSTCMD_ACT_MAC_ALL_MCAST_EN	0x0100

/* Proprietary TLV types. */
#define	TLV_TYPE_KEY_MATERIAL		0x0100
#define	TLV_TYPE_CHANLIST		0x0101
#define	TLV_TYPE_AUTH_TYPE		0x011f
#define	TLV_TYPE_KEY_PARAM_V2		0x019c
#define	TLV_TYPE_API_REV		0x01c7

#define	KEY_API_VER_ID			1
#define	KEY_MCAST			(1u << 0)
#define	KEY_UNICAST			(1u << 1)
#define	KEY_ENABLED			(1u << 2)
#define	KEY_TX_KEY			(1u << 4)
#define	KEY_RX_KEY			(1u << 5)

#define	KEY_TYPE_ID_TKIP		1
#define	KEY_TYPE_ID_AES			2

#define	EVENT_LINK_LOST			0x00000003
#define	EVENT_DEAUTHENTICATED		0x00000008
#define	EVENT_DISASSOCIATED		0x00000009

#define	CAPINFO_MASK			0x25ff

struct mwifiex_cmd_hdr {
	uint16_t	command;
	uint16_t	size;
	uint16_t	seq_num;
	uint16_t	result;
} __packed;

struct mwifiex_hw_spec {
	uint16_t	hw_if_version;
	uint16_t	version;
	uint16_t	reserved;
	uint16_t	num_of_mcast_adr;
	uint8_t		permanent_addr[6];
	uint16_t	region_code;
	uint16_t	number_of_antenna;
	uint32_t	fw_release_number;
	uint32_t	reserved_1;
	uint32_t	reserved_2;
	uint32_t	reserved_3;
	uint32_t	fw_cap_info;
	uint32_t	dot_11n_dev_cap;
	uint8_t		dev_mcs_support;
	uint16_t	mp_end_port;
	uint16_t	mgmt_buf_count;
	uint32_t	reserved_5;
	uint32_t	reserved_6;
	uint32_t	dot_11ac_dev_cap;
	uint32_t	dot_11ac_mcs_support;
} __packed;

struct mwifiex_chan_scan_param {
	uint8_t		radio_type;
	uint8_t		chan_number;
	uint8_t		scan_mode;
	uint16_t	min_scan_time;
	uint16_t	max_scan_time;
} __packed;

struct mwifiex_txpd {
	uint8_t		bss_type;
	uint8_t		bss_num;
	uint16_t	tx_pkt_length;
	uint16_t	tx_pkt_offset;
	uint16_t	tx_pkt_type;
	uint32_t	tx_control;
	uint8_t		priority;
	uint8_t		flags;
	uint8_t		pkt_delay_2ms;
	uint8_t		reserved1[2];
	uint8_t		tx_token_id;
	uint8_t		reserved[2];
} __packed;

struct mwifiex_rxpd {
	uint8_t		bss_type;
	uint8_t		bss_num;
	uint16_t	rx_pkt_length;
	uint16_t	rx_pkt_offset;
	uint16_t	rx_pkt_type;
	uint16_t	seq_num;
	uint8_t		priority;
	uint8_t		rx_rate;
	int8_t		snr;
	int8_t		nf;
	uint8_t		ht_info;
	uint8_t		reserved[3];
	uint8_t		flags;
} __packed;

struct mw_work_op {
	int		op;
	void		*arg;
	int		err;
	int		done;
};

struct mwifiex_softc {
	device_t	mmc_dev;
	device_t	sdhci_dev;
	if_t		ifp;
	uint16_t	vendor;
	uint16_t	product;
	uint32_t	ioport;
	uint16_t	seq_num;
	uint16_t	mp_end_port;
	uint32_t	fw_release;
	uint32_t	key_api_ver;

	uint16_t	mp_wr_bitmap;
	uint8_t		curr_rd_port;
	uint8_t		curr_wr_port;

	uint8_t		mac[6];
	int		associated;
	uint8_t		bssid[6];
	uint8_t		channel;
	uint8_t		ssid_len;
	char		ssid[33];

	uint64_t	tx_pkts;
	uint64_t	rx_pkts;

	struct mtx	work_mtx;
	volatile int	irq_pending;
	volatile int	tx_pending;
	uint32_t	irq_count;

	struct sx	ioctl_sx;
	struct mw_work_op *pending_op;

	/* Active synchronous HostCmd response state (worker-owned). */
	uint16_t	wait_cmd_id;
	uint8_t		*wait_resp_buf;
	size_t		wait_resp_cap;
	size_t		wait_resp_len;
	int		wait_cmd_done;
	int		wait_cmd_result;

	uint8_t		mp_regs[MWIFIEX_MAX_MP_REGS];
	uint8_t		txbuf[MWIFIEX_UPLD_SIZE + MWIFIEX_SDIO_BLOCK_SIZE];
	uint8_t		rxbuf[4096];
};

static struct mwifiex_softc *mwifiex_global_sc;

static int
mw_read_reg(struct mwifiex_softc *sc, uint32_t reg, uint8_t *val)
{

	return (ps4_sdio_cmd52_read(sc->mmc_dev, 1, reg, val));
}

static int
mw_write_reg(struct mwifiex_softc *sc, uint32_t reg, uint8_t val)
{

	return (ps4_sdio_cmd52_write(sc->mmc_dev, 1, reg, val));
}

static void
mw_card_irq_cb(void *arg)
{
	struct mwifiex_softc *sc = arg;

	mtx_lock_spin(&sc->work_mtx);
	sc->irq_pending = 1;
	sc->irq_count++;
	mtx_unlock_spin(&sc->work_mtx);
	wakeup(__DEVOLATILE(void *, &sc->irq_pending));
}

static void
mw_bt_wake_cb(void *arg)
{
	struct mwifiex_softc *sc = arg;

	mtx_lock_spin(&sc->work_mtx);
	sc->tx_pending = 1;
	mtx_unlock_spin(&sc->work_mtx);
	wakeup(__DEVOLATILE(void *, &sc->irq_pending));
}

static void
mw_wake_worker(struct mwifiex_softc *sc)
{

	wakeup(__DEVOLATILE(void *, &sc->irq_pending));
}

static int
mw_poll_card_status(struct mwifiex_softc *sc, uint8_t bits)
{
	uint8_t cs = 0;
	int tries;

	for (tries = 0; tries < 2000; tries++) {
		if (mw_read_reg(sc, SD87XX_REG_POLL, &cs) != 0)
			return (-1);
		if ((cs & bits) == bits)
			return (0);
		DELAY(20);
	}
	printf("mwifiex0: poll card status timeout (cs=0x%02x want=0x%02x)\n",
	    cs, bits);
	return (-1);
}

static int
mw_read_fw_status(struct mwifiex_softc *sc, uint16_t *status)
{
	uint8_t s0 = 0, s1 = 0;

	if (mw_read_reg(sc, SD87XX_REG_STATUS_0, &s0) != 0 ||
	    mw_read_reg(sc, SD87XX_REG_STATUS_1, &s1) != 0)
		return (-1);
	*status = (uint16_t)s0 | ((uint16_t)s1 << 8);
	return (0);
}

static int
mw_download_fw(struct mwifiex_softc *sc)
{
	const uint8_t *fw = sd8797_fw_start;
	size_t fw_len = (size_t)(sd8797_fw_end - sd8797_fw_start);
	size_t offset = 0, txlen = 0, tx_blocks = 0;
	uint16_t fw_stat = 0, req_len = 0;
	uint8_t base0, base1, winner = 0;
	int tries, crc_retries = 0, err;

	if (mw_read_fw_status(sc, &fw_stat) == 0 && fw_stat == SD87XX_FW_READY) {
		printf("mwifiex0: firmware already active (0x%04x)\n", fw_stat);
		return (0);
	}

	if (mw_read_reg(sc, SD87XX_REG_STATUS_0, &winner) != 0) {
		printf("mwifiex0: failed to read winner status\n");
		return (-1);
	}
	printf("mwifiex0: downloading sd8797_uapsta.bin (%zu bytes, winner=%u, ioport=0x%x)\n",
	    fw_len, winner == 0 ? 1 : 0, sc->ioport);

	if (winner == 0) {
		for (;;) {
			if (mw_poll_card_status(sc,
			    SD87XX_CARD_IO_READY | SD87XX_DN_LD_CARD_RDY) != 0) {
				printf("mwifiex0: FW poll timeout @ offset %zu\n",
				    offset);
				return (-1);
			}
			if (offset >= fw_len)
				break;

			req_len = 0;
			for (tries = 0; tries < 2000; tries++) {
				if (mw_read_reg(sc, SD87XX_REG_BASE_0, &base0) != 0 ||
				    mw_read_reg(sc, SD87XX_REG_BASE_1, &base1) != 0) {
					printf("mwifiex0: BASE0/1 read failed @ %zu\n",
					    offset);
					return (-1);
				}
				req_len = (uint16_t)base0 | ((uint16_t)base1 << 8);
				if (req_len != 0)
					break;
				DELAY(20);
			}
			if (req_len == 0)
				break;
			if (req_len > MWIFIEX_UPLD_SIZE) {
				printf("mwifiex0: invalid FW chunk len %u @ %zu\n",
				    req_len, offset);
				return (-1);
			}

			if (req_len & 1) {
				crc_retries++;
				if (crc_retries > 2) {
					printf("mwifiex0: FW CRC retries exceeded @ %zu\n",
					    offset);
					return (-1);
				}
				txlen = 0;
			} else {
				crc_retries = 0;
				txlen = req_len;
				if (fw_len - offset < txlen)
					txlen = fw_len - offset;
				tx_blocks = (txlen + MWIFIEX_SDIO_BLOCK_SIZE - 1) /
				    MWIFIEX_SDIO_BLOCK_SIZE;
				memset(sc->txbuf, 0,
				    tx_blocks * MWIFIEX_SDIO_BLOCK_SIZE);
				memcpy(sc->txbuf, fw + offset, txlen);
			}

			err = ps4_sdio_cmd53(sc->mmc_dev, 1, 1, sc->ioport,
			    0, 1, sc->txbuf, MWIFIEX_SDIO_BLOCK_SIZE,
			    tx_blocks);
			if (err != 0) {
				printf("mwifiex0: FW CMD53 write err=%d @ %zu (blks=%zu)\n",
				    err, offset, tx_blocks);
				(void)mw_write_reg(sc, SD87XX_REG_CFG, 0x04);
				return (-1);
			}
			offset += txlen;
		}
		printf("mwifiex0: FW transfer complete (%zu bytes)\n", offset);
	}

	for (tries = 0; tries < 50; tries++) {
		if (mw_read_fw_status(sc, &fw_stat) == 0 &&
		    fw_stat == SD87XX_FW_READY) {
			printf("mwifiex0: firmware ready (0x%04x) after %dms\n",
			    fw_stat, tries * 100);
			return (0);
		}
		pause("mwfw", hz / 10);
	}
	printf("mwifiex0: firmware never became ready (status=0x%04x)\n", fw_stat);
	return (-1);
}

static void
mw_handle_rx_data(struct mwifiex_softc *sc, uint8_t *buf, uint16_t pkt_len)
{
	static const uint8_t rfc1042[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	static const uint8_t btunnel[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0xf8 };
	struct mwifiex_rxpd *rxpd;
	if_t ifp = sc->ifp;
	struct mbuf *m;
	uint16_t off, dlen;
	uint8_t *p;

	if (ifp == NULL || (if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
		return;
	if (pkt_len < MWIFIEX_INTF_HDR_LEN + sizeof(*rxpd))
		return;

	rxpd = (struct mwifiex_rxpd *)(buf + MWIFIEX_INTF_HDR_LEN);
	off = le16toh(rxpd->rx_pkt_offset);
	dlen = le16toh(rxpd->rx_pkt_length);
	if (MWIFIEX_INTF_HDR_LEN + (size_t)off + (size_t)dlen > pkt_len ||
	    dlen < ETHER_HDR_LEN)
		return;

	p = (uint8_t *)rxpd + off;

	/* Convert 802.3 + RFC1042 LLC/SNAP header into Ethernet II. */
	if (dlen >= 22 &&
	    (memcmp(p + 14, rfc1042, 6) == 0 ||
	     memcmp(p + 14, btunnel, 6) == 0)) {
		uint16_t etype = be16dec(p + 20);
		if (etype != 0x80f3 && etype != 0x8137) {
			memmove(p + 8, p, 12);
			p += 8;
			dlen -= 8;
		}
	}

	m = m_devget((char *)p, dlen, ETHER_ALIGN, ifp, NULL);
	if (m == NULL) {
		if_inc_counter(ifp, IFCOUNTER_IQDROPS, 1);
		return;
	}
	if_inc_counter(ifp, IFCOUNTER_IPACKETS, 1);
	sc->rx_pkts++;
	if_input(ifp, m);
}

static void
mw_handle_event(struct mwifiex_softc *sc, uint32_t ev)
{

	if (ev == EVENT_LINK_LOST || ev == EVENT_DEAUTHENTICATED ||
	    ev == EVENT_DISASSOCIATED) {
		if (sc->associated) {
			printf("mwifiex0: disconnected (event 0x%08x)\n", ev);
			sc->associated = 0;
			memset(sc->bssid, 0, sizeof(sc->bssid));
			sc->ssid[0] = '\0';
			sc->ssid_len = 0;
			sc->channel = 0;
			if (sc->ifp != NULL)
				if_link_state_change(sc->ifp, LINK_STATE_DOWN);
		}
	}
}

static void
mw_process_sdio_int(struct mwifiex_softc *sc, int reenable_irq, int refresh_wr)
{
	uint8_t ireg;
	uint16_t rd_bitmap;
	int err;

	err = ps4_sdio_cmd53(sc->mmc_dev, 0, 1, 0, 0, 0,
	    sc->mp_regs, 1, MWIFIEX_MAX_MP_REGS);
	if (reenable_irq)
		sdhci_ps4_enable_card_irq(sc->sdhci_dev, 1);
	if (err != 0)
		return;

	ireg = sc->mp_regs[SD87XX_REG_HOST_INT_STATUS];

	if (refresh_wr || (ireg & SD87XX_DN_LD_HOST_INT)) {
		sc->mp_wr_bitmap = (uint16_t)sc->mp_regs[SD87XX_REG_WR_BITMAP_L] |
		    ((uint16_t)sc->mp_regs[SD87XX_REG_WR_BITMAP_U] << 8);
	}
	sc->mp_wr_bitmap |= sc->mp_regs[SD87XX_REG_WR_BITMAP_L] &
	    SD87XX_CTRL_PORT_MASK;

	if ((ireg & SD87XX_UP_LD_HOST_INT) == 0)
		return;

	rd_bitmap = (uint16_t)sc->mp_regs[SD87XX_REG_RD_BITMAP_L] |
	    ((uint16_t)sc->mp_regs[SD87XX_REG_RD_BITMAP_U] << 8);

	/* 1. Control port (port 0): HostCmd responses & firmware events. */
	if (rd_bitmap & SD87XX_CTRL_PORT_MASK) {
		uint16_t rx_len, pkt_len, pkt_type;
		size_t rx_blocks;

		rd_bitmap &= ~SD87XX_CTRL_PORT_MASK;
		rx_len = (uint16_t)sc->mp_regs[SD87XX_REG_RD_LEN_P0_L] |
		    ((uint16_t)sc->mp_regs[SD87XX_REG_RD_LEN_P0_U] << 8);
		rx_blocks = (rx_len + MWIFIEX_SDIO_BLOCK_SIZE - 1) /
		    MWIFIEX_SDIO_BLOCK_SIZE;
		if (rx_len > MWIFIEX_INTF_HDR_LEN &&
		    rx_blocks * MWIFIEX_SDIO_BLOCK_SIZE <= sizeof(sc->rxbuf)) {
			err = ps4_sdio_cmd53(sc->mmc_dev, 0, 1,
			    sc->ioport + SD87XX_CTRL_PORT, 0, 1, sc->rxbuf,
			    MWIFIEX_SDIO_BLOCK_SIZE, rx_blocks);
			if (err == 0) {
				pkt_len = le16dec(sc->rxbuf + 0);
				pkt_type = le16dec(sc->rxbuf + 2);
				if (pkt_type == MWIFIEX_TYPE_EVENT &&
				    pkt_len >= MWIFIEX_INTF_HDR_LEN + 4) {
					mw_handle_event(sc,
					    le32dec(sc->rxbuf + MWIFIEX_INTF_HDR_LEN));
				} else if (pkt_type == MWIFIEX_TYPE_CMD &&
				    pkt_len >= MWIFIEX_INTF_HDR_LEN +
				    sizeof(struct mwifiex_cmd_hdr)) {
					struct mwifiex_cmd_hdr *rh =
					    (struct mwifiex_cmd_hdr *)(sc->rxbuf +
					    MWIFIEX_INTF_HDR_LEN);
					uint16_t rcmd = le16toh(rh->command);
					size_t pay = pkt_len - MWIFIEX_INTF_HDR_LEN;

					if (sc->wait_cmd_id != 0 &&
					    rcmd == (sc->wait_cmd_id | HOSTCMD_RET_BIT)) {
						if (sc->wait_resp_buf != NULL &&
						    sc->wait_resp_cap > 0) {
							size_t c = min(pay, sc->wait_resp_cap);
							memcpy(sc->wait_resp_buf, rh, c);
						}
						sc->wait_resp_len = pay;
						sc->wait_cmd_result = le16toh(rh->result);
						sc->wait_cmd_done = 1;
					}
				}
			}
		}
	}

	/* 2. Data ports (1 .. mp_end_port - 1) in round-robin order. */
	while ((rd_bitmap & (1u << sc->curr_rd_port)) != 0) {
		uint8_t port = sc->curr_rd_port;
		uint16_t rx_len, pkt_len, pkt_type;
		size_t rx_blocks;

		rd_bitmap &= ~(1u << port);
		if (++sc->curr_rd_port >= sc->mp_end_port)
			sc->curr_rd_port = 1;

		rx_len = (uint16_t)sc->mp_regs[SD87XX_REG_RD_LEN_P0_L + (port << 1)] |
		    ((uint16_t)sc->mp_regs[SD87XX_REG_RD_LEN_P0_U + (port << 1)] << 8);
		rx_blocks = (rx_len + MWIFIEX_SDIO_BLOCK_SIZE - 1) /
		    MWIFIEX_SDIO_BLOCK_SIZE;
		if (rx_len <= MWIFIEX_INTF_HDR_LEN ||
		    rx_blocks * MWIFIEX_SDIO_BLOCK_SIZE > sizeof(sc->rxbuf))
			continue;

		err = ps4_sdio_cmd53(sc->mmc_dev, 0, 1,
		    sc->ioport + port, 0, 1, sc->rxbuf,
		    MWIFIEX_SDIO_BLOCK_SIZE, rx_blocks);
		if (err != 0)
			continue;

		pkt_len = le16dec(sc->rxbuf + 0);
		pkt_type = le16dec(sc->rxbuf + 2);
		if (pkt_type == MWIFIEX_TYPE_DATA && pkt_len <= rx_blocks * MWIFIEX_SDIO_BLOCK_SIZE)
			mw_handle_rx_data(sc, sc->rxbuf, pkt_len);
	}
}

/* Worker-thread-only synchronous HostCmd helper (services RX data while waiting). */
static int
mw_send_cmd_worker(struct mwifiex_softc *sc, uint16_t cmd_id,
    const void *body, size_t body_len, void *resp_buf, size_t resp_cap,
    size_t *resp_len_out, int timeout_ms)
{
	struct mwifiex_cmd_hdr *hdr;
	size_t cmd_size, total_len, blocks;
	int err, elapsed;

	cmd_size = sizeof(*hdr) + body_len;
	total_len = MWIFIEX_INTF_HDR_LEN + cmd_size;
	blocks = (total_len + MWIFIEX_SDIO_BLOCK_SIZE - 1) /
	    MWIFIEX_SDIO_BLOCK_SIZE;
	if (blocks * MWIFIEX_SDIO_BLOCK_SIZE > sizeof(sc->txbuf))
		return (E2BIG);

	memset(sc->txbuf, 0, blocks * MWIFIEX_SDIO_BLOCK_SIZE);
	le16enc(sc->txbuf + 0, (uint16_t)total_len);
	le16enc(sc->txbuf + 2, MWIFIEX_TYPE_CMD);

	hdr = (struct mwifiex_cmd_hdr *)(sc->txbuf + MWIFIEX_INTF_HDR_LEN);
	hdr->command = htole16(cmd_id);
	hdr->size = htole16((uint16_t)cmd_size);
	hdr->seq_num = htole16(++sc->seq_num);
	hdr->result = 0;
	if (body != NULL && body_len > 0)
		memcpy(hdr + 1, body, body_len);

	sc->wait_cmd_id = cmd_id;
	sc->wait_resp_buf = resp_buf;
	sc->wait_resp_cap = resp_cap;
	sc->wait_resp_len = 0;
	sc->wait_cmd_done = 0;
	sc->wait_cmd_result = -1;

	err = ps4_sdio_cmd53(sc->mmc_dev, 1, 1, sc->ioport + SD87XX_CTRL_PORT,
	    0, 1, sc->txbuf, MWIFIEX_SDIO_BLOCK_SIZE, blocks);
	if (err != 0) {
		sc->wait_cmd_id = 0;
		printf("mwifiex0: cmd 0x%04x TX CMD53 err=%d\n", cmd_id, err);
		return (EIO);
	}

	for (elapsed = 0; elapsed < timeout_ms; elapsed += 10) {
		int got_irq;

		mtx_lock_spin(&sc->work_mtx);
		got_irq = sc->irq_pending;
		sc->irq_pending = 0;
		mtx_unlock_spin(&sc->work_mtx);

		if (!got_irq) {
			tsleep(__DEVOLATILE(void *, &sc->irq_pending), 0,
			    "mwcmd", max(1, hz / 100));
			mtx_lock_spin(&sc->work_mtx);
			got_irq = sc->irq_pending;
			sc->irq_pending = 0;
			mtx_unlock_spin(&sc->work_mtx);
		}

		if (got_irq)
			ps4_bt_service(sc->mmc_dev);
		mw_process_sdio_int(sc, got_irq, 0);
		if (sc->wait_cmd_done) {
			sc->wait_cmd_id = 0;
			if (resp_len_out != NULL)
				*resp_len_out = sc->wait_resp_len;
			return (sc->wait_cmd_result == 0 ? 0 : EIO);
		}
	}

	sc->wait_cmd_id = 0;
	printf("mwifiex0: cmd 0x%04x timed out (irqs=%u)\n", cmd_id, sc->irq_count);
	return (ETIMEDOUT);
}

static void
mw_add_scan_bss(struct mw_scan_list *list, const uint8_t *e, size_t elen,
    uint8_t default_radio)
{
	struct mw_bss_info bss;
	const uint8_t *ie, *eend = e + elen;
	uint32_t i;

	if (elen < 19)
		return;

	memset(&bss, 0, sizeof(bss));
	memcpy(bss.bssid, e, 6);
	bss.rssi = -(int8_t)e[6];
	bss.beacon_period = le16dec(e + 15);
	bss.cap_info = le16dec(e + 17);
	bss.radio_type = default_radio;

	ie = e + 19;
	while (ie + 2 <= eend) {
		uint8_t id = ie[0];
		uint8_t il = ie[1];
		if (ie + 2 + il > eend)
			break;
		if (id == 0) {
			uint8_t n = min(il, (uint8_t)32);
			bss.ssid_len = n;
			memcpy(bss.ssid, ie + 2, n);
			bss.ssid[n] = '\0';
		} else if (id == 1 || id == 50) {
			uint8_t k;
			for (k = 0; k < il && bss.rates_len < sizeof(bss.rates); k++)
				bss.rates[bss.rates_len++] = ie[2 + k];
		} else if (id == 3 && il == 1) {
			bss.channel = ie[2];
			if (bss.channel > 14)
				bss.radio_type = 1;
		} else if (id == 48 && 2 + il <= MW_MAX_IE_LEN) {
			bss.rsn_ie_len = (uint8_t)(2 + il);
			memcpy(bss.rsn_ie, ie, 2 + il);
		} else if (id == 221 && il >= 4 &&
		    ie[2] == 0x00 && ie[3] == 0x50 && ie[4] == 0xf2 &&
		    ie[5] == 0x01 && 2 + il <= MW_MAX_IE_LEN) {
			bss.wpa_ie_len = (uint8_t)(2 + il);
			memcpy(bss.wpa_ie, ie, 2 + il);
		}
		ie += 2 + il;
	}

	/* Deduplicate by BSSID, keeping stronger RSSI. */
	for (i = 0; i < list->count; i++) {
		if (memcmp(list->bss[i].bssid, bss.bssid, 6) == 0) {
			if (bss.rssi > list->bss[i].rssi ||
			    (list->bss[i].ssid_len == 0 && bss.ssid_len > 0))
				list->bss[i] = bss;
			return;
		}
	}
	if (list->count < MW_MAX_SCAN_BSS)
		list->bss[list->count++] = bss;
}

static int
mw_do_scan_batch(struct mwifiex_softc *sc, struct mw_scan_list *list,
    uint8_t radio_type, const uint8_t *chans, int nchans)
{
	uint8_t req[1 + 6 + 4 + 14 * sizeof(struct mwifiex_chan_scan_param)];
	struct mwifiex_chan_scan_param *cp;
	uint8_t resp[2304];
	size_t req_len, rlen = 0;
	int i, err, count;

	if (nchans <= 0 || nchans > 14)
		return (EINVAL);

	req_len = 1 + 6 + 4 + (size_t)nchans * sizeof(*cp);
	memset(req, 0, req_len);
	req[0] = 3; /* MWIFIEX_BSS_MODE_ANY */
	le16enc(req + 7, TLV_TYPE_CHANLIST);
	le16enc(req + 9, (uint16_t)((size_t)nchans * sizeof(*cp)));
	cp = (struct mwifiex_chan_scan_param *)(req + 11);
	for (i = 0; i < nchans; i++) {
		cp[i].radio_type = radio_type;
		cp[i].chan_number = chans[i];
		cp[i].scan_mode = 0;
		cp[i].min_scan_time = 0;
		cp[i].max_scan_time = htole16(70);
	}

	err = mw_send_cmd_worker(sc, HOSTCMD_802_11_SCAN, req, req_len,
	    resp, sizeof(resp), &rlen, 5000);
	if (err != 0)
		return (err);
	if (rlen < sizeof(struct mwifiex_cmd_hdr) + 3)
		return (0);

	{
		const uint8_t *p = resp + sizeof(struct mwifiex_cmd_hdr);
		uint16_t desc_size = le16dec(p);
		const uint8_t *end;

		count = p[2];
		p += 3;
		end = p + desc_size;
		if (end > resp + rlen)
			end = resp + rlen;
		for (i = 0; i < count && p + 2 <= end; i++) {
			uint16_t elen = le16dec(p);
			p += 2;
			if (p + elen > end)
				break;
			mw_add_scan_bss(list, p, elen, radio_type);
			p += elen;
		}
	}
	return (0);
}

static int
mw_op_scan(struct mwifiex_softc *sc, struct mw_scan_list *list)
{
	static const uint8_t ch24_a[] = { 1, 2, 3, 4, 5, 6 };
	static const uint8_t ch24_b[] = { 7, 8, 9, 10, 11, 12, 13 };
	static const uint8_t ch5_a[]  = { 36, 40, 44, 48 };
	static const uint8_t ch5_b[]  = { 149, 153, 157, 161, 165 };
	int err;

	memset(list, 0, sizeof(*list));
	err = mw_do_scan_batch(sc, list, 0, ch24_a, nitems(ch24_a));
	if (err != 0)
		return (err);
	(void)mw_do_scan_batch(sc, list, 0, ch24_b, nitems(ch24_b));
	(void)mw_do_scan_batch(sc, list, 1, ch5_a, nitems(ch5_a));
	(void)mw_do_scan_batch(sc, list, 1, ch5_b, nitems(ch5_b));
	return (0);
}

static int
mw_op_assoc(struct mwifiex_softc *sc, const struct mw_assoc_req *req)
{
	static const uint8_t def_rates_24[] = {
		0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24,
		0x30, 0x48, 0x60, 0x6c
	};
	static const uint8_t def_rates_5[] = {
		0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c
	};
	uint8_t cmd[512];
	uint8_t resp[512];
	uint8_t *pos = cmd;
	size_t rlen = 0;
	const uint8_t *rates;
	size_t rates_len;
	uint16_t status_code, aid, cap;
	int err;

	memset(cmd, 0, sizeof(cmd));

	/* Fixed fields of host_cmd_ds_802_11_associate (13 bytes). */
	memcpy(pos, req->bssid, 6);
	pos += 6;
	cap = req->cap_info & CAPINFO_MASK;
	le16enc(pos, cap);
	pos += 2;
	le16enc(pos, 10); /* listen_interval */
	pos += 2;
	le16enc(pos, req->beacon_period ? req->beacon_period : 100);
	pos += 2;
	*pos++ = 0; /* dtim_period */

	/* SSID TLV (0x0000). */
	le16enc(pos, 0x0000);
	le16enc(pos + 2, req->ssid_len);
	memcpy(pos + 4, req->ssid, req->ssid_len);
	pos += 4 + req->ssid_len;

	/* DS_PARAMS TLV (0x0003). */
	le16enc(pos, 0x0003);
	le16enc(pos + 2, 1);
	pos[4] = req->channel;
	pos += 5;

	/* CF_PARAMS TLV (0x0004). */
	le16enc(pos, 0x0004);
	le16enc(pos + 2, 6);
	pos += 10;

	/* SUPP_RATES TLV (0x0001). */
	if (req->rates_len > 0) {
		rates = req->rates;
		rates_len = min((size_t)req->rates_len, (size_t)12);
	} else if (req->radio_type == 1) {
		rates = def_rates_5;
		rates_len = sizeof(def_rates_5);
	} else {
		rates = def_rates_24;
		rates_len = sizeof(def_rates_24);
	}
	le16enc(pos, 0x0001);
	le16enc(pos + 2, (uint16_t)rates_len);
	memcpy(pos + 4, rates, rates_len);
	pos += 4 + rates_len;

	/* AUTH_TYPE TLV (0x011f): 0 = Open System (used for open & WPA2). */
	le16enc(pos, TLV_TYPE_AUTH_TYPE);
	le16enc(pos + 2, 2);
	le16enc(pos + 4, 0x0000);
	pos += 6;

	/* CHANLIST TLV (0x0101). */
	le16enc(pos, TLV_TYPE_CHANLIST);
	le16enc(pos + 2, sizeof(struct mwifiex_chan_scan_param));
	{
		struct mwifiex_chan_scan_param *cp =
		    (struct mwifiex_chan_scan_param *)(pos + 4);
		cp->radio_type = req->radio_type;
		cp->chan_number = req->channel;
		cp->scan_mode = 0;
		cp->min_scan_time = 0;
		cp->max_scan_time = 0;
	}
	pos += 4 + sizeof(struct mwifiex_chan_scan_param);

	/* RSN/WPA IE TLV (type = ie[0], len = ie[1], value = ie+2). */
	if (req->rsn_ie_len >= 2 && req->rsn_ie_len <= MW_MAX_IE_LEN &&
	    (size_t)(2 + req->rsn_ie[1]) <= req->rsn_ie_len) {
		le16enc(pos, req->rsn_ie[0]);
		le16enc(pos + 2, req->rsn_ie[1]);
		memcpy(pos + 4, req->rsn_ie + 2, req->rsn_ie[1]);
		pos += 4 + req->rsn_ie[1];
	}

	err = mw_send_cmd_worker(sc, HOSTCMD_802_11_ASSOCIATE,
	    cmd, (size_t)(pos - cmd), resp, sizeof(resp), &rlen, 5000);
	if (err != 0)
		return (err);
	if (rlen < sizeof(struct mwifiex_cmd_hdr) + 6)
		return (EIO);

	status_code = le16dec(resp + sizeof(struct mwifiex_cmd_hdr) + 2);
	aid = le16dec(resp + sizeof(struct mwifiex_cmd_hdr) + 4);
	if (status_code != 0 || aid == 0) {
		printf("mwifiex0: associate rejected (status=0x%04x aid=0x%04x)\n",
		    status_code, aid);
		return (ECONNREFUSED);
	}

	sc->associated = 1;
	memcpy(sc->bssid, req->bssid, 6);
	sc->channel = req->channel;
	sc->ssid_len = min(req->ssid_len, (uint8_t)32);
	memcpy(sc->ssid, req->ssid, sc->ssid_len);
	sc->ssid[sc->ssid_len] = '\0';
	if (sc->ifp != NULL)
		if_link_state_change(sc->ifp, LINK_STATE_UP);
	printf("mwifiex0: associated to \"%s\" (%02x:%02x:%02x:%02x:%02x:%02x ch=%u aid=0x%x)\n",
	    sc->ssid, sc->bssid[0], sc->bssid[1], sc->bssid[2],
	    sc->bssid[3], sc->bssid[4], sc->bssid[5], sc->channel, aid);
	return (0);
}

static int
mw_op_set_key(struct mwifiex_softc *sc, const struct mw_key_req *req)
{
	uint8_t cmd[128];
	uint8_t resp[128];
	size_t cmd_len = 0, rlen = 0;
	uint16_t key_type, key_info;

	if (req->key_len != 16 && req->key_len != 32)
		return (EINVAL);

	memset(cmd, 0, sizeof(cmd));
	key_type = (req->cipher == MW_CIPHER_TKIP) ?
	    KEY_TYPE_ID_TKIP : KEY_TYPE_ID_AES;

	if (sc->key_api_ver == 2) {
		/* Key API V2 (TLV_TYPE_KEY_PARAM_V2 = 0x019c). */
		uint16_t param_len = (req->cipher == MW_CIPHER_TKIP) ?
		    (8 + 2 + 32) : (8 + 2 + 16);
		uint16_t tlv_len = 10 + param_len;

		le16enc(cmd + 0, HOSTCMD_ACT_GEN_SET);
		le16enc(cmd + 2, TLV_TYPE_KEY_PARAM_V2);
		le16enc(cmd + 4, tlv_len);
		memcpy(cmd + 6, req->mac, 6);
		cmd[12] = req->key_idx & 0x03;
		cmd[13] = (uint8_t)key_type;
		key_info = KEY_ENABLED | (req->is_pairwise ?
		    (KEY_UNICAST | KEY_TX_KEY | KEY_RX_KEY) :
		    (KEY_MCAST | KEY_RX_KEY));
		le16enc(cmd + 14, key_info);
		memcpy(cmd + 16, req->pn, 8);
		le16enc(cmd + 24, req->key_len);
		memcpy(cmd + 26, req->key, req->key_len);
		cmd_len = 2 + 4 + tlv_len;
	} else {
		/* Key API V1 (TLV_TYPE_KEY_MATERIAL = 0x0100). */
		le16enc(cmd + 0, HOSTCMD_ACT_GEN_SET);
		le16enc(cmd + 2, TLV_TYPE_KEY_MATERIAL);
		le16enc(cmd + 4, (uint16_t)(6 + req->key_len));
		le16enc(cmd + 6, key_type);
		key_info = KEY_ENABLED |
		    (req->is_pairwise ? KEY_UNICAST : KEY_MCAST);
		le16enc(cmd + 8, key_info);
		le16enc(cmd + 10, req->key_len);
		memcpy(cmd + 12, req->key, req->key_len);
		cmd_len = 12 + req->key_len;
	}

	return (mw_send_cmd_worker(sc, HOSTCMD_802_11_KEY_MATERIAL,
	    cmd, cmd_len, resp, sizeof(resp), &rlen, 2000));
}

static int
mw_op_deauth(struct mwifiex_softc *sc)
{
	uint8_t cmd[8];
	uint8_t resp[64];
	size_t rlen = 0;
	int err = 0;

	if (sc->associated) {
		memcpy(cmd, sc->bssid, 6);
		le16enc(cmd + 6, 3); /* WLAN_REASON_DEAUTH_LEAVING */
		err = mw_send_cmd_worker(sc, HOSTCMD_802_11_DEAUTHENTICATE,
		    cmd, sizeof(cmd), resp, sizeof(resp), &rlen, 2000);
	}
	sc->associated = 0;
	memset(sc->bssid, 0, sizeof(sc->bssid));
	sc->ssid[0] = '\0';
	sc->ssid_len = 0;
	sc->channel = 0;
	if (sc->ifp != NULL)
		if_link_state_change(sc->ifp, LINK_STATE_DOWN);
	return (err);
}

static void
mw_drain_tx(struct mwifiex_softc *sc)
{
	if_t ifp = sc->ifp;
	struct mbuf *m;

	if (ifp == NULL || (if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
		return;

	while (!if_sendq_empty(ifp)) {
		struct mwifiex_txpd *txpd;
		size_t eth_len, total_len, blocks;
		uint8_t port;
		int err;

		if (!sc->associated) {
			m = if_dequeue(ifp);
			if (m != NULL) {
				if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
				m_freem(m);
			}
			continue;
		}

		/*
		 * Refresh wr_bitmap via mw_process_sdio_int() so that reading
		 * mp_regs (which resets HOST_INT_STATUS on read) also services
		 * any pending RX packets or firmware events.
		 */
		if ((sc->mp_wr_bitmap & (1u << sc->curr_wr_port)) == 0)
			mw_process_sdio_int(sc, 0, 1);
		if ((sc->mp_wr_bitmap & (1u << sc->curr_wr_port)) == 0)
			break;

		m = if_dequeue(ifp);
		if (m == NULL)
			break;

		eth_len = m->m_pkthdr.len;
		total_len = MWIFIEX_INTF_HDR_LEN + sizeof(*txpd) + eth_len;
		blocks = (total_len + MWIFIEX_SDIO_BLOCK_SIZE - 1) /
		    MWIFIEX_SDIO_BLOCK_SIZE;
		if (eth_len < ETHER_HDR_LEN ||
		    blocks * MWIFIEX_SDIO_BLOCK_SIZE > sizeof(sc->txbuf)) {
			if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
			m_freem(m);
			continue;
		}

		BPF_MTAP(ifp, m);

		memset(sc->txbuf, 0, MWIFIEX_INTF_HDR_LEN + sizeof(*txpd));
		le16enc(sc->txbuf + 0, (uint16_t)total_len);
		le16enc(sc->txbuf + 2, MWIFIEX_TYPE_DATA);

		txpd = (struct mwifiex_txpd *)(sc->txbuf + MWIFIEX_INTF_HDR_LEN);
		txpd->bss_type = 0;
		txpd->bss_num = 0;
		txpd->tx_pkt_length = htole16((uint16_t)eth_len);
		txpd->tx_pkt_offset = htole16((uint16_t)sizeof(*txpd));
		m_copydata(m, 0, (int)eth_len,
		    (caddr_t)(sc->txbuf + MWIFIEX_INTF_HDR_LEN + sizeof(*txpd)));
		if (blocks * MWIFIEX_SDIO_BLOCK_SIZE > total_len)
			memset(sc->txbuf + total_len, 0,
			    blocks * MWIFIEX_SDIO_BLOCK_SIZE - total_len);
		m_freem(m);

		port = sc->curr_wr_port;
		sc->mp_wr_bitmap &= ~(1u << port);
		if (++sc->curr_wr_port >= sc->mp_end_port)
			sc->curr_wr_port = 1;

		err = ps4_sdio_cmd53(sc->mmc_dev, 1, 1, sc->ioport + port,
		    0, 1, sc->txbuf, MWIFIEX_SDIO_BLOCK_SIZE, blocks);
		if (err != 0) {
			if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
			printf("mwifiex0: TX CMD53 err=%d port=%u blks=%zu\n",
			    err, port, blocks);
			break;
		}
		if_inc_counter(ifp, IFCOUNTER_OPACKETS, 1);
		sc->tx_pkts++;
	}
}

static int
mw_exec_op(struct mwifiex_softc *sc, int op, void *arg)
{
	struct mw_work_op wop;

	sx_xlock(&sc->ioctl_sx);
	wop.op = op;
	wop.arg = arg;
	wop.err = 0;
	wop.done = 0;

	mtx_lock_spin(&sc->work_mtx);
	sc->pending_op = &wop;
	mtx_unlock_spin(&sc->work_mtx);
	mw_wake_worker(sc);

	while (!wop.done)
		tsleep(&wop, 0, "mwop", hz);

	sx_xunlock(&sc->ioctl_sx);
	return (wop.err);
}

static void
mwifiex_if_init(void *xsc)
{
	struct mwifiex_softc *sc = xsc;
	if_t ifp = sc->ifp;

	if_setdrvflagbits(ifp, IFF_DRV_RUNNING, IFF_DRV_OACTIVE);
}

static void
mwifiex_start(if_t ifp)
{
	struct mwifiex_softc *sc = if_getsoftc(ifp);

	if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
		return;
	mtx_lock_spin(&sc->work_mtx);
	sc->tx_pending = 1;
	mtx_unlock_spin(&sc->work_mtx);
	mw_wake_worker(sc);
}

static int
mwifiex_ioctl(if_t ifp, u_long cmd, caddr_t data)
{
	struct mwifiex_softc *sc = if_getsoftc(ifp);
	struct ifdrv *ifd;
	int err = 0;

	switch (cmd) {
	case SIOCSIFFLAGS:
		if (if_getflags(ifp) & IFF_UP) {
			if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
				mwifiex_if_init(sc);
		} else {
			if_setdrvflagbits(ifp, 0, IFF_DRV_RUNNING);
		}
		break;

	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;

	case SIOCGDRVSPEC:
	case SIOCSDRVSPEC:
		ifd = (struct ifdrv *)data;
		if (ifd->ifd_cmd != MW_CMD_STATUS) {
			err = priv_check(curthread, PRIV_NET80211_VAP_MANAGE);
			if (err != 0)
				return (err);
		}
		switch (ifd->ifd_cmd) {
		case MW_CMD_SCAN: {
			struct mw_scan_list *list;
			if (ifd->ifd_len < sizeof(*list))
				return (EINVAL);
			list = malloc(sizeof(*list), M_TEMP, M_WAITOK | M_ZERO);
			err = mw_exec_op(sc, MW_CMD_SCAN, list);
			if (err == 0)
				err = copyout(list, ifd->ifd_data, sizeof(*list));
			free(list, M_TEMP);
			break;
		}
		case MW_CMD_ASSOC: {
			struct mw_assoc_req req;
			if (ifd->ifd_len != sizeof(req))
				return (EINVAL);
			err = copyin(ifd->ifd_data, &req, sizeof(req));
			if (err == 0)
				err = mw_exec_op(sc, MW_CMD_ASSOC, &req);
			break;
		}
		case MW_CMD_SET_KEY: {
			struct mw_key_req req;
			if (ifd->ifd_len != sizeof(req))
				return (EINVAL);
			err = copyin(ifd->ifd_data, &req, sizeof(req));
			if (err == 0)
				err = mw_exec_op(sc, MW_CMD_SET_KEY, &req);
			explicit_bzero(&req, sizeof(req));
			break;
		}
		case MW_CMD_DEAUTH:
			err = mw_exec_op(sc, MW_CMD_DEAUTH, NULL);
			break;
		case MW_CMD_STATUS: {
			struct mw_status st;
			if (ifd->ifd_len < sizeof(st))
				return (EINVAL);
			memset(&st, 0, sizeof(st));
			st.associated = sc->associated;
			st.fw_release = sc->fw_release;
			st.key_api_ver = sc->key_api_ver;
			st.irqs = sc->irq_count;
			st.tx_pkts = sc->tx_pkts;
			st.rx_pkts = sc->rx_pkts;
			memcpy(st.mac, sc->mac, 6);
			memcpy(st.bssid, sc->bssid, 6);
			st.channel = sc->channel;
			st.ssid_len = sc->ssid_len;
			memcpy(st.ssid, sc->ssid, sizeof(st.ssid));
			err = copyout(&st, ifd->ifd_data, sizeof(st));
			break;
		}
		default:
			err = EINVAL;
			break;
		}
		break;

	default:
		err = ether_ioctl(ifp, cmd, data);
		break;
	}
	return (err);
}

static void
mw_parse_hw_spec_tlvs(struct mwifiex_softc *sc, const uint8_t *buf, size_t len)
{
	size_t off = 0;

	while (off + 4 <= len) {
		uint16_t type = le16dec(buf + off);
		uint16_t tlen = le16dec(buf + off + 2);
		if (off + 4 + tlen > len)
			break;
		if (type == TLV_TYPE_API_REV && tlen >= 4) {
			uint16_t api_id = le16dec(buf + off + 4);
			uint8_t major = buf[off + 6];
			if (api_id == KEY_API_VER_ID)
				sc->key_api_ver = major;
		}
		off += 4 + tlen;
	}
}

static void
mwifiex_kthread(void *arg)
{
	struct mwifiex_softc *sc = arg;
	if_t ifp;
	uint8_t val = 0, p0 = 0, p1 = 0, p2 = 0;
	uint8_t resp[256];
	size_t rlen = 0;
	int tries, err;

	/* Allow SMP AP launch and MSI remap to settle cleanly first. */
	pause("mwsmp", hz / 2);

	/* Switch SDIO bus to 4-bit width and 25 MHz clock. */
	if (ps4_sdio_cmd52_read(sc->mmc_dev, 0, SDIO_CCCR_IF, &val) == 0) {
		val = (val & ~0x03) | 0x02; /* 4-bit bus */
		(void)ps4_sdio_cmd52_write(sc->mmc_dev, 0, SDIO_CCCR_IF, val);
	}
	ps4_sdio_set_bus(sc->mmc_dev, 1, 25000000, 0);

	/* Enable Function 1 (WLAN). */
	if (ps4_sdio_cmd52_read(sc->mmc_dev, 0, SDIO_CCCR_IOEx, &val) != 0) {
		printf("mwifiex0: CCCR IOEx read failed\n");
		kproc_exit(0);
	}
	val |= (1u << 1);
	if (ps4_sdio_cmd52_write(sc->mmc_dev, 0, SDIO_CCCR_IOEx, val) != 0) {
		printf("mwifiex0: CCCR IOEx write failed\n");
		kproc_exit(0);
	}
	for (tries = 0; tries < 100; tries++) {
		if (ps4_sdio_cmd52_read(sc->mmc_dev, 0, SDIO_CCCR_IORx, &val) == 0 &&
		    (val & (1u << 1)) != 0)
			break;
		pause("mwior", max(1, hz / 100));
	}
	if ((val & (1u << 1)) == 0) {
		printf("mwifiex0: Function 1 never became ready (IORx=0x%02x)\n", val);
		kproc_exit(0);
	}

	/* Set Function 1 block size = 256 bytes (0x0100). */
	(void)ps4_sdio_cmd52_write(sc->mmc_dev, 0, SDIO_FBR1_BLKSIZE_0,
	    MWIFIEX_SDIO_BLOCK_SIZE & 0xff);
	(void)ps4_sdio_cmd52_write(sc->mmc_dev, 0, SDIO_FBR1_BLKSIZE_1,
	    (MWIFIEX_SDIO_BLOCK_SIZE >> 8) & 0xff);

	/* ACK bootloader interrupt and read SDIO Func1 IO port. */
	(void)mw_read_reg(sc, SD87XX_REG_HOST_INT_STATUS, &val);
	if (mw_read_reg(sc, SD87XX_REG_IO_PORT_0, &p0) != 0 ||
	    mw_read_reg(sc, SD87XX_REG_IO_PORT_1, &p1) != 0 ||
	    mw_read_reg(sc, SD87XX_REG_IO_PORT_2, &p2) != 0) {
		printf("mwifiex0: failed to read IO port regs\n");
		kproc_exit(0);
	}
	sc->ioport = (uint32_t)p0 | ((uint32_t)p1 << 8) | ((uint32_t)p2 << 16);

	/* Configure reset-on-read interrupt status and auto re-enable. */
	if (mw_read_reg(sc, SD87XX_REG_HOST_INT_RSR, &val) == 0)
		(void)mw_write_reg(sc, SD87XX_REG_HOST_INT_RSR,
		    val | SD87XX_SDIO_INT_MASK);
	if (mw_read_reg(sc, SD87XX_REG_CARD_MISC_CFG, &val) == 0)
		(void)mw_write_reg(sc, SD87XX_REG_CARD_MISC_CFG,
		    val | SD87XX_AUTO_RE_ENABLE_INT);

	/* Download SD8797 firmware and wait for 0xfedc ready signature. */
	if (mw_download_fw(sc) != 0)
		kproc_exit(0);

	/* Enable SDIO Card Interrupt (CCCR IENx + SDHCI + SD8797 INT_MASK). */
	sdhci_ps4_set_card_irq(sc->sdhci_dev, mw_card_irq_cb, sc);
	(void)ps4_sdio_cmd52_write(sc->mmc_dev, 0, SDIO_CCCR_IENx, 0x03);
	sdhci_ps4_enable_card_irq(sc->sdhci_dev, 1);
	(void)mw_write_reg(sc, SD87XX_REG_HOST_INT_MASK,
	    SD87XX_UP_LD_HOST_INT | SD87XX_DN_LD_HOST_INT);

	/* 1. FUNC_INIT */
	err = mw_send_cmd_worker(sc, HOSTCMD_FUNC_INIT, NULL, 0,
	    resp, sizeof(resp), &rlen, 2000);
	if (err != 0) {
		printf("mwifiex0: FUNC_INIT failed err=%d\n", err);
		kproc_exit(0);
	}

	/* 2. GET_HW_SPEC */
	{
		struct mwifiex_hw_spec req_spec;
		memset(&req_spec, 0, sizeof(req_spec));
		memset(req_spec.permanent_addr, 0xff, sizeof(req_spec.permanent_addr));
		err = mw_send_cmd_worker(sc, HOSTCMD_GET_HW_SPEC,
		    &req_spec, sizeof(req_spec), resp, sizeof(resp), &rlen, 2000);
		if (err != 0 || rlen < sizeof(struct mwifiex_cmd_hdr) +
		    offsetof(struct mwifiex_hw_spec, mgmt_buf_count)) {
			printf("mwifiex0: GET_HW_SPEC failed err=%d rlen=%zu\n",
			    err, rlen);
			kproc_exit(0);
		}
		{
			struct mwifiex_hw_spec *sp =
			    (struct mwifiex_hw_spec *)(resp + sizeof(struct mwifiex_cmd_hdr));
			sc->fw_release = le32toh(sp->fw_release_number);
			memcpy(sc->mac, sp->permanent_addr, 6);
			sc->mp_end_port = le16toh(sp->mp_end_port);
			if (sc->mp_end_port < 2 || sc->mp_end_port > 16)
				sc->mp_end_port = 16;
			sc->key_api_ver = 1;
			if (rlen > sizeof(struct mwifiex_cmd_hdr) + sizeof(*sp))
				mw_parse_hw_spec_tlvs(sc,
				    resp + sizeof(struct mwifiex_cmd_hdr) + sizeof(*sp),
				    rlen - sizeof(struct mwifiex_cmd_hdr) - sizeof(*sp));
			printf("mwifiex0: Marvell SD8797 fw=%u.%u.%u.p%u mac=%02x:%02x:%02x:%02x:%02x:%02x key_api=v%u mp_end=%u\n",
			    (sc->fw_release >> 24) & 0xff,
			    (sc->fw_release >> 16) & 0xff,
			    (sc->fw_release >> 8) & 0xff,
			    sc->fw_release & 0xff,
			    sc->mac[0], sc->mac[1], sc->mac[2],
			    sc->mac[3], sc->mac[4], sc->mac[5],
			    sc->key_api_ver, sc->mp_end_port);
		}
	}

	/* 3. MAC_CONTROL (RX_ON | TX_ON | ETHII_EN | ALL_MCAST_EN) */
	{
		uint32_t mac_act = htole32(HOSTCMD_ACT_MAC_RX_ON |
		    HOSTCMD_ACT_MAC_TX_ON | HOSTCMD_ACT_MAC_ETHII_EN |
		    HOSTCMD_ACT_MAC_ALL_MCAST_EN);
		(void)mw_send_cmd_worker(sc, HOSTCMD_MAC_CONTROL,
		    &mac_act, sizeof(mac_act), resp, sizeof(resp), &rlen, 2000);
	}

	/* Initialize data port pointers and seed wr_bitmap. */
	sc->curr_rd_port = 1;
	sc->curr_wr_port = 1;
	sc->mp_wr_bitmap = 0xfffe;
	if (ps4_sdio_cmd53(sc->mmc_dev, 0, 1, 0, 0, 0,
	    sc->mp_regs, 1, MWIFIEX_MAX_MP_REGS) == 0) {
		uint16_t wb = (uint16_t)sc->mp_regs[SD87XX_REG_WR_BITMAP_L] |
		    ((uint16_t)sc->mp_regs[SD87XX_REG_WR_BITMAP_U] << 8);
		if (wb != 0)
			sc->mp_wr_bitmap = wb;
	}

	/* Attach FreeBSD Ethernet interface mwifiex0. */
	ifp = if_alloc(IFT_ETHER);
	if (ifp == NULL) {
		printf("mwifiex0: if_alloc failed\n");
		kproc_exit(0);
	}
	if_initname(ifp, "mwifiex", 0);
	if_setsoftc(ifp, sc);
	if_setflags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST);
	if_setioctlfn(ifp, mwifiex_ioctl);
	if_setstartfn(ifp, mwifiex_start);
	if_setinitfn(ifp, mwifiex_if_init);
	if_setsendqlen(ifp, 128);
	if_setsendqready(ifp);
	sc->ifp = ifp;
	ether_ifattach(ifp, sc->mac);
	if_link_state_change(ifp, LINK_STATE_DOWN);
	printf("mwifiex0: network interface attached (use ps4wifi to connect)\n");

	/* Bring up Marvell SD8797 Bluetooth on SDIO Function 2. */
	ps4_bt_init(sc->mmc_dev, mw_bt_wake_cb, sc);

	/* Main SDIO IRQ / TX / Control worker loop. */
	for (;;) {
		struct mw_work_op *wop;
		int got_irq, got_tx;

		mtx_lock_spin(&sc->work_mtx);
		got_irq = sc->irq_pending;
		sc->irq_pending = 0;
		got_tx = sc->tx_pending;
		sc->tx_pending = 0;
		wop = sc->pending_op;
		sc->pending_op = NULL;
		mtx_unlock_spin(&sc->work_mtx);

		if (got_irq) {
			/* Clear BT Func 2 IRQ before Func 1 re-enables Card IRQ. */
			ps4_bt_service(sc->mmc_dev);
			mw_process_sdio_int(sc, 1, 0);
		}

		if (wop != NULL) {
			switch (wop->op) {
			case MW_CMD_SCAN:
				wop->err = mw_op_scan(sc, wop->arg);
				break;
			case MW_CMD_ASSOC:
				wop->err = mw_op_assoc(sc, wop->arg);
				break;
			case MW_CMD_SET_KEY:
				wop->err = mw_op_set_key(sc, wop->arg);
				break;
			case MW_CMD_DEAUTH:
				wop->err = mw_op_deauth(sc);
				break;
			default:
				wop->err = EINVAL;
				break;
			}
			wop->done = 1;
			wakeup(wop);
		}

		if (got_tx || (ifp != NULL && !if_sendq_empty(ifp)))
			mw_drain_tx(sc);

		if (got_tx || ps4_bt_has_tx())
			ps4_bt_service(sc->mmc_dev);

		/* Sleep until IRQ, TX, or ioctl (with 100ms safety poll if TX queued). */
		mtx_lock_spin(&sc->work_mtx);
		if (!sc->irq_pending && !sc->tx_pending &&
		    sc->pending_op == NULL && !ps4_bt_has_tx()) {
			int timo = (!if_sendq_empty(ifp)) ?
			    max(1, hz / 20) : hz;
			mtx_unlock_spin(&sc->work_mtx);
			tsleep(__DEVOLATILE(void *, &sc->irq_pending), 0,
			    "mwwork", timo);
		} else {
			mtx_unlock_spin(&sc->work_mtx);
		}
	}
}

void
ps4_mwifiex_attach(device_t mmc_dev, device_t sdhci_dev,
    uint16_t vendor, uint16_t product)
{
	struct mwifiex_softc *sc;
	struct proc *p;
	int err;

	if (mwifiex_global_sc != NULL)
		return;

	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->mmc_dev = mmc_dev;
	sc->sdhci_dev = sdhci_dev;
	sc->vendor = vendor;
	sc->product = product;
	mtx_init(&sc->work_mtx, "mwifiex_work", NULL, MTX_SPIN);
	sx_init(&sc->ioctl_sx, "mwifiex_ioctl");
	mwifiex_global_sc = sc;

	err = kproc_create(mwifiex_kthread, sc, &p, 0, 0, "mwifiex0");
	if (err != 0)
		printf("mwifiex0: kproc_create failed: %d\n", err);
}
