#include "alarm_handler.h"
#include "version.h"
#include "event_publisher.h"
#include "settings.h"
#include "token_manager.h"
#include "validate.h"

#include <curl/curl.h>
#include <errno.h>
#include <glib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <syslog.h>
#include <time.h>

#define COOLDOWN_SECONDS          2
#define MAX_INFLIGHT_WORKERS      8

static int64_t         last_action_mono = 0;
static pthread_mutex_t g_alarm_mutex = PTHREAD_MUTEX_INITIALIZER;

static int             g_workers_inflight = 0;
static pthread_mutex_t g_workers_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_workers_cv;          /* CLOCK_MONOTONIC; set in init */
static atomic_bool     g_shutting_down = false;
static bool            g_workers_drained = true;

static int64_t mono_now_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (int64_t)ts.tv_sec;
}

static bool workers_try_add(void)
{
    bool ok = false;
    pthread_mutex_lock(&g_workers_mtx);
    if (!atomic_load(&g_shutting_down) && g_workers_inflight < MAX_INFLIGHT_WORKERS) {
        g_workers_inflight++;
        ok = true;
    }
    pthread_mutex_unlock(&g_workers_mtx);
    return ok;
}

static void workers_remove(void)
{
    pthread_mutex_lock(&g_workers_mtx);
    if (g_workers_inflight > 0)
        g_workers_inflight--;
    pthread_cond_broadcast(&g_workers_cv);
    pthread_mutex_unlock(&g_workers_mtx);
}

/* First part of the peer's reply; the rest is read and dropped. */
typedef struct {
    char   data[4096];
    size_t len;
} Reply;

static size_t reply_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    Reply *r = userdata;
    size_t n = size * nmemb;
    size_t room = sizeof r->data - 1 - r->len;
    size_t take = n < room ? n : room;
    memcpy(r->data + r->len, ptr, take);
    r->len += take;
    r->data[r->len] = '\0';
    return n;
}

