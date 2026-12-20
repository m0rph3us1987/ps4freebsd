/*
 * Minimal sys/param.h shim: the FreeBSD config(8) tool only needs
 * MAXPATHLEN from it.
 */
#ifndef _SYS_PARAM_SHIM_H_
#define _SYS_PARAM_SHIM_H_

#include <limits.h>

#ifndef MAXPATHLEN
#define MAXPATHLEN	1024
#endif

#endif /* _SYS_PARAM_SHIM_H_ */
