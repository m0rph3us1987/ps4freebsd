#ifndef _DEV_PS4_PS4_GPU_IOCTL_H_
#define _DEV_PS4_PS4_GPU_IOCTL_H_

#include <sys/ioccom.h>

struct ps4gpu_reg {
	uint32_t offset;	/* GPU MMIO byte offset (< 0x40000) */
	uint32_t value;
};

struct ps4gpu_mn_reg {
	uint16_t reg;		/* MN86471A 16-bit register address */
	uint8_t  value;
	uint8_t  pad;
};

#define PS4GPU_RREG	_IOWR('G', 1, struct ps4gpu_reg)
#define PS4GPU_WREG	_IOW('G',  2, struct ps4gpu_reg)
#define PS4GPU_MN_READ	_IOWR('G', 3, struct ps4gpu_mn_reg)
#define PS4GPU_MN_WRITE	_IOW('G',  4, struct ps4gpu_mn_reg)

#endif /* !_DEV_PS4_PS4_GPU_IOCTL_H_ */
