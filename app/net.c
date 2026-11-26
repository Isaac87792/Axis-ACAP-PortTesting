/*
 * net.c: allowed networks, name lookup, and small socket helpers.
 * The allowed networks are the only addresses Port Testing talks to or answers.
 */
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include "pt.h"

typedef struct {
	int family;           /* AF_INET or AF_INET6 */
	uint8_t lo[16], hi[16];
} Range;

static GMutex netLock;
static GArray* ranges = NULL;   /* of Range, under netLock */

static gboolean parse_addr(const char* s, int* family, uint8_t out[16]) {
	memset(out, 0, 16);
	if (inet_pton(AF_INET, s, out) == 1) { *family = AF_INET; return TRUE; }
	if (inet_pton(AF_INET6, s, out) == 1) {
		/* an IPv4-mapped IPv6 address counts as the IPv4 address */
		static const uint8_t mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
		if (memcmp(out, mapped, 12) == 0) { memmove(out, out + 12, 4); memset(out + 4, 0, 12); *family = AF_INET; return TRUE; }
		*family = AF_INET6;
		return TRUE;
	}
	return FALSE;
}

/* One entry: a.b.c.d, a.b.c.d/n, a.b.c.d-e.f.g.h, or the IPv6 forms of the first two */
static gboolean parse_range(const char* text, Range* r, gchar** why) {
	gchar* t = g_strstrip(g_strdup(text));
	gboolean ok = FALSE;
	char* dash = strchr(t, '-');
	char* slash = strchr(t, '/');
	int bytes;
	if (dash && !slash) {
		*dash = 0;
		gchar* a = g_strstrip(t);
		gchar* b = g_strstrip(dash + 1);
		int fa, fb;
		if (parse_addr(a, &fa, r->lo) && parse_addr(b, &fb, r->hi) && fa == fb) {
			bytes = fa == AF_INET ? 4 : 16;
			r->family = fa;
			ok = memcmp(r->lo, r->hi, bytes) <= 0;
			if (!ok) *why = g_strdup_printf("'%s': the first address is after the last.", text);
		} else *why = g_strdup_printf("'%s' is not a range of two addresses.", text);
	} else if (slash) {
		*slash = 0;
		char* end = NULL;
		long n = strtol(slash + 1, &end, 10);
		int f;
		if (!parse_addr(t, &f, r->lo) || !end || *end || slash[1] == 0) {
			*why = g_strdup_printf("'%s' is not a network such as 10.0.0.0/8.", text);
		} else {
			int bits = f == AF_INET ? 32 : 128;
			if (n < 0 || n > bits) *why = g_strdup_printf("'%s': the number after / must be 0 to %d.", text, bits);
			else {
				r->family = f;
				memcpy(r->hi, r->lo, 16);
				bytes = bits / 8;
				for (int i = 0; i < bytes; i++) {
					int keep = (int)n - i * 8;
					uint8_t mask = keep >= 8 ? 0xff : keep <= 0 ? 0 : (uint8_t)(0xff << (8 - keep));
					r->lo[i] &= mask;
					r->hi[i] = r->lo[i] | (uint8_t)~mask;
				}
				ok = TRUE;
			}
		}
	} else {
		int f;
		if (parse_addr(t, &f, r->lo)) { r->family = f; memcpy(r->hi, r->lo, 16); ok = TRUE; }
		else *why = g_strdup_printf("'%s' is not an address, a network (10.0.0.0/8) or a range (10.0.0.1-10.0.0.50).", text);
	}
	g_free(t);
	return ok;
}

static GArray* parse_all(const char* text, gchar** why) {
	GArray* list = g_array_new(FALSE, FALSE, sizeof(Range));
	gchar** parts = g_strsplit_set(text ? text : "", ",;\n", -1);
	for (int i = 0; parts[i]; i++) {
		gchar* p = g_strstrip(parts[i]);
		if (!*p) continue;
		Range r;
		if (!parse_range(p, &r, why)) { g_array_free(list, TRUE); list = NULL; break; }
		g_array_append_val(list, r);
		if (list->len > 64) { *why = g_strdup("at most 64 networks."); g_array_free(list, TRUE); list = NULL; break; }
	}
	g_strfreev(parts);
	if (list && list->len == 0) { *why = g_strdup("give at least one network."); g_array_free(list, TRUE); list = NULL; }
	return list;
}

gchar* pt_networks_check(const char* text) {
	gchar* why = NULL;
	GArray* list = parse_all(text, &why);
	if (list) g_array_free(list, TRUE);
	return list ? NULL : (why ? why : g_strdup("the networks could not be read."));
}

void pt_networks_set(const char* text) {
	gchar* why = NULL;
	GArray* list = parse_all(text, &why);
	g_free(why);
	if (!list) return;   /* keep the last good list */
	g_mutex_lock(&netLock);
	if (ranges) g_array_free(ranges, TRUE);
	ranges = list;
	g_mutex_unlock(&netLock);
}

gboolean pt_allowed(const char* ip) {
	int f;
	uint8_t a[16];
	if (!ip || !parse_addr(ip, &f, a)) return FALSE;
	int bytes = f == AF_INET ? 4 : 16;
	gboolean ok = FALSE;
	g_mutex_lock(&netLock);
	for (guint i = 0; ranges && i < ranges->len && !ok; i++) {
		Range* r = &g_array_index(ranges, Range, i);
		if (r->family == f && memcmp(a, r->lo, bytes) >= 0 && memcmp(a, r->hi, bytes) <= 0) ok = TRUE;
	}
	g_mutex_unlock(&netLock);
	return ok;
}

