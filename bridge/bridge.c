/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Linux Development Bridge server. See bridge.h.
 *
 * Protocol inside TLS, one request at a time:
 *   request : "<CMD> <arg>...\n"   (args percent-encoded, no spaces)
 *   reply   : "OK <n>\n" followed by n bytes, or "ERR <text>\n"
 *   PUT sends "PUT <path> <n> <sha256hex>\n" then n bytes.
 * Commands: PAIR (pairing session only), INFO, LS, GET, PUT, LOG, EXEC, BYE.
 * Paths: "app/<rel>" -> app_dir, "diag/<rel>" -> diag_dir; nothing else.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/platform_util.h>

#include "bridge.h"
#include "nx2diag.h"
#include "nx2host.h"

static struct {
	const struct nx2_bridge_ops *ops;
	char app[160], diag[160], keyfile[200];
	volatile int run;
	int started;   /* thread running or ended on its own, not yet joined */
	int lsock, bsock;
	uint64_t deadline_ns;
	unsigned char key[32];
	int paired;
	unsigned char pair_secret[16];
	char pair_code[32];
	char state[160];
	nx2h_thread_t thread;
	mbedtls_ctr_drbg_context drbg;
	uint64_t sessions, commands;
} B;

static const int suites[] = { MBEDTLS_TLS_ECDHE_PSK_WITH_CHACHA20_POLY1305_SHA256, 0 };

static int entropy(void *ctx, unsigned char *out, size_t len)
{
	(void)ctx;
	nx2h_random(out, len);
	return 0;
}

static void base32(const unsigned char *in, size_t n, char *out)
{
	static const char a[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";   /* no I, O, 0, 1 */
	uint32_t buf = 0;
	int bits = 0, o = 0;
	for (size_t i = 0; i < n; i++) {
		buf = (buf << 8) | in[i];
		bits += 8;
		while (bits >= 5) {
			out[o++] = a[(buf >> (bits - 5)) & 31];
			bits -= 5;
		}
	}
	if (bits)
		out[o++] = a[(buf << (5 - bits)) & 31];
	out[o] = 0;
}

static int load_key(void)
{
	FILE *f = fopen(B.keyfile, "rb");
	if (!f)
		return 0;
	int ok = fread(B.key, 1, 32, f) == 32;
	fclose(f);
	return ok;
}

static int save_key(void)
{
	char part[220];
	snprintf(part, sizeof(part), "%s.part", B.keyfile);
	FILE *f = fopen(part, "wb");
	if (!f)
		return -1;
	int ok = fwrite(B.key, 1, 32, f) == 32;
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	if (!ok || rename(part, B.keyfile))
		return -1;
	return 0;
}

int nx2_bridge_revoke(void)
{
	mbedtls_platform_zeroize(B.key, sizeof(B.key));
	B.paired = 0;
	int rc = remove(B.keyfile);
	NX2_LOGW(BRIDGE, 13020, "pairing revoked at the console");
	return rc;
}

int nx2_bridge_paired(void) { return B.paired; }
const char *nx2_bridge_pairing_code(void) { return B.run && !B.paired ? B.pair_code : NULL; }
const char *nx2_bridge_state(void) { return B.state; }

static int psk_cb(void *ctx, mbedtls_ssl_context *ssl, const unsigned char *id, size_t idlen)
{
	(void)ctx;
	if (idlen == 6 && !memcmp(id, "nx2dev", 6) && B.paired)
		return mbedtls_ssl_set_hs_psk(ssl, B.key, 32);
	if (idlen == 7 && !memcmp(id, "nx2pair", 7) && !B.paired)
		return mbedtls_ssl_set_hs_psk(ssl, B.pair_secret, 16);
	return -1;
}

/* ---- paths: only NX2Linux's own directories ---- */
static int resolve(const char *rel, char *out, size_t n)
{
	const char *root, *rest;
	if (!strncmp(rel, "app/", 4) || !strcmp(rel, "app")) {
		root = B.app;
		rest = rel + 3;
	} else if (!strncmp(rel, "diag/", 5) || !strcmp(rel, "diag")) {
		root = B.diag;
		rest = rel + 4;
	} else {
		return -1;
	}
	if (*rest == '/')
		rest++;
	for (const char *p = rest; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 0x20 || c == '\\' || c == ':' || c == 0x7f)
			return -1;
		if (c == '/' && (p[1] == '/' || p[1] == 0))
			return -1;
	}
	/* no ".." or "." segment anywhere */
	for (const char *seg = rest; *seg;) {
		const char *e = strchr(seg, '/');
		size_t l = e ? (size_t)(e - seg) : strlen(seg);
		if ((l == 1 && seg[0] == '.') || (l == 2 && seg[0] == '.' && seg[1] == '.'))
			return -1;
		seg += l + (e ? 1 : 0);
	}
	if ((size_t)snprintf(out, n, "%s%s%s", root, *rest ? "/" : "", rest) >= n)
		return -1;
	return 0;
}

