/*
 * peers.c: the other cameras, their pair codes, and the signed control port.
 *
 * Every control message is one line: <json> TAB <HMAC-SHA256 of the json under the pair code, hex>.
 * The json always has "op", "t" (unix seconds) and "n" (a random nonce). A message older or newer than
 * 2 minutes, or a nonce seen in the last 5 minutes, is refused, so a recorded message can't be played
 * again. Answers are signed the same way and carry "re" = the request's nonce.
 * Messages come only from enabled cameras in the list, at their own address, inside the allowed networks.
 *
 * Files: localdata/cameras.json (the list, no codes), localdata/paircodes.json (0600, id -> code).
 * Lock: camLock guards cameras.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <syslog.h>
#include <time.h>
#include "pt.h"
#include "kit.h"

const char* ACAP_FILE_AppPath(void);   /* ACAP.c; ACAP.h is not included here (it changes FILE) */

static GMutex camLock;
static GPtrArray* cameras = NULL;   /* of PtCamera*, under camLock */
static GHashTable* codes = NULL;    /* id -> pair code, under camLock */
static GHashTable* ips = NULL;      /* id -> resolved address, under camLock */

static volatile int listenerStop = 0;
static GThread* listener = NULL;
static volatile int helloRunning = 0;

#define NONCES 512
static GMutex nonceLock;
static gchar* nonceSeen[NONCES];
static gint64 nonceAt[NONCES];
static int nonceNext = 0;

static gchar* data_path(const char* name) { return g_strdup_printf("%slocaldata/%s", ACAP_FILE_AppPath(), name); }

static void camera_free(gpointer p) {
	PtCamera* c = p;
	g_free(c->id); g_free(c->name); g_free(c->address); g_free(c->state);
	g_free(c);
}

static void set_state(PtCamera* c, const char* state) { g_free(c->state); c->state = g_strdup(state); }

/*------------------------------------------------------------ files */
static void save_codes_locked(void) {
	cJSON* o = cJSON_CreateObject();
	GHashTableIter it;
	gpointer k, v;
	g_hash_table_iter_init(&it, codes);
	while (g_hash_table_iter_next(&it, &k, &v)) cJSON_AddStringToObject(o, k, v);
	char* text = cJSON_PrintUnformatted(o);
	gchar* path = data_path("paircodes.json");
	gchar* tmp = g_strconcat(path, ".new", NULL);
	if (g_file_set_contents(tmp, text, -1, NULL)) {
		chmod(tmp, 0600);
		if (rename(tmp, path) != 0) syslog(LOG_WARNING, "Could not save the pair codes: %s", g_strerror(errno));
	}
	memset(text, 0, strlen(text));
	free(text);
	g_free(tmp); g_free(path);
	cJSON_Delete(o);
}

static int save_cameras_locked(void) {
	cJSON* list = cJSON_CreateArray();
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		cJSON* o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", c->id);
		cJSON_AddStringToObject(o, "name", c->name);
		cJSON_AddStringToObject(o, "address", c->address);
		cJSON_AddBoolToObject(o, "enabled", c->enabled);
		cJSON_AddItemToArray(list, o);
	}
	char* text = cJSON_Print(list);
	gchar* path = data_path("cameras.json");
	gchar* tmp = g_strconcat(path, ".new", NULL);
	int ok = g_file_set_contents(tmp, text, -1, NULL) && rename(tmp, path) == 0;
	free(text);
	g_free(tmp); g_free(path);
	cJSON_Delete(list);
	return ok;
}

static void load(void) {
	gchar* path = data_path("cameras.json");
	gchar* text = NULL;
	if (g_file_get_contents(path, &text, NULL, NULL)) {
		cJSON* list = cJSON_Parse(text);
		cJSON* o;
		cJSON_ArrayForEach(o, list) {
			const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(o, "id"));
			const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(o, "name"));
			const char* addr = cJSON_GetStringValue(cJSON_GetObjectItem(o, "address"));
			if (!id || !name || !addr || cameras->len >= MAX_CAMERAS) continue;
			PtCamera* c = g_new0(PtCamera, 1);
			c->id = g_strdup(id); c->name = g_strdup(name); c->address = g_strdup(addr);
			c->enabled = cJSON_IsTrue(cJSON_GetObjectItem(o, "enabled"));
			c->rttMs = -1;
			set_state(c, "Checking");
			g_ptr_array_add(cameras, c);
		}
		cJSON_Delete(list);
	}
	g_free(text); g_free(path);
	path = data_path("paircodes.json");
	text = NULL;
	if (g_file_get_contents(path, &text, NULL, NULL)) {
		cJSON* o = cJSON_Parse(text);
		for (cJSON* f = o ? o->child : NULL; f; f = f->next)
			if (cJSON_IsString(f)) g_hash_table_replace(codes, g_strdup(f->string), g_strdup(f->valuestring));
		cJSON_Delete(o);
		memset(text, 0, strlen(text));
	}
	g_free(text); g_free(path);
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		c->pairSet = g_hash_table_contains(codes, c->id);
	}
}

