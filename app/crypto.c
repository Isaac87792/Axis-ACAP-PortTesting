/*
 * crypto.c: signatures and sealing for Port Testing.
 * HMAC-SHA256 from GLib; random numbers and AES-256-GCM from the camera's OpenSSL.
 */
#include <string.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include "pt.h"

void pt_random(void* buf, size_t len) {
	if (RAND_bytes((unsigned char*)buf, (int)len) != 1) {
		/* OpenSSL's generator failed: fall back to GLib's (seeded from /dev/urandom) */
		guint8* b = buf;
		for (size_t i = 0; i < len; i++) b[i] = (guint8)g_random_int_range(0, 256);
	}
}

gchar* pt_random_hex(size_t bytes) {
	guint8 b[64];
	if (bytes > sizeof(b)) bytes = sizeof(b);
	pt_random(b, bytes);
	GString* s = g_string_sized_new(bytes * 2);
	for (size_t i = 0; i < bytes; i++) g_string_append_printf(s, "%02x", b[i]);
	return g_string_free(s, FALSE);
}

void pt_hmac(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[32]) {
	GHmac* h = g_hmac_new(G_CHECKSUM_SHA256, (const guchar*)key, keyLen);
	g_hmac_update(h, (const guchar*)data, len);
	gsize n = 32;
	g_hmac_get_digest(h, out, &n);
	g_hmac_unref(h);
}

gchar* pt_hmac_hex(const char* key, const char* data) {
	return g_compute_hmac_for_string(G_CHECKSUM_SHA256, (const guchar*)key, strlen(key), data, -1);
}

gboolean pt_equal_hex(const char* a, const char* b) {
	if (!a || !b) return FALSE;
	size_t la = strlen(a), lb = strlen(b);
	unsigned diff = la ^ lb;
	for (size_t i = 0; i < la && i < lb; i++) diff |= (unsigned)(g_ascii_tolower(a[i]) ^ g_ascii_tolower(b[i]));
	return diff == 0;
}

void pt_match_key(const char* pairCode, const char* matchId, const char* nonceA, const char* nonceB, uint8_t key[32]) {
	uint8_t base[32];
	static const char label[] = "port-testing v1";
	pt_hmac(pairCode, strlen(pairCode), label, strlen(label), base);
	gchar* info = g_strdup_printf("match:%s:%s:%s", matchId, nonceA, nonceB);
	pt_hmac(base, sizeof(base), info, strlen(info), key);
	g_free(info);
	memset(base, 0, sizeof(base));
}

int pt_seal(const uint8_t key[32], const uint8_t* plain, int len, uint8_t* out, int outMax) {
	if (outMax < len + 28) return -1;
	uint8_t* nonce = out;
	pt_random(nonce, 12);
	EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
	int n = 0, total = -1;
	if (c && EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, nonce) == 1 &&
	    EVP_EncryptUpdate(c, out + 12, &n, plain, len) == 1) {
		int more = 0;
		if (EVP_EncryptFinal_ex(c, out + 12 + n, &more) == 1 &&
		    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, out + 12 + n + more) == 1)
			total = 12 + n + more + 16;
	}
	EVP_CIPHER_CTX_free(c);
	return total;
}

int pt_open(const uint8_t key[32], const uint8_t* sealed, int len, uint8_t* out, int outMax) {
	if (len < 28 || outMax < len - 28) return -1;
	EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
	int n = 0, total = -1;
	if (c && EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, sealed) == 1 &&
	    EVP_DecryptUpdate(c, out, &n, sealed + 12, len - 28) == 1 &&
	    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, (void*)(sealed + len - 16)) == 1) {
		int more = 0;
		if (EVP_DecryptFinal_ex(c, out + n, &more) == 1) total = n + more;
	}
	EVP_CIPHER_CTX_free(c);
	return total;
}