static void pct_decode(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (*s == '%' && s[1] && s[2]) {
			char h[3] = { s[1], s[2], 0 };
			*o++ = (char)strtol(h, NULL, 16);
			s += 2;
		} else {
			*o++ = *s;
		}
	}
	*o = 0;
}

/* ---- TLS I/O ---- */
static int wr(mbedtls_ssl_context *ssl, const void *p, size_t n)
{
	const unsigned char *b = p;
	while (n) {
		int r = mbedtls_ssl_write(ssl, b, n);
		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (r <= 0)
			return -1;
		b += r;
		n -= (size_t)r;
	}
	return 0;
}

static int rd_exact(mbedtls_ssl_context *ssl, void *p, size_t n)
{
	unsigned char *b = p;
	while (n) {
		int r = mbedtls_ssl_read(ssl, b, n);
		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (r <= 0)
			return -1;
		b += r;
		n -= (size_t)r;
	}
	return 0;
}

static int rd_line(mbedtls_ssl_context *ssl, char *line, size_t n)
{
	size_t o = 0;
	while (o + 1 < n) {
		unsigned char c;
		if (rd_exact(ssl, &c, 1))
			return -1;
		if (c == '\n')
			break;
		line[o++] = (char)c;
	}
	line[o] = 0;
	return (int)o;
}

static int reply_ok(mbedtls_ssl_context *ssl, const void *p, size_t n)
{
	char h[32];
	int l = snprintf(h, sizeof(h), "OK %zu\n", n);
	return wr(ssl, h, (size_t)l) || (n && wr(ssl, p, n)) ? -1 : 0;
}

static int reply_err(mbedtls_ssl_context *ssl, const char *msg)
{
	char h[200];
	int l = snprintf(h, sizeof(h), "ERR %s\n", msg);
	return wr(ssl, h, (size_t)l);
}

static int send_file(mbedtls_ssl_context *ssl, const char *path, long off)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return reply_err(ssl, "not found");
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	if (off < 0 || off > size)
		off = size;
	fseek(f, off, SEEK_SET);
	char h[32];
	int l = snprintf(h, sizeof(h), "OK %ld\n", size - off);
	if (wr(ssl, h, (size_t)l)) {
		fclose(f);
		return -1;
	}
	static unsigned char buf[16384];
	size_t r;
	while ((r = fread(buf, 1, sizeof(buf), f)) > 0)
		if (wr(ssl, buf, r)) {
			fclose(f);
			return -1;
		}
	fclose(f);
	return 0;
}

static void hex(const unsigned char *in, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", in[i]);
}