/*------------------------------------------------------------ the list */
cJSON* pt_cameras_json(gboolean withLive) {
	cJSON* list = cJSON_CreateArray();
	g_mutex_lock(&camLock);
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		cJSON* o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", c->id);
		cJSON_AddStringToObject(o, "name", c->name);
		cJSON_AddStringToObject(o, "address", c->address);
		cJSON_AddBoolToObject(o, "enabled", c->enabled);
		if (withLive) {
			cJSON_AddBoolToObject(o, "pairSet", c->pairSet);
			cJSON_AddStringToObject(o, "state", !c->enabled ? "Disabled" : !c->pairSet ? "No pair code" : c->state ? c->state : "Checking");
			if (c->rttMs >= 0) cJSON_AddNumberToObject(o, "rttMs", ((int)(c->rttMs * 10)) / 10.0);
			if (c->seenAt) cJSON_AddNumberToObject(o, "seenAt", (double)c->seenAt);
			const char* ip = g_hash_table_lookup(ips, c->id);
			if (ip) cJSON_AddStringToObject(o, "ip", ip);
			if (c->clockKnown) cJSON_AddNumberToObject(o, "clockGapS", c->clockGapS);
		}
		cJSON_AddItemToArray(list, o);
	}
	g_mutex_unlock(&camLock);
	return list;
}

static gboolean good_code(const char* s) {
	size_t n = s ? strlen(s) : 0;
	if (n < PAIR_MIN || n > PAIR_MAX) return FALSE;
	for (; *s; s++) if (*s < 0x21 || *s > 0x7e) return FALSE;
	return TRUE;
}

gchar* pt_cameras_check(cJSON* list, cJSON* notes) {
	if (!cJSON_IsArray(list)) return g_strdup("the cameras must be a list.");
	int n = cJSON_GetArraySize(list);
	if (n > MAX_CAMERAS) return g_strdup_printf("at most %d cameras; that would make %d.", MAX_CAMERAS, n);
	GHashTable* names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GHashTable* ids = g_hash_table_new(g_str_hash, g_str_equal);
	gchar* err = NULL;
	cJSON* it;
	cJSON_ArrayForEach(it, list) {
		cJSON* nm = cJSON_GetObjectItem(it, "name");
		if (cJSON_IsString(nm)) {
			gchar* t = g_strstrip(g_strdup(nm->valuestring));
			cJSON_ReplaceItemInObject(it, "name", cJSON_CreateString(t));
			g_free(t);
		}
		const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(it, "name"));
		const char* addr = cJSON_GetStringValue(cJSON_GetObjectItem(it, "address"));
		cJSON* en = cJSON_GetObjectItem(it, "enabled");
		cJSON* code = cJSON_GetObjectItem(it, "pairCode");
		if (!name || !*name || strlen(name) > 64) { err = g_strdup("each camera needs a name of 1 to 64 characters."); break; }
		gchar* key = g_utf8_casefold(name, -1);
		if (g_hash_table_contains(names, key)) { g_free(key); err = g_strdup_printf("two cameras are called '%s'; give each its own name.", name); break; }
		g_hash_table_add(names, key);
		if (!pt_good_address_text(addr)) { err = g_strdup_printf("'%s' needs an address such as 192.0.2.10 or a name.", name); break; }
		if (en && !cJSON_IsBool(en)) { err = g_strdup_printf("'%s': enabled must be true or false.", name); break; }
		if (!en) cJSON_AddBoolToObject(it, "enabled", 1);
		if (code && !cJSON_IsNull(code) && !(cJSON_IsString(code) && (!*code->valuestring || good_code(code->valuestring)))) {
			err = g_strdup_printf("'%s': the pair code must be %d to %d letters, digits or signs, without spaces.", name, PAIR_MIN, PAIR_MAX);
			break;
		}
		for (cJSON* f = it->child; f; ) {
			cJSON* next = f->next;
			if (f->string && strcmp(f->string, "id") && strcmp(f->string, "name") && strcmp(f->string, "address") &&
			    strcmp(f->string, "enabled") && strcmp(f->string, "pairCode")) {
				if (notes) kit_configio_note(notes, "'%s': the field '%.32s' is not used and was left out.", name, f->string);
				cJSON_Delete(cJSON_DetachItemViaPointer(it, f));
			}
			f = next;
		}
		const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(it, "id"));
		if (!id || !*id || strlen(id) > 40 || g_hash_table_contains(ids, id)) {
			gchar* nid = pt_random_hex(6);
			gchar* full = g_strconcat("c", nid, NULL);
			if (cJSON_GetObjectItem(it, "id")) cJSON_ReplaceItemInObject(it, "id", cJSON_CreateString(full));
			else cJSON_AddStringToObject(it, "id", full);
			g_free(nid); g_free(full);
			id = cJSON_GetStringValue(cJSON_GetObjectItem(it, "id"));
		}
		g_hash_table_add(ids, (gpointer)id);
		if (notes && (!code || !cJSON_IsString(code) || !*code->valuestring)) {
			g_mutex_lock(&camLock);
			gboolean has = g_hash_table_contains(codes, id);
			g_mutex_unlock(&camLock);
			if (!has) kit_configio_note(notes, "'%s' has no pair code on this camera yet: type it on the Cameras tab.", name);
		}
	}
	g_hash_table_destroy(names);
	g_hash_table_destroy(ids);
	return err;
}

