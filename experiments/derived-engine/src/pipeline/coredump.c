#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "engine.h"

// #region reader

#define COREDUMP_MAX_FILE 1181116006ull // 1.1 GiB
#define COREDUMP_MAX_MEM (4ull << 30)
#define WASM_PAGE 65536ull

typedef struct rd {
	const uint8_t* p;
	size_t n;
	size_t pos;
} rd;

static int fail(dm_error* err, int code, const char* msg) {
	err->code = code;
	snprintf(err->msg, sizeof err->msg, "%s", msg);
	return code;
}

static int rd_u8(rd* r, uint8_t* v) {
	if (r->pos >= r->n) return DM_EINVAL;
	*v = r->p[r->pos++];
	return DM_OK;
}

static int rd_uleb(rd* r, uint64_t* v) {
	uint64_t x = 0;
	for (unsigned shift = 0;; shift += 7) {
		uint8_t b;
		if (rd_u8(r, &b)) return DM_EINVAL;
		if (shift == 63 ? (b & 0x7e) : shift > 63) return DM_EINVAL;
		x |= (uint64_t) (b & 0x7f) << shift;
		if (!(b & 0x80)) break;
	}
	*v = x;
	return DM_OK;
}

static int rd_sleb(rd* r, int64_t* v) {
	uint64_t x = 0;
	unsigned shift = 0;
	uint8_t b;
	do {
		if (shift > 63 || rd_u8(r, &b)) return DM_EINVAL;
		x |= (uint64_t) (b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);
	if (shift < 64 && (b & 0x40)) x |= ~0ull << shift;
	*v = (int64_t) x;
	return DM_OK;
}

// #endregion

// #region sections

// the limits of memory `want`; with multi 0 a section with more than one memory is refused
static int read_memory(rd* s, uint32_t want, int multi, dm_mem* out, int* is64, dm_error* err) {
	uint64_t count, min = 0;
	if (rd_uleb(s, &count) || count == 0) return fail(err, DM_EINVAL, "memory section empty");
	if (count > 1 && !multi) return fail(err, DM_ENOTSUP, "multiple memories");
	if (count > 16) return fail(err, DM_ELIMIT, "too many memories");
	if (want >= count) return fail(err, DM_EINVAL, "no such memory");
	for (uint64_t i = 0; i < count; i++) {
		uint8_t flags;
		uint64_t m, max;
		if (rd_u8(s, &flags) || (flags & ~0x07u)) return fail(err, DM_EINVAL, "bad memory limits");
		if (rd_uleb(s, &m)) return fail(err, DM_EINVAL, "bad memory minimum");
		if ((flags & 1) && rd_uleb(s, &max)) return fail(err, DM_EINVAL, "bad memory maximum");
		if (i == want) {
			min = m;
			*is64 = (flags & 4) != 0;
		}
	}
	if (s->pos != s->n) return fail(err, DM_EINVAL, "memory section has trailing bytes");
	if (min > COREDUMP_MAX_MEM / WASM_PAGE) return fail(err, DM_ELIMIT, "memory over 4 GiB");
	int rc = dm_mem_init(out, min * WASM_PAGE);
	return rc ? fail(err, rc, "memory allocation failed") : DM_OK;
}

static int read_data(rd* s, uint32_t want, int multi, dm_mem* m, int is64, dm_error* err) {
	uint64_t count;
	if (rd_uleb(s, &count) || count > s->n - s->pos) return fail(err, DM_EINVAL, "bad data count");
	for (uint64_t i = 0; i < count; i++) {
		uint64_t flags;
		if (rd_uleb(s, &flags)) return fail(err, DM_EINVAL, "bad data flags");
		if (flags == 1) { // passive: not placed in memory
			uint64_t len;
			if (rd_uleb(s, &len) || len > s->n - s->pos)
				return fail(err, DM_EINVAL, "passive segment past section");
			s->pos += len;
			continue;
		}
		if (flags != 0 && flags != 2) return fail(err, DM_ENOTSUP, "unsupported data flags");
		uint64_t midx = 0;
		if (flags == 2 && rd_uleb(s, &midx)) return fail(err, DM_EINVAL, "bad data memory index");
		if (midx != want && !multi) return fail(err, DM_ENOTSUP, "data for another memory");
		uint8_t op, end;
		int64_t off;
		if (rd_u8(s, &op)) return fail(err, DM_EINVAL, "truncated offset");
		if (op == 0x41) {
			if (rd_sleb(s, &off)) return fail(err, DM_EINVAL, "bad i32 offset");
		}
		else if (op == 0x42 && (is64 || midx != want)) {
			if (rd_sleb(s, &off)) return fail(err, DM_EINVAL, "bad i64 offset");
		}
		else {
			return fail(err, DM_ENOTSUP, "offset is not a constant");
		}
		if (rd_u8(s, &end) || end != 0x0b) return fail(err, DM_ENOTSUP, "offset not an expression");
		uint64_t len;
		if (rd_uleb(s, &len) || len > s->n - s->pos)
			return fail(err, DM_EINVAL, "data segment past section");
		if (midx != want) { // another memory's segment, read with multi only
			s->pos += len;
			continue;
		}
		uint64_t base = is64 ? (uint64_t) off : (uint64_t) (uint32_t) off;
		if (len > m->size || base > m->size - len)
			return fail(err, DM_EINVAL, "data segment past memory");
		for (uint64_t done = 0; done < len;) {
			uint64_t at = base + done;
			size_t in_page = (size_t) (at % DM_PAGE);
			size_t chunk = DM_PAGE - in_page;
			if (chunk > len - done) chunk = (size_t) (len - done);
			uint8_t* pg = dm_mem_page_rw(m, (uint32_t) (at / DM_PAGE));
			if (!pg) return fail(err, DM_ENOMEM, "page allocation failed");
			memcpy(pg + in_page, s->p + s->pos + done, chunk);
			done += chunk;
		}
		s->pos += len;
	}
	return s->pos == s->n ? DM_OK : fail(err, DM_EINVAL, "data section has trailing bytes");
}

// #endregion

// #region load

static int read_file(const char* path, uint8_t** buf, size_t* len, dm_error* err) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return fail(err, DM_EIO, "cannot open coredump");
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		return fail(err, DM_EREFUSE, "coredump is not a regular file");
	}
	if ((uint64_t) st.st_size > COREDUMP_MAX_FILE) {
		close(fd);
		return fail(err, DM_ELIMIT, "coredump over 1.1 GiB");
	}
	*len = (size_t) st.st_size;
	*buf = malloc(*len ? *len : 1);
	if (!*buf) {
		close(fd);
		return fail(err, DM_ENOMEM, "coredump buffer");
	}
	size_t got = 0;
	while (got < *len) {
		ssize_t k = read(fd, *buf + got, *len - got);
		if (k <= 0) {
			free(*buf);
			close(fd);
			return fail(err, DM_EIO, "short read on coredump");
		}
		got += (size_t) k;
	}
	close(fd);
	return DM_OK;
}