static int put_file(mbedtls_ssl_context *ssl, const char *path, unsigned long long size, const char *want)
{
	char part[400];
	snprintf(part, sizeof(part), "%s.part", path);
	char dir[400];
	snprintf(dir, sizeof(dir), "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl) {
		*sl = 0;
		mkdir(dir, 0755);
	}
	FILE *f = fopen(part, "wb");
	mbedtls_sha256_context sh;
	mbedtls_sha256_init(&sh);
	mbedtls_sha256_starts_ret(&sh, 0);
	static unsigned char buf[16384];
	unsigned long long left = size;
	int ok = f != NULL;
	while (left) {
		size_t n = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
		if (rd_exact(ssl, buf, n)) {
			if (f)
				fclose(f);
			remove(part);
			return -1;   /* connection gone */
		}
		mbedtls_sha256_update_ret(&sh, buf, n);
		if (ok && fwrite(buf, 1, n, f) != n)
			ok = 0;
		left -= n;
	}
	unsigned char got[32];
	char gothex[65];
	mbedtls_sha256_finish_ret(&sh, got);
	hex(got, 32, gothex);
	if (f) {
		fflush(f);
		fsync(fileno(f));
		fclose(f);
	}
	if (!ok) {
		remove(part);
		return reply_err(ssl, "write failed");
	}
	if (strcmp(gothex, want)) {
		remove(part);
		NX2_LOGW(BRIDGE, 13031, "PUT %s: SHA-256 mismatch, discarded", path);
		return reply_err(ssl, "sha256 mismatch");
	}
	/* FAT cannot rename over a file: move the old one aside first and put
	 * it back if the new one cannot take its place */
	char old[600];
	snprintf(old, sizeof(old), "%s.old", path);
	struct stat ob;
	int had = !stat(path, &ob);
	if (had)   /* a .old left by an earlier failed restore is only dropped when the target exists */
		remove(old);
	if (had && rename(path, old)) {
		remove(part);
		return reply_err(ssl, "target busy");
	}
	if (rename(part, path)) {
		remove(part);
		if (had && rename(old, path)) {
			NX2_LOGE(BRIDGE, 13033, "PUT %s: replace and restore failed, previous file kept as .old", path);
			return reply_err(ssl, "rename failed; previous file kept as <name>.old");
		}
		return reply_err(ssl, "rename failed");
	}
	if (had)
		remove(old);
	NX2_LOGI(BRIDGE, 13030, "PUT %s %llu bytes sha256 %.16s ok", path, size, gothex);
	return reply_ok(ssl, gothex, 64);
}

static int list_dir(mbedtls_ssl_context *ssl, const char *path)
{
	DIR *d = opendir(path);
	if (!d)
		return reply_err(ssl, "not a directory");
	static char out[32768];
	size_t o = 0;
	struct dirent *de;
	while ((de = readdir(d)) && o < sizeof(out) - 300) {
		if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2])))
			continue;
		char p[600];
		struct stat sb;
		snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
		if (stat(p, &sb))
			continue;
		o += (size_t)snprintf(out + o, sizeof(out) - o, "%c %lld %s\n", S_ISDIR(sb.st_mode) ? 'd' : 'f',
				      (long long)sb.st_size, de->d_name);
	}
	closedir(d);
	return reply_ok(ssl, out, o);
}

static int info(mbedtls_ssl_context *ssl)
{
	static char out[4096];
	const struct nx2h_info *hi = nx2h_info();
	struct nx2h_stats st;
	nx2h_stats(&st);
	int o = snprintf(out, sizeof(out),
			 "app=NX2Linux\nversion=%s\nbuild=%s\nhost_title=%s\nprofile=%s\nmem_total_mib=%llu\n"
			 "nx2_mem_used_mib=%llu\nsysres_used_kib=%llu\nsysres_total_kib=%llu\nimages=%d\nthreads=%d\n"
			 "data_anywhere=%d\nsession=%s\n",
			 NX2_VERSION, NX2_BUILD_ID, hi->host_title, hi->profile, (unsigned long long)(hi->mem_total >> 20),
			 (unsigned long long)(st.mem_used >> 20), (unsigned long long)(st.sysres_used >> 10),
			 (unsigned long long)(hi->sysres_total >> 10), st.image_maps, st.threads, hi->data_anywhere,
			 nx2diag_session_id());
	if (B.ops && B.ops->status_text)
		o += snprintf(out + o, sizeof(out) - (size_t)o, "%s", B.ops->status_text());
	return reply_ok(ssl, out, (size_t)o);
}