int pt_cameras_apply(cJSON* list) {
	GPtrArray* next = g_ptr_array_new_with_free_func(camera_free);
	g_mutex_lock(&camLock);
	gboolean codesChanged = FALSE;
	cJSON* it;
	cJSON_ArrayForEach(it, list) {
		PtCamera* c = g_new0(PtCamera, 1);
		c->id = g_strdup(cJSON_GetStringValue(cJSON_GetObjectItem(it, "id")));
		c->name = g_strdup(cJSON_GetStringValue(cJSON_GetObjectItem(it, "name")));
		c->address = g_strdup(cJSON_GetStringValue(cJSON_GetObjectItem(it, "address")));
		c->enabled = cJSON_IsTrue(cJSON_GetObjectItem(it, "enabled"));
		c->rttMs = -1;
		/* keep what was known about a camera that did not move */
		for (guint i = 0; i < cameras->len; i++) {
			PtCamera* o = cameras->pdata[i];
			if (strcmp(o->id, c->id) == 0 && strcmp(o->address, c->address) == 0) {
				c->rttMs = o->rttMs; c->seenAt = o->seenAt; c->failed = o->failed;
				set_state(c, o->state);
			}
		}
		if (!c->state) set_state(c, "Checking");
		const char* code = cJSON_GetStringValue(cJSON_GetObjectItem(it, "pairCode"));
		if (code && *code) { g_hash_table_replace(codes, g_strdup(c->id), g_strdup(code)); codesChanged = TRUE; }
		g_ptr_array_add(next, c);
	}
	/* codes of removed cameras go too */
	GHashTableIter hi;
	gpointer k, v;
	g_hash_table_iter_init(&hi, codes);
	while (g_hash_table_iter_next(&hi, &k, &v)) {
		gboolean kept = FALSE;
		for (guint i = 0; i < next->len; i++) if (strcmp(((PtCamera*)next->pdata[i])->id, k) == 0) kept = TRUE;
		if (!kept) { g_hash_table_iter_remove(&hi); codesChanged = TRUE; }
	}
	for (guint i = 0; i < next->len; i++) {
		PtCamera* c = next->pdata[i];
		c->pairSet = g_hash_table_contains(codes, c->id);
	}
	g_ptr_array_unref(cameras);
	cameras = next;
	g_hash_table_remove_all(ips);
	if (codesChanged) save_codes_locked();
	int ok = save_cameras_locked();
	g_mutex_unlock(&camLock);
	pt_peers_hello_now(NULL);
	return ok;
}

static PtCamera* find_locked(const char* idOrName) {
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		if (strcmp(c->id, idOrName) == 0 || g_ascii_strcasecmp(c->name, idOrName) == 0) return c;
	}
	return NULL;
}

/* The address of a camera, looked up once and kept until the list changes */
static gchar* ip_of(const char* id, const char* address, gchar** why) {
	g_mutex_lock(&camLock);
	gchar* ip = g_strdup(g_hash_table_lookup(ips, id));
	g_mutex_unlock(&camLock);
	if (ip) return ip;
	ip = pt_resolve(address, why);
	if (ip) {
		g_mutex_lock(&camLock);
		g_hash_table_replace(ips, g_strdup(id), g_strdup(ip));
		g_mutex_unlock(&camLock);
	}
	return ip;
}

