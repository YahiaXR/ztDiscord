#include "ztdiscord.h"

#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <json-c/json.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <qrencode.h>

static pthread_mutex_t g_auth_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_auth_cond;
static bool g_cond_init = false;
static struct ztd_auth_snap g_snap;
static char g_done_token[256];
static bool g_done_ready = false;
static _Atomic bool g_stop = false;
static _Atomic bool g_restart = false;
static _Atomic bool g_running = false;
static bool g_thread_started = false;
static pthread_t g_thread;

static void ensure_cond_locked(void) {
	if (g_cond_init) return;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_auth_cond, &attr);
	pthread_condattr_destroy(&attr);
	g_cond_init = true;
}

static void set_state(enum ztd_auth_state st, const char *msg) {
	pthread_mutex_lock(&g_auth_lock);
	g_snap.state = st;
	if (msg) snprintf(g_snap.status, sizeof(g_snap.status), "%s", msg);
	pthread_mutex_unlock(&g_auth_lock);
	store_wake_ui();
}

static EVP_PKEY *gen_rsa2048(void) {
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
	if (!ctx) return NULL;
	EVP_PKEY *pkey = NULL;
	if (EVP_PKEY_keygen_init(ctx) <= 0 ||
	    EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ||
	    EVP_PKEY_keygen(ctx, &pkey) <= 0) {
		EVP_PKEY_CTX_free(ctx);
		return NULL;
	}
	EVP_PKEY_CTX_free(ctx);
	return pkey;
}

static bool rsa_oaep_sha256_decrypt(EVP_PKEY *pkey, const uint8_t *in, size_t in_len, uint8_t *out, size_t *out_len) {
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(pkey, NULL);
	if (!ctx) return false;
	bool ok = false;
	if (EVP_PKEY_decrypt_init(ctx) > 0 &&
	    EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_OAEP_PADDING) > 0 &&
	    EVP_PKEY_CTX_set_rsa_oaep_md(ctx, EVP_sha256()) > 0 &&
	    EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, EVP_sha256()) > 0 &&
	    EVP_PKEY_decrypt(ctx, out, out_len, in, in_len) > 0) {
		ok = true;
	}
	EVP_PKEY_CTX_free(ctx);
	return ok;
}

static bool ws_send_json(CURL *curl, const char *json) {
	size_t sent = 0;
	size_t len = strlen(json);
	CURLcode rc = curl_ws_send(curl, json, len, &sent, 0, CURLWS_TEXT);
	return rc == CURLE_OK && sent == len;
}

static void encode_qr_into_snap(const char *url, const char *fp) {
	QRcode *qr = QRcode_encodeString(url, 0, QR_ECLEVEL_M, QR_MODE_8, 1);
	if (!qr || qr->width <= 0 || qr->width > 177) {
		if (qr) QRcode_free(qr);
		return;
	}
	pthread_mutex_lock(&g_auth_lock);
	snprintf(g_snap.url, sizeof(g_snap.url), "%.255s", url);
	snprintf(g_snap.fingerprint, sizeof(g_snap.fingerprint), "%.127s", fp);
	g_snap.fingerprint_verified = true;
	g_snap.qr_width = qr->width;
	for (int i = 0; i < qr->width * qr->width; i++) {
		g_snap.qr_data[i] = qr->data[i] & 1;
	}
	g_snap.state = AUTH_QR_READY;
	snprintf(g_snap.status, sizeof(g_snap.status), "Scan with Discord mobile app");
	pthread_mutex_unlock(&g_auth_lock);
	QRcode_free(qr);
	store_wake_ui();
}