/* one TLS connection; returns when it ends */
static void serve(int fd, const char *peer)
{
	mbedtls_ssl_config conf;
	mbedtls_ssl_context ssl;
	mbedtls_net_context net = { fd };
	mbedtls_ssl_config_init(&conf);
	mbedtls_ssl_init(&ssl);
	int pairing = !B.paired;
	if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT))
		goto out;
	mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &B.drbg);
	mbedtls_ssl_conf_ciphersuites(&conf, suites);
	mbedtls_ssl_conf_min_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
	mbedtls_ssl_conf_psk_cb(&conf, psk_cb, NULL);
	mbedtls_ssl_conf_read_timeout(&conf, 30000);
	if (mbedtls_ssl_setup(&ssl, &conf))
		goto out;
	mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, NULL, mbedtls_net_recv_timeout);
	int r;
	while ((r = mbedtls_ssl_handshake(&ssl)) != 0) {
		if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
			NX2_LOGW(BRIDGE, 13010, "handshake from %s refused (%#x)", peer, -r);
			goto out;
		}
	}
	B.sessions++;
	NX2_LOGI(BRIDGE, 13011, "%s session from %s", pairing ? "pairing" : "authenticated", peer);
	char line[1024];
	while (B.run && rd_line(&ssl, line, sizeof(line)) >= 0) {
		char *argv[5] = { 0 };
		int argc = 0;
		for (char *t = strtok(line, " "); t && argc < 5; t = strtok(NULL, " "))
			argv[argc++] = t;
		if (!argc)
			continue;
		for (int i = 1; i < argc; i++)
			pct_decode(argv[i]);
		B.commands++;
		NX2_LOGI(BRIDGE, 13012, "command %s %s from %s", argv[0], argc > 1 && strcmp(argv[0], "EXEC") ? argv[1] : "",
			 peer);
		char path[400];
		if (pairing) {
			if (!strcmp(argv[0], "PAIR")) {
				mbedtls_ctr_drbg_random(&B.drbg, B.key, 32);
				if (save_key()) {
					reply_err(&ssl, "cannot store key");
					break;
				}
				B.paired = 1;
				mbedtls_platform_zeroize(B.pair_secret, sizeof(B.pair_secret));
				B.pair_code[0] = 0;
				reply_ok(&ssl, B.key, 32);
				NX2_LOGI(BRIDGE, 13013, "paired with %s", peer);
				snprintf(B.state, sizeof(B.state), "paired, waiting for connections");
			} else {
				reply_err(&ssl, "pairing session: only PAIR");
			}
			break;
		}
		if (!strcmp(argv[0], "BYE"))
			break;
		else if (!strcmp(argv[0], "INFO"))
			r = info(&ssl);
		else if (!strcmp(argv[0], "LS") && argc == 2)
			r = resolve(argv[1], path, sizeof(path)) ? reply_err(&ssl, "path not allowed") : list_dir(&ssl, path);
		else if (!strcmp(argv[0], "GET") && argc >= 2)
			r = resolve(argv[1], path, sizeof(path)) ? reply_err(&ssl, "path not allowed")
								 : send_file(&ssl, path, argc > 2 ? atol(argv[2]) : 0);
		else if (!strcmp(argv[0], "LOG"))
			r = send_file(&ssl, nx2diag_session_path(), argc > 1 ? atol(argv[1]) : 0);
		else if (!strcmp(argv[0], "PUT") && argc == 4 && strlen(argv[3]) == 64) {
			if (resolve(argv[1], path, sizeof(path))) {
				/* the data must still be read off the connection */
				reply_err(&ssl, "path not allowed");
				break;
			}
			/* the running program is never overwritten: staged for the next start */
			const char *base = strrchr(argv[1], '/');
			if (base && strstr(base + 1, ".nro") && !strncmp(argv[1], "app/", 4) && !strchr(argv[1] + 4, '/')) {
				snprintf(path, sizeof(path), "%s/update/%s", B.app, base + 1);
				NX2_LOGI(BRIDGE, 13032, "PUT of %s staged as update/%s", argv[1], base + 1);
			}
			r = put_file(&ssl, path, strtoull(argv[2], NULL, 10), argv[3]);
		} else if (!strcmp(argv[0], "EXEC") && argc == 2) {
			if (!B.ops || !B.ops->guest_exec) {
				r = reply_err(&ssl, "Linux not running");
			} else {
				static char out[65536];
				int st = B.ops->guest_exec(argv[1], out, sizeof(out) - 16);
				size_t n = strlen(out);
				n += (size_t)snprintf(out + n, sizeof(out) - n, "\n[status %d]\n", st);
				r = reply_ok(&ssl, out, n);
			}
		} else {
			r = reply_err(&ssl, "unknown command");
		}
		if (r)
			break;
	}
	mbedtls_ssl_close_notify(&ssl);
