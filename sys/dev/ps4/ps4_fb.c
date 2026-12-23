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
 * PS4 Liverpool / Gladius GPU (AMD CIK DCE8) + Panasonic MN86471A HDMI
 * framebuffer driver.
 *
 * Attaches as a child of vgapci0 (PCI 1002:9920 / 9922 / 9923), inherits the
 * active HDMI display mode programmed by Orbis on the DCE8 CRTC and MN86471A
 * DP->HDMI bridge, maps a linear 32bpp XRGB8888 framebuffer in safe high GDDR5
 * VRAM through PCI BAR0 (HDP), flips the active CRTC to linear scanout,
 * exposes /dev/ps4gpu for live register diagnostics, and registers /dev/fb0 +
 * vt(4) framebuffer console via fbd_register().
 */

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/conf.h>
#include <sys/fbio.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/cpufunc.h>
#include <machine/resource.h>
#include <machine/specialreg.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_phys.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/ps4/aeolia_pcie.h>
#include <dev/ps4/ps4_gpu_ioctl.h>

/* PCI IDs for PS4 Liverpool / Starsha / Gladius GPU */
#define PCI_VENDOR_ATI			0x1002
#define PCI_DEVICE_LIVERPOOL		0x9920
#define PCI_DEVICE_GLADIUS		0x9922
#define PCI_DEVICE_STARSHA		0x9923

/* AMD CIK / Liverpool MMIO registers (BAR5 = 0xe4800000, 256 KB) */
#define PS4GPU_MMIO_SIZE		0x40000

#define VGA_RENDER_CONTROL		0x0300
#define VGA_HDP_CONTROL			0x0328
#define  VGA_MEMORY_DISABLE		(1u << 4)
#define AVIVO_D1VGA_CONTROL		0x0330
#define AVIVO_D2VGA_CONTROL		0x0338

#define VM_L2_CNTL			0x1400
#define VM_L2_CNTL2			0x1404
#define  INVALIDATE_ALL_L1_TLBS		(1u << 0)
#define  INVALIDATE_L2_CACHE		(1u << 1)
#define VM_CONTEXT0_CNTL		0x1410
#define VM_CONTEXT1_FAULT_STATUS	0x14dc
#define VM_CONTEXT1_FAULT_ADDR		0x14fc
#define VM_CONTEXT0_PT_BASE_ADDR	0x153c
#define VM_CONTEXT0_PT_START_ADDR	0x155c
#define VM_CONTEXT0_PT_END_ADDR		0x157c

#define MC_VM_FB_LOCATION		0x2024
#define MC_VM_AGP_BASE			0x2028
#define MC_VM_AGP_TOP			0x202c
#define MC_VM_AGP_BOT			0x2030
#define MC_VM_SYSTEM_APERTURE_LOW_ADDR	0x2034
#define MC_VM_SYSTEM_APERTURE_HIGH_ADDR	0x2038
#define MC_VM_MX_L1_TLB_CNTL		0x2064
#define MC_VM_FB_OFFSET			0x2068
#define MC_SHARED_BLACKOUT_CNTL		0x20ac

#define HDP_HOST_PATH_CNTL		0x2c00
#define HDP_NONSURFACE_BASE		0x2c04
#define HDP_NONSURFACE_INFO		0x2c08
#define HDP_NONSURFACE_SIZE		0x2c0c
#define HDP_MISC_CNTL			0x2f4c
#define  HDP_FLUSH_INVALIDATE_CACHE	(1u << 0)

#define CONFIG_MEMSIZE			0x5428
#define HDP_MEM_COHERENCY_FLUSH_CNTL	0x5480
#define BIF_FB_EN			0x5490

#define GB_TILE_MODE0			0x9910

/* DCE8 GRPH / Color / Scaler / CRTC registers (add crtc_offsets[i]) */
#define GRPH_ENABLE			0x6800
#define GRPH_CONTROL			0x6804
#define  GRPH_DEPTH_32BPP		(2u << 0)
#define  GRPH_FORMAT_ARGB8888		(0u << 8)
#define  GRPH_ARRAY_LINEAR_GENERAL	(0u << 20)
#define  GRPH_ARRAY_LINEAR_ALIGNED	(1u << 20)
#define  GRPH_PIPE_CONFIG_MASK		(0x1fu << 24)
#define GRPH_LUT_10BIT_BYPASS_CONTROL	0x6808
#define  LUT_10BIT_BYPASS_EN		(1u << 8)
#define GRPH_SWAP_CONTROL		0x680c
#define GRPH_PRIMARY_SURFACE_ADDR	0x6810
#define GRPH_SECONDARY_SURFACE_ADDR	0x6814
#define  GRPH_SURFACE_ADDR_MASK		0xffffff00u
#define GRPH_PITCH			0x6818
#define GRPH_PRIMARY_SURFACE_ADDR_HI	0x681c
#define GRPH_SECONDARY_SURFACE_ADDR_HI	0x6820
#define GRPH_SURFACE_OFFSET_X		0x6824
#define GRPH_SURFACE_OFFSET_Y		0x6828
#define GRPH_X_START			0x682c
#define GRPH_Y_START			0x6830
#define GRPH_X_END			0x6834
#define GRPH_Y_END			0x6838
#define INPUT_GAMMA_CONTROL		0x6840	/* mm 0x1a10: 0=LUT, 1=BYPASS */
#define GRPH_UPDATE			0x6844
#define  GRPH_SURFACE_UPDATE_PENDING	(1u << 2)
#define  GRPH_UPDATE_LOCK		(1u << 16)
#define GRPH_FLIP_CONTROL		0x6848
#define OVL_ENABLE			0x6870	/* mm 0x1a1c */
#define PRESCALE_GRPH_CONTROL		0x68b4	/* mm 0x1a2d: bit 4=BYPASS */
#define PRESCALE_OVL_CONTROL		0x68c4	/* mm 0x1a31: bit 4=BYPASS */
#define INPUT_CSC_CONTROL		0x68d4	/* mm 0x1a35: 0=BYPASS */
#define OUTPUT_CSC_CONTROL		0x68f0	/* mm 0x1a3c: 0=BYPASS */
#define DENORM_CONTROL			0x6940	/* mm 0x1a50: 0=unity 12b */
#define DEGAMMA_CONTROL			0x6960	/* mm 0x1a58: 0=BYPASS */
#define GAMUT_REMAP_CONTROL		0x6964	/* mm 0x1a59: 0=BYPASS */
#define CUR_CONTROL			0x6998
#define DC_LUT_RW_MODE			0x69e0	/* mm 0x1a78 */
#define DC_LUT_RW_INDEX			0x69e4	/* mm 0x1a79 */
#define DC_LUT_30_COLOR			0x69f0	/* mm 0x1a7c */
#define DC_LUT_WRITE_EN_MASK		0x69f8	/* mm 0x1a7e */
#define DC_LUT_CONTROL			0x6a00	/* mm 0x1a80 */
#define DC_LUT_BLACK_OFFSET_BLUE	0x6a04	/* mm 0x1a81 */
#define DC_LUT_BLACK_OFFSET_GREEN	0x6a08	/* mm 0x1a82 */
#define DC_LUT_BLACK_OFFSET_RED		0x6a0c	/* mm 0x1a83 */
#define DC_LUT_WHITE_OFFSET_BLUE	0x6a10	/* mm 0x1a84 */
#define DC_LUT_WHITE_OFFSET_GREEN	0x6a14	/* mm 0x1a85 */
#define DC_LUT_WHITE_OFFSET_RED		0x6a18	/* mm 0x1a86 */
#define REGAMMA_CONTROL			0x6a80	/* mm 0x1aa0: 0=BYPASS */
#define ALPHA_CONTROL			0x6af0	/* mm 0x1abc */
#define CIK_LB_DESKTOP_HEIGHT		0x6b0c

#define SCL_MODE			0x6d08	/* mm 0x1b42: 0=BYPASS */
#define SCL_UPDATE			0x6d44	/* mm 0x1b51 */
#define VIEWPORT_START			0x6d70
#define VIEWPORT_SIZE			0x6d74
#define BLND_CONTROL			0x6db4	/* mm 0x1b6d */

#define CRTC_H_TOTAL			0x6e00	/* mm 0x1b80 */
#define CRTC_H_BLANK_START_END		0x6e04	/* mm 0x1b81 */
#define CRTC_V_TOTAL			0x6e1c	/* mm 0x1b87 */
#define CRTC_V_BLANK_START_END		0x6e34	/* mm 0x1b8d */
#define CRTC_CONTROL			0x6e70
#define  CRTC_MASTER_EN			(1u << 0)
#define  CRTC_DISP_READ_REQ_DISABLE	(1u << 24)
#define CRTC_BLANK_CONTROL		0x6e74
#define  CRTC_BLANK_DATA_EN		(1u << 8)
#define CRTC_STATUS			0x6e8c
#define CRTC_STATUS_POSITION		0x6e90
#define CRTC_UPDATE_LOCK		0x6ed4
#define MASTER_UPDATE_LOCK		0x6ef4
#define MASTER_UPDATE_MODE		0x6ef8
#define CRTC_BLACK_COLOR		0x6f30	/* mm 0x1bcc */
#define FMT_CONTROL			0x6fb8	/* mm 0x1bee */
#define FMT_BIT_DEPTH_CONTROL		0x6fc8	/* mm 0x1bf2 */
#define FMT_CLAMP_CONTROL		0x6fe4	/* mm 0x1bf9 */

