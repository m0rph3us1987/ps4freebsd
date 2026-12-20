/*
 * db_185.h - minimal implementation of the classic "db" (dbm) API used by
 *            sys/dev/aic7xxx/aicasm/aicasm_symbol.c when building on a
 *            non-BSD host.  FreeBSD's <db.h> is used on BSD systems
 *            (the "BSD" macro selects it); this header provides the
 *            same interface backed by a simple in-memory table.
 */
#ifndef _DB_185_H_
#define _DB_185_H_

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define	RET_ERROR	-1
#define	RET_SUCCESS	 0
#define	RET_SPECIAL	 1

#define	R_CURSOR	1
#define	R_FIRST		3
#define	R_NEXT		7
#define	R_IREPLACE	0
#define	R_NOOVERWRITE	8

typedef enum { DB_BTREE, DB_HASH, DB_RECNO } DBTYPE;

typedef struct {
	void	*data;
	size_t	 size;
} DBT;

struct __db;

typedef struct __db {
	DBTYPE	type;
	int	(*close)(struct __db *);
	int	(*del)(const struct __db *, const DBT *, unsigned int);
	int	(*get)(const struct __db *, const DBT *, DBT *, unsigned int);
	int	(*put)(const struct __db *, DBT *, const DBT *, unsigned int);
	int	(*seq)(const struct __db *, DBT *, DBT *, unsigned int);
	int	(*sync)(const struct __db *, unsigned int);
	void	*internal;
	int	(*fd)(const struct __db *);
} DB;

struct db_entry {
	char	*key;
	size_t	 keylen;
	char	*data;
	size_t	 datalen;
};

struct db_hash {
	struct db_entry	*entries;
	size_t		 nentries;
	size_t		 capacity;
	size_t		 cursor;
};

static int
db_hash_find(struct db_hash *h, const void *key, size_t keylen)
{
	size_t i;

	for (i = 0; i < h->nentries; i++) {
		if (h->entries[i].keylen == keylen &&
		    memcmp(h->entries[i].key, key, keylen) == 0)
			return ((int)i);
	}
	return (-1);
}

static int
db_hash_put(const struct __db *dbp, DBT *key, const DBT *data,
    unsigned int flags)
{
	struct db_hash *h = (struct db_hash *)dbp->internal;
	int idx;

	if (h == NULL || key == NULL || data == NULL)
		return (RET_ERROR);
	idx = db_hash_find(h, key->data, key->size);
	if (idx >= 0) {
		if (flags == R_NOOVERWRITE)
			return (RET_SPECIAL);
		free(h->entries[idx].data);
		h->entries[idx].data = malloc(data->size ? data->size : 1);
		if (h->entries[idx].data == NULL)
			return (RET_ERROR);
		memcpy(h->entries[idx].data, data->data, data->size);
		h->entries[idx].datalen = data->size;
		return (RET_SUCCESS);
	}
	if (h->nentries == h->capacity) {
		size_t newcap = h->capacity ? h->capacity * 2 : 16;
		struct db_entry *ne = realloc(h->entries,
		    newcap * sizeof(struct db_entry));
		if (ne == NULL)
			return (RET_ERROR);
		h->entries = ne;
		h->capacity = newcap;
	}
	h->entries[h->nentries].key = malloc(key->size ? key->size : 1);
	if (h->entries[h->nentries].key == NULL)
		return (RET_ERROR);
	memcpy(h->entries[h->nentries].key, key->data, key->size);
	h->entries[h->nentries].keylen = key->size;
	h->entries[h->nentries].data = malloc(data->size ? data->size : 1);
	if (h->entries[h->nentries].data == NULL) {
		free(h->entries[h->nentries].key);
		return (RET_ERROR);
	}
	memcpy(h->entries[h->nentries].data, data->data, data->size);
	h->entries[h->nentries].datalen = data->size;
	h->nentries++;
	return (RET_SUCCESS);
}

static int
db_hash_get(const struct __db *dbp, const DBT *key, DBT *data,
    unsigned int flags)
{
	struct db_hash *h = (struct db_hash *)dbp->internal;
	int idx;

	(void)flags;
	if (h == NULL || key == NULL || data == NULL)
		return (RET_ERROR);
	idx = db_hash_find(h, key->data, key->size);
	if (idx < 0)
		return (RET_SPECIAL);
	data->data = h->entries[idx].data;
	data->size = h->entries[idx].datalen;
	return (RET_SUCCESS);
}

static int
db_hash_del(const struct __db *dbp, const DBT *key, unsigned int flags)
{
	struct db_hash *h = (struct db_hash *)dbp->internal;
	int idx;

	(void)flags;
	if (h == NULL || key == NULL)
		return (RET_ERROR);
	idx = db_hash_find(h, key->data, key->size);
	if (idx < 0)
		return (RET_SPECIAL);
	free(h->entries[idx].key);
	free(h->entries[idx].data);
	memmove(&h->entries[idx], &h->entries[idx + 1],
	    (h->nentries - idx - 1) * sizeof(struct db_entry));
	h->nentries--;
	return (RET_SUCCESS);
}

static int
db_hash_seq(const struct __db *dbp, DBT *key, DBT *data, unsigned int flags)
{
	struct db_hash *h = (struct db_hash *)dbp->internal;

	if (h == NULL || key == NULL || data == NULL)
		return (RET_ERROR);
	if (flags == R_FIRST)
		h->cursor = 0;
	if (h->cursor >= h->nentries)
		return (RET_SPECIAL);
	key->data = h->entries[h->cursor].key;
	key->size = h->entries[h->cursor].keylen;
	data->data = h->entries[h->cursor].data;
	data->size = h->entries[h->cursor].datalen;
	h->cursor++;
	return (RET_SUCCESS);
}

static int
db_hash_close(struct __db *dbp)
{
	struct db_hash *h;
	size_t i;

	if (dbp == NULL)
		return (RET_ERROR);
	h = (struct db_hash *)dbp->internal;
	if (h != NULL) {
		for (i = 0; i < h->nentries; i++) {
			free(h->entries[i].key);
			free(h->entries[i].data);
		}
		free(h->entries);
		free(h);
	}
	free(dbp);
	return (RET_SUCCESS);
}

static int
db_hash_sync(const struct __db *dbp, unsigned int flags)
{
	(void)dbp;
	(void)flags;
	return (RET_SUCCESS);
}

static int
db_hash_fd(const struct __db *dbp)
{
	(void)dbp;
	return (-1);
}

static DB *
dbopen(const char *file, int oflags, int mode, DBTYPE type,
    const void *openinfo)
{
	struct __db *dbp;
	struct db_hash *h;

	(void)file;
	(void)oflags;
	(void)mode;
	(void)openinfo;
	dbp = calloc(1, sizeof(*dbp));
	if (dbp == NULL)
		return (NULL);
	h = calloc(1, sizeof(*h));
	if (h == NULL) {
		free(dbp);
		return (NULL);
	}
	dbp->type = type;
	dbp->internal = h;
	dbp->close = db_hash_close;
	dbp->del = db_hash_del;
	dbp->get = db_hash_get;
	dbp->put = db_hash_put;
	dbp->seq = db_hash_seq;
	dbp->sync = db_hash_sync;
	dbp->fd = db_hash_fd;
	return (dbp);
}

#endif /* _DB_185_H_ */
