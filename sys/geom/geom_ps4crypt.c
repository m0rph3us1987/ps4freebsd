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
 * GEOM class for the PS4's AES-128-XTS encrypted /user (/data) partition.
 *
 * Reads the 32-byte EAP HDD key from the kernel environment variable
 * "ps4.eap_hdd_key" (64 hex chars), tastes GPT partitions for a valid
 * UFS2 superblock after AES-128-XTS decryption, and exposes the decrypted
 * partition (read/write) as /dev/<part>.ps4.
 */

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/bio.h>
#include <sys/endian.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/systm.h>

#include <crypto/rijndael/rijndael.h>
#include <geom/geom.h>
#include <ufs/ffs/fs.h>

#define	PS4CRYPT_SECTOR_SIZE	512
#define	PS4CRYPT_XTS_BLKSIZE	16
#define	PS4CRYPT_XTS_ALPHA	0x87
#define	PS4CRYPT_KEY_BYTES	32

static MALLOC_DEFINE(M_PS4CRYPT, "ps4crypt", "PS4 HDD crypto data");

struct g_ps4crypt_softc {
	rijndael_ctx		sc_key1;
	rijndael_ctx		sc_key2;
	struct g_consumer	*sc_cp;
	struct mtx		sc_queue_mtx;
	struct bio_queue_head	sc_queue;
	struct proc		*sc_worker;
	int			sc_stopping;
};

static g_taste_t g_ps4crypt_taste;
static g_access_t g_ps4crypt_access;
static g_start_t g_ps4crypt_start;
static g_orphan_t g_ps4crypt_orphan;

static int
ps4crypt_hex_val(char c)
{

	if (c >= '0' && c <= '9')
		return (c - '0');
	if (c >= 'a' && c <= 'f')
		return (c - 'a' + 10);
	if (c >= 'A' && c <= 'F')
		return (c - 'A' + 10);
	return (-1);
}

static int
ps4crypt_load_key(uint8_t *key_out)
{
	char *env;
	int i, hi, lo;

	env = getenv("ps4.eap_hdd_key");
	if (env == NULL)
		return (ENOENT);
	if (strlen(env) != PS4CRYPT_KEY_BYTES * 2) {
		freeenv(env);
		return (EINVAL);
	}
	for (i = 0; i < PS4CRYPT_KEY_BYTES; i++) {
		hi = ps4crypt_hex_val(env[i * 2]);
		lo = ps4crypt_hex_val(env[i * 2 + 1]);
		if (hi < 0 || lo < 0) {
			freeenv(env);
			return (EINVAL);
		}
		key_out[i] = (uint8_t)((hi << 4) | lo);
	}
	freeenv(env);
	return (0);
}

static void
ps4crypt_xts_decrypt_sector(const struct g_ps4crypt_softc *sc, uint64_t sector,
    uint8_t *buf)
{
	uint8_t tweak[PS4CRYPT_XTS_BLKSIZE];
	uint8_t block[PS4CRYPT_XTS_BLKSIZE];
	uint32_t blk;
	u_int i, carry_in, carry_out;

	le64enc(tweak, sector);
	bzero(tweak + 8, 8);
	rijndael_encrypt(&sc->sc_key2, tweak, tweak);

	for (blk = 0; blk < PS4CRYPT_SECTOR_SIZE / PS4CRYPT_XTS_BLKSIZE; blk++) {
		uint8_t *p = buf + blk * PS4CRYPT_XTS_BLKSIZE;

		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++)
			block[i] = p[i] ^ tweak[i];

		rijndael_decrypt(&sc->sc_key1, block, p);

		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++)
			p[i] ^= tweak[i];

		carry_in = 0;
		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++) {
			carry_out = tweak[i] & 0x80;
			tweak[i] = (uint8_t)((tweak[i] << 1) |
			    (carry_in ? 1 : 0));
			carry_in = carry_out;
		}
		if (carry_in)
			tweak[0] ^= PS4CRYPT_XTS_ALPHA;
	}
	bzero(block, sizeof(block));
	bzero(tweak, sizeof(tweak));
}