/* DIG / DP encoder blocks (offsets 0x0000, 0x0c00, 0x9800) */
#define DIG_FE_CNTL			0x7000
#define HDMI_AUDIO_PACKET_CONTROL	0x7038
#define  HDMI_AUDIO_DELAY_EN(x)		(((x) & 3u) << 4)
#define  HDMI_AUDIO_PACKETS_PER_LINE(x)	(((x) & 0x1fu) << 16)
#define AFMT_AUDIO_PACKET_CONTROL2	0x705c
#define  AFMT_AUDIO_CHANNEL_ENABLE(x)	(((x) & 0xffu) << 8)
#define AFMT_60958_0			0x7104
#define  AFMT_60958_CS_CHANNEL_L(x)	(((x) & 0xfu) << 20)
#define AFMT_60958_1			0x7108
#define  AFMT_60958_CS_CHANNEL_R(x)	(((x) & 0xfu) << 20)
#define AFMT_60958_2			0x7120
#define AFMT_AUDIO_PACKET_CONTROL	0x712c
#define  AFMT_AUDIO_SAMPLE_SEND		(1u << 0)
#define  AFMT_RESET_FIFO_WHEN_AUDIO_DIS	(1u << 11)
#define  AFMT_60958_CS_UPDATE		(1u << 26)
#define AFMT_INFOFRAME_CONTROL0		0x7134
#define  AFMT_AUDIO_INFO_UPDATE		(1u << 7)
#define AFMT_AUDIO_SRC_CONTROL		0x713c
#define DIG_BE_CNTL			0x7140
#define DP_SEC_CNTL			0x7280
#define  DP_SEC_STREAM_ENABLE		(1u << 0)
#define  DP_SEC_ASP_ENABLE		(1u << 4)
#define  DP_SEC_ATP_ENABLE		(1u << 8)
#define  DP_SEC_AIP_ENABLE		(1u << 12)
#define DP_SEC_AUD_N			0x7294
#define DP_SEC_TIMESTAMP		0x72a4
#define  DP_SEC_TIMESTAMP_MODE(x)	(((x) & 0x3u) << 0)
#define DP_PIXEL_FORMAT			0x7304	/* mm 0x1cc1 */
#define DP_VID_STREAM_CNTL		0x730c
#define  DP_VID_STREAM_ENABLE		(1u << 0)

/* DCE8 Audio DTO & Azalia Endpoint registers */
#define DENTIST_DISPCLK_CNTL		0x0490
#define DCCG_AUDIO_DTO_SOURCE		0x05ac
#define  DCCG_AUDIO_DTO_SEL		(1u << 4)
#define DCE8_DCCG_AUDIO_DTO1_PHASE	0x05b8
#define DCE8_DCCG_AUDIO_DTO1_MODULE	0x05bc
#define AZ_F0_CODEC_ENDPOINT_INDEX	0x5e00
#define AZ_F0_CODEC_ENDPOINT_DATA	0x5e04
#define  AZ_PIN_STRIDE			0x18
#define  AZ_ENDPOINT_REG_WRITE_EN	(1u << 8)
#define  AZ_PIN_CHANNEL_SPEAKER		0x25
#define   AZ_HDMI_CONNECTION		(1u << 16)
#define   AZ_DP_CONNECTION		(1u << 17)
#define  AZ_PIN_AUDIO_DESCRIPTOR0	0x28	/* LPCM SAD */
#define  AZ_PIN_RESPONSE_LIPSYNC	0x37
#define  AZ_PIN_HOT_PLUG_CONTROL	0x54
#define   AZ_AUDIO_ENABLED		(1u << 31)
#define  AZ_PIN_CONFIG_DEFAULT		0x56
#define AZ_LVP_AUDIO_EN0		0x13404
#define AZ_LVP_AUDIO_EN1		0x1340c

/* Panasonic MN86471A DP->HDMI bridge registers (over Aeolia ICC 0x10:0) */
#define MN_TSYSCTRL			0x7005
#define MN_TSRST			0x7006
#define  MN_TSRST_ENCSRST		(1u << 1)
#define  MN_TSRST_FIFOSRST		(1u << 2)
#define  MN_TSRST_HDCPSRST		(1u << 4)
#define  MN_TSRST_AUDSRST		(1u << 6)
#define MN_TMONREG			0x7008
#define  MN_TMONREG_HPD			(1u << 3)
#define  MN_TMONREG_RXSENSE_N		(1u << 4)	/* 0 = sink active */
#define MN_TDPCMODE			0x7009
#define MN_VMUTECNT			0x705f
#define  MN_VMUTECNT_LINEWIDTH_90	(1u << 4)
#define MN_VIC_REG			0x7062
#define MN_PKTENA			0x7202
#define MN_INFENA			0x7203
#define MN_AKESTA			0x7a84
#define  MN_AKESTA_BUSY			(1u << 0)
#define MN_AKESRST			0x7a88
#define MN_HDCPEN			0x7a8b
#define  MN_HDCPEN_ENC_DIS		0x05

#define MN_CMD_READ_MAJOR		1
#define MN_CMD_READ_MINOR		1
#define MN_CMD_WRITE_MAJOR		2
#define MN_CMD_WRITE_MINOR		2
#define MN_CMD_MASK_MAJOR		2
#define MN_CMD_MASK_MINOR		3
#define MN_CMD_WAIT_SET_MAJOR		3
#define MN_CMD_WAIT_SET_MINOR		2
#define MN_CMD_WAIT_CLR_MAJOR		3
#define MN_CMD_WAIT_CLR_MINOR		3
#define MN_CMD_DELAY_MAJOR		3
#define MN_CMD_DELAY_MINOR		1

#define MN_UPDCTRL			0x7011
#define  MN_UPDCTRL_ALLUPD		(1u << 7)
#define  MN_UPDCTRL_AVIIUPD		(1u << 6)
#define  MN_UPDCTRL_AUDIUPD		(1u << 5)
#define  MN_UPDCTRL_CLKUPD		(1u << 4)
#define  MN_UPDCTRL_VIFUPD		(1u << 2)
#define  MN_UPDCTRL_AUDUPD		(1u << 1)
#define  MN_UPDCTRL_CSCUPD		(1u << 0)
#define MN_VINCNT			0x7040
#define  MN_VINCNT_VIF_FILEN		(1u << 6)
#define MN_CSCMOD			0x70c0
#define MN_C420SET			0x70c2
#define MN_OUTWSET			0x70c3
#define MN_TSYSCTRL_HDMI		(1u << 7)
#define MN_INFENA_AVIEN			(1u << 6)
#define MN_INFENA_AUDIEN		(1u << 4)
#define MN_VMUTECNT_MUTE_NORMAL		2u

/*
 * Safe physical GDDR5 address for GPU VRAM (4 GiB, above the 2 GiB low RAM
 * window and 2 GiB PCIe MMIO hole).  Actual size is passed by the loader via
 * ps4.vram_base / ps4.vram_size / ps4.vram_gb in kenv (default: 6128 MiB).
 */
#define PS4_VRAM_SAFE_PHYS		0x100000000ULL
#define PS4_VRAM_FALLBACK_MC		0x0f00000000ULL
#define PS4_VRAM_MAX_SIZE		0x017f000000ULL	/* 6128 MiB */
#define PS4_VRAM_MIN_SIZE		0x40000000ULL	/* 1 GiB */

static uint64_t ps4_vram_phys_base = PS4_VRAM_SAFE_PHYS;
static uint64_t ps4_vram_size = PS4_VRAM_MAX_SIZE;
static uint64_t ps4_vram_mc_base = PS4_VRAM_FALLBACK_MC;
static u_int ps4_vram_mb = (u_int)(PS4_VRAM_MAX_SIZE >> 20);

/* Leave the GPU PCI function free for a DRM driver when explicitly requested. */
static int ps4fb_disabled;
TUNABLE_INT("hw.ps4fb.disabled", &ps4fb_disabled);

SYSCTL_NODE(_hw, OID_AUTO, ps4, CTLFLAG_RD, 0, "Sony PS4 hardware");
SYSCTL_INT(_hw_ps4, OID_AUTO, fb_disabled, CTLFLAG_RWTUN,
    &ps4fb_disabled, 0, "Disable early PS4 framebuffer");
SYSCTL_UQUAD(_hw_ps4, OID_AUTO, vram_base, CTLFLAG_RD,
    &ps4_vram_phys_base, 0, "Reserved GPU VRAM physical base address");
SYSCTL_UQUAD(_hw_ps4, OID_AUTO, vram_size, CTLFLAG_RD,
    &ps4_vram_size, 0, "Reserved GPU VRAM size in bytes");
SYSCTL_UINT(_hw_ps4, OID_AUTO, vram_mb, CTLFLAG_RD,
    &ps4_vram_mb, 0, "Reserved GPU VRAM size in MiB");
SYSCTL_UQUAD(_hw_ps4, OID_AUTO, vram_mc_base, CTLFLAG_RD,
    &ps4_vram_mc_base, 0, "GPU MC aperture base address for VRAM");

static const uint32_t ps4_crtc_offsets[6] = {
	0x0000,				/* CRTC0 */
	0x0c00,				/* CRTC1 (0x79f0 - 0x6df0) */
	0x9800,				/* CRTC2 (0x105f0 - 0x6df0) */
	0xa400,				/* CRTC3 (0x111f0 - 0x6df0) */
	0xb000,				/* CRTC4 (0x11df0 - 0x6df0) */
	0xbc00				/* CRTC5 (0x129f0 - 0x6df0) */
};

struct mn_i2c_hdr {
	uint8_t major;
	uint8_t length;
	uint8_t minor;
	uint8_t count;
} __packed;

struct mn_i2c_req {
	uint8_t code;
	uint16_t length;
	uint8_t count;
	uint8_t cmdbuf[512];
} __packed;

struct mn_i2c_reply {
	uint8_t res1, res2;
	uint8_t unk1, unk2;
	uint8_t count;
	uint8_t databuf[256];
} __packed;

struct mn_cq {
	struct mn_i2c_req	req;
	struct mn_i2c_reply	rep;
	uint8_t			*p;
	struct mn_i2c_hdr	*cmd;
};

struct ps4fb_softc {
	device_t		dev;
	struct resource		*mmio_res;
	int			mmio_rid;
	bus_space_tag_t		mmio_tag;
	bus_space_handle_t	mmio_hdl;

	vm_paddr_t		bar0_phys;
	vm_size_t		bar0_size;
	void			*fb_kva;
	vm_size_t		fb_map_size;

	uint64_t		fb_mc_addr;
	int			active_crtc;
	uint8_t			hdmi_vic;
	uint32_t		width;
	uint32_t		height;
	uint32_t		pitch_pixels;
	uint32_t		stride;
	uint32_t		fb_size;

	struct fb_info		fb_info;
	struct callout		flush_callout;
	struct cdev		*gpu_cdev;
	struct sx		mn_sx;
	struct mtx		hpd_lock;
	bool			hpd_running;
	bool			fb_registered;
	volatile u_int		detaching;
	uint8_t			init_tmon;
};

static inline uint32_t
ps4fb_rreg(struct ps4fb_softc *sc, uint32_t reg)
{

	return (bus_space_read_4(sc->mmio_tag, sc->mmio_hdl, reg));
}

static inline void
ps4fb_wreg(struct ps4fb_softc *sc, uint32_t reg, uint32_t val)
{

	bus_space_write_4(sc->mmio_tag, sc->mmio_hdl, reg, val);
}

static inline void
ps4fb_hdp_flush(struct ps4fb_softc *sc)
{

	wmb();
	ps4fb_wreg(sc, HDP_MEM_COHERENCY_FLUSH_CNTL, 0);
	(void)ps4fb_rreg(sc, HDP_MEM_COHERENCY_FLUSH_CNTL);
}

