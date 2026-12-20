/*
 * Host compatibility helpers for building the FreeBSD config(8) tool
 * on Linux: strlcpy()/strlcat() (not in glibc < 2.38) and the sbuf
 * string buffer implementation.
 */
#ifndef _FREEBSD_HOST_COMPAT_H_
#define _FREEBSD_HOST_COMPAT_H_

#include <stddef.h>

size_t strlcpy(char *dst, const char *src, size_t size);
size_t strlcat(char *dst, const char *src, size_t size);

#endif /* _FREEBSD_HOST_COMPAT_H_ */