static void
ps4crypt_xts_encrypt_sector(const struct g_ps4crypt_softc *sc, uint64_t sector,
    const uint8_t *src, uint8_t *dst)
{
	uint8_t tweak[PS4CRYPT_XTS_BLKSIZE];
	uint8_t block[PS4CRYPT_XTS_BLKSIZE];
	uint32_t blk;
	u_int i, carry_in, carry_out;

	le64enc(tweak, sector);
	bzero(tweak + 8, 8);
	rijndael_encrypt(&sc->sc_key2, tweak, tweak);

	for (blk = 0; blk < PS4CRYPT_SECTOR_SIZE / PS4CRYPT_XTS_BLKSIZE; blk++) {
		const uint8_t *sp = src + blk * PS4CRYPT_XTS_BLKSIZE;
		uint8_t *dp = dst + blk * PS4CRYPT_XTS_BLKSIZE;

		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++)
			block[i] = sp[i] ^ tweak[i];

		rijndael_encrypt(&sc->sc_key1, block, dp);

		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++)
			dp[i] ^= tweak[i];

		carry_in = 0;
		for (i = 0; i < PS4CRYPT_XTS_BLKSIZE; i++) {
			carry_out = tweak[i] & 0x80;
			tweak[i] = (uint8_t)((tweak[i] << 1) |
			    (carry_in ? 1 : 0));
			carry_in = carry_out;
		}
		if (carry_in)
			tweak[0] ^= PS4CRYPT_XTS_ALPHA;
	}
	bzero(block, sizeof(block));
	bzero(tweak, sizeof(tweak));
}

static int
ps4crypt_self_test(const struct g_ps4crypt_softc *sc)
{
	uint8_t plain[PS4CRYPT_SECTOR_SIZE];
	uint8_t enc[PS4CRYPT_SECTOR_SIZE];
	uint8_t dec[PS4CRYPT_SECTOR_SIZE];
	u_int i;

	for (i = 0; i < sizeof(plain); i++)
		plain[i] = (uint8_t)((i * 37) ^ 0x5a);

	ps4crypt_xts_encrypt_sector(sc, 0x12345ULL, plain, enc);
	if (bcmp(plain, enc, sizeof(plain)) == 0)
		return (EIO);
	bcopy(enc, dec, sizeof(dec));
	ps4crypt_xts_decrypt_sector(sc, 0x12345ULL, dec);
	if (bcmp(plain, dec, sizeof(plain)) != 0)
		return (EIO);
	return (0);
}

static void
g_ps4crypt_write_done(struct bio *cbp)
{
	void *buf;

	buf = cbp->bio_driver1;
	cbp->bio_driver1 = NULL;
	if (buf != NULL)
		free(buf, M_PS4CRYPT);
	g_std_done(cbp);
}

static void
g_ps4crypt_worker(void *arg)
{
	struct g_ps4crypt_softc *sc = arg;
	struct bio *cbp, *pbp;
	uint64_t sector;
	off_t off;
	uint8_t *data, *buf;
	int error;

	for (;;) {
		mtx_lock(&sc->sc_queue_mtx);
		cbp = bioq_takefirst(&sc->sc_queue);
		if (cbp == NULL) {
			if (sc->sc_stopping) {
				mtx_unlock(&sc->sc_queue_mtx);
				kproc_exit(0);
			}
			msleep(&sc->sc_queue, &sc->sc_queue_mtx, PRIBIO,
			    "ps4crypt", 0);
			mtx_unlock(&sc->sc_queue_mtx);
			continue;
		}
		mtx_unlock(&sc->sc_queue_mtx);

		pbp = cbp->bio_parent;
		if (cbp->bio_cmd == BIO_WRITE) {
			buf = malloc(cbp->bio_length, M_PS4CRYPT, M_WAITOK);
			sector = (uint64_t)(cbp->bio_offset /
			    PS4CRYPT_SECTOR_SIZE);
			data = (uint8_t *)cbp->bio_data;
			for (off = 0; off < cbp->bio_length;
			    off += PS4CRYPT_SECTOR_SIZE, sector++) {
				ps4crypt_xts_encrypt_sector(sc, sector,
				    data + off, buf + off);
			}
			cbp->bio_data = (caddr_t)buf;
			cbp->bio_driver1 = buf;
			cbp->bio_done = g_ps4crypt_write_done;
			g_io_request(cbp, sc->sc_cp);
			continue;
		}

		error = cbp->bio_error;
		if (error == 0 && cbp->bio_cmd == BIO_READ) {
			sector = (uint64_t)(cbp->bio_offset /
			    PS4CRYPT_SECTOR_SIZE);
			data = (uint8_t *)cbp->bio_data;
			for (off = 0; off < cbp->bio_completed;
			    off += PS4CRYPT_SECTOR_SIZE, sector++) {
				ps4crypt_xts_decrypt_sector(sc, sector,
				    data + off);
			}
		}
		pbp->bio_inbed++;
		pbp->bio_completed += cbp->bio_completed;
		g_destroy_bio(cbp);
		g_io_deliver(pbp, error);
	}
}

