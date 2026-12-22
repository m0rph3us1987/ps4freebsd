#ifndef _PS4_SDIO_H_
#define _PS4_SDIO_H_

#include <sys/types.h>
#include <sys/bus.h>

/* SDHCI SDIO Card Interrupt hooks (sdhci.c). */
void	sdhci_ps4_set_card_irq(device_t sdhci_dev, void (*cb)(void *),
	    void *arg);
void	sdhci_ps4_enable_card_irq(device_t sdhci_dev, int enable);

/* MMC-level SDIO transport helpers (mmc.c). */
int	ps4_sdio_cmd52_read(device_t mmc_dev, uint8_t func, uint32_t addr,
	    uint8_t *val);
int	ps4_sdio_cmd52_write(device_t mmc_dev, uint8_t func, uint32_t addr,
	    uint8_t val);
int	ps4_sdio_cmd53(device_t mmc_dev, int write, uint8_t func,
	    uint32_t addr, int incr, int blk_mode, void *buf,
	    size_t blksz, size_t count);
int	ps4_sdio_set_bus(device_t mmc_dev, int width4, uint32_t clock, int hs);

/* Marvell SD8797 WiFi driver entry point (if_mwifiex.c). */
void	ps4_mwifiex_attach(device_t mmc_dev, device_t sdhci_dev,
	    uint16_t vendor, uint16_t product);

/* Marvell SD8797 Bluetooth Function 2 driver hooks (ps4_bt.c). */
void	ps4_bt_init(device_t mmc_dev, void (*wake_cb)(void *), void *wake_arg);
void	ps4_bt_service(device_t mmc_dev);
int	ps4_bt_has_tx(void);

#endif /* _PS4_SDIO_H_ */