/* Abort in-flight transfers promptly once shutdown starts. */
static int progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow)
{
    (void)clientp; (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    return atomic_load(&g_shutting_down) ? 1 : 0;
}

/* Everything a worker needs, copied so it owns its data. */
typedef struct {
    char         url[1024];
    char         user[128];
    char         pass[128];
    char         method[8];
    char         payload[1024];
    char         header[256];
    char         pin[1024];
    AlarmTlsMode tls;
    bool         device_api;   /* VAPIX peer: check the reply body too */
    uint64_t     alarm_id;
} Job;

static void job_free(Job *j)
{
    if (!j) return;
    explicit_bzero(j->user, sizeof j->user);
    explicit_bzero(j->pass, sizeof j->pass);
    explicit_bzero(j->header, sizeof j->header);
    explicit_bzero(j->payload, sizeof j->payload);
    free(j);
}

/* Log only scheme://host[:port].  Webhook URLs (Slack, Teams, ...) carry
 * their secret in the path or query, so neither is ever logged. */
static void sanitize_url_for_log(const char *in, char *out, size_t out_len)
{
    if (!in || !out || out_len == 0) return;
    out[0] = '\0';
    const char *se = strstr(in, "://");
    if (!se) { snprintf(out, out_len, "<url>"); return; }
    const char *auth = se + 3;
    const char *end = strpbrk(auth, "/?#");
    const char *at = strchr(auth, '@');
    if (at && (!end || at < end)) auth = at + 1;
    size_t sl = (size_t)(se - in);
    size_t al = end ? (size_t)(end - auth) : strlen(auth);
    if (sl + 3 + al + 1 > out_len) { snprintf(out, out_len, "<url>"); return; }
    memcpy(out, in, sl);
    memcpy(out + sl, "://", 3);
    memcpy(out + sl + 3, auth, al);
    out[sl + 3 + al] = '\0';
}

/* A JSON body needs a JSON content type (libcurl's default for a POST is
 * form-urlencoded, which Teams/Slack-style webhooks reject).  There is only
 * one custom header, usually Authorization, so add it here. */
static bool needs_json_content_type(const Job *j)
{
    if (strcmp(j->method, "POST") != 0 && strcmp(j->method, "PUT") != 0)
        return false;
    const char *p = j->payload + strspn(j->payload, " ");
    return (*p == '{' || *p == '[') &&
           g_ascii_strncasecmp(j->header, "Content-Type:", 13) != 0;
}

/* Perform one request.  Returns true if the peer accepted it; status gets a
 * short human-readable result either way. */
static bool do_curl_request(const Job *j, const char *url,
                            char *status, size_t status_len)
{
    g_strlcpy(status, "No response (connection, TLS, or pin failure; "
              "see the device log)", status_len);

    /* Fail closed: "pin" with no pin would otherwise be an unauthenticated
     * connection (VERIFYPEER=0) that looks like a pinned one. */
    if (j->tls == TLS_PIN && !j->pin[0]) {
        syslog(LOG_ERR, "aoa_entryverify: alarm action refused: pin mode without a pin");
        return false;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        syslog(LOG_ERR, "aoa_entryverify: alarm action: curl_easy_init failed");
        return false;
    }
    Reply reply = { .len = 0 };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, reply_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "aoa_entryverify/" APP_VERSION);
    /* No redirects on a credentialed request: a redirect can re-target it
     * (and its auth / body) to another host, or downgrade https->http. */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    /* CURLOPT_PROTOCOLS_STR is an enum (not a macro), so gate on the
     * libcurl version rather than #ifdef.  Added in 7.85.0 (0x075500). */
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif

    /* TLS posture. */
    switch (j->tls) {
        case TLS_VERIFY:
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            break;
        case TLS_PIN:
            /* Pin the peer's public key; still require the hostname match
             * off, since Axis peripherals use IP-only self-signed certs. */
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, j->pin);
            break;
        case TLS_NOVERIFY:
        case TLS_HTTP:
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            break;
    }

    if (j->user[0]) {
        /* Separate options: a ':' in the username can't shift the split. */
        curl_easy_setopt(curl, CURLOPT_USERNAME, j->user);
        curl_easy_setopt(curl, CURLOPT_PASSWORD, j->pass);
        /* Basic sends the password itself; only allow it over an
         * authenticated channel.  Over noverify/http a man-in-the-middle
         * could answer with "WWW-Authenticate: Basic" and harvest it, so
         * only Digest (a challenge-response) is offered there. */
        long auth = (j->tls == TLS_VERIFY || j->tls == TLS_PIN)
                        ? (long)(CURLAUTH_DIGEST | CURLAUTH_BASIC)
                        : (long)CURLAUTH_DIGEST;
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, auth);
    }

    if (!strcmp(j->method, "POST")) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, j->payload);
    } else if (!strcmp(j->method, "PUT")) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, j->payload);
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    struct curl_slist *headers = NULL;
    if (j->header[0])
        headers = curl_slist_append(headers, j->header);
    if (needs_json_content_type(j))
        headers = curl_slist_append(headers, "Content-Type: application/json");
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode res = curl_easy_perform(curl);
    bool ok = false;
    if (res != CURLE_OK) {
        syslog(LOG_ERR, "aoa_entryverify: alarm action failed: %s", curl_easy_strerror(res));
    } else {
        long http_code = 0;
        char why[96];
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        ok = (http_code >= 200 && http_code < 300);
        if (ok && j->device_api && axis_response_error(reply.data, why, sizeof why)) {
            ok = false;
            snprintf(status, status_len, "Device refused the request: %s", why);
        } else {
            snprintf(status, status_len, "HTTP %ld", http_code);
        }
    }

    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return ok;
}

static void *alarm_worker(void *arg)
{
    Job *j = arg;
    char safe[1024];
    sanitize_url_for_log(j->url, safe, sizeof safe);
    syslog(LOG_INFO, "aoa_entryverify: alarm action: %s %s", j->method, safe);

    char status[160];
    bool ok = do_curl_request(j, j->url, status, sizeof status);
    syslog(ok ? LOG_INFO : LOG_WARNING, "aoa_entryverify: alarm action %s: %s",
           ok ? "completed" : "FAILED", status);
    if (j->alarm_id)
        alarm_record_update(j->alarm_id, ok ? "request_succeeded" : "request_failed");

    job_free(j);
    workers_remove();
    return NULL;
}

void alarm_handler_init(void)
{
    /* Monotonic condvar so an NTP step can't stretch or skip the drain. */
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_workers_cv, &ca);
    pthread_condattr_destroy(&ca);
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

bool alarm_handler_drain(int timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec  += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }

    pthread_mutex_lock(&g_workers_mtx);
    while (g_workers_inflight > 0) {
        if (pthread_cond_timedwait(&g_workers_cv, &g_workers_mtx, &deadline) == ETIMEDOUT)
            break;
    }
    int left = g_workers_inflight;
    g_workers_drained = (left == 0);
    pthread_mutex_unlock(&g_workers_mtx);

    if (left)
        syslog(LOG_WARNING,
               "aoa_entryverify: %d alarm worker(s) still in flight after %d ms",
               left, timeout_ms);
    return left == 0;
}

void alarm_handler_begin_shutdown(void)
{
    atomic_store(&g_shutting_down, true);
}