out:
	mbedtls_ssl_free(&ssl);
	mbedtls_ssl_config_free(&conf);
	close(fd);
}

static void loop(void *arg)
{
	(void)arg;
	uint64_t last_beacon = 0;
	int first = 1;
	while (B.run) {
		uint64_t now = nx2h_monotonic_ns();
		if (now > B.deadline_ns) {
			NX2_LOGI(BRIDGE, 13002, "session time over: the bridge stops");
			break;
		}
		if (now - last_beacon > 2000000000ULL && B.bsock >= 0) {
			char msg[160];
			int l = snprintf(msg, sizeof(msg), "NX2LINUX-DEV %s %s port=%d paired=%d\n", NX2_VERSION, NX2_BUILD_ID,
					 NX2_BRIDGE_PORT, B.paired);
			struct sockaddr_in bc = { .sin_family = AF_INET, .sin_port = htons(NX2_BRIDGE_BEACON_PORT),
						  .sin_addr.s_addr = htonl(INADDR_BROADCAST) };
			if (first)
				NX2_OP(BRIDGE, 13066, "loop: first beacon");
			sendto(B.bsock, msg, (size_t)l, 0, (struct sockaddr *)&bc, sizeof(bc));
			last_beacon = now;
		}
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(B.lsock, &rf);
		struct timeval tv = { 0, 500000 };
		if (first)
			NX2_OP(BRIDGE, 13067, "loop: first select");
		int sr = select(B.lsock + 1, &rf, NULL, NULL, &tv);
		if (first) {
			NX2_OP(BRIDGE, 13068, "loop: select = %d, running", sr);
			first = 0;
		}
		if (sr <= 0)
			continue;
		struct sockaddr_in peer;
		socklen_t pl = sizeof(peer);
		int fd = accept(B.lsock, (struct sockaddr *)&peer, &pl);
		if (fd < 0)
			continue;
		char ps[40];
		snprintf(ps, sizeof(ps), "%s", inet_ntoa(peer.sin_addr));
		serve(fd, ps);
	}
	B.run = 0;
	close(B.lsock);
	if (B.bsock >= 0)
		close(B.bsock);
	snprintf(B.state, sizeof(B.state), "off");
}