/*
 * Single-register read/write helpers for Panasonic MN86471A DP->HDMI bridge
 * via Aeolia ICC command 0x10:0.
 */
static int
mn86471a_read_reg(uint16_t reg, uint8_t *val)
{
	struct mn_i2c_req req;
	struct mn_i2c_reply rep;
	struct mn_i2c_hdr *hdr;
	uint8_t *p;
	int ret;

	memset(&req, 0, sizeof(req));
	memset(&rep, 0, sizeof(rep));

	req.code = 4;
	req.count = 1;
	p = req.cmdbuf;
	hdr = (struct mn_i2c_hdr *)p;
	hdr->major = MN_CMD_READ_MAJOR;
	hdr->minor = MN_CMD_READ_MINOR;
	hdr->count = 1;
	p += sizeof(*hdr);
	*p++ = 1;			/* byte count */
	*p++ = (uint8_t)(reg >> 8);
	*p++ = (uint8_t)(reg & 0xff);
	*p++ = 0;
	hdr->length = (uint8_t)(p - (uint8_t *)hdr);
	req.length = (uint16_t)(p - (uint8_t *)&req);

	ret = apcie_icc_cmd(0x10, 0, &req, req.length, &rep, sizeof(rep));
	if (ret < 9 || rep.res1 != 0 || rep.res2 != 0)
		return (-EIO);

	*val = rep.databuf[3];
	return (0);
}

static int
mn86471a_write_reg(uint16_t reg, uint8_t val)
{
	struct mn_i2c_req req;
	struct mn_i2c_reply rep;
	struct mn_i2c_hdr *hdr;
	uint8_t *p;
	int ret;

	memset(&req, 0, sizeof(req));
	memset(&rep, 0, sizeof(rep));

	req.code = 4;
	req.count = 1;
	p = req.cmdbuf;
	hdr = (struct mn_i2c_hdr *)p;
	hdr->major = MN_CMD_WRITE_MAJOR;
	hdr->minor = MN_CMD_WRITE_MINOR;
	hdr->count = 1;
	p += sizeof(*hdr);
	*p++ = 1;
	*p++ = (uint8_t)(reg >> 8);
	*p++ = (uint8_t)(reg & 0xff);
	*p++ = val;
	hdr->length = (uint8_t)(p - (uint8_t *)hdr);
	req.length = (uint16_t)(p - (uint8_t *)&req);

	ret = apcie_icc_cmd(0x10, 0, &req, req.length, &rep, sizeof(rep));
	if (ret < 5 || rep.res1 != 0 || rep.res2 != 0)
		return (-EIO);

	return (0);
}

/* /dev/ps4gpu ioctl interface for live GPU MMIO & MN86471A register access */
static d_ioctl_t ps4gpu_ioctl;

static struct cdevsw ps4gpu_cdevsw = {
	.d_version =	D_VERSION,
	.d_ioctl =	ps4gpu_ioctl,
	.d_name =	"ps4gpu",
};

static int
ps4gpu_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct ps4fb_softc *sc = dev->si_drv1;
	struct ps4gpu_reg *gr;
	struct ps4gpu_mn_reg *mr;
	int ret;

	switch (cmd) {
	case PS4GPU_RREG:
		gr = (struct ps4gpu_reg *)data;
		if ((gr->offset & 3u) != 0 || gr->offset >= PS4GPU_MMIO_SIZE)
			return (EINVAL);
		gr->value = ps4fb_rreg(sc, gr->offset);
		return (0);

	case PS4GPU_WREG:
		gr = (struct ps4gpu_reg *)data;
		if ((gr->offset & 3u) != 0 || gr->offset >= PS4GPU_MMIO_SIZE)
			return (EINVAL);
		ps4fb_wreg(sc, gr->offset, gr->value);
		return (0);

	case PS4GPU_MN_READ:
		mr = (struct ps4gpu_mn_reg *)data;
		sx_xlock(&sc->mn_sx);
		ret = mn86471a_read_reg(mr->reg, &mr->value);
		sx_xunlock(&sc->mn_sx);
		return (ret < 0 ? -ret : 0);

	case PS4GPU_MN_WRITE:
		mr = (struct ps4gpu_mn_reg *)data;
		sx_xlock(&sc->mn_sx);
		ret = mn86471a_write_reg(mr->reg, mr->value);
		sx_xunlock(&sc->mn_sx);
		return (ret < 0 ? -ret : 0);

	default:
		return (ENOTTY);
	}
}

static void
mn_cq_init(struct mn_cq *q, uint8_t code)
{

	memset(q, 0, sizeof(*q));
	q->req.code = code;
	q->p = q->req.cmdbuf;
	q->cmd = NULL;
}

static void
mn_cq_cmd(struct mn_cq *q, uint8_t major, uint8_t minor)
{

	if (q->cmd == NULL || q->cmd->major != major || q->cmd->minor != minor) {
		if (q->cmd != NULL)
			q->cmd->length = (uint8_t)(q->p - (uint8_t *)q->cmd);
		q->cmd = (struct mn_i2c_hdr *)q->p;
		q->cmd->major = major;
		q->cmd->minor = minor;
		q->cmd->length = 0;
		q->cmd->count = 1;
		q->req.count++;
		q->p += sizeof(*q->cmd);
	} else {
		q->cmd->count++;
	}
}

static void
mn_cq_writereg(struct mn_cq *q, uint16_t addr, uint8_t data)
{

	mn_cq_cmd(q, MN_CMD_WRITE_MAJOR, MN_CMD_WRITE_MINOR);
	*q->p++ = 1;
	*q->p++ = (uint8_t)(addr >> 8);
	*q->p++ = (uint8_t)(addr & 0xff);
	*q->p++ = data;
}

static void
mn_cq_mask(struct mn_cq *q, uint16_t addr, uint8_t val, uint8_t mask)
{

	mn_cq_cmd(q, MN_CMD_MASK_MAJOR, MN_CMD_MASK_MINOR);
	*q->p++ = 1;
	*q->p++ = (uint8_t)(addr >> 8);
	*q->p++ = (uint8_t)(addr & 0xff);
	*q->p++ = val;
	*q->p++ = mask;
}

static void
mn_cq_wait_set(struct mn_cq *q, uint16_t addr, uint8_t mask)
{

	mn_cq_cmd(q, MN_CMD_WAIT_SET_MAJOR, MN_CMD_WAIT_SET_MINOR);
	*q->p++ = 0;
	*q->p++ = (uint8_t)(addr >> 8);
	*q->p++ = (uint8_t)(addr & 0xff);
	*q->p++ = mask;
}

static void
mn_cq_wait_clear(struct mn_cq *q, uint16_t addr, uint8_t mask)
{

	mn_cq_cmd(q, MN_CMD_WAIT_CLR_MAJOR, MN_CMD_WAIT_CLR_MINOR);
	*q->p++ = 0;
	*q->p++ = (uint8_t)(addr >> 8);
	*q->p++ = (uint8_t)(addr & 0xff);
	*q->p++ = mask;
}

static void
mn_cq_delay(struct mn_cq *q, uint16_t time)
{

	mn_cq_cmd(q, MN_CMD_DELAY_MAJOR, MN_CMD_DELAY_MINOR);
	*q->p++ = 0;
	*q->p++ = (uint8_t)(time & 0xff);
	*q->p++ = (uint8_t)(time >> 8);
	*q->p++ = 0;
}

static void
mn_cq_audio_ctrl(struct mn_cq *q, uint16_t addr, uint8_t value)
{

	mn_cq_cmd(q, 2, 1);
	*q->p++ = 1;
	*q->p++ = (uint8_t)(addr >> 8);
	*q->p++ = (uint8_t)(addr & 0xff);
	*q->p++ = value;
}

static int
mn_cq_exec(struct mn_cq *q)
{
	int res;

	if (q->cmd == NULL)
		return (0);
	q->cmd->length = (uint8_t)(q->p - (uint8_t *)q->cmd);
	q->req.length = (uint16_t)(q->p - (uint8_t *)&q->req);

	res = apcie_icc_cmd(0x10, 0, &q->req, q->req.length,
	    &q->rep, sizeof(q->rep));
	if (res < 5 || q->rep.res1 != 0 || q->rep.res2 != 0)
		return (-EIO);
	return (res);
}

/*
 * Mute and power down HDMI TMDS output cleanly while disconnected / in standby.
 */
static void
mn86471a_disable_hdmi(struct ps4fb_softc *sc)
{
	struct mn_cq *q;

	q = malloc(sizeof(*q), M_TEMP, M_WAITOK | M_ZERO);
	mn_cq_init(q, 4);
	mn_cq_writereg(q, MN_VMUTECNT,
	    MN_VMUTECNT_LINEWIDTH_90 | MN_VMUTECNT_MUTE_NORMAL);
	mn_cq_writereg(q, MN_INFENA, 0x00);
	mn_cq_writereg(q, 0x7020, 0x20);
	mn_cq_writereg(q, 0x700b, 0x00);
	(void)mn_cq_exec(q);
	free(q, M_TEMP);
}

/*
 * Reset MN86471A encoder / HDCP / TMDS state prior to re-enabling HDMI output
 * (matches ps4-linux mn86471a_pre_enable + TMDS PHY cycle).
 */
static void
mn86471a_pre_enable(struct ps4fb_softc *sc)
{
	struct mn_cq *q;

	q = malloc(sizeof(*q), M_TEMP, M_WAITOK | M_ZERO);
	mn_cq_init(q, 4);
	mn_cq_writereg(q, MN_VMUTECNT,
	    MN_VMUTECNT_LINEWIDTH_90 | MN_VMUTECNT_MUTE_NORMAL);
	mn_cq_writereg(q, MN_INFENA, 0x00);
	mn_cq_writereg(q, 0x7020, 0x20);
	mn_cq_writereg(q, 0x700b, 0x00);
	mn_cq_writereg(q, MN_TSRST, MN_TSRST_ENCSRST);
	mn_cq_writereg(q, MN_AKESRST, 0xff);
	mn_cq_wait_clear(q, MN_AKESTA, MN_AKESTA_BUSY);
	(void)mn_cq_exec(q);
	free(q, M_TEMP);
}

/*
 * Enable HDMI TMDS output on the Panasonic MN86471A DP->HDMI bridge.
 * Follows the verified PS4 Linux ps4_bridge.c mn86471a_enable() sequence.
 */
