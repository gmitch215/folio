#include "../../vendor/zstd/lib/zstd.h"
#include "io.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct dm_pack {
	char path[PATH_MAX];
	int fd;
	int level;
	uint64_t off;
	dm_buf idx; // TSV: name, offset, clen, len, extra
};

// #region pack

static int write_all(int fd, const uint8_t* p, size_t n) {
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return -1;
		p += w, n -= (size_t) w;
	}
	return 0;
}

static int tsv_safe(const char* s) {
	for (; *s; s++)
		if (*s == '\t' || *s == '\n' || *s == '\r') return 0;
	return 1;
}

#define PACK_MT_MIN (8u << 20)
#define PACK_MT_WORKERS 4

int dm_pack_open(const char* path, int level, dm_pack** out, dm_error* err) {
	*out = NULL;
	if (strlen(path) >= PATH_MAX) return dm_err_set(err, DM_EINVAL, "pack path too long");
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
	if (fd < 0)
		return dm_err_set(
			err, errno == EEXIST ? DM_EREFUSE : DM_EIO, "open pack %s: %s", path, strerror(errno)
		);
	dm_pack* p = calloc(1, sizeof *p);
	if (!p) {
		close(fd);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	snprintf(p->path, sizeof p->path, "%s", path);
	p->fd = fd;
	p->level = level > 0 && level <= ZSTD_maxCLevel() ? level : 15;
	static const char hdr[] = "name\toffset\tclen\tlen\textra\n";
	if (dm_buf_put(&p->idx, hdr, sizeof hdr - 1)) {
		close(fd);
		free(p);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	*out = p;
	return DM_OK;
}

int dm_pack_add(
	dm_pack* p, const char* name, const uint8_t* buf, size_t len, const char* extra,
	uint64_t* offset, uint64_t* clen, dm_error* err
) {
	if (!p || !name || !*name || !tsv_safe(name) || !extra || !tsv_safe(extra))
		return dm_err_set(err, DM_EINVAL, "pack name and extra must be tab-free");
	size_t bound = ZSTD_compressBound(len);
	uint8_t* dst = malloc(bound);
	if (!dst) return dm_err_set(err, DM_ENOMEM, "out of memory");
	size_t n;
	// one 40 MB to 1 GB coredump at level 15 took most of snappack's 17 s per snapshot on one
	// thread (2026-11-28); zstd's workers keep the frame standard, content size included
	if (len > PACK_MT_MIN) {
		ZSTD_CCtx* cc = ZSTD_createCCtx();
		n = (size_t) -1;
		if (cc && !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, p->level)) &&
			!ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_nbWorkers, PACK_MT_WORKERS)))
			n = ZSTD_compress2(cc, dst, bound, buf, len);
		ZSTD_freeCCtx(cc);
	}
	else
		n = ZSTD_compress(dst, bound, buf, len, p->level);
	if (ZSTD_isError(n)) {
		free(dst);
		return dm_err_set(err, DM_EIO, "zstd: %s", ZSTD_getErrorName(n));
	}
	int rc = DM_OK;
	if (write_all(p->fd, dst, n)) rc = dm_err_set(err, DM_EIO, "write pack: %s", strerror(errno));
	free(dst);
	if (rc) return rc;
	uint64_t off = p->off;
	p->off += n;
	if (dm_buf_printf(
			&p->idx, "%s\t%llu\t%zu\t%zu\t%s\n", name, (unsigned long long) off, n, len, extra
		))
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	if (offset) *offset = off;
	if (clen) *clen = n;
	return DM_OK;
}

uint64_t dm_pack_bytes(const dm_pack* p) {
	return p ? p->off : 0;
}

int dm_pack_seal(dm_pack* p, dm_error* err) {
	if (!p) return dm_err_set(err, DM_EINVAL, "null pack");
	int rc = DM_OK;
	if (close(p->fd) != 0) rc = dm_err_set(err, DM_EIO, "close pack: %s", strerror(errno));
	p->fd = -1;
	if (!rc) {
		size_t bound = ZSTD_compressBound(p->idx.n);
		uint8_t* z = malloc(bound);
		if (!z)
			rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		else {
			size_t n = ZSTD_compress(z, bound, p->idx.p, p->idx.n, p->level);
			char idx[PATH_MAX + 32];
			snprintf(idx, sizeof idx, "%s.idx.tsv.zst", p->path);
			if (ZSTD_isError(n))
				rc = dm_err_set(err, DM_EIO, "zstd: %s", ZSTD_getErrorName(n));
			else
				rc = dm_write_file(idx, z, n, err);
			free(z);
		}
	}
	dm_buf_free(&p->idx);
	free(p);
	return rc;
}

// #endregion