static const char *jstr(json_object *o, const char *k) {
	json_object *v = NULL;
	if (!o || !json_object_object_get_ex(o, k, &v) || json_object_is_type(v, json_type_null)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}

static bool handle_frame(CURL *curl, EVP_PKEY *pkey, const char *spki_b64, const char *expected_fp,
                         const char *payload, uint64_t *hb_interval_ms, bool *session_done) {
	json_object *jr = json_tokener_parse(payload);
	if (!jr) return true;
	const char *op = jstr(jr, "op");

	if (strcmp(op, "hello") == 0) {
		json_object *hb = NULL;
		if (json_object_object_get_ex(jr, "heartbeat_interval", &hb)) {
			int ms = json_object_get_int(hb);
			if (ms > 1000) *hb_interval_ms = (uint64_t)ms;
		}
		json_object *init = json_object_new_object();
		json_object_object_add(init, "op", json_object_new_string("init"));
		json_object_object_add(init, "encoded_public_key", json_object_new_string(spki_b64));
		bool ok = ws_send_json(curl, json_object_to_json_string(init));
		json_object_put(init);
		json_object_put(jr);
		return ok;
	}

	if (strcmp(op, "nonce_proof") == 0) {
		const char *enc = jstr(jr, "encrypted_nonce");
		uint8_t cipher[512];
		int clen = platform_b64_decode(enc, cipher, sizeof(cipher));
		if (clen > 0) {
			uint8_t plain[512];
			size_t plen = sizeof(plain);
			if (rsa_oaep_sha256_decrypt(pkey, cipher, (size_t)clen, plain, &plen)) {
				uint8_t digest[32];
				char proof[64];
				// Discord Remote Auth v2 expects base64url(SHA-256(decrypted_nonce)) without '=' padding.
				if (platform_sha256(plain, plen, digest) &&
				    platform_b64url_encode_nopad(digest, sizeof(digest), proof, sizeof(proof))) {
					json_object *resp = json_object_new_object();
					json_object_object_add(resp, "op", json_object_new_string("nonce_proof"));
					json_object_object_add(resp, "proof", json_object_new_string(proof));
					ws_send_json(curl, json_object_to_json_string(resp));
					json_object_put(resp);
				}
				OPENSSL_cleanse(plain, sizeof(plain));
			}
		}
		json_object_put(jr);
		return true;
	}

	if (strcmp(op, "pending_remote_init") == 0) {
		const char *fp = jstr(jr, "fingerprint");
		if (!fp[0] || strcmp(fp, expected_fp) != 0) {
			set_state(AUTH_ERROR, "Fingerprint verification failed");
			if (g_app.log_perf) fprintf(stderr, "[auth_qr] fingerprint mismatch got=%s exp=%s\n", fp, expected_fp);
			json_object_put(jr);
			return false;
		}
		char url[256];
		snprintf(url, sizeof(url), "https://discord.com/ra/%.200s", fp);
		encode_qr_into_snap(url, fp);
		if (g_app.log_perf) fprintf(stderr, "[auth_qr] fingerprint verified url=%s\n", url);
		json_object_put(jr);
		return true;
	}

	if (strcmp(op, "pending_ticket") == 0) {
		const char *enc = jstr(jr, "encrypted_user_payload");
		uint8_t cipher[512];
		int clen = platform_b64_decode(enc, cipher, sizeof(cipher));
		if (clen > 0) {
			uint8_t plain[512];
			size_t plen = sizeof(plain);
			if (rsa_oaep_sha256_decrypt(pkey, cipher, (size_t)clen, plain, &plen) && plen < sizeof(plain)) {
				plain[plen] = '\0';
				char copy[512];
				memcpy(copy, plain, plen + 1);
				char *p1 = strchr(copy, ':');
				char *p2 = p1 ? strchr(p1 + 1, ':') : NULL;
				char *p3 = p2 ? strchr(p2 + 1, ':') : NULL;
				pthread_mutex_lock(&g_auth_lock);
				g_snap.state = AUTH_SCANNED;
				snprintf(g_snap.status, sizeof(g_snap.status), "Confirm login on your phone");
				if (p1 && p2 && p3) {
					*p1 = *p2 = *p3 = '\0';
					snprintf(g_snap.preview_id, sizeof(g_snap.preview_id), "%.31s", copy);
					snprintf(g_snap.preview_avatar, sizeof(g_snap.preview_avatar), "%.95s", p2 + 1);
					snprintf(g_snap.preview_name, sizeof(g_snap.preview_name), "%.95s", p3 + 1);
				}
				pthread_mutex_unlock(&g_auth_lock);
				OPENSSL_cleanse(plain, sizeof(plain));
				store_wake_ui();
			}
		}
		json_object_put(jr);
		return true;
	}

	if (strcmp(op, "cancel") == 0) {
		pthread_mutex_lock(&g_auth_lock);
		g_snap.state = AUTH_CANCELLED;
		g_snap.preview_id[0] = g_snap.preview_name[0] = g_snap.preview_avatar[0] = '\0';
		snprintf(g_snap.status, sizeof(g_snap.status), "Login cancelled — tap refresh QR");
		pthread_mutex_unlock(&g_auth_lock);
		store_wake_ui();
		json_object_put(jr);
		return false;
	}

	if (strcmp(op, "pending_login") == 0) {
		const char *ticket = jstr(jr, "ticket");
		set_state(AUTH_EXCHANGING, "Signing in...");
		char enc_token[1024];
		if (rest_remote_auth_login(ticket, enc_token, sizeof(enc_token))) {
			uint8_t cipher[768];
			int clen = platform_b64_decode(enc_token, cipher, sizeof(cipher));
			if (clen > 0) {
				uint8_t plain[512];
				size_t plen = sizeof(plain);
				if (rsa_oaep_sha256_decrypt(pkey, cipher, (size_t)clen, plain, &plen) && plen < sizeof(plain)) {
					plain[plen] = '\0';
					struct ztd_config cfg = config_snapshot();
					snprintf(cfg.token, sizeof(cfg.token), "%.255s", (char *)plain);
					config_save(&cfg);
					pthread_mutex_lock(&g_auth_lock);
					snprintf(g_done_token, sizeof(g_done_token), "%.255s", (char *)plain);
					g_done_ready = true;
					g_snap.state = AUTH_DONE;
					snprintf(g_snap.status, sizeof(g_snap.status), "Signed in");
					pthread_mutex_unlock(&g_auth_lock);
					OPENSSL_cleanse(plain, sizeof(plain));
					OPENSSL_cleanse(enc_token, sizeof(enc_token));
					OPENSSL_cleanse(cipher, sizeof(cipher));
					*session_done = true;
					store_wake_ui();
					json_object_put(jr);
					return false;
				}
			}
		}
		set_state(AUTH_ERROR, "Token exchange failed — tap refresh QR");
		json_object_put(jr);
		return false;
	}

	json_object_put(jr);
	return true;
}

static void run_one_session(void) {
	pthread_mutex_lock(&g_auth_lock);
	memset(&g_snap, 0, sizeof(g_snap));
	g_snap.state = AUTH_CONNECTING;
	snprintf(g_snap.status, sizeof(g_snap.status), "Connecting to Discord...");
	pthread_mutex_unlock(&g_auth_lock);
	store_wake_ui();

	EVP_PKEY *pkey = gen_rsa2048();
	if (!pkey) {
		set_state(AUTH_ERROR, "RSA key generation failed");
		return;
	}
	unsigned char *spki_der = NULL;
	int spki_len = i2d_PUBKEY(pkey, &spki_der);
	if (spki_len <= 0 || !spki_der) {
		EVP_PKEY_free(pkey);
		set_state(AUTH_ERROR, "Public key export failed");
		return;
	}
	char spki_b64[1024];
	uint8_t spki_hash[32];
	char expected_fp[64];
	if (!platform_b64_encode(spki_der, (size_t)spki_len, spki_b64, sizeof(spki_b64)) ||
	    !platform_sha256(spki_der, (size_t)spki_len, spki_hash) ||
	    !platform_b64url_encode_nopad(spki_hash, sizeof(spki_hash), expected_fp, sizeof(expected_fp))) {
		OPENSSL_free(spki_der);
		EVP_PKEY_free(pkey);
		set_state(AUTH_ERROR, "Key encoding failed");
		return;
	}
	OPENSSL_free(spki_der);

	CURL *curl = curl_easy_init();
	if (!curl) {
		EVP_PKEY_free(pkey);
		set_state(AUTH_ERROR, "HTTP init failed");
		return;
	}
	struct curl_slist *hdrs = NULL;
	hdrs = curl_slist_append(hdrs, "Origin: https://discord.com");
	curl_easy_setopt(curl, CURLOPT_URL, "wss://remote-auth-gateway.discord.gg/?v=2");
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, ZTD_WEB_UA);
	curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);

	CURLcode rc = curl_easy_perform(curl);
	if (rc != CURLE_OK) {
		if (g_app.log_perf) fprintf(stderr, "[auth_qr] ws connect failed: %s\n", curl_easy_strerror(rc));
		curl_slist_free_all(hdrs);
		curl_easy_cleanup(curl);
		EVP_PKEY_free(pkey);
		set_state(AUTH_ERROR, "Connection failed — tap refresh QR");
		return;
	}

	curl_socket_t sock = CURL_SOCKET_BAD;
	curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);

	uint64_t hb_interval_ms = 41250;
	uint64_t next_hb = platform_now_ms() + hb_interval_ms;
	bool session_done = false;
	char frame_buf[8192];
	size_t frame_len = 0;

	while (!atomic_load_explicit(&g_stop, memory_order_acquire) &&
	       !atomic_load_explicit(&g_restart, memory_order_acquire)) {
		uint64_t now = platform_now_ms();
		if (now >= next_hb) {
			ws_send_json(curl, "{\"op\":\"heartbeat\"}");
			next_hb = now + hb_interval_ms;
		}
		char chunk[2048];
		size_t rlen = 0;
		const struct curl_ws_frame *meta = NULL;
		CURLcode rrc = curl_ws_recv(curl, chunk, sizeof(chunk), &rlen, &meta);
		if (rrc == CURLE_AGAIN) {
			if (sock != CURL_SOCKET_BAD) {
				struct pollfd pfd = { .fd = sock, .events = POLLIN };
				poll(&pfd, 1, 200);
			} else {
				usleep(100000);
			}
			continue;
		}
		if (rrc != CURLE_OK) {
			if (!atomic_load_explicit(&g_stop, memory_order_acquire) &&
			    !atomic_load_explicit(&g_restart, memory_order_acquire) && !session_done) {
				set_state(AUTH_ERROR, "Session closed — tap refresh QR");
			}
			break;
		}
		if (meta && (meta->flags & CURLWS_CLOSE)) {
			unsigned code = 0;
			if (rlen >= 2) code = ((unsigned)(unsigned char)chunk[0] << 8) | (unsigned char)chunk[1];
			if (g_app.log_perf) fprintf(stderr, "[auth_qr] ws close code=%u\n", code);
			if (code == 4003) set_state(AUTH_CANCELLED, "QR expired — tap refresh QR");
			else if (!session_done) set_state(AUTH_ERROR, "Disconnected — tap refresh QR");
			break;
		}
		if (meta && (meta->flags & CURLWS_PING)) {
			size_t sent = 0;
			curl_ws_send(curl, chunk, rlen, &sent, 0, CURLWS_PONG);
			continue;
		}
		if (frame_len + rlen + 1 < sizeof(frame_buf)) {
			memcpy(frame_buf + frame_len, chunk, rlen);
			frame_len += rlen;
			frame_buf[frame_len] = '\0';
		}
		if (meta && meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT)) {
			if ((meta->flags & CURLWS_TEXT) && frame_len > 0) {
				if (!handle_frame(curl, pkey, spki_b64, expected_fp, frame_buf, &hb_interval_ms, &session_done)) {
					frame_len = 0;
					break;
				}
				next_hb = platform_now_ms() + hb_interval_ms;
			}
			frame_len = 0;
		}
	}

	curl_slist_free_all(hdrs);
	curl_easy_cleanup(curl);
	EVP_PKEY_free(pkey);
}