static int
mn86471a_enable_hdmi(struct ps4fb_softc *sc, uint8_t vic)
{
	struct mn_cq *q;
	uint8_t dp[3];
	int ret;

	if (vic == 0) {
		if (sc->width == 1920 && sc->height == 1080)
			vic = 16;
		else if (sc->width == 1280 && sc->height == 720)
			vic = 4;
		else
			vic = 1;
	}

	if (mn86471a_read_reg(0x76e1, &dp[0]) != 0 ||
	    mn86471a_read_reg(0x76e2, &dp[1]) != 0 ||
	    mn86471a_read_reg(0x76e3, &dp[2]) != 0) {
		device_printf(sc->dev, "MN86471A: failed to read DP status 0x76e1..3\n");
		return (-EIO);
	}

	q = malloc(sizeof(*q), M_TEMP, M_WAITOK | M_ZERO);
	mn_cq_init(q, 4);

	/* Wait for DP 4-lane lock and video lock. */
	mn_cq_wait_set(q, 0x761e, 0x77);
	mn_cq_wait_set(q, 0x761f, 0x77);
	mn_cq_wait_set(q, 0x7669, 0x01);

	mn_cq_writereg(q, 0x76d9, (dp[0] & 0x1f) | (dp[0] << 5));
	mn_cq_writereg(q, 0x76da,
	    (dp[1] & 0x7c) | ((dp[0] >> 3) & 3) | ((dp[1] << 5) & 0x80));
	mn_cq_writereg(q, 0x76db, 0x80 | ((dp[1] >> 3) & 0xf));
	mn_cq_writereg(q, 0x76e4, 0x01);

	mn_cq_writereg(q, MN_TSYSCTRL, MN_TSYSCTRL_HDMI);
	mn_cq_writereg(q, MN_VINCNT, MN_VINCNT_VIF_FILEN);
	mn_cq_writereg(q, 0x7071, 0x00);
	mn_cq_writereg(q, MN_VIC_REG, vic);
	mn_cq_writereg(q, 0x765a, 0x00);
	mn_cq_writereg(q, MN_VIC_REG, vic | 0x80);
	mn_cq_writereg(q, 0x7215, 0x28);	/* 16:9 aspect */
	mn_cq_writereg(q, 0x7217, vic);
	mn_cq_writereg(q, 0x7218, 0x00);
	mn_cq_writereg(q, MN_CSCMOD, 0xdc);
	mn_cq_writereg(q, MN_C420SET, 0xaa);
	mn_cq_writereg(q, MN_TDPCMODE, 0x4a);
	mn_cq_writereg(q, MN_OUTWSET, 0x00);
	mn_cq_writereg(q, 0x70c4, 0x08);
	mn_cq_writereg(q, 0x70c5, 0x08);
	mn_cq_writereg(q, 0x7096, 0xff);
	mn_cq_writereg(q, 0x7027, 0x00);
	mn_cq_writereg(q, 0x7020, 0x20);
	mn_cq_writereg(q, 0x700b, 0x01);	/* Enable HDMI TMDS PHY */
	mn_cq_writereg(q, MN_PKTENA, 0x20);
	mn_cq_writereg(q, 0x7096, 0xff);
	mn_cq_writereg(q, MN_INFENA, MN_INFENA_AVIEN);
	mn_cq_writereg(q, MN_UPDCTRL,
	    MN_UPDCTRL_ALLUPD | MN_UPDCTRL_AVIIUPD |
	    MN_UPDCTRL_CLKUPD | MN_UPDCTRL_VIFUPD | MN_UPDCTRL_CSCUPD);
	mn_cq_wait_set(q, 0x7096, 0x80);

	/* Set AVI InfoFrame Byte 3 to Full-Range RGB (Q1:Q0 = 10, 0x08). */
	mn_cq_writereg(q, 0x7216, 0x08);
	mn_cq_writereg(q, 0x7218, 0x00);

	mn_cq_writereg(q, 0x7096, 0xff);
	mn_cq_writereg(q, MN_VMUTECNT,
	    MN_VMUTECNT_LINEWIDTH_90 | MN_VMUTECNT_MUTE_NORMAL);
	mn_cq_writereg(q, 0x7016, 0x04);
	mn_cq_writereg(q, 0x7a88, 0xff);
	mn_cq_writereg(q, 0x7a83, 0x88);
	mn_cq_writereg(q, 0x7204, 0x40);
	mn_cq_wait_set(q, 0x7096, 0x80);

	mn_cq_writereg(q, MN_TSRST, 0x02);
	mn_cq_writereg(q, 0x7020, 0x21);
	mn_cq_writereg(q, 0x7020, 0x21);
	mn_cq_writereg(q, MN_VMUTECNT, MN_VMUTECNT_LINEWIDTH_90);

	ret = mn_cq_exec(q);
	free(q, M_TEMP);

	if (ret < 0) {
		device_printf(sc->dev, "MN86471A: enable HDMI failed (%d)\n", ret);
		return (ret);
	}
	device_printf(sc->dev,
	    "MN86471A: HDMI TMDS output enabled (vic=%u dp=%02x/%02x/%02x)\n",
	    vic, dp[0], dp[1], dp[2]);
	return (0);
}

/*
 * Enable Panasonic MN86471A DP->HDMI audio routing (48 kHz 2ch LPCM) and
 * unmute HDMI audio sample packets (decoded from Orbis FW 12.00
 * setAudioConfigForFlava / setAudioASPForFlava / sceHdmiSetAudioMute).
 */
static int
mn86471a_enable_audio(struct ps4fb_softc *sc)
{
	struct mn_cq *q;
	int ret;

	q = malloc(sizeof(*q), M_TEMP, M_WAITOK | M_ZERO);
	mn_cq_init(q, 4);

	/* Route DisplayPort audio stream as 48 kHz 2-channel LPCM. */
	mn_cq_writereg(q, 0x70b3, 0x00);
	mn_cq_writereg(q, 0x70b7, 0x0b);
	mn_cq_writereg(q, 0x70b8, 0x24);
	mn_cq_mask(q, 0x70b9, 0x60, 0x60);	/* 2ch stereo */
	mn_cq_mask(q, 0x70b6, 0x02, 0x0f);	/* 48 kHz IEC60958 rate */
	mn_cq_mask(q, 0x70ba, 0x40, 0x70);	/* 48 kHz clock ratio */
	mn_cq_mask(q, 0x70b2, 0x20, 0xe0);	/* 2ch audio layout */
	mn_cq_mask(q, 0x7257, 0x00, 0xff);	/* Audio InfoFrame CA=0 (FL/FR) */
	mn_cq_mask(q, 0x70b0, 0x01, 0x21);	/* LPCM mode */
	mn_cq_mask(q, 0x70ba, 0x00, 0x88);
	mn_cq_mask(q, 0x70b9, 0x01, 0x01);	/* LPCM enable bit */
	mn_cq_audio_ctrl(q, 0x7ed8, 0x01);
	mn_cq_mask(q, 0x70b4, 0x00, 0x3e);
	mn_cq_writereg(q, 0x70b5, 0x79);
	mn_cq_writereg(q, 0x70ab, 0x00);
	mn_cq_mask(q, 0x70b6, 0x02, 0x3f);
	mn_cq_mask(q, 0x70b7, 0x0b, 0x0f);
	mn_cq_writereg(q, 0x70ac, 0x00);
	mn_cq_writereg(q, 0x70bd, 0x00);

	/* Commit audio configuration + Audio InfoFrame update. */
	mn_cq_writereg(q, 0x7204, 0x10);
	mn_cq_writereg(q, MN_UPDCTRL,
	    MN_UPDCTRL_ALLUPD | MN_UPDCTRL_AUDIUPD | MN_UPDCTRL_AUDUPD);
	mn_cq_wait_set(q, 0x7096, 0x80);
	mn_cq_writereg(q, 0x7096, 0xff);

	mn_cq_mask(q, MN_INFENA, MN_INFENA_AUDIEN, MN_INFENA_AUDIEN);
	mn_cq_delay(q, 0x1e);
	mn_cq_writereg(q, 0x70b1, 0xc0);
	mn_cq_mask(q, MN_TSRST, MN_TSRST_FIFOSRST, MN_TSRST_FIFOSRST);
	mn_cq_mask(q, 0x70b1, 0x40, 0x40);

	ret = mn_cq_exec(q);
	free(q, M_TEMP);

	if (ret < 0) {
		device_printf(sc->dev, "MN86471A: enable audio failed (%d)\n", ret);
		return (ret);
	}
	device_printf(sc->dev,
	    "MN86471A: HDMI audio enabled (48kHz 2ch LPCM, ASP unmuted)\n");
	return (0);
}

static inline void
ps4fb_az_wreg(struct ps4fb_softc *sc, int pin, uint32_t reg, uint32_t val)
{
	uint32_t off = (uint32_t)pin * AZ_PIN_STRIDE;

	ps4fb_wreg(sc, AZ_F0_CODEC_ENDPOINT_INDEX + off,
	    AZ_ENDPOINT_REG_WRITE_EN | (reg & 0xffu));
	ps4fb_wreg(sc, AZ_F0_CODEC_ENDPOINT_DATA + off, val);
}

static uint32_t
ps4fb_decode_dfs_div(uint32_t div)
{

	if (div >= 8 && div < 64)
		return ((div - 8) * 25 + 200);
	if (div >= 64 && div < 96)
		return ((div - 64) * 50 + 1600);
	if (div >= 96 && div < 128)
		return ((div - 96) * 100 + 3200);
	return (0);
}

/*
 * Configure AMD Liverpool DCE8 Azalia endpoints (ELD/SAD/pins), DisplayPort
 * audio DTO1 clock, AFMT channel routing, and DP Secondary Stream Engine.
 */
