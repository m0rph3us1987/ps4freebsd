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

#include <sys/param.h>
#include <sys/bio.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/systm.h>

#include <opencrypto/xform_enc.h>
#include <geom/geom.h>
#include <ufs/ffs/fs.h>

#define PS4CRYPT_KEY "ps4.eap_hdd_key"
#define PS4CRYPT_KEY_BYTES 32
#define PS4CRYPT_SECTOR_SIZE 512

static MALLOC_DEFINE(M_PS4CRYPT, "ps4crypt", "PS4 encrypted disk buffers");
static struct aes_xts_ctx ps4crypt_boot_context;
static bool ps4crypt_key_present;

static int
ps4crypt_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (c - '0');
	if (c >= 'A' && c <= 'F')
		return (c - 'A' + 10);
	if (c >= 'a' && c <= 'f')
		return (c - 'a' + 10);
	return (-1);
}

static void
ps4crypt_init(void *arg)
{
	uint8_t key[PS4CRYPT_KEY_BYTES];
	char *value;
	size_t len;
	int hi, lo;

	value = kern_getenv(PS4CRYPT_KEY);
	if (value == NULL)
		return;
	kern_unsetenv(PS4CRYPT_KEY);
	len = strlen(value);
	if (len != sizeof(key) * 2)
		goto out;
	for (size_t i = 0; i < sizeof(key); i++) {
		hi = ps4crypt_nibble(value[i * 2]);
		lo = ps4crypt_nibble(value[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			goto out;
		key[i] = (hi << 4) | lo;
	}
	ps4crypt_key_present = enc_xform_aes_xts.setkey(
	    &ps4crypt_boot_context, key, sizeof(key)) == 0;
out:
	explicit_bzero(key, sizeof(key));
	explicit_bzero(value, len);
	freeenv(value);
}
SYSINIT(ps4crypt_key, SI_SUB_DRIVERS, SI_ORDER_FIRST, ps4crypt_init, NULL);

static void
ps4crypt_transform(off_t offset, uint8_t *data, size_t size, bool encrypt)
{
	struct aes_xts_ctx ctx = ps4crypt_boot_context;
	uint8_t iv[sizeof(uint64_t)];

	while (size != 0) {
		le64enc(iv, offset / PS4CRYPT_SECTOR_SIZE);
		enc_xform_aes_xts.reinit(&ctx, iv, sizeof(iv));
		if (encrypt)
			enc_xform_aes_xts.encrypt_multi(&ctx, data, data,
			    PS4CRYPT_SECTOR_SIZE);
		else
			enc_xform_aes_xts.decrypt_multi(&ctx, data, data,
			    PS4CRYPT_SECTOR_SIZE);
		offset += PS4CRYPT_SECTOR_SIZE;
		data += PS4CRYPT_SECTOR_SIZE;
		size -= PS4CRYPT_SECTOR_SIZE;
	}
	explicit_bzero(&ctx, sizeof(ctx));
}

static void
ps4crypt_done(struct bio *bio)
{
	if (bio->bio_cmd == BIO_READ && bio->bio_completed != 0) {
		if (bio->bio_error != 0 ||
		    bio->bio_completed % PS4CRYPT_SECTOR_SIZE != 0) {
			explicit_bzero(bio->bio_data, bio->bio_completed);
			bio->bio_completed = 0;
			if (bio->bio_error == 0)
				bio->bio_error = EIO;
		} else {
			ps4crypt_transform(bio->bio_offset, bio->bio_data,
			    bio->bio_completed, false);
		}
	}
	free(bio->bio_driver1, M_PS4CRYPT);
	g_std_done(bio);
}

static void
ps4crypt_start(struct bio *bio)
{
	struct g_consumer *consumer = LIST_FIRST(&bio->bio_to->geom->consumer);
	struct bio *child;
	void *buffer = NULL;

	switch (bio->bio_cmd) {
	case BIO_WRITE:
	case BIO_READ:
		if ((bio->bio_flags & (BIO_UNMAPPED | BIO_VLIST)) != 0 ||
		    bio->bio_offset % PS4CRYPT_SECTOR_SIZE != 0 ||
		    bio->bio_length % PS4CRYPT_SECTOR_SIZE != 0) {
			g_io_deliver(bio, EINVAL);
			return;
		}
		if (bio->bio_length == 0) {
			g_io_deliver(bio, 0);
			return;
		}
		if (bio->bio_cmd == BIO_WRITE) {
			buffer = malloc(bio->bio_length, M_PS4CRYPT, M_NOWAIT);
			if (buffer == NULL) {
				g_io_deliver(bio, ENOMEM);
				return;
			}
			memcpy(buffer, bio->bio_data, bio->bio_length);
			ps4crypt_transform(bio->bio_offset, buffer,
			    bio->bio_length, true);
		}
		break;
	case BIO_FLUSH:
		break;
	case BIO_GETATTR:
		if (g_handleattr_int(bio, "GEOM::candelete", 0))
			return;
		/* Do not forward access to an unencrypted dump device. */
		if (strcmp(bio->bio_attribute, "GEOM::physpath") == 0)
			break;
		/* FALLTHROUGH */
	default:
		g_io_deliver(bio, EOPNOTSUPP);
		return;
	}

	child = g_clone_bio(bio);
	if (child == NULL) {
		free(buffer, M_PS4CRYPT);
		g_io_deliver(bio, ENOMEM);
		return;
	}
	if (buffer != NULL)
		child->bio_data = buffer;
	child->bio_driver1 = buffer;
	child->bio_done = ps4crypt_done;
	g_io_request(child, consumer);
}

static int
ps4crypt_access(struct g_provider *provider, int dr, int dw, int de)
{
	return (g_access(LIST_FIRST(&provider->geom->consumer), dr, dw, de));
}

static void
ps4crypt_orphan(struct g_consumer *consumer)
{
	g_wither_geom(consumer->geom, ENXIO);
}

static struct g_geom *
ps4crypt_taste(struct g_class *class, struct g_provider *provider, int flags)
{
	const off_t magic_offset = SBLOCK_UFS2 + offsetof(struct fs, fs_magic);
	const off_t offset = rounddown(magic_offset, PS4CRYPT_SECTOR_SIZE);
	struct g_consumer *consumer, *parent_cp;
	struct g_geom *geom;
	struct g_provider *decrypted;
	char scheme[8];
	uint8_t *sector;
	size_t len;
	int attrlen;
	bool match;
	int error;

	g_topology_assert();
	len = strlen(provider->name);
	if (!ps4crypt_key_present || len < 3 ||
	    strcmp(provider->name + len - 3, "p27") != 0 ||
	    strcmp(provider->geom->class->name, "PART") != 0 ||
	    provider->sectorsize != PS4CRYPT_SECTOR_SIZE ||
	    provider->mediasize < offset + PS4CRYPT_SECTOR_SIZE)
		return (NULL);
	/*
	 * Only attach to partitions backed directly by a DISK provider;
	 * skip duplicate PART tables created on top of GEOM_LABEL diskid/
	 * aliases so we never expose a second conflicting .ps4 provider.
	 */
	parent_cp = LIST_FIRST(&provider->geom->consumer);
	if (parent_cp == NULL || parent_cp->provider == NULL ||
	    strcmp(parent_cp->provider->geom->class->name, "DISK") != 0)
		return (NULL);

	geom = g_new_geomf(class, "%s.ps4crypt", provider->name);
	consumer = g_new_consumer(geom);
	error = g_attach(consumer, provider);
	if (error != 0)
		goto destroy;
	error = g_access(consumer, 1, 0, 0);
	if (error != 0)
		goto detach;

	g_topology_unlock();
	attrlen = sizeof(scheme);
	error = g_io_getattr("PART::scheme", consumer, &attrlen, scheme);
	sector = (error == 0 && strcmp(scheme, "GPT") == 0) ?
	    g_read_data(consumer, offset, PS4CRYPT_SECTOR_SIZE, &error) : NULL;
	match = false;
	if (sector != NULL) {
		ps4crypt_transform(offset, sector, PS4CRYPT_SECTOR_SIZE, false);
		match = le32dec(sector + magic_offset - offset) == FS_UFS2_MAGIC;
		explicit_bzero(sector, PS4CRYPT_SECTOR_SIZE);
		g_free(sector);
	}
	g_topology_lock();
	g_access(consumer, -1, 0, 0);
	if (!match || (consumer->flags & G_CF_ORPHAN) != 0 ||
	    (geom->flags & G_GEOM_WITHER) != 0)
		goto detach;

	decrypted = g_new_providerf(geom, "%s.ps4", provider->name);
	decrypted->mediasize = provider->mediasize;
	decrypted->sectorsize = PS4CRYPT_SECTOR_SIZE;
	g_error_provider(decrypted, 0);
	return (geom);

detach:
	g_detach(consumer);
destroy:
	g_destroy_consumer(consumer);
	g_destroy_geom(geom);
	return (NULL);
}

static struct g_class g_ps4crypt_class = {
	.name = "PS4CRYPT",
	.version = G_VERSION,
	.taste = ps4crypt_taste,
	.start = ps4crypt_start,
	.access = ps4crypt_access,
	.orphan = ps4crypt_orphan,
	.spoiled = g_std_spoiled,
};
DECLARE_GEOM_CLASS(g_ps4crypt_class, g_ps4crypt);