gboolean pt_camera_lookup(const char* idOrName, gchar** id, gchar** name, gchar** address, gchar** pairCode, gchar** why) {
	g_mutex_lock(&camLock);
	PtCamera* c = idOrName ? find_locked(idOrName) : NULL;
	gboolean ok = FALSE;
	gchar* cid = NULL; gchar* addr = NULL;
	if (!c) *why = g_strdup_printf("No camera called '%s' on the Cameras tab", idOrName ? idOrName : "");
	else if (!c->enabled) *why = g_strdup_printf("%s is switched off on the Cameras tab", c->name);
	else if (!c->pairSet) *why = g_strdup_printf("%s has no pair code yet", c->name);
	else {
		ok = TRUE;
		cid = g_strdup(c->id);
		addr = g_strdup(c->address);
		if (name) *name = g_strdup(c->name);
		if (pairCode) *pairCode = g_strdup(g_hash_table_lookup(codes, c->id));
	}
	g_mutex_unlock(&camLock);
	if (!ok) return FALSE;
	gchar* ip = ip_of(cid, addr, why);
	g_free(addr);
	if (!ip) { g_free(cid); if (name) { g_free(*name); *name = NULL; } if (pairCode) { g_free(*pairCode); *pairCode = NULL; } return FALSE; }
	if (!pt_allowed(ip)) {
		*why = g_strdup_printf("%s is outside the allowed networks (Settings)", ip);
		g_free(ip); g_free(cid);
		if (name) { g_free(*name); *name = NULL; }
		if (pairCode) { g_free(*pairCode); *pairCode = NULL; }
		return FALSE;
	}
	if (id) *id = cid; else g_free(cid);
	if (address) *address = ip; else g_free(ip);
	return TRUE;
}

gchar* pt_camera_name_for_ip(const char* ip) {
	gchar* name = NULL;
	g_mutex_lock(&camLock);
	for (guint i = 0; i < cameras->len && !name; i++) {
		PtCamera* c = cameras->pdata[i];
		const char* cip = g_hash_table_lookup(ips, c->id);
		if (c->enabled && ((cip && strcmp(cip, ip) == 0) || strcmp(c->address, ip) == 0)) name = g_strdup(c->name);
	}
	g_mutex_unlock(&camLock);
	return name;
}

/*------------------------------------------------------------ signing */
static gchar* sign_line(const char* code, cJSON* msg) {
	char* json = cJSON_PrintUnformatted(msg);
	gchar* mac = pt_hmac_hex(code, json);
	gchar* line = g_strdup_printf("%s\t%s", json, mac);
	free(json); g_free(mac);
	return line;
}

/* Splits "<json>\t<mac>" and checks the mac; returns the parsed json or NULL */
static cJSON* verify_line(const char* line, const char* code) {
	const char* tab = strrchr(line, '\t');
	if (!tab || !code) return NULL;
	gchar* json = g_strndup(line, tab - line);
	gchar* mac = pt_hmac_hex(code, json);
	cJSON* msg = pt_equal_hex(mac, tab + 1) ? cJSON_Parse(json) : NULL;
	g_free(mac); g_free(json);
	return msg;
}

gchar* pt_gap_words(double seconds) {
	long s = (long)(seconds < 0 ? -seconds : seconds) ;
	if (s < 60) return g_strdup_printf("%ld s", s);
	if (s < 3600) return s % 60 ? g_strdup_printf("%ld min %ld s", s / 60, s % 60) : g_strdup_printf("%ld min", s / 60);
	if (s < 86400) return g_strdup_printf("%ld h %ld min", s / 3600, s % 3600 / 60);
	return g_strdup_printf("%ld days", s / 86400);
}

static __thread double lastGap = 0;
static __thread gboolean lastGapKnown = FALSE;

gboolean pt_control_clock_gap(double* gapS) {
	if (lastGapKnown && gapS) *gapS = lastGap;
	return lastGapKnown;
}