static void
ps4fb_init_dce8_audio(struct ps4fb_softc *sc)
{
	uint32_t off = ps4_crtc_offsets[sc->active_crtc];
	uint32_t dentist, raw_div, dfs_div, dto_mod, pkt_ctl;

	/*
	 * 1. Azalia endpoint pin defaults & ELD/SAD capabilities:
	 *    Pin 0 = HDMI via DisplayPort (connected, 2..8ch LPCM 32..192 kHz)
	 *    Pin 1 = unused (Not Connected so snd_hda skips it)
	 *    Pin 2 = rear Optical S/PDIF (always enabled)
	 */
	ps4fb_wreg(sc, AZ_LVP_AUDIO_EN0, 1);
	ps4fb_wreg(sc, AZ_LVP_AUDIO_EN1, 1);

	ps4fb_az_wreg(sc, 0, AZ_PIN_CONFIG_DEFAULT, 0x185600f0u);
	ps4fb_az_wreg(sc, 0, AZ_PIN_CHANNEL_SPEAKER,
	    AZ_DP_CONNECTION | AZ_HDMI_CONNECTION | 0x05u);
	ps4fb_az_wreg(sc, 0, AZ_PIN_AUDIO_DESCRIPTOR0, 0x7f077f07u);
	ps4fb_az_wreg(sc, 0, AZ_PIN_RESPONSE_LIPSYNC, 0);
	ps4fb_az_wreg(sc, 0, AZ_PIN_HOT_PLUG_CONTROL, AZ_AUDIO_ENABLED);

	ps4fb_az_wreg(sc, 1, AZ_PIN_CONFIG_DEFAULT, 0x500000f0u);
	ps4fb_az_wreg(sc, 1, AZ_PIN_HOT_PLUG_CONTROL, 0);

	ps4fb_az_wreg(sc, 2, AZ_PIN_CONFIG_DEFAULT, 0x014510f0u);
	ps4fb_az_wreg(sc, 2, AZ_PIN_HOT_PLUG_CONTROL, AZ_AUDIO_ENABLED);

	/*
	 * 2. DCE8 DisplayPort audio DTO1 clock (24 MHz derived from dprefclk,
	 *    matching radeon dce6_dp_audio_set_dto for 3.6 GHz GPU PLL VCO).
	 */
	dentist = ps4fb_rreg(sc, DENTIST_DISPCLK_CNTL);
	raw_div = (dentist >> 24) & 0x7fu;
	dfs_div = ps4fb_decode_dfs_div(raw_div);
	/*
	 * Liverpool's effective audio DTO source differs from the generic
	 * 3.6 GHz DCE8 fallback.  At divider 550, 580410 gives DP audio
	 * M/N = 4972/32768 on a 162 MHz link (48 kHz PCM); the generic
	 * value 654545 gave M = 4408 and audible crackle.
	 */
	dto_mod = (dfs_div != 0) ?
	    (uint32_t)(319225500ULL / dfs_div) : 580410u;

	ps4fb_wreg(sc, DCCG_AUDIO_DTO_SOURCE,
	    DCCG_AUDIO_DTO_SEL | ((uint32_t)sc->active_crtc & 0x7u));
	ps4fb_wreg(sc, DCE8_DCCG_AUDIO_DTO1_PHASE, 24000u);
	ps4fb_wreg(sc, DCE8_DCCG_AUDIO_DTO1_MODULE, dto_mod);

	/*
	 * 3. DCE8 AFMT packet routing and DisplayPort Secondary Stream Engine
	 *    (Audio Sample Packets, Audio Timestamp Packets, Audio InfoFrames).
	 */
	ps4fb_wreg(sc, AFMT_AUDIO_SRC_CONTROL + off, 0);	/* Pin 0 */
	ps4fb_wreg(sc, AFMT_INFOFRAME_CONTROL0 + off, AFMT_AUDIO_INFO_UPDATE);
	ps4fb_wreg(sc, AFMT_60958_0 + off, AFMT_60958_CS_CHANNEL_L(1));
	ps4fb_wreg(sc, AFMT_60958_1 + off, AFMT_60958_CS_CHANNEL_R(2));
	ps4fb_wreg(sc, AFMT_60958_2 + off,
	    (3u << 0) | (4u << 4) | (5u << 8) |
	    (6u << 12) | (7u << 16) | (8u << 20));
	ps4fb_wreg(sc, AFMT_AUDIO_PACKET_CONTROL2 + off,
	    AFMT_AUDIO_CHANNEL_ENABLE(0xff));
	ps4fb_wreg(sc, HDMI_AUDIO_PACKET_CONTROL + off,
	    HDMI_AUDIO_DELAY_EN(1) | HDMI_AUDIO_PACKETS_PER_LINE(3));

	pkt_ctl = ps4fb_rreg(sc, AFMT_AUDIO_PACKET_CONTROL + off);
	pkt_ctl |= AFMT_RESET_FIFO_WHEN_AUDIO_DIS | AFMT_60958_CS_UPDATE |
	    AFMT_AUDIO_SAMPLE_SEND;
	ps4fb_wreg(sc, AFMT_AUDIO_PACKET_CONTROL + off, pkt_ctl);

	ps4fb_wreg(sc, DP_SEC_TIMESTAMP + off, DP_SEC_TIMESTAMP_MODE(1));
	ps4fb_wreg(sc, DP_SEC_CNTL + off,
	    DP_SEC_STREAM_ENABLE | DP_SEC_ASP_ENABLE |
	    DP_SEC_ATP_ENABLE | DP_SEC_AIP_ENABLE);

	device_printf(sc->dev,
	    "DCE8 audio configured: CRTC%d DTO1=24000/%u (dentist=0x%08x div=%u) DP_SEC=0x%08x\n",
	    sc->active_crtc, dto_mod, dentist, dfs_div,
	    ps4fb_rreg(sc, DP_SEC_CNTL + off));
}

/*
 * Monitor HDMI Hot-Plug Detect (TMONREG bit 3) and TMDS output state so
 * turning the monitor off and back on (or unplugging/replugging HDMI) cleanly
 * restores video output.
 */
static void
ps4fb_hpd_thread(void *arg)
{
	struct ps4fb_softc *sc = arg;
	uint8_t tmon, r700b, r7020, vmute, infena;
	int last_hpd, need_reinit, hpd, drifted;

	last_hpd = (sc->init_tmon & MN_TMONREG_HPD) ? 1 : 0;
	need_reinit = !last_hpd;

	while (atomic_load_acq_int(&sc->detaching) == 0) {
		pause("ps4hpd", hz / 4);
		if (atomic_load_acq_int(&sc->detaching) != 0)
			break;

		sx_xlock(&sc->mn_sx);
		if (mn86471a_read_reg(MN_TMONREG, &tmon) != 0) {
			sx_xunlock(&sc->mn_sx);
			continue;
		}
		hpd = (tmon & MN_TMONREG_HPD) ? 1 : 0;

		if (!hpd) {
			if (last_hpd) {
				device_printf(sc->dev,
				    "MN86471A: HDMI disconnected (tmon=0x%02x)\n",
				    tmon);
				mn86471a_disable_hdmi(sc);
			}
			need_reinit = 1;
			last_hpd = 0;
			sx_xunlock(&sc->mn_sx);
			continue;
		}

		if (!last_hpd) {
			device_printf(sc->dev,
			    "MN86471A: HDMI connected (tmon=0x%02x)\n", tmon);
			need_reinit = 1;
			last_hpd = 1;
		}

		/* Also detect if Syscon or a brief HPD glitch disabled/muted TMDS. */
		drifted = 0;
		if (!need_reinit &&
		    mn86471a_read_reg(0x700b, &r700b) == 0 &&
		    mn86471a_read_reg(0x7020, &r7020) == 0 &&
		    mn86471a_read_reg(MN_VMUTECNT, &vmute) == 0 &&
		    mn86471a_read_reg(MN_INFENA, &infena) == 0) {
			if (r700b != 0x01 || r7020 != 0x21 ||
			    (vmute & 0x0fu) != 0 ||
			    (infena & MN_INFENA_AVIEN) == 0) {
				device_printf(sc->dev,
				    "MN86471A: TMDS state drifted (tmon=0x%02x 700b=0x%02x 7020=0x%02x vmute=0x%02x inf=0x%02x), re-enabling\n",
				    tmon, r700b, r7020, vmute, infena);
				drifted = 1;
			}
		}

		if (need_reinit || drifted) {
			sx_xunlock(&sc->mn_sx);
			/* Give monitor HDMI receiver time to settle on power-on. */
			pause("ps4hpdw", (hz * 3) / 10);
			if (atomic_load_acq_int(&sc->detaching) != 0)
				break;

			sx_xlock(&sc->mn_sx);
			if (mn86471a_read_reg(MN_TMONREG, &tmon) == 0 &&
			    (tmon & MN_TMONREG_HPD) != 0) {
				mn86471a_pre_enable(sc);
				sx_xunlock(&sc->mn_sx);
				pause("ps4hpd2", hz / 20);
				if (atomic_load_acq_int(&sc->detaching) != 0)
					break;
				sx_xlock(&sc->mn_sx);
				if (mn86471a_enable_hdmi(sc, sc->hdmi_vic) == 0) {
					(void)mn86471a_enable_audio(sc);
					ps4fb_hdp_flush(sc);
					need_reinit = 0;
					r700b = r7020 = vmute = infena = 0xff;
					(void)mn86471a_read_reg(MN_TMONREG, &tmon);
					(void)mn86471a_read_reg(0x700b, &r700b);
					(void)mn86471a_read_reg(0x7020, &r7020);
					(void)mn86471a_read_reg(MN_VMUTECNT, &vmute);
					(void)mn86471a_read_reg(MN_INFENA, &infena);
					device_printf(sc->dev,
					    "MN86471A: post-enable tmon=0x%02x 700b=0x%02x 7020=0x%02x vmute=0x%02x inf=0x%02x\n",
					    tmon, r700b, r7020, vmute, infena);
				} else {
					sx_xunlock(&sc->mn_sx);
					pause("ps4hpdr", 2 * hz);
					continue;
				}
			}
		}
		sx_xunlock(&sc->mn_sx);
	}

	mtx_lock(&sc->hpd_lock);
	sc->hpd_running = false;
	wakeup(&sc->hpd_running);
	mtx_unlock(&sc->hpd_lock);
	kproc_exit(0);
}

static void
ps4fb_check_hdmi_bridge(struct ps4fb_softc *sc)
{
	uint8_t tmon = 0, tsys = 0, tsrst = 0, tdpc = 0, r700b = 0, r7020 = 0;
	uint8_t vmute = 0, vic = 0, pktena = 0, infena = 0, hdcp = 0;
	uint8_t dp01 = 0, dp23 = 0, dp69 = 0;
	int ok = 0;

	if (mn86471a_read_reg(MN_TMONREG, &tmon) == 0) ok++;
	if (mn86471a_read_reg(MN_TSYSCTRL, &tsys) == 0) ok++;
	if (mn86471a_read_reg(MN_TSRST, &tsrst) == 0) ok++;
	if (mn86471a_read_reg(MN_TDPCMODE, &tdpc) == 0) ok++;
	if (mn86471a_read_reg(0x700b, &r700b) == 0) ok++;
	if (mn86471a_read_reg(0x7020, &r7020) == 0) ok++;
	if (mn86471a_read_reg(MN_VMUTECNT, &vmute) == 0) ok++;
	if (mn86471a_read_reg(MN_VIC_REG, &vic) == 0) ok++;
	if (mn86471a_read_reg(MN_PKTENA, &pktena) == 0) ok++;
	if (mn86471a_read_reg(MN_INFENA, &infena) == 0) ok++;
	if (mn86471a_read_reg(MN_HDCPEN, &hdcp) == 0) ok++;
	if (mn86471a_read_reg(0x761e, &dp01) == 0) ok++;
	if (mn86471a_read_reg(0x761f, &dp23) == 0) ok++;
	if (mn86471a_read_reg(0x7669, &dp69) == 0) ok++;

	if (ok == 0) {
		device_printf(sc->dev, "HDMI bridge MN86471A: ICC probe failed\n");
		return;
	}

	sc->hdmi_vic = vic & 0x7f;
	sc->init_tmon = tmon;
	device_printf(sc->dev,
	    "MN86471A: HPD=%d RxSense=%d tmon=0x%02x vic=%u dp=%02x/%02x/%02x\n",
	    (tmon & MN_TMONREG_HPD) ? 1 : 0,
	    (tmon & MN_TMONREG_RXSENSE_N) ? 0 : 1,
	    tmon, sc->hdmi_vic, dp01, dp23, dp69);
}