static void *auth_thread(void *arg) {
	(void)arg;
	while (!atomic_load_explicit(&g_stop, memory_order_acquire)) {
		atomic_store_explicit(&g_restart, false, memory_order_release);
		run_one_session();
		pthread_mutex_lock(&g_auth_lock);
		ensure_cond_locked();
		bool done = g_done_ready;
		if (done || atomic_load_explicit(&g_stop, memory_order_acquire)) {
			pthread_mutex_unlock(&g_auth_lock);
			break;
		}
		while (!atomic_load_explicit(&g_stop, memory_order_acquire) &&
		       !atomic_load_explicit(&g_restart, memory_order_acquire)) {
			uint64_t wait_ms = platform_now_ms() + 1000;
			struct timespec ts = { (time_t)(wait_ms / 1000ULL), (long)((wait_ms % 1000ULL) * 1000000ULL) };
			pthread_cond_timedwait(&g_auth_cond, &g_auth_lock, &ts);
		}
		pthread_mutex_unlock(&g_auth_lock);
	}
	atomic_store_explicit(&g_running, false, memory_order_release);
	return NULL;
}

void auth_qr_start(void) {
	pthread_mutex_lock(&g_auth_lock);
	ensure_cond_locked();
	if (atomic_load_explicit(&g_running, memory_order_acquire)) {
		pthread_mutex_unlock(&g_auth_lock);
		return;
	}
	bool need_join = g_thread_started;
	pthread_t old_th = g_thread;
	g_thread_started = false;
	pthread_mutex_unlock(&g_auth_lock);

	if (need_join) pthread_join(old_th, NULL);

	pthread_mutex_lock(&g_auth_lock);
	if (atomic_load_explicit(&g_running, memory_order_acquire)) {
		pthread_mutex_unlock(&g_auth_lock);
		return;
	}
	atomic_store_explicit(&g_stop, false, memory_order_release);
	atomic_store_explicit(&g_restart, false, memory_order_release);
	g_done_ready = false;
	memset(g_done_token, 0, sizeof(g_done_token));
	atomic_store_explicit(&g_running, true, memory_order_release);
	if (pthread_create(&g_thread, NULL, auth_thread, NULL) == 0) {
		g_thread_started = true;
	} else {
		atomic_store_explicit(&g_running, false, memory_order_release);
	}
	pthread_mutex_unlock(&g_auth_lock);
}