gboolean pt_good_address_text(const char* s) {
	if (!s || !*s || strlen(s) > 253) return FALSE;
	for (; *s; s++) if (!g_ascii_isalnum(*s) && *s != '.' && *s != '-' && *s != ':') return FALSE;
	return TRUE;
}

gchar* pt_resolve(const char* host, gchar** why) {
	if (!pt_good_address_text(host)) { *why = g_strdup("Not an address or a name"); return NULL; }
	int f;
	uint8_t a[16];
	if (parse_addr(host, &f, a)) {
		char buf[INET6_ADDRSTRLEN];
		inet_ntop(f, a, buf, sizeof(buf));
		return g_strdup(buf);
	}
	struct addrinfo hints = { 0 }, *res = NULL;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	int rc = getaddrinfo(host, NULL, &hints, &res);
	if (rc != 0 || !res) { *why = g_strdup_printf("The name %s was not found", host); return NULL; }
	gchar* found = NULL;
	for (int pass = 0; pass < 2 && !found; pass++) {
		for (struct addrinfo* p = res; p && !found; p = p->ai_next) {
			char buf[INET6_ADDRSTRLEN];
			if (pass == 0 && p->ai_family == AF_INET) {
				inet_ntop(AF_INET, &((struct sockaddr_in*)p->ai_addr)->sin_addr, buf, sizeof(buf));
				found = g_strdup(buf);
			} else if (pass == 1 && p->ai_family == AF_INET6) {
				inet_ntop(AF_INET6, &((struct sockaddr_in6*)p->ai_addr)->sin6_addr, buf, sizeof(buf));
				found = g_strdup(buf);
			}
		}
	}
	freeaddrinfo(res);
	if (!found) *why = g_strdup_printf("The name %s has no address", host);
	return found;
}

double pt_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static socklen_t fill_sockaddr(const char* ip, int port, struct sockaddr_storage* ss) {
	memset(ss, 0, sizeof(*ss));
	struct sockaddr_in* s4 = (struct sockaddr_in*)ss;
	struct sockaddr_in6* s6 = (struct sockaddr_in6*)ss;
	if (inet_pton(AF_INET, ip, &s4->sin_addr) == 1) { s4->sin_family = AF_INET; s4->sin_port = htons(port); return sizeof(*s4); }
	if (inet_pton(AF_INET6, ip, &s6->sin6_addr) == 1) { s6->sin6_family = AF_INET6; s6->sin6_port = htons(port); return sizeof(*s6); }
	return 0;
}

int pt_tcp_connect(const char* ip, int port, int timeoutMs, double* tookMs, gchar** why, int* refused) {
	struct sockaddr_storage ss;
	socklen_t len = fill_sockaddr(ip, port, &ss);
	if (refused) *refused = 0;
	if (!len) { *why = g_strdup("Not an address"); return -1; }
	int fd = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) { *why = g_strdup_printf("No socket: %s", g_strerror(errno)); return -1; }
	double t0 = pt_now_ms();
	int rc = connect(fd, (struct sockaddr*)&ss, len);
	if (rc != 0 && errno == EINPROGRESS) {
		struct pollfd p = { fd, POLLOUT, 0 };
		rc = poll(&p, 1, timeoutMs);
		if (rc == 0) { close(fd); *why = g_strdup_printf("No answer in %d s", (timeoutMs + 500) / 1000); return -1; }
		int err = 0;
		socklen_t el = sizeof(err);
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
		if (rc < 0 || err) {
			int e = rc < 0 ? errno : err;
			close(fd);
			if (e == ECONNREFUSED) { if (refused) *refused = 1; *why = g_strdup("Refused"); }
			else if (e == EHOSTUNREACH || e == ENETUNREACH) *why = g_strdup("No route to that address");
			else if (e == ETIMEDOUT) *why = g_strdup_printf("No answer in %d s", (timeoutMs + 500) / 1000);
			else *why = g_strdup(g_strerror(e));
			return -1;
		}
	} else if (rc != 0) {
		int e = errno;
		close(fd);
		if (e == ECONNREFUSED) { if (refused) *refused = 1; *why = g_strdup("Refused"); }
		else *why = g_strdup(g_strerror(e));
		return -1;
	}
	if (tookMs) *tookMs = pt_now_ms() - t0;
	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

int pt_line_write(int fd, const char* line) {
	gchar* l = g_strconcat(line, "\n", NULL);
	size_t n = strlen(l), done = 0;
	while (done < n) {
		ssize_t w = send(fd, l + done, n - done, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { g_free(l); return -1; }
		done += (size_t)w;
	}
	g_free(l);
	return 0;
}

gchar* pt_line_read(int fd, int timeoutMs, char* buf, size_t bufLen, size_t* have) {
	double until = pt_now_ms() + timeoutMs;
	for (;;) {
		char* nl = memchr(buf, '\n', *have);
		if (nl) {
			gchar* line = g_strndup(buf, nl - buf);
			size_t used = (nl - buf) + 1;
			memmove(buf, buf + used, *have - used);
			*have -= used;
			if (*line && line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
			return line;
		}
		if (*have >= bufLen) return NULL;   /* too long */
		int left = (int)(until - pt_now_ms());
		if (left <= 0) return NULL;
		struct pollfd p = { fd, POLLIN, 0 };
		int rc = poll(&p, 1, left);
		if (rc < 0 && errno == EINTR) continue;
		if (rc <= 0) return NULL;
		ssize_t r = recv(fd, buf + *have, bufLen - *have, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return NULL;
		*have += (size_t)r;
	}
}
