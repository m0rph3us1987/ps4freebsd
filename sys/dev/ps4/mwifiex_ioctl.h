#ifndef _MWIFIEX_IOCTL_H_
#define _MWIFIEX_IOCTL_H_

#include <sys/types.h>

#define	MW_CMD_SCAN		1
#define	MW_CMD_ASSOC		2
#define	MW_CMD_SET_KEY		3
#define	MW_CMD_DEAUTH		4
#define	MW_CMD_STATUS		5

#define	MW_MAX_SCAN_BSS		32
#define	MW_MAX_IE_LEN		64

#define	MW_CIPHER_TKIP		1
#define	MW_CIPHER_CCMP		2

struct mw_bss_info {
	uint8_t		bssid[6];
	uint8_t		ssid_len;
	char		ssid[33];
	uint8_t		channel;
	uint8_t		radio_type;	/* 0 = 2.4GHz, 1 = 5GHz */
	int8_t		rssi;
	uint8_t		pad;
	uint16_t	cap_info;
	uint16_t	beacon_period;
	uint8_t		rates_len;
	uint8_t		rates[16];
	uint8_t		rsn_ie_len;
	uint8_t		rsn_ie[MW_MAX_IE_LEN];
	uint8_t		wpa_ie_len;
	uint8_t		wpa_ie[MW_MAX_IE_LEN];
};

struct mw_scan_list {
	uint32_t		count;
	struct mw_bss_info	bss[MW_MAX_SCAN_BSS];
};

struct mw_assoc_req {
	uint8_t		bssid[6];
	uint8_t		ssid_len;
	char		ssid[33];
	uint8_t		channel;
	uint8_t		radio_type;
	uint16_t	cap_info;
	uint16_t	beacon_period;
	uint8_t		rates_len;
	uint8_t		rates[16];
	uint8_t		rsn_ie_len;
	uint8_t		rsn_ie[MW_MAX_IE_LEN];
};

struct mw_key_req {
	uint8_t		mac[6];
	uint8_t		key_idx;
	uint8_t		is_pairwise;
	uint8_t		cipher;		/* MW_CIPHER_TKIP or MW_CIPHER_CCMP */
	uint8_t		key_len;
	uint8_t		pn[8];
	uint8_t		key[32];
};

struct mw_status {
	uint32_t	associated;
	uint32_t	fw_release;
	uint32_t	key_api_ver;
	uint32_t	irqs;
	uint64_t	tx_pkts;
	uint64_t	rx_pkts;
	uint8_t		mac[6];
	uint8_t		bssid[6];
	uint8_t		channel;
	uint8_t		ssid_len;
	char		ssid[33];
};

#endif /* _MWIFIEX_IOCTL_H_ */