void auth_qr_stop(void) {
	pthread_mutex_lock(&g_auth_lock);
	ensure_cond_locked();
	atomic_store_explicit(&g_stop, true, memory_order_release);
	atomic_store_explicit(&g_restart, true, memory_order_release);
	pthread_cond_broadcast(&g_auth_cond);
	bool need_join = g_thread_started;
	pthread_t th = g_thread;
	g_thread_started = false;
	pthread_mutex_unlock(&g_auth_lock);
	if (need_join) pthread_join(th, NULL);
}

void auth_qr_restart(void) {
	pthread_mutex_lock(&g_auth_lock);
	ensure_cond_locked();
	bool r = atomic_load_explicit(&g_running, memory_order_acquire);
	if (r) {
		atomic_store_explicit(&g_restart, true, memory_order_release);
		pthread_cond_broadcast(&g_auth_cond);
	}
	pthread_mutex_unlock(&g_auth_lock);
	if (!r) auth_qr_start();
}

void auth_qr_snapshot_into(struct ztd_auth_snap *out) {
	if (!out) return;
	pthread_mutex_lock(&g_auth_lock);
	*out = g_snap;
	pthread_mutex_unlock(&g_auth_lock);
}

struct ztd_auth_snap auth_qr_snapshot(void) {
	struct ztd_auth_snap s;
	auth_qr_snapshot_into(&s);
	return s;
}

bool auth_qr_poll_done(char *token_out, size_t n) {
	bool ready = false;
	pthread_mutex_lock(&g_auth_lock);
	if (g_done_ready) {
		if (token_out) snprintf(token_out, n, "%s", g_done_token);
		OPENSSL_cleanse(g_done_token, sizeof(g_done_token));
		g_done_ready = false;
		ready = true;
	}
	pthread_mutex_unlock(&g_auth_lock);
	return ready;
}