/* 0 fresh, 1 its clock is too far from this one's (*gap = its minus ours), 2 sent twice or no nonce */
static int fresh(cJSON* msg, double* gap) {
	double t = cJSON_GetNumberValue(cJSON_GetObjectItem(msg, "t"));
	const char* n = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "n"));
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	*gap = t - (double)now;
	if (!n || strlen(n) < 16 || strlen(n) > 64) return 2;
	if (t < now - CLOCK_LIMIT_S || t > now + CLOCK_LIMIT_S) return 1;
	int ok = 0;
	g_mutex_lock(&nonceLock);
	for (int i = 0; i < NONCES; i++)
		if (nonceSeen[i] && now - nonceAt[i] < 300 && strcmp(nonceSeen[i], n) == 0) ok = 2;
	if (ok == 0) {
		g_free(nonceSeen[nonceNext]);
		nonceSeen[nonceNext] = g_strdup(n);
		nonceAt[nonceNext] = now;
		nonceNext = (nonceNext + 1) % NONCES;
	}
	g_mutex_unlock(&nonceLock);
	return ok;
}

static void stamp(cJSON* msg) {
	gchar* n = pt_random_hex(12);
	cJSON_AddNumberToObject(msg, "t", (double)(g_get_real_time() / G_USEC_PER_SEC));
	cJSON_AddStringToObject(msg, "n", n);
	g_free(n);
}

cJSON* pt_control_call(const char* address, const char* pairCode, cJSON* request, int timeoutMs, double* rttMs, gchar** why) {
	PtSettings s;
	pt_settings(&s);
	cJSON_AddNumberToObject(request, "v", 1);
	stamp(request);
	lastGapKnown = FALSE;
	const char* nonce = cJSON_GetStringValue(cJSON_GetObjectItem(request, "n"));
	gchar* line = sign_line(pairCode, request);
	double t0 = pt_now_ms();
	int refused = 0;
	int fd = pt_tcp_connect(address, s.controlPort, timeoutMs, NULL, why, &refused);
	if (fd < 0) {
		if (refused) { g_free(*why); *why = g_strdup_printf("Port Testing is not running there (TCP %d refused)", s.controlPort); }
		g_free(line);
		return NULL;
	}
	cJSON* answer = NULL;
	if (pt_line_write(fd, line) == 0) {
		char buf[4096];
		size_t have = 0;
		gchar* got = pt_line_read(fd, fd >= 0 ? timeoutMs : 0, buf, sizeof(buf), &have);
		if (!got) *why = g_strdup("No answer");
		else {
			answer = verify_line(got, pairCode);
			if (!answer) {
				cJSON* plain = cJSON_Parse(got);
				const char* w = cJSON_GetStringValue(cJSON_GetObjectItem(plain, "why"));
				cJSON* theirNow = cJSON_GetObjectItem(plain, "now");
				if (w && strcmp(w, "clock") == 0 && cJSON_IsNumber(theirNow)) {
					lastGap = theirNow->valuedouble - (double)(g_get_real_time() / G_USEC_PER_SEC);
					lastGapKnown = TRUE;
					gchar* g = pt_gap_words(lastGap);
					*why = g_strdup_printf("Clocks %s apart: the limit is %d min. Set both devices to the same NTP server", g, CLOCK_LIMIT_S / 60);
					g_free(g);
				} else
					*why = g_strdup(w && strcmp(w, "pair") == 0 ? "Wrong pair code" : w && strcmp(w, "unknown") == 0 ? "That camera doesn't list this one, or lists another address" :
					                w && strcmp(w, "stale") == 0 ? "The message was refused as sent twice" : "The answer was not signed with the pair code");
				cJSON_Delete(plain);
			} else {
				const char* re = cJSON_GetStringValue(cJSON_GetObjectItem(answer, "re"));
				if (!re || strcmp(re, nonce) != 0) { cJSON_Delete(answer); answer = NULL; *why = g_strdup("The answer was for another message"); }
				else {
					/* its answer carries its clock: keep the gap, rounded to the whole seconds both sides use */
					cJSON* t = cJSON_GetObjectItem(answer, "t");
					if (cJSON_IsNumber(t)) { lastGap = t->valuedouble - (double)(g_get_real_time() / G_USEC_PER_SEC); lastGapKnown = TRUE; }
				}
			}
			g_free(got);
		}
	} else *why = g_strdup("Could not send");
	close(fd);
	if (rttMs) *rttMs = pt_now_ms() - t0;
	g_free(line);
	return answer;
}

