// coredump loader: the WAT pattern fixture, bounds and truncation. Run from engine/.

#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/core/engine.h"

static const char* fixture = "tests/fixtures/wat-dyn/pattern.coredump";
static int checks;

static uint8_t at(const dm_mem* m, uint64_t a) {
	const uint8_t* p = dm_mem_page(m, (uint32_t) (a / DM_PAGE));
	return p ? p[a % DM_PAGE] : 0;
}

static int write_bytes(const char* path, const uint8_t* b, size_t n) {
	FILE* f = fopen(path, "wb");
	if (!f) return -1;
	size_t k = n ? fwrite(b, 1, n, f) : 0;
	fclose(f);
	return k == n ? 0 : -1;
}

static size_t put_uleb(uint8_t* p, uint64_t v) {
	size_t k = 0;
	do {
		uint8_t b = v & 0x7f;
		v >>= 7;
		p[k++] = b | (v ? 0x80 : 0);
	} while (v);
	return k;
}

static size_t put_sleb_nonneg(uint8_t* p, uint64_t v) {
	size_t k = 0;
	for (;;) {
		uint8_t b = v & 0x7f;
		v >>= 7;
		if (!v && !(b & 0x40)) {
			p[k++] = b;
			return k;
		}
		p[k++] = b | 0x80;
	}
}

// builds a module with an optional "core" custom section, one memory and one active data segment
static size_t build(
	uint8_t* out, uint64_t min_pages, int with_core, uint64_t off, const uint8_t* d, size_t dn
) {
	uint8_t* p = out;
	static const uint8_t magic[8] = {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
	memcpy(p, magic, 8);
	p += 8;
	if (with_core) {
		*p++ = 0;
		*p++ = 5;
		*p++ = 4;
		memcpy(p, "core", 4);
		p += 4;
	}
	uint8_t mem[16], dat[64];
	size_t mk = 0;
	mem[mk++] = 1;
	mem[mk++] = 0;
	mk += put_uleb(mem + mk, min_pages);
	*p++ = 5;
	*p++ = (uint8_t) mk;
	memcpy(p, mem, mk);
	p += mk;
	size_t dk = 0;
	dat[dk++] = 1;
	dat[dk++] = 0;
	dat[dk++] = 0x41;
	dk += put_sleb_nonneg(dat + dk, off);
	dat[dk++] = 0x0b;
	dk += put_uleb(dat + dk, dn);
	*p++ = 11;
	*p++ = (uint8_t) (dk + dn);
	memcpy(p, dat, dk);
	p += dk;
	memcpy(p, d, dn);
	p += dn;
	return (size_t) (p - out);
}

static void check(int ok, const char* what) {
	checks++;
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		exit(1);
	}
}

static int load_bytes(const uint8_t* b, size_t n, dm_mem* m, dm_error* err) {
	char path[] = "/tmp/dm-coredump-test-XXXXXX";
	int fd = mkstemp(path);
	check(fd >= 0, "mkstemp");
	close(fd);
	check(write_bytes(path, b, n) == 0, "write temp");
	int rc = dm_coredump_load(path, m, err);
	unlink(path);
	return rc;
}

static void test_pattern(void) {
	dm_mem m;
	dm_error err = {0};
	check(dm_coredump_load(fixture, &m, &err) == DM_OK, "load pattern fixture");
	check(m.size == 65536, "pattern memory is one page");
	for (uint64_t i = 0; i < 10000; i++) check(at(&m, i) == (uint8_t) (i * 7 + 3), "pattern byte");
	check(at(&m, 65535) == 170, "marker byte");
	for (uint64_t i = 10000; i < 65535; i++) check(at(&m, i) == 0, "zero tail");
	dm_mem_free(&m);
}

static void test_truncated_and_corrupt(void) {
	FILE* f = fopen(fixture, "rb");
	check(f != NULL, "open fixture");
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* b = malloc((size_t) n);
	check(fread(b, 1, (size_t) n, f) == (size_t) n, "read fixture");
	fclose(f);
	char path[] = "/tmp/dm-coredump-test-XXXXXX";
	int fd = mkstemp(path);
	check(fd >= 0, "mkstemp");
	close(fd);
	dm_mem m;
	dm_error err = {0};
	// one byte short always cuts the last section
	check(write_bytes(path, b, (size_t) n - 1) == 0, "write truncated");
	check(dm_coredump_load(path, &m, &err) == DM_EINVAL, "one byte short is refused");
	for (long k = 0; k < n; k += (k < 64 || k > n - 64) ? 1 : 29) { // prefixes: error or clean load
		check(write_bytes(path, b, (size_t) k) == 0, "write prefix");
		if (dm_coredump_load(path, &m, &err) == DM_OK) dm_mem_free(&m);
	}
	for (long k = 0; k < n; k += 3) { // every third byte flipped
		uint8_t saved = b[k];
		b[k] ^= 0xff;
		check(write_bytes(path, b, (size_t) n) == 0, "write corrupt");
		if (dm_coredump_load(path, &m, &err) == DM_OK) dm_mem_free(&m);
		b[k] = saved;
	}
	unlink(path);
	free(b);
}

static void test_refusals(void) {
	uint8_t buf[256];
	dm_mem m;
	dm_error err = {0};
	uint8_t one[3] = {'a', 'b', 'c'};
	size_t n = build(buf, 65537, 1, 0, one, 3);
	check(load_bytes(buf, n, &m, &err) == DM_ELIMIT, "memory over 4 GiB is refused");
	n = build(buf, 1, 0, 0, one, 3);
	check(load_bytes(buf, n, &m, &err) == DM_EINVAL, "no core section is refused");
	n = build(buf, 1, 1, 65535, one, 3);
	check(load_bytes(buf, n, &m, &err) == DM_EINVAL, "segment past memory is refused");
	n = build(buf, 1, 1, 4094, one, 3);
	check(load_bytes(buf, n, &m, &err) == DM_OK, "segment across a page boundary loads");
	check(at(&m, 4093) == 0 && at(&m, 4094) == 'a' && at(&m, 4095) == 'b', "page split bytes");
	check(at(&m, 4096) == 'c', "second page byte");
	dm_mem_free(&m);
	check(dm_coredump_load("/nonexistent/coredump", &m, &err) == DM_EIO, "missing file is EIO");
}

// a wasmtime 51 coredump of a module with two memories (two-memories.wat)
static void test_two_memories(void) {
	const char* f = "tests/fixtures/wat-dyn/two-memories.coredump";
	dm_mem m;
	dm_error e;
	assert(dm_coredump_load(f, &m, &e) == DM_ENOTSUP);
	checks++;
	assert(dm_coredump_load_mem(f, 0, &m, &e) == DM_OK);
	assert(m.size == 65536 && at(&m, 16) == 0x44 && at(&m, 19) == 0x11 && at(&m, 8) == 0);
	dm_mem_free(&m);
	checks++;
	assert(dm_coredump_load_mem(f, 1, &m, &e) == DM_OK);
	assert(m.size == 131072 && at(&m, 8) == 0x99 && at(&m, 12) == 0x55 && at(&m, 16) == 0);
	dm_mem_free(&m);
	checks++;
	assert(dm_coredump_load_mem(f, 2, &m, &e) == DM_EINVAL);
	checks++;
}

int main(void) {
	test_pattern();
	test_truncated_and_corrupt();
	test_refusals();
	test_two_memories();
	printf("test_coredump: %d checks passed\n", checks);
	return 0;
}
