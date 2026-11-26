/*
 * check.c: the instant port check. Does an address answer on a port, from this camera?
 *
 * TCP: open a connection and close it at once (nothing is sent). Open, Refused, or No answer in 2 s.
 * UDP to a camera on the Cameras tab: it is asked over the signed control port to echo on that UDP port
 * for 5 s, to this camera's address only; then a datagram goes there and its echo is timed.
 * UDP to anything else: a datagram goes there; an ICMP "port unreachable" shows as Closed, silence as
 * "No answer (open or dropped)", since UDP gives no answer of its own.
 * Only addresses in the allowed networks can be checked, one check at a time, at most 10 tries.
 */
#include <string.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "pt.h"
#include "kit.h"

static GMutex checkLock;      /* one check at a time */
static volatile int echoes = 0;

static socklen_t to_addr(const char* ip, int port, struct sockaddr_storage* ss) {
	memset(ss, 0, sizeof(*ss));
	struct sockaddr_in* s4 = (struct sockaddr_in*)ss;
	struct sockaddr_in6* s6 = (struct sockaddr_in6*)ss;
	if (inet_pton(AF_INET, ip, &s4->sin_addr) == 1) { s4->sin_family = AF_INET; s4->sin_port = htons(port); return sizeof(*s4); }
	if (inet_pton(AF_INET6, ip, &s6->sin6_addr) == 1) { s6->sin6_family = AF_INET6; s6->sin6_port = htons(port); return sizeof(*s6); }
	return 0;
}