/*------------------------------------------------------------ hellos: who answers, and how fast */
/* Keeps what a hello found: state, round trip, and how far apart the two clocks are */
static void note_hello(const char* id, cJSON* ans, double rtt, const char* why) {
	double gap = 0;
	gboolean gapKnown = pt_control_clock_gap(&gap);
	g_mutex_lock(&camLock);
	PtCamera* c = find_locked(id);
	if (c) {
		if (gapKnown) { c->clockGapS = gap; c->clockKnown = TRUE; }
		if (ans) {
			c->rttMs = rtt; c->seenAt = g_get_real_time() / G_USEC_PER_SEC; c->failed = 0;
			set_state(c, cJSON_IsTrue(cJSON_GetObjectItem(ans, "busy")) ? "Busy" : "Reachable");
		} else {
			c->failed++;
			set_state(c, why && g_str_has_prefix(why, "Clocks") ? "Clocks apart" : why && strstr(why, "pair") ? "Wrong pair code" :
			             why && strstr(why, "doesn't list") ? "Not listed there" : why && strstr(why, "not running") ? "App not running" : "Not answering");
		}
	}
	g_mutex_unlock(&camLock);
}

static void hello_one(const char* id) {
	gchar* name = NULL; gchar* ip = NULL; gchar* code = NULL; gchar* why = NULL;
	const char* state;
	double rtt = -1;
	if (!pt_camera_lookup(id, NULL, &name, &ip, &code, &why)) {
		state = why && strstr(why, "outside the allowed") ? "Not allowed" : why && strstr(why, "not found") ? "Name not found" : NULL;
		g_mutex_lock(&camLock);
		PtCamera* c = find_locked(id);
		if (c && state) set_state(c, state);
		g_mutex_unlock(&camLock);
		g_free(why);
		return;
	}
	cJSON* req = cJSON_CreateObject();
	cJSON_AddStringToObject(req, "op", "hello");
	cJSON* ans = pt_control_call(ip, code, req, 2000, &rtt, &why);
	cJSON_Delete(req);
	note_hello(id, ans, rtt, why);
	cJSON_Delete(ans);
	g_free(why); g_free(name); g_free(ip); g_free(code);
}

static gpointer hello_all(gpointer data) {
	gchar* only = data;
	GPtrArray* ids = g_ptr_array_new_with_free_func(g_free);
	g_mutex_lock(&camLock);
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		if (c->enabled && (!only || strcmp(only, c->id) == 0)) g_ptr_array_add(ids, g_strdup(c->id));
	}
	g_mutex_unlock(&camLock);
	for (guint i = 0; i < ids->len; i++) hello_one(ids->pdata[i]);
	g_ptr_array_unref(ids);
	g_free(only);
	g_atomic_int_set(&helloRunning, 0);
	return NULL;
}

void pt_peers_hello_now(const char* id) {
	if (!g_atomic_int_compare_and_exchange(&helloRunning, 0, 1)) return;
	GThread* t = g_thread_try_new("hello", hello_all, g_strdup(id), NULL);
	if (t) g_thread_unref(t); else g_atomic_int_set(&helloRunning, 0);
}

double pt_peers_hello_sync(const char* id, gchar** why) {
	gchar* ip = NULL; gchar* code = NULL;
	if (!pt_camera_lookup(id, NULL, NULL, &ip, &code, why)) return -1;
	cJSON* req = cJSON_CreateObject();
	cJSON_AddStringToObject(req, "op", "hello");
	double rtt = -1;
	cJSON* ans = pt_control_call(ip, code, req, 2000, &rtt, why);
	cJSON_Delete(req);
	note_hello(id, ans, rtt, *why);
	gboolean ok = ans != NULL;
	cJSON_Delete(ans);
	g_free(ip); g_free(code);
	return ok ? rtt : -1;
}

static gboolean hello_timer(gpointer data) {
	(void)data;
	pt_peers_hello_now(NULL);
	return G_SOURCE_CONTINUE;
}

static gboolean hello_first(gpointer data) {
	(void)data;
	pt_peers_hello_now(NULL);
	return G_SOURCE_REMOVE;
}

void pt_peers_trouble(GString* names) {
	g_mutex_lock(&camLock);
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		if (c->enabled && c->pairSet && c->failed >= 3) {
			if (names->len) g_string_append(names, ", ");
			g_string_append(names, c->name);
		}
	}
	g_mutex_unlock(&camLock);
}

/*------------------------------------------------------------ the control listener */
static void answer_plain(int fd, const char* why) {
	gchar* line = g_strdup_printf("{\"ok\":false,\"why\":\"%s\"}", why);
	pt_line_write(fd, line);
	g_free(line);
}

