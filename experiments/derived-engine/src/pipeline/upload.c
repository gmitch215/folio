#include "io.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// #region helpers

// a curl config value; the credentials and URL travel this way, never on argv
static int cfg(dm_buf* b, const char* key, const char* val, dm_error* err) {
	if (dm_buf_printf(b, "%s = \"", key)) return dm_err_set(err, DM_ENOMEM, "out of memory");
	for (const char* s = val; *s; s++) {
		if (*s == '\n' || *s == '\r') return dm_err_set(err, DM_EINVAL, "newline in %s", key);
		if (*s == '"' || *s == '\\') dm_buf_put(b, "\\", 1);
		dm_buf_put(b, s, 1);
	}
	dm_buf_put(b, "\"\n", 2);
	return DM_OK;
}

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_encode(const uint8_t* p, size_t n, char* out) {
	size_t o = 0;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t) p[i] << 16;
		if (i + 1 < n) v |= (uint32_t) p[i + 1] << 8;
		if (i + 2 < n) v |= p[i + 2];
		out[o++] = b64[v >> 18 & 63];
		out[o++] = b64[v >> 12 & 63];
		out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
		out[o++] = i + 2 < n ? b64[v & 63] : '=';
	}
	out[o] = 0;
}

// full object keys, always under r->prefix ("derived/v1/")
static int key_ok(const dm_r2* r, const char* k) {
	if (!*k || *k == '/' || strncmp(k, r->prefix, strlen(r->prefix)) != 0) return 0;
	for (const char* s = k; *s; s++)
		if (!(isalnum((unsigned char) *s) || *s == '-' || *s == '_' || *s == '.' || *s == '/'))
			return 0;
	return !strstr(k, "..");
}

// the request config: credentials from the environment, the object URL (with query, for the
// multipart calls) and any headers
static int query_cfg(const dm_r2* r, dm_buf* b, const char* key, const char* query, dm_error* err) {
	const char* kid = getenv("CLOUDFLARE_R2_KEY_ID");
	const char* sec = getenv("CLOUDFLARE_R2_SECRET_ACCESS_KEY");
	if (!kid || !sec)
		return dm_err_set(err, DM_EREFUSE, "R2 credentials are not in the environment");
	char user[512], url[4096];
	snprintf(user, sizeof user, "%s:%s", kid, sec);
	if (snprintf(
			url, sizeof url, "%s/%s/%s%s%s", r->endpoint, r->bucket, key, query ? "?" : "",
			query ? query : ""
		) >= (int) sizeof url)
		return dm_err_set(err, DM_EINVAL, "R2 URL too long for %s", key);
	int rc = cfg(b, "user", user, err);
	if (!rc) rc = cfg(b, "url", url, err);
	return rc;
}

static int base_cfg(const dm_r2* r, dm_buf* b, const char* key, dm_error* err) {
	return query_cfg(r, b, key, NULL, err);
}

// status, content length and etag (quotes stripped) of the last response block in hdr
static void parse_head(char* hdr, long* status, int64_t* size, char etag[65]) {
	*status = 0;
	*size = -1;
	if (etag) etag[0] = 0;
	for (char* p = hdr; p && *p;) {
		char* eol = strchr(p, '\n');
		if (eol) *eol = 0;
		if (!strncasecmp(p, "HTTP/", 5)) {
			char* sp = strchr(p, ' ');
			*status = sp ? strtol(sp + 1, NULL, 10) : 0;
			*size = -1;
		}
		else if (!strncasecmp(p, "content-length:", 15))
			*size = strtoll(p + 15, NULL, 10);
		else if (!strncasecmp(p, "etag:", 5) && etag) {
			char* v = p + 5;
			while (*v == ' ' || *v == '"') v++;
			size_t n = strlen(v);
			while (n && (v[n - 1] == '"' || v[n - 1] == '\r' || v[n - 1] == ' ')) n--;
			if (n >= 65) n = 64;
			memcpy(etag, v, n), etag[n] = 0;
		}
		p = eol ? eol + 1 : NULL;
	}
}