/* One UDP try: 1 echo came back, 0 no answer, -1 closed (ICMP), -2 could not send */
static int udp_try(const char* ip, int port, const char* payload, double* took) {
	struct sockaddr_storage ss;
	socklen_t len = to_addr(ip, port, &ss);
	if (!len) return -2;
	int fd = socket(ss.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -2;
	int rc = 0;
	if (connect(fd, (struct sockaddr*)&ss, len) != 0) { close(fd); return -2; }
	double t0 = pt_now_ms();
	if (send(fd, payload, strlen(payload), 0) < 0) { close(fd); return errno == ECONNREFUSED ? -1 : -2; }
	while (pt_now_ms() - t0 < 2000) {
		struct pollfd p = { fd, POLLIN, 0 };
		int left = (int)(2000 - (pt_now_ms() - t0));
		if (poll(&p, 1, left > 0 ? left : 0) <= 0) break;
		char buf[256];
		ssize_t r = recv(fd, buf, sizeof(buf) - 1, 0);
		if (r < 0 && errno == ECONNREFUSED) { rc = -1; break; }
		if (r > 0) {
			buf[r] = 0;
			if (strcmp(buf, payload) == 0) { rc = 1; *took = pt_now_ms() - t0; break; }
		}
	}
	close(fd);
	return rc;
}

cJSON* pt_check_run(const char* address, const char* proto, int port, int repeat, const char* who, gchar** why) {
	gboolean udp = proto && g_ascii_strcasecmp(proto, "udp") == 0;
	if (!proto || (!udp && g_ascii_strcasecmp(proto, "tcp") != 0)) { *why = g_strdup("Pick TCP or UDP"); return NULL; }
	if (port < 1 || port > 65535) { *why = g_strdup("The port must be 1 to 65535"); return NULL; }
	gchar* ip = pt_resolve(address, why);
	if (!ip) return NULL;
	if (!pt_allowed(ip)) { *why = g_strdup_printf("%s is outside the allowed networks (Settings)", ip); g_free(ip); return NULL; }
	if (!g_mutex_trylock(&checkLock)) { *why = g_strdup("A check is already running; try again in a moment"); g_free(ip); return NULL; }

	int tries = repeat ? 10 : 1, open = 0, closed = 0, quiet = 0;
	double minMs = 1e9, maxMs = 0, sum = 0;
	gchar* lastWhy = NULL;
	gchar* camera = pt_camera_name_for_ip(ip);
	gchar* details = NULL;
	gboolean echoAsked = FALSE;

	if (udp && camera) {
		/* ask the other camera to echo on that port, to this camera only */
		gchar *pip = NULL, *code = NULL, *w = NULL;
		if (pt_camera_lookup(camera, NULL, NULL, &pip, &code, &w)) {
			cJSON* req = cJSON_CreateObject();
			cJSON_AddStringToObject(req, "op", "udpecho");
			cJSON_AddNumberToObject(req, "port", port);
			cJSON* ans = pt_control_call(pip, code, req, 3000, NULL, &w);
			cJSON_Delete(req);
			if (ans && cJSON_IsTrue(cJSON_GetObjectItem(ans, "ok"))) echoAsked = TRUE;
			else {
				const char* m = ans ? cJSON_GetStringValue(cJSON_GetObjectItem(ans, "message")) : w;
				details = g_strdup_printf("%s could not echo: %s", camera, m ? m : "no answer");
			}
			cJSON_Delete(ans);
		} else details = g_strdup(w);
		g_free(pip); g_free(code); g_free(w);
		if (echoAsked) g_usleep(100000);   /* let it open the port */
	}

	for (int i = 0; i < tries; i++) {
		double took = 0;
		if (!udp) {
			int refusedNow = 0;
			g_free(lastWhy); lastWhy = NULL;
			int fd = pt_tcp_connect(ip, port, 2000, &took, &lastWhy, &refusedNow);
			if (fd >= 0) { close(fd); open++; }
			else if (refusedNow) closed++;
			else quiet++;
		} else {
			gchar* nonce = pt_random_hex(8);
			gchar* payload = g_strdup_printf("PORT-TESTING %s", nonce);
			int r = udp_try(ip, port, payload, &took);
			g_free(nonce); g_free(payload);
			if (r == 1) open++;
			else if (r == -1) closed++;
			else quiet++;
		}
		if (took > 0) { minMs = fmin(minMs, took); maxMs = fmax(maxMs, took); sum += took; }
		if (i + 1 < tries) g_usleep(200000);
	}
	g_mutex_unlock(&checkLock);

	cJSON* o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "at", (double)(g_get_real_time() / G_USEC_PER_SEC));
	cJSON_AddStringToObject(o, "address", address);
	cJSON_AddStringToObject(o, "ip", ip);
	cJSON_AddStringToObject(o, "proto", udp ? "UDP" : "TCP");
	cJSON_AddNumberToObject(o, "port", port);
	cJSON_AddNumberToObject(o, "tries", tries);
	cJSON_AddNumberToObject(o, "open", open);
	cJSON_AddNumberToObject(o, "closed", closed);
	cJSON_AddNumberToObject(o, "quiet", quiet);
	if (open) {
		cJSON_AddNumberToObject(o, "minMs", round(minMs * 10) / 10);
		cJSON_AddNumberToObject(o, "maxMs", round(maxMs * 10) / 10);
		cJSON_AddNumberToObject(o, "avgMs", round(sum / open * 10) / 10);
	}
	gchar* result;
	const char* kind;
	if (tries == 1) {
		if (open) { result = g_strdup_printf("%s · %.1f ms", udp ? "Echo" : "Open", sum); kind = "ok"; }
		else if (closed) { result = g_strdup(udp ? "Closed (port unreachable)" : "Refused"); kind = "bad"; }
		else { result = g_strdup(udp && !echoAsked ? "No answer (open or dropped)" : "No answer in 2 s"); kind = "quiet"; }
	} else {
		if (open == tries) result = g_strdup_printf("%d %s · %.1f–%.1f ms", open, udp ? "echoed" : "open", minMs, maxMs);
		else result = g_strdup_printf("%d %s, %d %s, %d no answer", open, udp ? "echoed" : "open", closed, udp ? "closed" : "refused", quiet);
		kind = open == tries ? "ok" : open ? "quiet" : closed ? "bad" : "quiet";
	}
	if (!details) {
		if (camera) details = g_strdup_printf("%s%s", camera, udp && echoAsked ? " (Port Testing echo)" : "");
		else if (!open && closed && !udp) details = g_strdup("Nothing listens on this port");
		else if (!open && !closed) details = g_strdup(udp ? "UDP gives no answer unless something echoes" : "Dropped by a firewall, or no device there");
		else details = g_strdup("");
	}
	cJSON_AddStringToObject(o, "result", result);
	cJSON_AddStringToObject(o, "kind", kind);
	cJSON_AddStringToObject(o, "details", details);
	if (camera) cJSON_AddStringToObject(o, "camera", camera);

	gchar* what = g_strdup_printf("%s %s:%d%s", udp ? "UDP" : "TCP", address, port, repeat ? " ×10" : "");
	kit_log("Port check", what, result, who);
	if (repeat) {
		cJSON* r = cJSON_CreateObject();
		cJSON_AddNumberToObject(r, "at", cJSON_GetNumberValue(cJSON_GetObjectItem(o, "at")));
		cJSON_AddNumberToObject(r, "end", cJSON_GetNumberValue(cJSON_GetObjectItem(o, "at")));
		cJSON_AddStringToObject(r, "camera", camera ? camera : address);
		gchar* test = g_strdup_printf("%s %d ×10", udp ? "UDP" : "TCP", port);
		cJSON_AddStringToObject(r, "test", test);
		g_free(test);
		cJSON_AddStringToObject(r, "ip", ip);
		cJSON_AddStringToObject(r, "proto", udp ? "UDP" : "TCP");
		cJSON_AddNumberToObject(r, "port", port);
		cJSON_AddStringToObject(r, "result", result);
		cJSON_AddBoolToObject(r, "problem", open < tries);
		cJSON_AddNumberToObject(r, "seconds", 0);
		if (open) {
			cJSON_AddNumberToObject(r, "rttAvgMs", round(sum / open * 10) / 10);
			cJSON_AddNumberToObject(r, "rttWorstMs", round(maxMs * 10) / 10);
		}
		cJSON_AddNumberToObject(r, "lost", tries - open);
		pt_result_add(r);
	}
	g_free(what); g_free(result); g_free(details); g_free(camera); g_free(lastWhy); g_free(ip);
	return o;
}