static int
ps4fb_enter(void *priv)
{
	struct ps4fb_softc *sc = priv;

	ps4fb_hdp_flush(sc);
	return (0);
}

static void
ps4fb_flush_tick(void *arg)
{
	struct ps4fb_softc *sc = arg;

	ps4fb_hdp_flush(sc);
	if (atomic_load_acq_int(&sc->detaching) == 0)
		callout_reset(&sc->flush_callout, hz / 20, ps4fb_flush_tick, sc);
}

/*
 * Program a clean linear 32bpp XRGB8888 scanout on the active DCE8 CRTC.
 */
static void
ps4fb_program_crtc(struct ps4fb_softc *sc)
{
	uint32_t off = ps4_crtc_offsets[sc->active_crtc];
	uint32_t old_grph, pipe_cfg, grph_cntl, crtc_cntl, blank_cntl;
	uint32_t lo, hi, tmp;
	int i;

	old_grph = ps4fb_rreg(sc, GRPH_CONTROL + off);
	pipe_cfg = (old_grph & GRPH_PIPE_CONFIG_MASK) >> 24;
	if (pipe_cfg == 0)
		pipe_cfg = (ps4fb_rreg(sc, GB_TILE_MODE0 + 10 * 4) >> 6) & 0x1f;

	grph_cntl = GRPH_DEPTH_32BPP | GRPH_FORMAT_ARGB8888 |
	    GRPH_ARRAY_LINEAR_ALIGNED | ((pipe_cfg & 0x1f) << 24);

	lo = (uint32_t)(sc->fb_mc_addr & GRPH_SURFACE_ADDR_MASK);
	hi = (uint32_t)(sc->fb_mc_addr >> 32);

	/* Lock double-buffered display registers for atomic update. */
	ps4fb_wreg(sc, MASTER_UPDATE_LOCK + off, 1);
	ps4fb_wreg(sc, GRPH_UPDATE + off, GRPH_UPDATE_LOCK);

	/* Disable legacy VGA overlay on CRTC0/1, OVL plane, and hardware cursor. */
	if (sc->active_crtc == 0)
		ps4fb_wreg(sc, AVIVO_D1VGA_CONTROL, 0);
	else if (sc->active_crtc == 1)
		ps4fb_wreg(sc, AVIVO_D2VGA_CONTROL, 0);
	ps4fb_wreg(sc, OVL_ENABLE + off, 0);
	ps4fb_wreg(sc, CUR_CONTROL + off, 0);

	/*
	 * Disable dual-pipe hardware blending (Orbis leaves BLND0_CONTROL=0xff110202
	 * blending DCP1's tiled 320x240 overlay from low RAM on top of DCP0).
	 */
	ps4fb_wreg(sc, BLND_CONTROL + off, 0xff000000u);

	/* Quiesce all inactive display pipes so they cannot read FreeBSD RAM. */
	for (i = 0; i < 6; i++) {
		uint32_t o, cc;

		if (i == sc->active_crtc)
			continue;
		o = ps4_crtc_offsets[i];
		ps4fb_wreg(sc, MASTER_UPDATE_LOCK + o, 1);
		ps4fb_wreg(sc, GRPH_ENABLE + o, 0);
		ps4fb_wreg(sc, OVL_ENABLE + o, 0);
		ps4fb_wreg(sc, CUR_CONTROL + o, 0);
		ps4fb_wreg(sc, BLND_CONTROL + o, 0xff000000u);
		cc = ps4fb_rreg(sc, CRTC_CONTROL + o);
		if ((cc & CRTC_MASTER_EN) == 0)
			ps4fb_wreg(sc, CRTC_CONTROL + o,
			    cc | CRTC_DISP_READ_REQ_DISABLE);
		ps4fb_wreg(sc, MASTER_UPDATE_LOCK + o, 0);
	}

	/* Update surface address on vblank. */
	ps4fb_wreg(sc, GRPH_FLIP_CONTROL + off, 0);
	ps4fb_wreg(sc, GRPH_PRIMARY_SURFACE_ADDR_HI + off, hi);
	ps4fb_wreg(sc, GRPH_SECONDARY_SURFACE_ADDR_HI + off, hi);
	ps4fb_wreg(sc, GRPH_PRIMARY_SURFACE_ADDR + off, lo);
	ps4fb_wreg(sc, GRPH_SECONDARY_SURFACE_ADDR + off, lo);

	/*
	 * Linear 32bpp XRGB8888 (0x00RRGGBB in LE memory), clean 8bpc Full-Range
	 * color pipeline matching ps4-linux dce5/dce8_crtc_load_lut: load a
	 * linear 256-entry 10-bit DC_LUT, clear DENORM_CONTROL (Orbis leaves
	 * DENORM_14BIT_OUT=1 which severely darkens midtones), and disable
	 * Orbis's Limited-Range (16..235) clamping and random dithering.
	 */
	ps4fb_wreg(sc, GRPH_CONTROL + off, grph_cntl);
	ps4fb_wreg(sc, GRPH_SWAP_CONTROL + off, 0);
	tmp = ps4fb_rreg(sc, GRPH_LUT_10BIT_BYPASS_CONTROL + off);
	ps4fb_wreg(sc, GRPH_LUT_10BIT_BYPASS_CONTROL + off,
	    tmp & ~LUT_10BIT_BYPASS_EN);

	ps4fb_wreg(sc, INPUT_CSC_CONTROL + off, 0);
	ps4fb_wreg(sc, PRESCALE_GRPH_CONTROL + off, 0x10);
	ps4fb_wreg(sc, PRESCALE_OVL_CONTROL + off, 0x10);
	ps4fb_wreg(sc, INPUT_GAMMA_CONTROL + off, 0); /* USE_LUT */

	ps4fb_wreg(sc, DC_LUT_CONTROL + off, 0);
	ps4fb_wreg(sc, DC_LUT_BLACK_OFFSET_BLUE + off, 0);
	ps4fb_wreg(sc, DC_LUT_BLACK_OFFSET_GREEN + off, 0);
	ps4fb_wreg(sc, DC_LUT_BLACK_OFFSET_RED + off, 0);
	ps4fb_wreg(sc, DC_LUT_WHITE_OFFSET_BLUE + off, 0xffff);
	ps4fb_wreg(sc, DC_LUT_WHITE_OFFSET_GREEN + off, 0xffff);
	ps4fb_wreg(sc, DC_LUT_WHITE_OFFSET_RED + off, 0xffff);
	ps4fb_wreg(sc, DC_LUT_RW_MODE + off, 0);
	ps4fb_wreg(sc, DC_LUT_WRITE_EN_MASK + off, 0x7);
	ps4fb_wreg(sc, DC_LUT_RW_INDEX + off, 0);
	for (i = 0; i < 256; i++) {
		uint32_t v = ((uint32_t)i << 2) | ((uint32_t)i >> 6);
		ps4fb_wreg(sc, DC_LUT_30_COLOR + off,
		    (v << 20) | (v << 10) | v);
	}

	ps4fb_wreg(sc, DEGAMMA_CONTROL + off, 0);
	ps4fb_wreg(sc, GAMUT_REMAP_CONTROL + off, 0);
	ps4fb_wreg(sc, REGAMMA_CONTROL + off, 0);
	ps4fb_wreg(sc, OUTPUT_CSC_CONTROL + off, 0);
	ps4fb_wreg(sc, DENORM_CONTROL + off, 0);

	/* Clean 8bpc Full-Range RGB output (no TV 16..235 clamp or dither). */
	ps4fb_wreg(sc, FMT_CLAMP_CONTROL + off, 0);
	ps4fb_wreg(sc, FMT_BIT_DEPTH_CONTROL + off, 0x00000021u);
	ps4fb_wreg(sc, DP_PIXEL_FORMAT + off, 0x01000000u);

	ps4fb_wreg(sc, GRPH_SURFACE_OFFSET_X + off, 0);
	ps4fb_wreg(sc, GRPH_SURFACE_OFFSET_Y + off, 0);
	ps4fb_wreg(sc, GRPH_X_START + off, 0);
	ps4fb_wreg(sc, GRPH_Y_START + off, 0);
	ps4fb_wreg(sc, GRPH_X_END + off, sc->width);
	ps4fb_wreg(sc, GRPH_Y_END + off, sc->height);
	ps4fb_wreg(sc, GRPH_PITCH + off, sc->pitch_pixels);
	ps4fb_wreg(sc, GRPH_ENABLE + off, 1);

	/* Bypass scaler so 1:1 native CRTC active pixels are scanned out. */
	ps4fb_wreg(sc, SCL_MODE + off, 0);
	ps4fb_wreg(sc, SCL_UPDATE + off, 0);

	ps4fb_wreg(sc, CIK_LB_DESKTOP_HEIGHT + off, sc->height);
	ps4fb_wreg(sc, VIEWPORT_START + off, 0);
	ps4fb_wreg(sc, VIEWPORT_SIZE + off, (sc->width << 16) | sc->height);

	/* Ensure CRTC is unblanked and enabled. */
	blank_cntl = ps4fb_rreg(sc, CRTC_BLANK_CONTROL + off);
	if (blank_cntl & CRTC_BLANK_DATA_EN)
		ps4fb_wreg(sc, CRTC_BLANK_CONTROL + off,
		    blank_cntl & ~CRTC_BLANK_DATA_EN);

	crtc_cntl = ps4fb_rreg(sc, CRTC_CONTROL + off);
	crtc_cntl &= ~CRTC_DISP_READ_REQ_DISABLE;
	crtc_cntl |= CRTC_MASTER_EN;
	ps4fb_wreg(sc, CRTC_CONTROL + off, crtc_cntl);

	/* Unlock to trigger atomic flip on next vblank. */
	ps4fb_wreg(sc, MASTER_UPDATE_MODE + off, 0);
	ps4fb_wreg(sc, GRPH_UPDATE + off, 0);
	ps4fb_wreg(sc, MASTER_UPDATE_LOCK + off, 0);

	for (i = 0; i < 50000; i++) {
		if ((ps4fb_rreg(sc, GRPH_UPDATE + off) &
		    GRPH_SURFACE_UPDATE_PENDING) == 0)
			break;
		DELAY(1);
	}

	device_printf(sc->dev,
	    "CRTC%d programmed: %ux%u pitch=%u mc=0x%jx grph=0x%08x (old=0x%08x) flip=%s\n",
	    sc->active_crtc, sc->width, sc->height, sc->pitch_pixels,
	    (uintmax_t)sc->fb_mc_addr, grph_cntl, old_grph,
	    (i < 50000) ? "done" : "pending");
}