// curl with the config on stdin; the captured stdout is the response (headers for HEAD)
static int curl_r2(
	const dm_buf* config, const char* const* extra, dm_buf* out, size_t cap, int* st, dm_error* err
) {
	const char* av[24];
	int ac = 0;
	av[ac++] = "curl", av[ac++] = "-sS", av[ac++] = "--aws-sigv4", av[ac++] = "aws:amz:auto:s3";
	av[ac++] = "--connect-timeout", av[ac++] = "20", av[ac++] = "--max-time", av[ac++] = "3600";
	av[ac++] = "-K", av[ac++] = "-";
	for (; *extra; extra++) av[ac++] = *extra;
	av[ac] = NULL;
	dm_run_opts o = {0};
	o.argv = (char* const*) av, o.stdin_data = config->p, o.stdin_len = config->n;
	o.out = out, o.out_cap = cap, o.stderr_path = "/dev/null", o.timeout_ms = 3900000;
	return dm_run_argv(&o, st, err);
}

// #endregion

// #region r2

int dm_r2_init(dm_r2* r, dm_error* err) {
	memset(r, 0, sizeof *r);
	const char* acct = getenv("CLOUDFLARE_ACCOUNT_ID");
	const char* names[] = {"CLOUDFLARE_R2_KEY_ID", "CLOUDFLARE_R2_SECRET_ACCESS_KEY"};
	if (!acct || !*acct) return dm_err_set(err, DM_EREFUSE, "CLOUDFLARE_ACCOUNT_ID is not set");
	for (size_t i = 0; i < 2; i++)
		if (!getenv(names[i])) return dm_err_set(err, DM_EREFUSE, "%s is not set", names[i]);
	snprintf(r->endpoint, sizeof r->endpoint, "https://%s.r2.cloudflarestorage.com", acct);
	snprintf(r->bucket, sizeof r->bucket, "folio");
	snprintf(r->prefix, sizeof r->prefix, "derived/v1/");
	r->multipart_min = 64LL << 20;
	r->part_bytes = 32LL << 20;
	r->retry_s = 5;
	return DM_OK;
}

int dm_r2_head(const dm_r2* r, const char* key, int64_t* size, char etag[65], dm_error* err) {
	if (!key_ok(r, key)) return dm_err_set(err, DM_EINVAL, "bad object key");
	dm_buf cfgb = {0}, out = {0};
	int rc = base_cfg(r, &cfgb, key, err);
	if (rc) goto done;
	const char* extra[] = {"-I", NULL};
	int st = 0;
	dm_buf hdr = {0};
	rc = curl_r2(&cfgb, extra, &hdr, 1 << 20, &st, err);
	if (rc) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "R2 HEAD failed for %s (curl exit %d)", key, st);
		goto done;
	}
	dm_buf_put(&hdr, "", 1), hdr.n--;
	long status = 0;
	parse_head((char*) hdr.p, &status, size, etag);
	dm_buf_free(&hdr);
	if (status == 404)
		rc = dm_err_set(err, DM_EIO, "R2 object not found: %s", key);
	else if (status != 200)
		rc = dm_err_set(err, DM_EIO, "R2 HEAD %ld for %s", status, key);
done:
	dm_buf_free(&cfgb);
	dm_buf_free(&out);
	return rc;
}

// x-amz-meta-* headers, one "k=v" line per label; k is lowercase [a-z0-9-]
static int meta_cfg(dm_buf* cfgb, const char* meta, dm_error* err) {
	const char* p = meta ? meta : "";
	while (*p) {
		const char* eol = strchr(p, '\n');
		size_t len = (size_t) ((eol ? eol : p + strlen(p)) - p);
		if (len) {
			char line[512];
			if (len >= sizeof line) return dm_err_set(err, DM_EINVAL, "meta line too long");
			memcpy(line, p, len), line[len] = 0;
			char* eq = strchr(line, '=');
			if (!eq) return dm_err_set(err, DM_EINVAL, "meta line without '='");
			*eq = 0;
			for (char* c = line; *c; c++)
				if (!(islower((unsigned char) *c) || isdigit((unsigned char) *c) || *c == '-'))
					return dm_err_set(err, DM_EINVAL, "meta key must be [a-z0-9-]");
			char h[600];
			snprintf(h, sizeof h, "x-amz-meta-%s: %s", line, eq + 1);
			int rc = cfg(cfgb, "header", h, err);
			if (rc) return rc;
		}
		p = eol ? eol + 1 : p + len;
	}
	return DM_OK;
}