static void
g_ps4crypt_read_done(struct bio *cbp)
{
	struct g_ps4crypt_softc *sc;

	sc = cbp->bio_from->geom->softc;
	mtx_lock(&sc->sc_queue_mtx);
	bioq_insert_tail(&sc->sc_queue, cbp);
	wakeup(&sc->sc_queue);
	mtx_unlock(&sc->sc_queue_mtx);
}

static void
g_ps4crypt_start(struct bio *bp)
{
	struct g_geom *gp;
	struct g_consumer *cp;
	struct bio *cbp;

	gp = bp->bio_to->geom;
	cp = LIST_FIRST(&gp->consumer);
	if (cp == NULL) {
		g_io_deliver(bp, ENXIO);
		return;
	}

	switch (bp->bio_cmd) {
	case BIO_READ:
		if ((bp->bio_offset % PS4CRYPT_SECTOR_SIZE) != 0 ||
		    (bp->bio_length % PS4CRYPT_SECTOR_SIZE) != 0) {
			g_io_deliver(bp, EINVAL);
			return;
		}
		cbp = g_clone_bio(bp);
		if (cbp == NULL) {
			g_io_deliver(bp, ENOMEM);
			return;
		}
		cbp->bio_done = g_ps4crypt_read_done;
		g_io_request(cbp, cp);
		break;
	case BIO_WRITE: {
		struct g_ps4crypt_softc *sc;

		if ((bp->bio_offset % PS4CRYPT_SECTOR_SIZE) != 0 ||
		    (bp->bio_length % PS4CRYPT_SECTOR_SIZE) != 0) {
			g_io_deliver(bp, EINVAL);
			return;
		}
		sc = gp->softc;
		if (sc == NULL) {
			g_io_deliver(bp, ENXIO);
			return;
		}
		cbp = g_clone_bio(bp);
		if (cbp == NULL) {
			g_io_deliver(bp, ENOMEM);
			return;
		}
		mtx_lock(&sc->sc_queue_mtx);
		bioq_insert_tail(&sc->sc_queue, cbp);
		wakeup(&sc->sc_queue);
		mtx_unlock(&sc->sc_queue_mtx);
		break;
	}
	case BIO_DELETE:
		g_io_deliver(bp, EOPNOTSUPP);
		break;
	case BIO_FLUSH:
	case BIO_GETATTR:
		cbp = g_clone_bio(bp);
		if (cbp == NULL) {
			g_io_deliver(bp, ENOMEM);
			return;
		}
		cbp->bio_done = g_std_done;
		g_io_request(cbp, cp);
		break;
	default:
		g_io_deliver(bp, EOPNOTSUPP);
		break;
	}
}

static int
g_ps4crypt_access(struct g_provider *pp, int dr, int dw, int de)
{
	struct g_geom *gp;
	struct g_consumer *cp;

	gp = pp->geom;
	cp = LIST_FIRST(&gp->consumer);
	if (cp == NULL)
		return (ENXIO);
	return (g_access(cp, dr, dw, de));
}

static void
g_ps4crypt_orphan(struct g_consumer *cp)
{
	struct g_geom *gp;
	struct g_ps4crypt_softc *sc;

	g_topology_assert();
	gp = cp->geom;
	sc = gp->softc;
	if (sc != NULL) {
		mtx_lock(&sc->sc_queue_mtx);
		sc->sc_stopping = 1;
		wakeup(&sc->sc_queue);
		mtx_unlock(&sc->sc_queue_mtx);
		mtx_destroy(&sc->sc_queue_mtx);
		free(sc, M_PS4CRYPT);
		gp->softc = NULL;
	}
	g_wither_geom(gp, ENXIO);
}