int nx2_bridge_start(const struct nx2_bridge_ops *ops, const char *app_dir, const char *diag_dir, int minutes)
{
	if (B.run)
		return 0;
	if (B.started)   /* the last session ended at its deadline: clean it up first */
		nx2_bridge_stop();
	memset(&B.drbg, 0, sizeof(B.drbg));
	B.ops = ops;
	snprintf(B.app, sizeof(B.app), "%s", app_dir);
	snprintf(B.diag, sizeof(B.diag), "%s", diag_dir);
	char bdir[200];
	snprintf(bdir, sizeof(bdir), "%s/bridge", app_dir);
	NX2_OP(BRIDGE, 13060, "start: mkdir %s", bdir);
	mkdir(bdir, 0700);
	snprintf(B.keyfile, sizeof(B.keyfile), "%s/key", bdir);
	NX2_OP(BRIDGE, 13061, "start: ctr_drbg_seed");
	mbedtls_ctr_drbg_init(&B.drbg);
	if (mbedtls_ctr_drbg_seed(&B.drbg, entropy, NULL, (const unsigned char *)"nx2bridge", 9)) {
		mbedtls_ctr_drbg_free(&B.drbg);
		return -1;
	}
	NX2_OP(BRIDGE, 13062, "start: load_key");
	B.paired = load_key();
	if (!B.paired) {
		mbedtls_ctr_drbg_random(&B.drbg, B.pair_secret, 16);
		base32(B.pair_secret, 16, B.pair_code);
	}
	NX2_OP(BRIDGE, 13063, "start: socket/bind/listen port %d", NX2_BRIDGE_PORT);
	B.lsock = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(B.lsock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(NX2_BRIDGE_PORT), .sin_addr.s_addr = INADDR_ANY };
	if (B.lsock < 0 || bind(B.lsock, (struct sockaddr *)&a, sizeof(a)) || listen(B.lsock, 2)) {
		NX2_LOGE(BRIDGE, 13001, "listen on %d failed (errno %d)", NX2_BRIDGE_PORT, errno);
		if (B.lsock >= 0)
			close(B.lsock);
		mbedtls_ctr_drbg_free(&B.drbg);
		mbedtls_platform_zeroize(B.key, sizeof(B.key));
		return -1;
	}
	NX2_OP(BRIDGE, 13064, "start: beacon socket");
	B.bsock = socket(AF_INET, SOCK_DGRAM, 0);
	if (B.bsock >= 0)
		setsockopt(B.bsock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	B.deadline_ns = nx2h_monotonic_ns() + (uint64_t)minutes * 60000000000ULL;
	B.run = 1;
	snprintf(B.state, sizeof(B.state), "%s, port %d, %d min", B.paired ? "paired" : "pairing open",
		 NX2_BRIDGE_PORT, minutes);
	NX2_OP(BRIDGE, 13065, "start: thread");
	if (nx2h_thread_create(&B.thread, loop, NULL, NULL, 128 * 1024, -1)) {
		B.run = 0;
		close(B.lsock);
		if (B.bsock >= 0)
			close(B.bsock);
		B.bsock = -1;
		mbedtls_ctr_drbg_free(&B.drbg);
		mbedtls_platform_zeroize(B.key, sizeof(B.key));
		B.lsock = -1;
		NX2_LOGE(BRIDGE, 13002, "bridge thread not created");
		return -1;
	}
	B.started = 1;
	NX2_LOGI(BRIDGE, 13000, "Development Bridge on, port %d, %d minutes, %s", NX2_BRIDGE_PORT, minutes,
		 B.paired ? "paired" : "pairing open");
	return 0;
}

void nx2_bridge_stop(void)
{
	/* also after the loop ended at its deadline (run already 0): join the
	 * thread and free what the start allocated */
	if (!B.started)
		return;
	B.run = 0;
	nx2h_thread_join(B.thread);
	B.started = 0;
	mbedtls_ctr_drbg_free(&B.drbg);
	mbedtls_platform_zeroize(B.key, sizeof(B.key));
	NX2_LOGI(BRIDGE, 13003, "Development Bridge off (%llu sessions, %llu commands)",
		 (unsigned long long)B.sessions, (unsigned long long)B.commands);
}

/* A new build of the program itself was sent to app/update/<name>: the
 * running file is not replaced while it runs; at the next start it is. */
int nx2_bridge_apply_staged_update(const char *app_dir, const char *nro)
{
	char staged[300], live[300], backup[300];
	snprintf(staged, sizeof(staged), "%s/update/%s", app_dir, nro);
	snprintf(live, sizeof(live), "%s/%s", app_dir, nro);
	snprintf(backup, sizeof(backup), "%s/update/%s.previous", app_dir, nro);
	struct stat sb;
	if (stat(staged, &sb))
		return 0;
	remove(backup);
	if (rename(live, backup)) {
		NX2_LOGE(BRIDGE, 13040, "staged update of %s not applied (current build kept)", nro);
		return -1;
	}
	if (rename(staged, live)) {
		/* put the running build back where the loader looks for it */
		int back = rename(backup, live);
		NX2_LOGE(BRIDGE, 13042, "staged update of %s not applied, previous build %s", nro,
			 back ? "NOT restored: update/<name>.previous" : "restored");
		return -1;
	}
	NX2_LOGI(BRIDGE, 13041, "staged update applied: %s (previous kept as update/%s.previous); active next start",
		 nro, nro);
	return 1;
}