static void md5_header(const char* md5_hex, char hdr[64]) {
	uint8_t raw[16];
	char b[32];
	dm_unhex(md5_hex, raw, 16);
	b64_encode(raw, 16, b);
	snprintf(hdr, 64, "Content-MD5: %s", b);
}

// #region multipart

// R2 upload ids are 343 bytes; S3 sets no documented bound
#define MP_ID 1024
#define MP_QUERY (MP_ID * 3 + 64)

// percent-encodes everything outside the unreserved set (an upload id goes into the query)
static void url_esc(const char* s, char* out, size_t n) {
	size_t o = 0;
	for (; *s && o + 4 < n; s++) {
		unsigned char c = (unsigned char) *s;
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
			out[o++] = (char) c;
		else
			o += (size_t) snprintf(out + o, n - o, "%%%02X", c);
	}
	out[o] = 0;
}

static int tmp_write(char path[64], const void* p, size_t n, dm_error* err) {
	snprintf(path, 64, "/tmp/derived-r2-XXXXXX");
	int fd = mkstemp(path);
	if (fd < 0) return dm_err_set(err, DM_EIO, "mkstemp: %s", strerror(errno));
	const uint8_t* q = p;
	while (n) {
		ssize_t w = write(fd, q, n);
		if (w <= 0) {
			close(fd);
			unlink(path);
			return dm_err_set(err, DM_EIO, "write %s: %s", path, strerror(errno));
		}
		q += w, n -= (size_t) w;
	}
	close(fd);
	return DM_OK;
}

// one part, up to 4 tries; R2 checks Content-MD5, so a 200 means the part arrived intact
static int mp_part(
	const dm_r2* r, const char* key, const char* qid, int num, const uint8_t* p, size_t n,
	char etag[65], dm_error* err
) {
	char tmp[64], md5[33], hdr[64], q[MP_QUERY];
	int rc = tmp_write(tmp, p, n, err);
	if (rc) return rc;
	dm_md5_hex(p, n, md5);
	md5_header(md5, hdr);
	snprintf(q, sizeof q, "partNumber=%d&uploadId=%s", num, qid);
	for (int t = 0; t < 4; t++) {
		if (t) sleep(1u << (t - 1));
		dm_buf c = {0}, out = {0};
		int st = 0;
		long status = 0;
		int64_t sz;
		rc = query_cfg(r, &c, key, q, err);
		if (!rc) rc = cfg(&c, "header", hdr, err);
		const char* extra[] = {"-T", tmp, "-X", "PUT", "-D", "-", "-o", "/dev/null", NULL};
		if (!rc) rc = curl_r2(&c, extra, &out, 1 << 16, &st, err);
		if (!rc) {
			dm_buf_put(&out, "", 1);
			parse_head((char*) out.p, &status, &sz, etag);
		}
		dm_buf_free(&c);
		dm_buf_free(&out);
		if (rc) break;
		if (!st && status == 200 && etag[0]) break;
		rc = dm_err_set(
			err, DM_ESUB, "R2 part %d of %s failed (http %ld, curl exit %d)", num, key, status, st
		);
	}
	unlink(tmp);
	return rc;
}

static void mp_abort(const dm_r2* r, const char* key, const char* qid) {
	dm_buf c = {0}, out = {0};
	dm_error e;
	char q[MP_QUERY];
	int st;
	snprintf(q, sizeof q, "uploadId=%s", qid);
	const char* extra[] = {"-X", "DELETE", "-o", "/dev/null", NULL};
	if (!query_cfg(r, &c, key, q, &e)) curl_r2(&c, extra, &out, 4096, &st, &e);
	dm_buf_free(&c);
	dm_buf_free(&out);
}

