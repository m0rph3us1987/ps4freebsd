/*
 * Minimal BSD sys/sbuf.h shim for building the FreeBSD config(8) tool
 * on a Linux host.
 */
#ifndef _SYS_SBUF_SHIM_H_
#define _SYS_SBUF_SHIM_H_

#include <stdarg.h>
#include <stddef.h>
#include <sys/types.h>

#define SBUF_AUTOEXTEND		0x001	/* grow the buffer as needed */
#define SBUF_FINISHED		0x002	/* processing is finished */
#define SBUF_LEN(b)		((b)->len)
#define SBUF_DATA(b)		((b)->buf)

struct sbuf {
	char	*buf;
	size_t	 len;
	size_t	 size;
	int	 flags;
};

struct sbuf *sbuf_new(const char *buf, size_t len, size_t size, int flags);
void sbuf_delete(struct sbuf *);
void sbuf_clear(struct sbuf *);
void sbuf_finish(struct sbuf *);
char *sbuf_data(const struct sbuf *);
size_t sbuf_len(const struct sbuf *);
int sbuf_printf(struct sbuf *, const char *, ...);
int sbuf_vprintf(struct sbuf *, const char *, va_list);
int sbuf_putc(struct sbuf *, int);
int sbuf_puts(struct sbuf *, const char *);
int sbuf_write(struct sbuf *, const char *, size_t);

#endif /* _SYS_SBUF_SHIM_H_ */