static void handle(int fd, const char* fromIp) {
	char buf[4096];
	size_t have = 0;
	gchar* line = pt_line_read(fd, 3000, buf, sizeof(buf), &have);
	if (!line) return;
	if (!pt_allowed(fromIp)) { g_free(line); return; }   /* not a word to addresses outside the networks */
	/* Which camera is it? The enabled ones at that address, tried with each one's code */
	GPtrArray* cand = g_ptr_array_new_with_free_func(g_free);
	g_mutex_lock(&camLock);
	for (guint i = 0; i < cameras->len; i++) {
		PtCamera* c = cameras->pdata[i];
		if (!c->enabled || !c->pairSet) continue;
		const char* cip = g_hash_table_lookup(ips, c->id);
		if ((cip && strcmp(cip, fromIp) == 0) || strcmp(c->address, fromIp) == 0) g_ptr_array_add(cand, g_strdup(c->id));
	}
	g_mutex_unlock(&camLock);
	/* addresses given as names are looked up now, once */
	if (cand->len == 0) {
		GPtrArray* named = g_ptr_array_new_with_free_func(g_free);
		GPtrArray* addrs = g_ptr_array_new_with_free_func(g_free);
		g_mutex_lock(&camLock);
		for (guint i = 0; i < cameras->len; i++) {
			PtCamera* c = cameras->pdata[i];
			if (c->enabled && c->pairSet && !g_hash_table_contains(ips, c->id)) { g_ptr_array_add(named, g_strdup(c->id)); g_ptr_array_add(addrs, g_strdup(c->address)); }
		}
		g_mutex_unlock(&camLock);
		for (guint i = 0; i < named->len; i++) {
			gchar* why = NULL;
			gchar* ip = ip_of(named->pdata[i], addrs->pdata[i], &why);
			if (ip && strcmp(ip, fromIp) == 0) g_ptr_array_add(cand, g_strdup(named->pdata[i]));
			g_free(ip); g_free(why);
		}
		g_ptr_array_unref(named); g_ptr_array_unref(addrs);
	}
	if (cand->len == 0) {
		answer_plain(fd, "unknown");
		kit_log("Control port", "Refused a message", fromIp, NULL);
		g_ptr_array_unref(cand); g_free(line);
		return;
	}
	cJSON* msg = NULL;
	gchar* code = NULL; gchar* id = NULL; gchar* name = NULL;
	for (guint i = 0; i < cand->len && !msg; i++) {
		g_mutex_lock(&camLock);
		gchar* c = g_strdup(g_hash_table_lookup(codes, cand->pdata[i]));
		PtCamera* cam = find_locked(cand->pdata[i]);
		gchar* cname = cam ? g_strdup(cam->name) : NULL;
		g_mutex_unlock(&camLock);
		msg = verify_line(line, c);
		if (msg) { code = c; id = g_strdup(cand->pdata[i]); name = cname; }
		else { g_free(c); g_free(cname); }
	}
	g_ptr_array_unref(cand);
	g_free(line);
	if (!msg) {
		answer_plain(fd, "pair");
		gchar* d = g_strdup_printf("from %s: the pair code doesn't match", fromIp);
		kit_log("Control port", "Refused a message", d, NULL);
		g_free(d);
		return;
	}
	double gap = 0;
	int fr = fresh(msg, &gap);
	if (fr == 1) {
		/* its clock is too far from this one's: say so, with this camera's time, so the sender can tell how far */
		gchar* line = g_strdup_printf("{\"ok\":false,\"why\":\"clock\",\"now\":%lld}", (long long)(g_get_real_time() / G_USEC_PER_SEC));
		pt_line_write(fd, line);
		g_free(line);
		gchar* g = pt_gap_words(gap);
		gchar* d = g_strdup_printf("its clock is %s %s this camera's; the limit is %d min. Set both devices to the same NTP server.", g, gap > 0 ? "ahead of" : "behind", CLOCK_LIMIT_S / 60);
		kit_log(name, "Refused a message", d, NULL);
		g_free(g); g_free(d);
		g_mutex_lock(&camLock);
		PtCamera* c = find_locked(id);
		if (c) { c->clockGapS = gap; c->clockKnown = TRUE; set_state(c, "Clocks apart"); }
		g_mutex_unlock(&camLock);
		cJSON_Delete(msg); g_free(code); g_free(id); g_free(name);
		return;
	}
	if (fr) {
		answer_plain(fd, "stale");
		kit_log(name, "Refused a message", "sent twice (a replay)", NULL);
		cJSON_Delete(msg); g_free(code); g_free(id); g_free(name);
		return;
	}
	g_mutex_lock(&camLock);
	{
		PtCamera* c = find_locked(id);
		if (c) { c->clockGapS = gap; c->clockKnown = TRUE; }
	}
	g_mutex_unlock(&camLock);
	const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "op"));
	cJSON* ans = cJSON_CreateObject();
	cJSON_AddStringToObject(ans, "re", cJSON_GetStringValue(cJSON_GetObjectItem(msg, "n")));
	if (op && strcmp(op, "hello") == 0) {
		cJSON_AddBoolToObject(ans, "ok", 1);
		cJSON_AddBoolToObject(ans, "busy", pt_match_busy());
		g_mutex_lock(&camLock);
		PtCamera* c = find_locked(id);
		if (c) { c->seenAt = g_get_real_time() / G_USEC_PER_SEC; c->failed = 0; if (!c->state || strcmp(c->state, "Reachable")) set_state(c, "Reachable"); }
		g_mutex_unlock(&camLock);
	} else if (op && strcmp(op, "invite") == 0) {
		gchar* why = pt_match_accept(fromIp, id, name, code, msg, ans);
		cJSON_AddBoolToObject(ans, "ok", why == NULL);
		if (why) cJSON_AddStringToObject(ans, "message", why);
		g_free(why);
	} else if (op && strcmp(op, "stop") == 0) {
		pt_match_remote_stop(cJSON_GetStringValue(cJSON_GetObjectItem(msg, "match")));
		cJSON_AddBoolToObject(ans, "ok", 1);
	} else if (op && strcmp(op, "udpecho") == 0) {
		int port = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(msg, "port"));
		gchar* why = pt_check_udp_listen(port, fromIp, 5);
		cJSON_AddBoolToObject(ans, "ok", why == NULL);
		if (why) cJSON_AddStringToObject(ans, "message", why);
		g_free(why);
	} else {
		cJSON_AddBoolToObject(ans, "ok", 0);
		cJSON_AddStringToObject(ans, "message", "This version of Port Testing doesn't know that request");
	}
	stamp(ans);
	gchar* out = sign_line(code, ans);
	pt_line_write(fd, out);
	g_free(out);
	cJSON_Delete(ans); cJSON_Delete(msg);
	g_free(code); g_free(id); g_free(name);
}