/*------------------------------------------------------------ echo for another camera's UDP check */
typedef struct { int fd; gchar* ip; int seconds; } Echo;

static gboolean from_ip(const struct sockaddr_storage* a, const char* ip) {
	char t[INET6_ADDRSTRLEN] = "";
	if (a->ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in*)a)->sin_addr, t, sizeof(t));
	else {
		const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)a;
		if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) inet_ntop(AF_INET, &s6->sin6_addr.s6_addr[12], t, sizeof(t));
		else inet_ntop(AF_INET6, &s6->sin6_addr, t, sizeof(t));
	}
	return strcmp(t, ip) == 0;
}

static gpointer echo_thread(gpointer data) {
	Echo* e = data;
	double until = pt_now_ms() + e->seconds * 1000.0;
	int n = 0;
	while (pt_now_ms() < until && n < 50) {
		struct pollfd p = { e->fd, POLLIN, 0 };
		if (poll(&p, 1, 200) <= 0) continue;
		char buf[128];
		struct sockaddr_storage from;
		socklen_t fl = sizeof(from);
		ssize_t r = recvfrom(e->fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
		if (r > 0 && r <= 64 && from_ip(&from, e->ip) && r >= 13 && memcmp(buf, "PORT-TESTING ", 13) == 0) {
			sendto(e->fd, buf, (size_t)r, 0, (struct sockaddr*)&from, fl);
			n++;
		}
	}
	close(e->fd);
	g_free(e->ip);
	g_free(e);
	g_atomic_int_dec_and_test(&echoes);
	return NULL;
}

gchar* pt_check_udp_listen(int port, const char* fromIp, int seconds) {
	PtSettings s;
	pt_settings(&s);
	if (port < 1024 || port > 65535) return g_strdup("only UDP ports 1024 to 65535 can be echoed");
	if (port == s.pongPort && pt_match_busy()) return g_strdup("that port is in use by a match");
	if (g_atomic_int_get(&echoes) >= 2) return g_strdup("busy with other checks");
	int fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int zero = 0;
	struct sockaddr_in6 a = { 0 };
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(port);
	a.sin6_addr = in6addr_any;
	if (fd >= 0) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
	if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
		gchar* w = g_strdup_printf("UDP %d is in use on that camera", port);
		if (fd >= 0) close(fd);
		return w;
	}
	Echo* e = g_new0(Echo, 1);
	e->fd = fd; e->ip = g_strdup(fromIp); e->seconds = seconds;
	g_atomic_int_inc(&echoes);
	GThread* t = g_thread_new("echo", echo_thread, e);
	g_thread_unref(t);
	return NULL;
}

void pt_check_init(void) { g_mutex_init(&checkLock); }