void alarm_handler_cleanup(void)
{
    atomic_store(&g_shutting_down, true);
    /* A worker that outlived the drain may still be inside libcurl; tearing
     * down curl's global state under it is undefined.  Leave it for the
     * process exit instead. */
    if (g_workers_drained)
        curl_global_cleanup();
}

/* Fill a Job from the snapshot for the current action type.  Returns false
 * (reason in err) if the action is not configured / not dispatchable. */
static bool job_from_settings(const Settings *s, Job *j, char *err, size_t err_len)
{
    memset(j, 0, sizeof *j);
    j->device_api = (s->alarm_type == ALARM_VIRTUAL_INPUT ||
                     s->alarm_type == ALARM_A9210_OUTPUT);
    j->tls = s->alarm_tls;
    if (!settings_build_alarm_urls(s, j->url, sizeof j->url, err, err_len))
        return false;
    g_strlcpy(j->user, s->alarm_user, sizeof j->user);
    g_strlcpy(j->pass, s->alarm_pass, sizeof j->pass);
    g_strlcpy(j->pin,  s->alarm_pin,  sizeof j->pin);
    if (s->alarm_type == ALARM_CUSTOM_HTTP) {
        g_strlcpy(j->method,  s->alarm_method,  sizeof j->method);
        g_strlcpy(j->payload, s->alarm_payload, sizeof j->payload);
        g_strlcpy(j->header,  s->alarm_header,  sizeof j->header);
    } else {
        g_strlcpy(j->method, "GET", sizeof j->method);
    }
    return true;
}

void alarm_handler_notify(bool is_test)
{
    syslog(LOG_INFO, "aoa_entryverify: alarm fired (test=%d)", is_test);

    /* The stateful TailgatingAlarm is the canonical notification and fires
     * for every real tailgate, independent of the optional HTTP action.
     * A test does NOT publish it — testing a webhook must not look like a
     * real tailgate to camera rules or the VMS. */
    if (!is_test)
        event_publisher_send_alarm(true);

    Settings s;
    settings_get(&s);

    uint64_t alarm_id = is_test ? 0 : alarm_record_create("pending");

    if (s.alarm_type == ALARM_NONE) {
        if (alarm_id) alarm_record_update(alarm_id, "not_configured");
        goto done;
    }

    if (!is_test) {
        pthread_mutex_lock(&g_alarm_mutex);
        int64_t now = mono_now_sec();
        if (now - last_action_mono < COOLDOWN_SECONDS) {
            pthread_mutex_unlock(&g_alarm_mutex);
            if (alarm_id) alarm_record_update(alarm_id, "skipped_cooldown");
            goto done;
        }
        last_action_mono = now;
        pthread_mutex_unlock(&g_alarm_mutex);
    }

    {
        char err[128];
        Job *j = calloc(1, sizeof *j);
        if (!j) { if (alarm_id) alarm_record_update(alarm_id, "dispatch_failed"); goto done; }
        if (!job_from_settings(&s, j, err, sizeof err)) {
            syslog(LOG_ERR, "aoa_entryverify: alarm action not dispatched: %s", err);
            if (alarm_id) alarm_record_update(alarm_id, "dispatch_failed");
            job_free(j);
            goto done;
        }
        j->alarm_id = alarm_id;

        if (!workers_try_add()) {
            syslog(LOG_WARNING, "aoa_entryverify: alarm worker cap reached / shutting down");
            if (alarm_id) alarm_record_update(alarm_id, "dispatch_failed");
            job_free(j);
            goto done;
        }
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        if (pthread_create(&tid, &attr, alarm_worker, j) != 0) {
            syslog(LOG_ERR, "aoa_entryverify: failed to create alarm worker");
            if (alarm_id) alarm_record_update(alarm_id, "dispatch_failed");
            job_free(j);
            workers_remove();
        }
        pthread_attr_destroy(&attr);
    }

done:
    settings_wipe(&s);
}

bool alarm_handler_test(char *status, size_t status_len)
{
    Settings s;
    settings_get(&s);
    char err[128];
    Job j;
    bool ok = false;
    if (!job_from_settings(&s, &j, err, sizeof err)) {
        g_strlcpy(status, err, status_len);
    } else {
        char safe[1024];
        sanitize_url_for_log(j.url, safe, sizeof safe);
        syslog(LOG_INFO, "aoa_entryverify: alarm action TEST: %s %s", j.method, safe);
        ok = do_curl_request(&j, j.url, status, status_len);
    }
    explicit_bzero(&j, sizeof j);
    settings_wipe(&s);
    return ok;
}