static gpointer listen_thread(gpointer data) {
	(void)data;
	while (!g_atomic_int_get(&listenerStop)) {
		PtSettings s;
		pt_settings(&s);
		int port = s.controlPort;
		int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1, zero = 0;
		struct sockaddr_in6 a = { 0 };
		a.sin6_family = AF_INET6;
		a.sin6_port = htons(port);
		a.sin6_addr = in6addr_any;
		if (fd >= 0) {
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
			setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
		}
		if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
			gchar* d = g_strdup_printf("TCP %d: %s. Trying again in 30 s.", port, g_strerror(errno));
			kit_log("Control port", "Could not listen", d, NULL);
			syslog(LOG_WARNING, "Control port: %s", d);
			g_free(d);
			if (fd >= 0) close(fd);
			for (int i = 0; i < 300 && !g_atomic_int_get(&listenerStop); i++) g_usleep(100000);
			continue;
		}
		while (!g_atomic_int_get(&listenerStop)) {
			PtSettings now;
			pt_settings(&now);
			if (now.controlPort != port) break;   /* the setting changed: listen again on the new port */
			struct pollfd p = { fd, POLLIN, 0 };
			if (poll(&p, 1, 1000) <= 0) continue;
			struct sockaddr_storage from;
			socklen_t fl = sizeof(from);
			int c = accept4(fd, (struct sockaddr*)&from, &fl, SOCK_CLOEXEC);
			if (c < 0) continue;
			char ip[INET6_ADDRSTRLEN] = "";
			if (from.ss_family == AF_INET6) {
				struct sockaddr_in6* f6 = (struct sockaddr_in6*)&from;
				if (IN6_IS_ADDR_V4MAPPED(&f6->sin6_addr)) inet_ntop(AF_INET, &f6->sin6_addr.s6_addr[12], ip, sizeof(ip));
				else inet_ntop(AF_INET6, &f6->sin6_addr, ip, sizeof(ip));
			} else inet_ntop(AF_INET, &((struct sockaddr_in*)&from)->sin_addr, ip, sizeof(ip));
			handle(c, ip);
			close(c);
		}
		close(fd);
	}
	return NULL;
}

void pt_control_restart(void) { /* the listener notices a new port within a second */ }

void pt_peers_init(void) {
	g_mutex_init(&camLock);
	g_mutex_init(&nonceLock);
	cameras = g_ptr_array_new_with_free_func(camera_free);
	codes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	ips = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	load();
	listener = g_thread_new("control", listen_thread, NULL);
	g_timeout_add_seconds(30, hello_timer, NULL);
	g_timeout_add_seconds(3, hello_first, NULL);
}