static struct g_geom *
g_ps4crypt_taste(struct g_class *mp, struct g_provider *pp, int flags __unused)
{
	uint8_t key[PS4CRYPT_KEY_BYTES];
	struct g_ps4crypt_softc *sc;
	struct g_geom *gp;
	struct g_consumer *cp;
	struct g_provider *newpp;
	uint8_t *buf;
	off_t magic_off, read_off;
	uint64_t sector;
	int32_t magic;
	int error;

	g_topology_assert();

	if (strcmp(pp->geom->class->name, "PART") != 0)
		return (NULL);
	if (pp->sectorsize != PS4CRYPT_SECTOR_SIZE ||
	    pp->mediasize < 128ULL * 1024 * 1024)
		return (NULL);
	if (ps4crypt_load_key(key) != 0)
		return (NULL);

	sc = malloc(sizeof(*sc), M_PS4CRYPT, M_WAITOK | M_ZERO);
	rijndael_set_key(&sc->sc_key1, key, 128);
	rijndael_set_key(&sc->sc_key2, key + 16, 128);
	bzero(key, sizeof(key));

	gp = g_new_geomf(mp, "%s.ps4crypt", pp->name);
	gp->softc = sc;
	gp->start = g_ps4crypt_start;
	gp->access = g_ps4crypt_access;
	gp->orphan = g_ps4crypt_orphan;

	cp = g_new_consumer(gp);
	error = g_attach(cp, pp);
	if (error != 0)
		goto fail;
	error = g_access(cp, 1, 0, 0);
	if (error != 0) {
		g_detach(cp);
		goto fail;
	}

	magic_off = SBLOCK_UFS2 + offsetof(struct fs, fs_magic);
	read_off = magic_off & ~(off_t)(PS4CRYPT_SECTOR_SIZE - 1);
	sector = (uint64_t)(read_off / PS4CRYPT_SECTOR_SIZE);

	g_topology_unlock();
	buf = g_read_data(cp, read_off, PS4CRYPT_SECTOR_SIZE, &error);
	g_topology_lock();
	g_access(cp, -1, 0, 0);

	if (buf == NULL || error != 0) {
		if (buf != NULL)
			g_free(buf);
		g_detach(cp);
		goto fail;
	}

	ps4crypt_xts_decrypt_sector(sc, sector, buf);
	bcopy(buf + (magic_off - read_off), &magic, sizeof(magic));
	g_free(buf);

	if (magic != FS_UFS2_MAGIC) {
		g_detach(cp);
		goto fail;
	}

	if (ps4crypt_self_test(sc) != 0) {
		printf("GEOM_PS4CRYPT: XTS roundtrip self-test failed on %s\n",
		    pp->name);
		g_detach(cp);
		goto fail;
	}

	sc->sc_cp = cp;
	mtx_init(&sc->sc_queue_mtx, "ps4crypt", NULL, MTX_DEF);
	bioq_init(&sc->sc_queue);
	error = kproc_create(g_ps4crypt_worker, sc, &sc->sc_worker, 0, 0,
	    "g_ps4crypt");
	if (error != 0) {
		mtx_destroy(&sc->sc_queue_mtx);
		g_detach(cp);
		goto fail;
	}

	newpp = g_new_providerf(gp, "%s.ps4", pp->name);
	newpp->mediasize = pp->mediasize;
	newpp->sectorsize = PS4CRYPT_SECTOR_SIZE;
	g_error_provider(newpp, 0);
	printf("GEOM_PS4CRYPT: attached %s as /dev/%s (%ju MB, rw)\n",
	    pp->name, newpp->name, (uintmax_t)(pp->mediasize >> 20));
	return (gp);

fail:
	g_destroy_consumer(cp);
	g_destroy_geom(gp);
	free(sc, M_PS4CRYPT);
	return (NULL);
}

static struct g_class g_ps4crypt_class = {
	.name = "PS4CRYPT",
	.version = G_VERSION,
	.taste = g_ps4crypt_taste,
};

DECLARE_GEOM_CLASS(g_ps4crypt_class, g_ps4crypt);