// the sidecar <file>.mp keeps an unfinished upload: the key, the upload id, then "part etag" per
// finished part. A restart or a failed part resumes from it instead of uploading every part again
// (at about 5 MB/s a 540 MB pack took an hour, and each daemon restart threw it away)
static int mp_load(
	const char* side, const char* key, char* id, size_t idn, char (*etags)[65], int64_t nparts
) {
	FILE* f = fopen(side, "r");
	if (!f) return 0;
	char line[MP_ID + 512];
	int ok = fgets(line, sizeof line, f) && (line[strcspn(line, "\n")] = 0, !strcmp(line, key)) &&
			 fgets(line, sizeof line, f);
	if (ok) {
		line[strcspn(line, "\n")] = 0;
		ok = line[0] && strlen(line) < idn;
		if (ok) snprintf(id, idn, "%s", line);
	}
	int got = 0;
	while (ok && fgets(line, sizeof line, f)) {
		int num = 0;
		char et[65];
		if (sscanf(line, "%d %64s", &num, et) == 2 && num >= 1 && num <= nparts && !etags[num][0]) {
			snprintf(etags[num], 65, "%s", et);
			got++;
		}
	}
	fclose(f);
	return ok ? got + 1 : 0;
}

static void mp_note(const char* side, const char* fmt, ...) {
	FILE* f = fopen(side, "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
}

// create (or resume from the sidecar), parts, complete. A failed part leaves the upload open for
// the next attempt; a failed complete aborts it so no parts stay billed
static int put_multipart(
	const dm_r2* r, const char* key, const char* file, int64_t size, const char* meta,
	const char* md5_hex, dm_error* err
) {
	int64_t nparts = (size + r->part_bytes - 1) / r->part_bytes;
	if (nparts > 10000)
		return dm_err_set(err, DM_ELIMIT, "%s needs %lld parts", key, (long long) nparts);
	dm_buf c = {0}, out = {0}, xml = {0};
	uint8_t* buf = NULL;
	FILE* f = NULL;
	char qid[MP_ID * 3 + 1] = "", h[128], tmp[64] = "", side[PATH_MAX + 4];
	char (*etags)[65] = calloc((size_t) nparts + 1, sizeof *etags);
	if (!etags) return dm_err_set(err, DM_ENOMEM, "out of memory");
	snprintf(side, sizeof side, "%s.mp", file);
	int st = 0, rc = DM_OK, fresh = 0, keep_open = 0;
	char id[MP_ID] = "";
	if (!mp_load(side, key, id, sizeof id, etags, nparts)) {
	create:
		fresh = 1;
		memset(etags, 0, ((size_t) nparts + 1) * sizeof *etags);
		unlink(side);
		dm_buf_free(&c);
		out.n = 0;
		snprintf(h, sizeof h, "x-amz-meta-content-md5: %s", md5_hex);
		rc = query_cfg(r, &c, key, "uploads", err);
		if (!rc) rc = cfg(&c, "header", "Content-Type: application/octet-stream", err);
		if (!rc) rc = cfg(&c, "header", h, err);
		if (!rc) rc = meta_cfg(&c, meta, err);
		const char* create[] = {"-X", "POST", "--data-binary", "", NULL};
		if (!rc) rc = curl_r2(&c, create, &out, 1 << 16, &st, err);
		if (rc) goto done;
		dm_buf_put(&out, "", 1);
		const char *a = strstr((char*) out.p, "<UploadId>"),
				   *b = a ? strstr(a, "</UploadId>") : NULL;
		if (st || !a || !b || b - a - 10 >= MP_ID) {
			const char* code = strstr((char*) out.p, "<Code>");
			rc = dm_err_set(
				err, DM_ESUB, "R2 multipart create failed for %s (curl exit %d, %s%.40s)", key, st,
				a && b ? "upload id too long" : "no upload id", code ? code : ""
			);
			goto done;
		}
		memcpy(id, a + 10, (size_t) (b - a - 10)), id[b - a - 10] = 0;
		mp_note(side, "%s\n%s\n", key, id);
	}
	url_esc(id, qid, sizeof qid);

	if (f) fclose(f);
	f = fopen(file, "rb");
	if (!buf) buf = malloc((size_t) r->part_bytes);
	if (!f || !buf) {
		rc = dm_err_set(err, f ? DM_ENOMEM : DM_EIO, "cannot read %s", file);
		goto done;
	}
	xml.n = 0;
	dm_buf_printf(&xml, "<CompleteMultipartUpload>");
	for (int i = 1; i <= nparts; i++) {
		size_t want = i < nparts ? (size_t) r->part_bytes
								 : (size_t) (size - (int64_t) (i - 1) * r->part_bytes);
		if (etags[i][0]) {
			if (fseeko(f, (off_t) want, SEEK_CUR)) {
				rc = dm_err_set(err, DM_EIO, "cannot seek in %s at part %d", file, i);
				goto done;
			}
			dm_buf_printf(
				&xml, "<Part><PartNumber>%d</PartNumber><ETag>\"%s\"</ETag></Part>", i, etags[i]
			);
			continue;
		}
		size_t n = fread(buf, 1, (size_t) r->part_bytes, f);
		if (!n || (i < nparts && n != (size_t) r->part_bytes)) {
			rc = dm_err_set(err, DM_EIO, "short read in %s at part %d", file, i);
			goto done;
		}
		char etag[65] = "";
		if ((rc = mp_part(r, key, qid, i, buf, n, etag, err))) {
			// a resumed id the store no longer knows starts over once; any other failure keeps the
			// upload open for the next attempt
			if (!fresh && strstr(err->msg, "http 404")) goto create;
			keep_open = 1;
			goto done;
		}
		snprintf(etags[i], 65, "%s", etag);
		mp_note(side, "%d %s\n", i, etag);
		dm_buf_printf(&xml, "<Part><PartNumber>%d</PartNumber><ETag>\"%s\"</ETag></Part>", i, etag);
	}
	dm_buf_printf(&xml, "</CompleteMultipartUpload>");
	if ((rc = tmp_write(tmp, xml.p, xml.n, err))) goto done;
	char q[MP_QUERY], body[600];
	snprintf(q, sizeof q, "uploadId=%s", qid);
	snprintf(body, sizeof body, "@%s", tmp);
	dm_buf_free(&c);
	out.n = 0;
	rc = query_cfg(r, &c, key, q, err);
	if (!rc) rc = cfg(&c, "header", "Content-Type: application/xml", err);
	const char* complete[] = {"-X", "POST", "--data-binary", body, NULL};
	if (!rc) rc = curl_r2(&c, complete, &out, 1 << 16, &st, err);
	if (rc) goto done;
	dm_buf_put(&out, "", 1);
	// S3 can answer 200 with an <Error> body, so the result element is what counts
	const char* res = (const char*) out.p;
	if (st || !strstr(res, "CompleteMultipartUploadResult") || strstr(res, "<Error>"))
		rc =
			dm_err_set(err, DM_ESUB, "R2 multipart complete failed for %s (curl exit %d)", key, st);
done:
	if (rc && qid[0] && !keep_open) {
		mp_abort(r, key, qid);
		unlink(side);
	}
	if (!rc) unlink(side);
	free(etags);
	if (tmp[0]) unlink(tmp);
	if (f) fclose(f);
	free(buf);
	dm_buf_free(&c);
	dm_buf_free(&out);
	dm_buf_free(&xml);
	return rc;
}

// #endregion

// PUT with Content-MD5 and x-amz-meta-* labels, then HEAD: size and ETag must match. Above
// multipart_min the file goes up in parts with a Content-MD5 each and the object carries the whole
// file's md5 as x-amz-meta-content-md5; its ETag is not an md5, so only the size is compared
int dm_r2_put_verified(
	const dm_r2* r, const char* key, const char* file, const char* meta, char md5_hex[33],
	dm_error* err
) {
	if (!key_ok(r, key)) return dm_err_set(err, DM_EINVAL, "bad object key");
	int rc = dm_md5_file(file, md5_hex, err);
	if (rc) return rc;
	struct stat sb;
	if (stat(file, &sb)) return dm_err_set(err, DM_EIO, "stat %s: %s", file, strerror(errno));
	int multi = r->multipart_min > 0 && r->part_bytes > 0 && sb.st_size > r->multipart_min;

	dm_buf cfgb = {0}, out = {0};
	if (multi) {
		if ((rc = put_multipart(r, key, file, (int64_t) sb.st_size, meta, md5_hex, err))) goto done;
	}
	else {
		char hdr[64];
		md5_header(md5_hex, hdr);
		if ((rc = base_cfg(r, &cfgb, key, err))) goto done;
		if ((rc = cfg(&cfgb, "header", hdr, err))) goto done;
		if ((rc = meta_cfg(&cfgb, meta, err))) goto done;
		const char* extra[] = {"-T",        file, "-X",           "PUT", "-o",
							   "/dev/null", "-w", "%{http_code}", NULL};
		int st = 0;
		rc = curl_r2(&cfgb, extra, &out, 4096, &st, err);
		if (rc) goto done;
		long code = out.p ? strtol((char*) out.p, NULL, 10) : 0;
		if (st || (code != 200 && code != 201)) {
			rc = dm_err_set(
				err, DM_ESUB, "R2 PUT failed for %s (http %ld, curl exit %d)", key, code, st
			);
			goto done;
		}
	}
	int64_t size = -1;
	char etag[65];
	if ((rc = dm_r2_head(r, key, &size, etag, err))) goto done;
	if (size != (int64_t) sb.st_size || (!multi && strcasecmp(etag, md5_hex))) {
		rc = dm_err_set(
			err, DM_EIO, "R2 verify failed for %s: size %lld, etag %s", key, (long long) size, etag
		);
	}
done:
	dm_buf_free(&cfgb);
	dm_buf_free(&out);
	return rc;
}

// ranged GET of one object range into out (appended)
int dm_r2_get_range(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, dm_buf* out, dm_error* err
) {
	return dm_r2_get_range_rate(r, key, off, len, 0, out, err);
}

int dm_r2_get_range_rate(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, int64_t rate, dm_buf* out,
	dm_error* err
) {
	if (!key_ok(r, key)) return dm_err_set(err, DM_EINVAL, "bad object key");
	if (!len) return DM_OK;
	dm_buf cfgb = {0}, body = {0};
	int rc = base_cfg(r, &cfgb, key, err);
	if (rc) goto done;
	char range[96];
	snprintf(
		range, sizeof range, "Range: bytes=%llu-%llu", (unsigned long long) off,
		(unsigned long long) (off + len - 1)
	);
	if ((rc = cfg(&cfgb, "header", range, err))) goto done;
	if (rate > 0) {
		char rs[32];
		snprintf(rs, sizeof rs, "%lld", (long long) rate);
		if ((rc = cfg(&cfgb, "limit-rate", rs, err))) goto done;
	}
	const char* extra[] = {"-f", NULL};
	// a dropped connection or a failed lookup (curl exit 6, 52, 56) skipped pool snapshots for
	// good; each try starts the range over
	for (int t = 0; t < R2_GET_TRIES; t++) {
		if (t) {
			if (dm_stop_flag) break;
			sleep(r->retry_s ? (unsigned) r->retry_s << (t - 1) : 0);
		}
		body.n = 0;
		int st = 0;
		rc = curl_r2(&cfgb, extra, &body, (size_t) len + 1, &st, err);
		if (rc) break;
		if (st)
			rc = dm_err_set(err, DM_ESUB, "R2 range GET failed for %s (curl exit %d)", key, st);
		else if (body.n != len)
			rc = dm_err_set(
				err, DM_EIO, "R2 range for %s returned %zu of %llu bytes", key, body.n,
				(unsigned long long) len
			);
		if (!rc) break;
	}
	if (rc) goto done;
	rc = dm_buf_put(out, body.p, body.n) ? dm_err_set(err, DM_ENOMEM, "out of memory") : DM_OK;
done:
	dm_buf_free(&cfgb);
	dm_buf_free(&body);
	return rc;
}

// #endregion