static void
ps4fb_identify(driver_t *driver, device_t parent)
{
	uint16_t vid, did;

	if (ps4fb_disabled != 0)
		return;
	if (device_find_child(parent, "drmn", -1) != NULL)
		return;
	if (device_find_child(parent, "ps4fb", -1) != NULL)
		return;

	vid = pci_get_vendor(parent);
	did = pci_get_device(parent);
	if (vid == PCI_VENDOR_ATI &&
	    (did == PCI_DEVICE_LIVERPOOL || did == PCI_DEVICE_GLADIUS ||
	     did == PCI_DEVICE_STARSHA)) {
		device_add_child(parent, "ps4fb", -1);
	}
}

static int
ps4fb_probe(device_t dev)
{

	if (ps4fb_disabled != 0 ||
	    device_find_child(device_get_parent(dev), "drmn", -1) != NULL)
		return (ENXIO);
	device_set_desc(dev, "Sony PS4 Liverpool GPU HDMI Framebuffer");
	return (BUS_PROBE_DEFAULT);
}

static int
ps4fb_attach(device_t dev)
{
	struct ps4fb_softc *sc;
	device_t parent;
	struct resource *bar0_res;
	int bar0_rid;
	uint32_t fb_loc, fb_off, hdp_base, hdp_info, memsize, bif_en;
	uint32_t sys_lo, sys_hi;
	uint64_t mc_start, mc_end, phys_off;
	uint64_t vram_phys, vram_sz;
	quad_t qval;
	int vram_gb;
	volatile uint32_t *fb32;
	uint32_t test_rd;
	int i, err;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->mn_sx, "ps4fb_mn");
	parent = device_get_parent(dev);

	/* Allocate BAR5 (MMIO registers at 0xe4800000, 256 KB). */
	sc->mmio_rid = PCIR_BAR(5);
	sc->mmio_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->mmio_rid, RF_ACTIVE);
	if (sc->mmio_res == NULL) {
		device_printf(dev, "failed to allocate GPU MMIO BAR5\n");
		return (ENXIO);
	}
	sc->mmio_tag = rman_get_bustag(sc->mmio_res);
	sc->mmio_hdl = rman_get_bushandle(sc->mmio_res);

	/* Query BAR0 physical address & size (VRAM aperture at 0xe0000000, 64 MB). */
	bar0_rid = PCIR_BAR(0);
	bar0_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &bar0_rid, 0);
	if (bar0_res == NULL) {
		device_printf(dev, "failed to query GPU VRAM BAR0\n");
		bus_release_resource(dev, SYS_RES_MEMORY, sc->mmio_rid,
		    sc->mmio_res);
		return (ENXIO);
	}
	sc->bar0_phys = rman_get_start(bar0_res);
	sc->bar0_size = rman_get_size(bar0_res);
	bus_release_resource(dev, SYS_RES_MEMORY, bar0_rid, bar0_res);

	pci_enable_busmaster(parent);

	/* Create /dev/ps4gpu for live MMIO/MN86471A register diagnostics. */
	sc->gpu_cdev = make_dev(&ps4gpu_cdevsw, 0, UID_ROOT, GID_WHEEL,
	    0600, "ps4gpu");
	if (sc->gpu_cdev != NULL)
		sc->gpu_cdev->si_drv1 = sc;

	/* Inspect MN86471A DP->HDMI bridge via Aeolia ICC. */
	ps4fb_check_hdmi_bridge(sc);

	/* Read and log GPU MC / HDP state inherited from Orbis. */
	fb_loc   = ps4fb_rreg(sc, MC_VM_FB_LOCATION);
	fb_off   = ps4fb_rreg(sc, MC_VM_FB_OFFSET);
	hdp_base = ps4fb_rreg(sc, HDP_NONSURFACE_BASE);
	hdp_info = ps4fb_rreg(sc, HDP_NONSURFACE_INFO);
	memsize  = ps4fb_rreg(sc, CONFIG_MEMSIZE);
	bif_en   = ps4fb_rreg(sc, BIF_FB_EN);
	sys_lo   = ps4fb_rreg(sc, MC_VM_SYSTEM_APERTURE_LOW_ADDR);
	sys_hi   = ps4fb_rreg(sc, MC_VM_SYSTEM_APERTURE_HIGH_ADDR);

	mc_start = (uint64_t)(fb_loc & 0xffffu) << 24;
	mc_end   = (((uint64_t)((fb_loc >> 16) & 0xffffu)) << 24) | 0xffffffULL;
	phys_off = (uint64_t)fb_off << 22;

	device_printf(dev,
	    "BAR0=0x%jx(%juMB) MC_FB=0x%08x[0x%jx..0x%jx] FB_OFF=0x%jx HDP=0x%08x info=0x%08x mem=%uMB bif=0x%x sys=[0x%x..0x%x]\n",
	    (uintmax_t)sc->bar0_phys, (uintmax_t)(sc->bar0_size >> 20),
	    fb_loc, (uintmax_t)mc_start, (uintmax_t)mc_end,
	    (uintmax_t)phys_off, hdp_base, hdp_info, memsize, bif_en,
	    sys_lo, sys_hi);

	/* Probe all 6 DCE8 CRTCs to find the active HDMI display output. */
	sc->active_crtc = -1;
	for (i = 0; i < 6; i++) {
		uint32_t off = ps4_crtc_offsets[i];
		uint32_t cc = ps4fb_rreg(sc, CRTC_CONTROL + off);
		uint32_t bc = ps4fb_rreg(sc, CRTC_BLANK_CONTROL + off);
		uint32_t vp = ps4fb_rreg(sc, VIEWPORT_SIZE + off);
		uint32_t gc = ps4fb_rreg(sc, GRPH_CONTROL + off);
		uint32_t gp = ps4fb_rreg(sc, GRPH_PITCH + off);
		uint32_t xe = ps4fb_rreg(sc, GRPH_X_END + off);
		uint32_t ye = ps4fb_rreg(sc, GRPH_Y_END + off);
		uint32_t hblk = ps4fb_rreg(sc, CRTC_H_BLANK_START_END + off);
		uint32_t vblk = ps4fb_rreg(sc, CRTC_V_BLANK_START_END + off);
		uint32_t act_w = (hblk & 0x1fffu) - ((hblk >> 16) & 0x1fffu);
		uint32_t act_h = (vblk & 0x1fffu) - ((vblk >> 16) & 0x1fffu);
		uint64_t sa = ((uint64_t)ps4fb_rreg(sc, GRPH_PRIMARY_SURFACE_ADDR_HI + off) << 32) |
		    ps4fb_rreg(sc, GRPH_PRIMARY_SURFACE_ADDR + off);

		if (cc & CRTC_MASTER_EN) {
			uint32_t vpw = (vp >> 16) & 0x3fff;
			uint32_t vph = vp & 0x3fff;
			device_printf(dev,
			    "CRTC%d ACTIVE: ctrl=0x%08x blank=0x%08x act=%ux%u vp=%ux%u grph=0x%08x end=%ux%u pitch=%u surf=0x%jx\n",
			    i, cc, bc, act_w, act_h, vpw, vph, gc, xe, ye, gp,
			    (uintmax_t)sa);
			if (sc->active_crtc < 0) {
				sc->active_crtc = i;
				/*
				 * Prefer true CRTC active timing over Orbis's
				 * shutdown 320x240 dummy viewport.
				 */
				if (act_w >= 640 && act_w <= 4096 &&
				    act_h >= 480 && act_h <= 2160) {
					sc->width = act_w;
					sc->height = act_h;
				} else {
					sc->width = vpw ? vpw : xe;
					sc->height = vph ? vph : ye;
				}
			}
		}
	}

	if (sc->active_crtc < 0) {
		device_printf(dev, "no active CRTC found, defaulting to CRTC0 1920x1080\n");
		sc->active_crtc = 0;
	}
	if (sc->width < 320 || sc->width > 4096 ||
	    sc->height < 200 || sc->height > 2160) {
		sc->width = 1920;
		sc->height = 1080;
	}

	/* DCE8 linear scanout requires 64-pixel (256-byte) pitch alignment. */
	sc->pitch_pixels = (sc->width + 63u) & ~63u;
	sc->stride = sc->pitch_pixels * 4u;
	sc->fb_size = sc->stride * sc->height;
	sc->fb_map_size = roundup2(sc->fb_size, 2 * 1024 * 1024);
	if (sc->fb_map_size > sc->bar0_size)
		sc->fb_map_size = sc->bar0_size;

	/*
	 * Synchronize the GPU MC VRAM aperture with the loader's high GDDR5
	 * reservation (ps4.vram_base / ps4.vram_size / ps4.vram_gb in kenv).
	 * Default is 6128 MiB at physical 4 GiB (leaving ~2 GiB low RAM for
	 * FreeBSD); when ps4.vram_gb=1..5 is configured in env.txt, the GPU
	 * aperture is sized strictly to the reserved VRAM carve-out so it can
	 * never overlap FreeBSD's high system RAM.
	 */
	vram_phys = PS4_VRAM_SAFE_PHYS;
	vram_sz = PS4_VRAM_MAX_SIZE;
	if (getenv_quad("ps4.vram_base", &qval) != 0 &&
	    qval >= (quad_t)PS4_VRAM_SAFE_PHYS &&
	    ((uint64_t)qval & 0x3fffffULL) == 0)
		vram_phys = (uint64_t)qval;

	if (getenv_quad("ps4.vram_size", &qval) != 0 &&
	    qval >= (quad_t)PS4_VRAM_MIN_SIZE &&
	    (uint64_t)qval <= PS4_VRAM_MAX_SIZE &&
	    ((uint64_t)qval & 0xffffffULL) == 0) {
		vram_sz = (uint64_t)qval;
	} else if (TUNABLE_INT_FETCH("ps4.vram_gb", &vram_gb)) {
		if (vram_gb < 1)
			vram_gb = 1;
		if (vram_gb >= 6)
			vram_sz = PS4_VRAM_MAX_SIZE;
		else
			vram_sz = ((uint64_t)vram_gb) << 30;
	}

	/* The firmware memory map must reserve the entire scanout range. */
	if (vram_phys > 0x280000000ULL - vram_sz)
		goto invalid_vram;
	for (size_t j = 0; phys_avail[j + 1] != 0; j += 2) {
		if (vram_phys < phys_avail[j + 1] &&
		    vram_phys + vram_sz > phys_avail[j])
			goto invalid_vram;
	}

	ps4_vram_phys_base = vram_phys;
	ps4_vram_size = vram_sz;
	ps4_vram_mc_base = PS4_VRAM_FALLBACK_MC;
	ps4_vram_mb = (u_int)(vram_sz >> 20);

	{
		uint64_t fb_top = PS4_VRAM_FALLBACK_MC + vram_sz - 1;
		uint32_t new_loc = (uint32_t)(((fb_top >> 24) << 16) |
		    (PS4_VRAM_FALLBACK_MC >> 24));

		device_printf(dev,
		    "VRAM aperture: phys=0x%jx size=%uMB MC=[0x%jx..0x%jx] loc=0x%08x\n",
		    (uintmax_t)vram_phys, (u_int)(vram_sz >> 20),
		    (uintmax_t)PS4_VRAM_FALLBACK_MC, (uintmax_t)fb_top,
		    new_loc);
		ps4fb_wreg(sc, VGA_RENDER_CONTROL, 0);
		ps4fb_wreg(sc, VGA_HDP_CONTROL, VGA_MEMORY_DISABLE);
		ps4fb_wreg(sc, MC_VM_FB_LOCATION, 0);
		ps4fb_wreg(sc, HDP_NONSURFACE_BASE, 0);
		ps4fb_wreg(sc, MC_VM_SYSTEM_APERTURE_LOW_ADDR,
		    (uint32_t)(PS4_VRAM_FALLBACK_MC >> 12));
		ps4fb_wreg(sc, MC_VM_SYSTEM_APERTURE_HIGH_ADDR,
		    (uint32_t)(fb_top >> 12));
		ps4fb_wreg(sc, MC_VM_FB_LOCATION, new_loc);
		ps4fb_wreg(sc, MC_VM_FB_OFFSET,
		    (uint32_t)(vram_phys >> 22));
		ps4fb_wreg(sc, CONFIG_MEMSIZE,
		    (uint32_t)(vram_sz >> 20));
		ps4fb_wreg(sc, MC_VM_AGP_BASE, 0);
		ps4fb_wreg(sc, MC_VM_AGP_TOP, 0x0fffffffu);
		ps4fb_wreg(sc, MC_VM_AGP_BOT, 0x0fffffffu);
		/* Disable stale Orbis VM_CONTEXT0 and flush L1/L2 TLBs. */
		ps4fb_wreg(sc, VM_CONTEXT0_CNTL, 0);
		ps4fb_wreg(sc, VM_L2_CNTL2,
		    INVALIDATE_ALL_L1_TLBS | INVALIDATE_L2_CACHE);
		sc->fb_mc_addr = PS4_VRAM_FALLBACK_MC;
	}

	/* Clear all 32 HDP surface tiling windows (matches cik_mc_program). */
	for (i = 0; i < 32; i++) {
		uint32_t j = (uint32_t)i * 0x18u;
		ps4fb_wreg(sc, 0x2c14 + j, 0);
		ps4fb_wreg(sc, 0x2c18 + j, 0);
		ps4fb_wreg(sc, 0x2c1c + j, 0);
		ps4fb_wreg(sc, 0x2c20 + j, 0);
		ps4fb_wreg(sc, 0x2c24 + j, 0);
	}

	/* Point PCI BAR0 (via HDP) directly at sc->fb_mc_addr. */
	ps4fb_wreg(sc, BIF_FB_EN, 3);
	ps4fb_wreg(sc, HDP_NONSURFACE_BASE, (uint32_t)(sc->fb_mc_addr >> 8));
	ps4fb_wreg(sc, HDP_NONSURFACE_INFO, (2u << 7) | (1u << 30));
	ps4fb_wreg(sc, HDP_NONSURFACE_SIZE, 0x3fffffffu);
	ps4fb_hdp_flush(sc);

	/* Map BAR0 framebuffer as write-combining in kernel virtual space. */
	sc->fb_kva = pmap_mapdev_attr(sc->bar0_phys, sc->fb_map_size,
	    VM_MEMATTR_WRITE_COMBINING);
	if (sc->fb_kva == NULL) {
		device_printf(dev, "pmap_mapdev_attr failed for BAR0\n");
		bus_release_resource(dev, SYS_RES_MEMORY, sc->mmio_rid,
		    sc->mmio_res);
		return (ENOMEM);
	}

	/* Verify BAR0 -> HDP -> GDDR5 readback before flipping CRTC. */
	fb32 = (volatile uint32_t *)sc->fb_kva;
	fb32[0] = 0x5a5a1234u;
	ps4fb_hdp_flush(sc);
	test_rd = fb32[0];
	device_printf(dev, "BAR0 VRAM test: wrote=0x5a5a1234 read=0x%08x (%s)\n",
	    test_rd, (test_rd == 0x5a5a1234u) ? "OK" : "MISMATCH");

	/* Clear framebuffer to black before switching scanout. */
	memset(sc->fb_kva, 0, sc->fb_size);
	ps4fb_hdp_flush(sc);

	/* Flip active DCE8 CRTC to our linear 32bpp framebuffer. */
	ps4fb_program_crtc(sc);
	/* Configure DCE8 Azalia endpoints, DP audio DTO1, and DP SEC engine. */
	ps4fb_init_dce8_audio(sc);
	/* Bring up MN86471A HDMI TMDS transmitter, unmute video, and enable audio. */
	sx_xlock(&sc->mn_sx);
	if (mn86471a_enable_hdmi(sc, sc->hdmi_vic) == 0)
		(void)mn86471a_enable_audio(sc);
	(void)mn86471a_read_reg(MN_TMONREG, &sc->init_tmon);
	sx_xunlock(&sc->mn_sx);

	mtx_init(&sc->hpd_lock, "PS4 HDMI monitor", NULL, MTX_DEF);
	sc->hpd_running = true;
	if (kproc_create(ps4fb_hpd_thread, sc, NULL, 0, 0, "ps4fb_hpd") != 0) {
		sc->hpd_running = false;
		device_printf(dev, "failed to start HDMI HPD monitor\n");
	}

	/* Start lightweight 20 Hz HDP coherency flush for vt(4) and /dev/fb0. */
	callout_init(&sc->flush_callout, CALLOUT_MPSAFE);
	callout_reset(&sc->flush_callout, hz / 20, ps4fb_flush_tick, sc);

	/* Register /dev/fb0 and attach vt(4) framebuffer console. */
	memset(&sc->fb_info, 0, sizeof(sc->fb_info));
	sc->fb_info.fb_name = device_get_nameunit(dev);
	sc->fb_info.fb_type = FBTYPE_PCIMISC;
	sc->fb_info.fb_width = sc->width;
	sc->fb_info.fb_height = sc->height;
	sc->fb_info.fb_stride = sc->stride;
	sc->fb_info.fb_depth = 32;
	sc->fb_info.fb_bpp = 32;
	sc->fb_info.fb_size = sc->fb_size;
	sc->fb_info.fb_pbase = (intptr_t)sc->bar0_phys;
	sc->fb_info.fb_vbase = (intptr_t)sc->fb_kva;
	sc->fb_info.fb_priv = sc;
	sc->fb_info.fb_flags = FB_FLAG_MEMATTR;
	sc->fb_info.fb_memattr = VM_MEMATTR_WRITE_COMBINING;
	sc->fb_info.enter = ps4fb_enter;

	err = fbd_register(&sc->fb_info);
	if (err != 0) {
		device_printf(dev, "fbd_register failed: %d\n", err);
	} else {
		sc->fb_registered = true;
		device_printf(dev,
		    "registered /dev/fb0 and vt(4) console (%ux%ux32, stride=%u)\n",
		    sc->width, sc->height, sc->stride);
	}

	return (0);

