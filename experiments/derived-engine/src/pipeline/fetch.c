#include "io.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// #region fetch

// percent-encodes the bytes curl refuses in a URL (controls, space, non-ASCII and "<>\^`{|}"); the
// rest, % included, passes through, so an already encoded URL is unchanged. NULL when out of memory
static char* curl_url(const char* url) {
	size_t n = strlen(url);
	char *out = malloc(3 * n + 1), *o = out;
	if (!out) return NULL;
	for (const unsigned char* p = (const unsigned char*) url; *p; p++) {
		if (*p <= 0x20 || *p >= 0x7f || strchr("\"<>\\^`{|}", *p))
			o += sprintf(o, "%%%02X", *p);
		else
			*o++ = (char) *p;
	}
	*o = 0;
	return out;
}

int dm_fetch(const dm_fetch_req* req, dm_fetch_res* res, dm_error* err) {
	memset(res, 0, sizeof *res);
	if (!req || !req->url || !req->dest || !res) return dm_err_set(err, DM_EINVAL, "null argument");
	char* url = curl_url(req->url);
	if (!url) return dm_err_set(err, DM_ENOMEM, "out of memory");
	int locked = 0;
	if (req->take_net_lock) {
		if (mkdir(dm_net_lock_path(), 0700) != 0) {
			free(url);
			return dm_err_set(err, DM_EREFUSE, "net lock held by another project");
		}
		locked = 1;
	}

	char maxs[32], rate[32], tos[32], cto[32];
	snprintf(tos, sizeof tos, "%d", req->timeout_s > 0 ? req->timeout_s : 1800);
	snprintf(cto, sizeof cto, "%s", "20");
	const char* av[32];
	int ac = 0;
	av[ac++] = "curl", av[ac++] = "-sS", av[ac++] = "--fail", av[ac++] = "--location";
	av[ac++] = "--connect-timeout", av[ac++] = cto;
	av[ac++] = "--max-time", av[ac++] = tos;
	av[ac++] = "--retry", av[ac++] = "3", av[ac++] = "--retry-delay", av[ac++] = "5";
	av[ac++] = "-C", av[ac++] = "-";
	av[ac++] = "-o", av[ac++] = req->dest;
	av[ac++] = "-w", av[ac++] = "%{http_code}";
	if (req->max_bytes > 0) {
		snprintf(maxs, sizeof maxs, "%lld", (long long) req->max_bytes);
		av[ac++] = "--max-filesize", av[ac++] = maxs;
	}
	if (req->rate_bytes_s > 0) {
		snprintf(rate, sizeof rate, "%lld", (long long) req->rate_bytes_s);
		av[ac++] = "--limit-rate", av[ac++] = rate;
	}
	av[ac++] = url;
	av[ac] = NULL;

	double t0 = dm_mono();
	int st = 0, rc = DM_OK;
	for (int pass = 0; pass < 2; pass++) {
		dm_buf out = {0};
		dm_run_opts o = {0};
		o.argv = (char* const*) av, o.out = &out, o.stderr_path = "/dev/null";
		o.timeout_ms = (req->timeout_s > 0 ? req->timeout_s : 1800) * 1000 + 30000;
		rc = dm_run_argv(&o, &st, err);
		dm_buf_put(&out, "", 1);
		res->http_status = out.p ? (int) strtol((char*) out.p, NULL, 10) : 0;
		dm_buf_free(&out);
		// exit 33: a server that ignores Range (jsdelivr) answered the resume of an earlier
		// attempt's partial file with 200; 491 items failed for good this way (2026-11-27)
		if (rc || st != 33 || pass || truncate(req->dest, 0) != 0) break;
	}
	free(url);
	if (locked) rmdir(dm_net_lock_path());
	res->seconds = dm_mono() - t0;
	if (rc) return rc;
	if (st == 63)
		return dm_err_set(
			err, DM_ELIMIT, "%s is larger than %lld bytes", req->url, (long long) req->max_bytes
		);
	if (st != 0)
		return dm_err_set(
			err, DM_ESUB, "curl exit %d for %s (http %d)", st, req->url, res->http_status
		);

	struct stat sb;
	if (stat(req->dest, &sb) != 0)
		return dm_err_set(err, DM_EIO, "no file after fetch: %s", strerror(errno));
	res->bytes = (int64_t) sb.st_size;
	if ((rc = dm_sha256_file(req->dest, res->sha256, NULL, err))) return rc;
	return DM_OK;
}

int dm_head_size(const char* url, int64_t* size, dm_error* err) {
	*size = -1;
	const char* av[] = {"curl", "-sS",        "-I", "-L", "--connect-timeout",
						"20",   "--max-time", "60", url,  NULL};
	dm_buf out = {0};
	dm_run_opts o = {0};
	o.argv = (char* const*) av, o.out = &out, o.stderr_path = "/dev/null", o.timeout_ms = 90000;
	int st = 0;
	int rc = dm_run_argv(&o, &st, err);
	if (rc) {
		dm_buf_free(&out);
		return rc;
	}
	if (st != 0) {
		dm_buf_free(&out);
		return dm_err_set(err, DM_ESUB, "HEAD failed for %s (curl exit %d)", url, st);
	}
	dm_buf_put(&out, "", 1);
	// only the last response block counts: a redirect's headers reset the status and length
	long status = 0;
	char* p = (char*) out.p;
	while (p && *p) {
		char* eol = strchr(p, '\n');
		if (eol) *eol = 0;
		if (!strncasecmp(p, "HTTP/", 5)) {
			char* sp = strchr(p, ' ');
			status = sp ? strtol(sp + 1, NULL, 10) : 0;
			*size = -1;
		}
		else if (!strncasecmp(p, "content-length:", 15)) {
			*size = strtoll(p + 15, NULL, 10);
		}
		p = eol ? eol + 1 : NULL;
	}
	dm_buf_free(&out);
	if (status >= 400 || status == 0)
		return dm_err_set(err, DM_ESUB, "HEAD %ld for %s", status, url);
	return DM_OK;
}

// #endregion
