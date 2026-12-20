#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat.h"
#include "sys/sbuf.h"

size_t
strlcpy(char *dst, const char *src, size_t size)
{
	size_t len;

	len = strlen(src);
	if (size != 0) {
		size_t n = (len >= size) ? size - 1 : len;
		memcpy(dst, src, n);
		dst[n] = '\0';
	}
	return len;
}

size_t
strlcat(char *dst, const char *src, size_t size)
{
	size_t dlen, slen;

	dlen = strnlen(dst, size);
	slen = strlen(src);
	if (dlen == size)
		return size + slen;
	if (slen < size - dlen)
		memcpy(dst + dlen, src, slen + 1);
	else {
		memcpy(dst + dlen, src, size - dlen - 1);
		dst[size - 1] = '\0';
	}
	return dlen + slen;
}

struct sbuf *
sbuf_new(const char *buf, size_t len, size_t size, int flags)
{
	struct sbuf *sb;

	sb = calloc(1, sizeof(*sb));
	if (sb == NULL)
		return (NULL);
	sb->flags = flags;
	if (size == 0)
		size = 256;
	sb->buf = malloc(size);
	if (sb->buf == NULL) {
		free(sb);
		return (NULL);
	}
	sb->size = size;
	sb->len = 0;
	sb->buf[0] = '\0';
	if (buf != NULL) {
		if (len == 0)
			len = strlen(buf);
		sbuf_write(sb, buf, len);
	}
	return (sb);
}

void
sbuf_delete(struct sbuf *sb)
{
	if (sb == NULL)
		return;
	free(sb->buf);
	free(sb);
}

void
sbuf_clear(struct sbuf *sb)
{
	sb->len = 0;
	if (sb->buf != NULL)
		sb->buf[0] = '\0';
}

void
sbuf_finish(struct sbuf *sb)
{
	sb->flags |= SBUF_FINISHED;
}

char *
sbuf_data(const struct sbuf *sb)
{
	return (sb->buf);
}

size_t
sbuf_len(const struct sbuf *sb)
{
	return (sb->len);
}

static void
sbuf_grow(struct sbuf *sb, size_t need)
{
	size_t newsize;
	char *nbuf;

	if (sb->len + need + 1 <= sb->size)
		return;
	if ((sb->flags & SBUF_AUTOEXTEND) == 0)
		return;
	newsize = sb->size;
	while (newsize < sb->len + need + 1)
		newsize *= 2;
	nbuf = realloc(sb->buf, newsize);
	if (nbuf == NULL)
		return;
	sb->buf = nbuf;
	sb->size = newsize;
}

int
sbuf_write(struct sbuf *sb, const char *buf, size_t len)
{
	sbuf_grow(sb, len);
	if (sb->len + len + 1 > sb->size)
		return (-1);
	memcpy(sb->buf + sb->len, buf, len);
	sb->len += len;
	sb->buf[sb->len] = '\0';
	return (0);
}

int
sbuf_putc(struct sbuf *sb, int c)
{
	char ch = (char)c;

	sbuf_write(sb, &ch, 1);
	return (0);
}

int
sbuf_puts(struct sbuf *sb, const char *str)
{
	return (sbuf_write(sb, str, strlen(str)));
}

int
sbuf_vprintf(struct sbuf *sb, const char *fmt, va_list ap)
{
	va_list ap2;
	int n;

	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap2);
	va_end(ap2);
	if (n < 0)
		return (-1);
	sbuf_grow(sb, (size_t)n);
	vsnprintf(sb->buf + sb->len, sb->size - sb->len, fmt, ap);
	sb->len += (size_t)n;
	return (n);
}

int
sbuf_printf(struct sbuf *sb, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = sbuf_vprintf(sb, fmt, ap);
	va_end(ap);
	return (n);
}