invalid_vram:
	device_printf(dev, "VRAM overlaps usable memory or is outside GDDR5\n");
	if (sc->gpu_cdev != NULL)
		destroy_dev(sc->gpu_cdev);
	bus_release_resource(dev, sc->mmio_res);
	sx_destroy(&sc->mn_sx);
	return (EINVAL);
}

static int
ps4fb_detach(device_t dev)
{
	struct ps4fb_softc *sc = device_get_softc(dev);

	atomic_store_rel_int(&sc->detaching, 1);
	mtx_lock(&sc->hpd_lock);
	while (sc->hpd_running)
		msleep(&sc->hpd_running, &sc->hpd_lock, 0, "ps4hpdd", 0);
	mtx_unlock(&sc->hpd_lock);
	mtx_destroy(&sc->hpd_lock);
	callout_drain(&sc->flush_callout);
	if (sc->fb_registered)
		fbd_unregister(&sc->fb_info);
	if (sc->gpu_cdev != NULL)
		destroy_dev(sc->gpu_cdev);
	if (sc->fb_kva != NULL)
		pmap_unmapdev(sc->fb_kva, sc->fb_map_size);
	if (sc->mmio_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, sc->mmio_rid,
		    sc->mmio_res);
	sx_destroy(&sc->mn_sx);
	return (0);
}

static device_method_t ps4fb_methods[] = {
	DEVMETHOD(device_identify,	ps4fb_identify),
	DEVMETHOD(device_probe,		ps4fb_probe),
	DEVMETHOD(device_attach,	ps4fb_attach),
	DEVMETHOD(device_detach,	ps4fb_detach),
	DEVMETHOD_END
};

static driver_t ps4fb_driver = {
	"ps4fb",
	ps4fb_methods,
	sizeof(struct ps4fb_softc),
};

DRIVER_MODULE(ps4fb, vgapci, ps4fb_driver, NULL, NULL);
MODULE_DEPEND(ps4fb, aeolia_pcie, 1, 1, 1);