static int parse(
	const uint8_t* buf, size_t n, uint32_t want, int multi, dm_mem* out, dm_error* err
) {
	static const uint8_t magic[8] = {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
	if (n < 8 || memcmp(buf, magic, 8)) return fail(err, DM_EINVAL, "not a wasm module");
	rd top = {buf, n, 8};
	int have_core = 0, have_mem = 0, is64 = 0;
	while (top.pos < n) {
		uint8_t id;
		uint64_t size;
		if (rd_u8(&top, &id) || rd_uleb(&top, &size))
			return fail(err, DM_EINVAL, "truncated section header");
		if (size > n - top.pos) return fail(err, DM_EINVAL, "section past end of file");
		rd sec = {buf + top.pos, (size_t) size, 0};
		top.pos += (size_t) size;
		int rc = DM_OK;
		switch (id) {
			case 0: { // custom: the coredump marker is the section named "core"
				uint64_t nl;
				if (rd_uleb(&sec, &nl) || nl > sec.n - sec.pos)
					return fail(err, DM_EINVAL, "bad custom section name");
				if (nl == 4 && !memcmp(sec.p + sec.pos, "core", 4)) have_core = 1;
				break;
			}
			case 5:
				if (have_mem) return fail(err, DM_EINVAL, "second memory section");
				rc = read_memory(&sec, want, multi, out, &is64, err);
				have_mem = rc == DM_OK;
				break;
			case 11:
				if (!have_mem) return fail(err, DM_EINVAL, "data before memory");
				rc = read_data(&sec, want, multi, out, is64, err);
				break;
			default: break;
		}
		if (rc) return rc;
	}
	if (!have_core) return fail(err, DM_EINVAL, "no core section");
	if (!have_mem) return fail(err, DM_EINVAL, "no memory section");
	return DM_OK;
}

static int load(const char* path, uint32_t want, int multi, dm_mem* out, dm_error* err) {
	memset(out, 0, sizeof *out);
	uint8_t* buf = NULL;
	size_t n = 0;
	int rc = read_file(path, &buf, &n, err);
	if (rc) return rc;
	rc = parse(buf, n, want, multi, out, err);
	free(buf);
	if (rc) dm_mem_free(out);
	return rc;
}

int dm_coredump_load(const char* path, dm_mem* out, dm_error* err) {
	return load(path, 0, 0, out, err);
}

int dm_coredump_load_mem(const char* path, uint32_t index, dm_mem* out, dm_error* err) {
	return load(path, index, 1, out, err);
}

// #endregion
