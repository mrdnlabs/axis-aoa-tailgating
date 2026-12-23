#include "settings.h"
#include "config.h"
#include "validate.h"
#include "event_subscriber.h"
#include "input_trigger.h"
#include "token_manager.h"

#include <axsdk/axparameter.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

/* AXParameter names (short form; the group is root.Aoa_entryverify). */
#define P_TTL        "TokenExpirationSeconds"
#define P_AOA        "AoaScenarioId"
#define P_INPUT      "InputTriggerPort"
#define P_CLEAR      "AlarmClearSeconds"
#define P_TYPE       "AlarmActionType"
#define P_TLS        "AlarmActionTlsMode"
#define P_HOST       "AlarmActionHost"
#define P_PORT       "AlarmActionPort"
#define P_DURATION   "AlarmActionDuration"
#define P_USER       "AlarmActionUser"
#define P_PASS       "AlarmActionPass"
#define P_PIN        "AlarmActionPin"
#define P_URL        "AlarmActionUrl"
#define P_METHOD     "AlarmActionMethod"
#define P_PAYLOAD    "AlarmActionPayload"
#define P_HEADER     "AlarmActionHeader"

#define K_CLEAR_PASS   "AlarmActionClearPass"
#define K_CLEAR_HEADER "AlarmActionClearHeader"
#define K_CLEAR_PIN    "AlarmActionClearPin"

static Settings g_settings;
static GMutex   g_settings_lock;   /* guards g_settings */
static GMutex   g_apply_lock;      /* serializes settings_apply / reset */
static bool     g_ready = false;
static AXParameter *g_ax = NULL;   /* borrowed from config.c for callbacks */

/* ------------------------------------------------------------------ */
/* Enum <-> string                                                     */
/* ------------------------------------------------------------------ */

const char *alarm_type_to_str(AlarmActionType t)
{
    switch (t) {
        case ALARM_VIRTUAL_INPUT: return "virtual_input";
        case ALARM_A9210_OUTPUT:  return "a9210_output";
        case ALARM_CUSTOM_HTTP:   return "custom_http";
        default:                  return "none";
    }
}

static bool alarm_type_from_str(const char *s, AlarmActionType *out)
{
    if (!s || !strcmp(s, "none"))          { *out = ALARM_NONE;          return true; }
    if (!strcmp(s, "virtual_input"))        { *out = ALARM_VIRTUAL_INPUT; return true; }
    if (!strcmp(s, "a9210_output"))         { *out = ALARM_A9210_OUTPUT;  return true; }
    if (!strcmp(s, "custom_http"))          { *out = ALARM_CUSTOM_HTTP;   return true; }
    return false;
}

const char *alarm_tls_to_str(AlarmTlsMode m)
{
    switch (m) {
        case TLS_PIN:      return "pin";
        case TLS_NOVERIFY: return "noverify";
        case TLS_HTTP:     return "http";
        default:           return "verify";
    }
}

static bool alarm_tls_from_str(const char *s, AlarmTlsMode *out)
{
    if (!s || !s[0] || !strcmp(s, "verify")) { *out = TLS_VERIFY;   return true; }
    if (!strcmp(s, "pin"))                    { *out = TLS_PIN;      return true; }
    if (!strcmp(s, "noverify"))               { *out = TLS_NOVERIFY; return true; }
    if (!strcmp(s, "http"))                   { *out = TLS_HTTP;     return true; }
    return false;
}

/* Authenticated TLS (verify/pin) > unauthenticated TLS > cleartext. */
static int tls_rank(AlarmTlsMode m)
{
    switch (m) {
        case TLS_VERIFY:
        case TLS_PIN:      return 3;
        case TLS_NOVERIFY: return 2;
        default:           return 1;
    }
}

void settings_wipe(Settings *s)
{
    if (!s) return;
    explicit_bzero(s->alarm_pass, sizeof s->alarm_pass);
    explicit_bzero(s->alarm_header, sizeof s->alarm_header);
}

/* ------------------------------------------------------------------ */
/* Defaults + load                                                     */
/* ------------------------------------------------------------------ */

static void fill_defaults(Settings *s)
{
    memset(s, 0, sizeof *s);
    s->token_ttl = 7;
    g_strlcpy(s->aoa_scenario_id, "1", sizeof s->aoa_scenario_id);
    g_strlcpy(s->input_port, "none", sizeof s->input_port);
    s->alarm_clear_seconds = 2;
    s->alarm_type = ALARM_NONE;
    s->alarm_tls = TLS_VERIFY;
    g_strlcpy(s->alarm_port, "1", sizeof s->alarm_port);
    g_strlcpy(s->alarm_duration, "5", sizeof s->alarm_duration);
    g_strlcpy(s->alarm_method, "GET", sizeof s->alarm_method);
}

/* "none" or a strict decimal 0..65535. */
static bool input_port_ok(const char *v)
{
    char err[64];
    return !strcmp(v, "none") ||
           (v[0] && validate_numeric_str(v, 0, 65535, P_INPUT, err, sizeof err));
}

static void load_str(const char *name, const char *dflt,
                     char *dst, size_t dst_len)
{
    char *v = config_get_string(name, dflt);
    g_strlcpy(dst, v ? v : "", dst_len);
    if (v) explicit_bzero(v, strlen(v));
    g_free(v);
}

static void load_from_store(Settings *s)
{
    fill_defaults(s);

    s->token_ttl = config_get_int(P_TTL, 7);
    if (s->token_ttl < 1 || s->token_ttl > 3600) s->token_ttl = 7;

    s->alarm_clear_seconds = config_get_int(P_CLEAR, 2);
    if (s->alarm_clear_seconds < 1 || s->alarm_clear_seconds > 60)
        s->alarm_clear_seconds = 2;

    /* Larger than any field, so an over-long stored value reaches its
     * validator intact and is rejected rather than silently cut to fit. */
    char tmp[2048];
    char err[128];

    load_str(P_AOA, "1", tmp, sizeof tmp);
    if (validate_scenario_id(tmp, P_AOA, err, sizeof err))
        g_strlcpy(s->aoa_scenario_id, tmp, sizeof s->aoa_scenario_id);

    load_str(P_INPUT, "none", tmp, sizeof tmp);
    if (!tmp[0]) g_strlcpy(tmp, "none", sizeof tmp);
    if (input_port_ok(tmp))
        g_strlcpy(s->input_port, tmp, sizeof s->input_port);
    else
        syslog(LOG_WARNING, "aoa_entryverify: ignoring invalid %s '%s'", P_INPUT, tmp);

    load_str(P_TYPE, "none", tmp, sizeof tmp);
    alarm_type_from_str(tmp, &s->alarm_type);

    load_str(P_TLS, "verify", tmp, sizeof tmp);
    alarm_tls_from_str(tmp, &s->alarm_tls);

    load_str(P_HOST, "", tmp, sizeof tmp);
    if (validate_host(tmp, P_HOST, err, sizeof err))
        g_strlcpy(s->alarm_host, tmp, sizeof s->alarm_host);

    load_str(P_PORT, "1", tmp, sizeof tmp);
    if (validate_numeric_str(tmp, 1, 65535, P_PORT, err, sizeof err) && tmp[0])
        g_strlcpy(s->alarm_port, tmp, sizeof s->alarm_port);

    load_str(P_DURATION, "5", tmp, sizeof tmp);
    if (validate_numeric_str(tmp, 1, 3600, P_DURATION, err, sizeof err) && tmp[0])
        g_strlcpy(s->alarm_duration, tmp, sizeof s->alarm_duration);

    load_str(P_USER, "", tmp, sizeof tmp);
    if (validate_text(tmp, 127, P_USER, err, sizeof err))
        g_strlcpy(s->alarm_user, tmp, sizeof s->alarm_user);

    load_str(P_PASS, "", s->alarm_pass, sizeof s->alarm_pass);

    load_str(P_PIN, "", tmp, sizeof tmp);
    if (validate_pinned_key(tmp, P_PIN, err, sizeof err))
        g_strlcpy(s->alarm_pin, tmp, sizeof s->alarm_pin);

    load_str(P_URL, "", tmp, sizeof tmp);
    if (validate_url(tmp, P_URL, err, sizeof err))
        g_strlcpy(s->alarm_url, tmp, sizeof s->alarm_url);

    load_str(P_METHOD, "GET", tmp, sizeof tmp);
    if (!strcmp(tmp, "GET") || !strcmp(tmp, "POST") || !strcmp(tmp, "PUT"))
        g_strlcpy(s->alarm_method, tmp, sizeof s->alarm_method);

    load_str(P_PAYLOAD, "", tmp, sizeof tmp);
    if (validate_text(tmp, 1023, P_PAYLOAD, err, sizeof err))
        g_strlcpy(s->alarm_payload, tmp, sizeof s->alarm_payload);

    load_str(P_HEADER, "", tmp, sizeof tmp);
    if (validate_header(tmp, P_HEADER, err, sizeof err))
        g_strlcpy(s->alarm_header, tmp, sizeof s->alarm_header);
    explicit_bzero(tmp, sizeof tmp);
}

/* ------------------------------------------------------------------ */
/* Resubscribe marshalling (always run on the main loop)              */
/* ------------------------------------------------------------------ */

static gboolean resub_aoa_idle(gpointer data)
{
    event_subscriber_resubscribe((const char *)data);  /* idempotent */
    return G_SOURCE_REMOVE;
}

static gboolean resub_input_idle(gpointer data)
{
    input_trigger_resubscribe((const char *)data);     /* idempotent */
    return G_SOURCE_REMOVE;
}

/* Schedules the resubscribe on the main loop so AXEvent handlers are only
 * ever touched from the dispatch thread.  The destroy notify frees the copy
 * even if the loop has already quit and the idle never runs. */
static void marshal_resub_aoa(const char *id)
{
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, resub_aoa_idle, g_strdup(id), g_free);
}
static void marshal_resub_input(const char *port)
{
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, resub_input_idle, g_strdup(port), g_free);
}

/* ------------------------------------------------------------------ */
/* Change callback (runs on the main loop; never calls ax_parameter_get) */
/* ------------------------------------------------------------------ */

static const char *short_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot ? dot + 1 : name;
}

static void on_param_changed(const gchar *name, const gchar *value, gpointer data)
{
    (void)data;
    const char *n = short_name(name);
    const char *v = value ? value : "";
    char err[128];
    bool resub_aoa = false, resub_input = false;
    int  new_ttl = 0;
    char new_aoa[65] = "", new_port[16] = "";

    g_mutex_lock(&g_settings_lock);
    if (!strcmp(n, P_TTL)) {
        long t = g_ascii_strtoll(v, NULL, 10);
        if (v[0] && validate_numeric_str(v, 1, 3600, n, err, sizeof err) &&
            t != g_settings.token_ttl) {
            g_settings.token_ttl = (int)t;
            new_ttl = (int)t;
        }
    } else if (!strcmp(n, P_CLEAR)) {
        long t = g_ascii_strtoll(v, NULL, 10);
        if (v[0] && validate_numeric_str(v, 1, 60, n, err, sizeof err))
            g_settings.alarm_clear_seconds = (int)t;
    } else if (!strcmp(n, P_AOA)) {
        if (validate_scenario_id(v, n, err, sizeof err) &&
            strcmp(v, g_settings.aoa_scenario_id) != 0) {
            g_strlcpy(g_settings.aoa_scenario_id, v, sizeof g_settings.aoa_scenario_id);
            g_strlcpy(new_aoa, g_settings.aoa_scenario_id, sizeof new_aoa);
            resub_aoa = true;
        }
    } else if (!strcmp(n, P_INPUT)) {
        const char *pv = v[0] ? v : "none";
        if (!input_port_ok(pv)) {
            syslog(LOG_WARNING, "aoa_entryverify: ignoring invalid %s '%s'", P_INPUT, pv);
        } else if (strcmp(pv, g_settings.input_port) != 0) {
            g_strlcpy(g_settings.input_port, pv, sizeof g_settings.input_port);
            g_strlcpy(new_port, g_settings.input_port, sizeof new_port);
            resub_input = true;
        }
    } else if (!strcmp(n, P_TYPE)) {
        alarm_type_from_str(v, &g_settings.alarm_type);
    } else if (!strcmp(n, P_TLS)) {
        alarm_tls_from_str(v, &g_settings.alarm_tls);
    } else if (!strcmp(n, P_HOST)) {
        if (validate_host(v, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_host, v, sizeof g_settings.alarm_host);
    } else if (!strcmp(n, P_PORT)) {
        if (v[0] && validate_numeric_str(v, 1, 65535, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_port, v, sizeof g_settings.alarm_port);
    } else if (!strcmp(n, P_DURATION)) {
        if (v[0] && validate_numeric_str(v, 1, 3600, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_duration, v, sizeof g_settings.alarm_duration);
    } else if (!strcmp(n, P_USER)) {
        if (validate_text(v, 127, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_user, v, sizeof g_settings.alarm_user);
    } else if (!strcmp(n, P_PASS)) {
        g_strlcpy(g_settings.alarm_pass, v, sizeof g_settings.alarm_pass);
    } else if (!strcmp(n, P_PIN)) {
        if (validate_pinned_key(v, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_pin, v, sizeof g_settings.alarm_pin);
    } else if (!strcmp(n, P_URL)) {
        if (validate_url(v, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_url, v, sizeof g_settings.alarm_url);
    } else if (!strcmp(n, P_METHOD)) {
        if (!strcmp(v, "GET") || !strcmp(v, "POST") || !strcmp(v, "PUT"))
            g_strlcpy(g_settings.alarm_method, v, sizeof g_settings.alarm_method);
    } else if (!strcmp(n, P_PAYLOAD)) {
        if (validate_text(v, 1023, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_payload, v, sizeof g_settings.alarm_payload);
    } else if (!strcmp(n, P_HEADER)) {
        if (validate_header(v, n, err, sizeof err))
            g_strlcpy(g_settings.alarm_header, v, sizeof g_settings.alarm_header);
    }
    g_mutex_unlock(&g_settings_lock);

    if (new_ttl)     token_set_expiration(new_ttl);
    if (resub_aoa)   marshal_resub_aoa(new_aoa);
    if (resub_input) marshal_resub_input(new_port);
}

static void register_callbacks(void)
{
    if (!g_ax)
        return;
    const char *names[] = {
        P_TTL, P_AOA, P_INPUT, P_CLEAR, P_TYPE, P_TLS, P_HOST, P_PORT,
        P_DURATION, P_USER, P_PASS, P_PIN, P_URL, P_METHOD, P_PAYLOAD,
        P_HEADER, NULL
    };
    for (const char **p = names; *p; p++) {
        GError *err = NULL;
        if (!ax_parameter_register_callback(g_ax, *p, on_param_changed, NULL, &err)) {
            syslog(LOG_WARNING, "aoa_entryverify: register_callback(%s) failed: %s",
                   *p, err ? err->message : "unknown");
            if (err) g_error_free(err);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void settings_init(void)
{
    g_ax = config_ax_parameter();
    g_mutex_lock(&g_settings_lock);
    load_from_store(&g_settings);
    g_ready = true;
    Settings s = g_settings;
    g_mutex_unlock(&g_settings_lock);
    register_callbacks();
    syslog(LOG_INFO,
           "aoa_entryverify: settings loaded (TTL=%d, scenario=%s, input=%s, "
           "alarm=%s, tls=%s)",
           s.token_ttl, s.aoa_scenario_id, s.input_port,
           alarm_type_to_str(s.alarm_type), alarm_tls_to_str(s.alarm_tls));
    settings_wipe(&s);
}

void settings_get(Settings *out)
{
    g_mutex_lock(&g_settings_lock);
    if (g_ready) {
        *out = g_settings;
    } else {
        fill_defaults(out);
    }
    g_mutex_unlock(&g_settings_lock);
}

int settings_alarm_clear_seconds(void)
{
    g_mutex_lock(&g_settings_lock);
    int v = g_ready ? g_settings.alarm_clear_seconds : 2;
    g_mutex_unlock(&g_settings_lock);
    return (v < 1) ? 1 : (v > 60 ? 60 : v);
}

void settings_to_json(GString *out)
{
    Settings s;
    settings_get(&s);
    g_string_append_c(out, '{');
    g_string_append_printf(out, "\"TokenExpirationSeconds\":%d,", s.token_ttl);
    g_string_append(out, "\"AoaScenarioId\":\"");
    json_escape_append(out, s.aoa_scenario_id);
    g_string_append(out, "\",\"InputTriggerPort\":\"");
    json_escape_append(out, s.input_port);
    g_string_append_printf(out, "\",\"AlarmClearSeconds\":%d,", s.alarm_clear_seconds);
    g_string_append_printf(out, "\"AlarmActionType\":\"%s\",", alarm_type_to_str(s.alarm_type));
    g_string_append_printf(out, "\"AlarmActionTlsMode\":\"%s\",", alarm_tls_to_str(s.alarm_tls));
    g_string_append(out, "\"AlarmActionHost\":\"");
    json_escape_append(out, s.alarm_host);
    g_string_append(out, "\",\"AlarmActionPort\":\"");
    json_escape_append(out, s.alarm_port);
    g_string_append(out, "\",\"AlarmActionDuration\":\"");
    json_escape_append(out, s.alarm_duration);
    g_string_append(out, "\",\"AlarmActionUser\":\"");
    json_escape_append(out, s.alarm_user);
    g_string_append(out, "\",\"AlarmActionUrl\":\"");
    json_escape_append(out, s.alarm_url);
    g_string_append(out, "\",\"AlarmActionMethod\":\"");
    json_escape_append(out, s.alarm_method);
    g_string_append(out, "\",\"AlarmActionPayload\":\"");
    json_escape_append(out, s.alarm_payload);
    /* Secrets: expose only a configured-boolean, never the value. */
    g_string_append_printf(out, "\",\"AlarmActionPassConfigured\":%s,",
                           s.alarm_pass[0] ? "true" : "false");
    g_string_append_printf(out, "\"AlarmActionHeaderConfigured\":%s,",
                           s.alarm_header[0] ? "true" : "false");
    g_string_append_printf(out, "\"AlarmActionPinConfigured\":%s}",
                           s.alarm_pin[0] ? "true" : "false");
    settings_wipe(&s);
}

/* scheme://authority the configured action would actually talk to; "" when
 * no action.  Stored secrets are bound to this: they are only ever sent to
 * the origin they were entered for. */
static void effective_origin(const Settings *s, char *out, size_t len)
{
    out[0] = '\0';
    switch (s->alarm_type) {
        case ALARM_VIRTUAL_INPUT:
        case ALARM_A9210_OUTPUT:
            snprintf(out, len, "%s://%s",
                     s->alarm_tls == TLS_HTTP ? "http" : "https", s->alarm_host);
            for (char *c = out; *c; c++) *c = g_ascii_tolower(*c);
            break;
        case ALARM_CUSTOM_HTTP: {
            const char *se = strstr(s->alarm_url, "://");
            if (!se) break;
            const char *end = strpbrk(se + 3, "/?#");
            size_t n = end ? (size_t)(end - s->alarm_url) : strlen(s->alarm_url);
            if (n >= len) n = len - 1;
            memcpy(out, s->alarm_url, n);
            out[n] = '\0';
            for (char *c = out; *c; c++) *c = g_ascii_tolower(*c);
            break;
        }
        default:
            break;
    }
}

/* Validate one present field into dst; return 1 ok, 0 absent, -1 error. */
static int apply_str(const JsonObject *req, const char *key,
                     bool (*vfn)(const char *, const char *, char *, size_t),
                     char *dst, size_t dst_len, char *err, size_t err_len)
{
    const char *v = NULL;
    int r = json_get_scalar_str(req, key, &v, err, err_len);
    if (r <= 0) return r;
    if (!vfn(v, key, err, err_len)) return -1;
    if (g_strlcpy(dst, v, dst_len) >= dst_len) {   /* never store a cut value */
        snprintf(err, err_len, "Field '%s' is too long", key);
        return -1;
    }
    return 1;
}

/* Keep-if-blank secret: a non-empty value replaces, "" / absent keeps, the
 * clear flag wipes.  Returns -1 on error, else sets supplied / cleared. */
static int apply_secret(const JsonObject *req, const char *key, const char *clear_key,
                        bool (*vfn)(const char *, const char *, char *, size_t),
                        char *dst, size_t dst_len, bool *supplied, bool *cleared,
                        char *err, size_t err_len)
{
    *supplied = *cleared = false;
    const char *v = NULL;
    int rr = json_get_str(req, key, &v, err, err_len);
    if (rr < 0) return -1;
    if (rr == 1 && v[0]) {
        if (!vfn(v, key, err, err_len)) return -1;
        if (g_strlcpy(dst, v, dst_len) >= dst_len) {
            snprintf(err, err_len, "Field '%s' is too long", key);
            return -1;
        }
        *supplied = true;
    }
    bool want_clear = false;
    rr = json_get_bool(req, clear_key, &want_clear, err, err_len);
    if (rr < 0) return -1;
    if (rr == 1 && want_clear) {
        if (*supplied) {
            snprintf(err, err_len, "Both %s and %s given", key, clear_key);
            return -1;
        }
        explicit_bzero(dst, dst_len);
        *cleared = true;
    }
    return 0;
}

/* Also used for the user name: same buffer size, same character rules. */
static bool validate_pass(const char *v, const char *f, char *e, size_t el)
{
    return validate_text(v, 127, f, e, el);
}

static bool validate_payload(const char *v, const char *f, char *e, size_t el)
{
    return validate_text(v, 1023, f, e, el);
}

/* Cross-field rules on the would-be configuration.  May drop a stored header
 * from nw (see the secret-binding note below). */
static bool check_consistency(const Settings *cur, Settings *nw,
                              bool pass_supplied, bool pass_cleared,
                              bool hdr_supplied, bool hdr_cleared,
                              char *err, size_t err_len)
{
    if (nw->alarm_type == ALARM_NONE)
        return true;

    if (nw->alarm_tls == TLS_PIN && !nw->alarm_pin[0]) {
        snprintf(err, err_len, "TLS mode 'pin' requires %s (sha256//...)", P_PIN);
        return false;
    }
    if (nw->alarm_type == ALARM_CUSTOM_HTTP) {
        bool is_https = g_ascii_strncasecmp(nw->alarm_url, "https://", 8) == 0;
        if (nw->alarm_tls == TLS_HTTP && is_https) {
            snprintf(err, err_len, "TLS mode 'http' with an https:// URL would "
                     "disable certificate checks; choose verify, pin, or noverify");
            return false;
        }
        if (nw->alarm_tls != TLS_HTTP && nw->alarm_url[0] && !is_https) {
            snprintf(err, err_len, "URL is http:// but TLS mode is not 'http'");
            return false;
        }
    }

    /* Secret binding: re-pointing the action somewhere else (new origin),
     * weakening its TLS, or swapping the pinned key must not silently carry
     * a stored credential to the new peer.  Otherwise an admin (who cannot
     * read the password back) could exfiltrate it to a server they control. */
    char o_cur[300], o_nw[300];
    effective_origin(cur, o_cur, sizeof o_cur);
    effective_origin(nw, o_nw, sizeof o_nw);
    bool rebound = strcmp(o_cur, o_nw) != 0 ||
                   tls_rank(nw->alarm_tls) < tls_rank(cur->alarm_tls) ||
                   /* Entering pin mode counts too: otherwise a pin staged
                    * while another mode was active is never checked. */
                   (nw->alarm_tls == TLS_PIN &&
                    (cur->alarm_tls != TLS_PIN ||
                     strcmp(cur->alarm_pin, nw->alarm_pin) != 0));
    if (!rebound)
        return true;
    if (cur->alarm_pass[0] && !pass_supplied && !pass_cleared) {
        snprintf(err, err_len, "Changing the alarm destination or its TLS "
                 "settings requires re-entering %s (or setting %s)",
                 P_PASS, K_CLEAR_PASS);
        return false;
    }
    if (cur->alarm_header[0] && !hdr_supplied && !hdr_cleared) {
        if (nw->alarm_type != ALARM_CUSTOM_HTTP) {
            /* Device actions never send the header.  Drop it: kept, it would
             * become bound to this new host and a later switch back to
             * custom_http on that host would send it there. */
            explicit_bzero(nw->alarm_header, sizeof nw->alarm_header);
            return true;
        }
        snprintf(err, err_len, "Changing the alarm destination or its TLS "
                 "settings requires re-entering %s (or setting %s)",
                 P_HEADER, K_CLEAR_HEADER);
        return false;
    }
    return true;
}

/* Copy only the fields that differ between a and b into the live snapshot,
 * so a concurrent param.cgi write to an untouched field is not reverted. */
static void commit_changed_locked(const Settings *a, const Settings *b)
{
#define C_INT(f) if (a->f != b->f) g_settings.f = b->f
#define C_STR(f) if (strcmp(a->f, b->f) != 0) g_strlcpy(g_settings.f, b->f, sizeof g_settings.f)
    C_INT(token_ttl); C_INT(alarm_clear_seconds); C_INT(alarm_type); C_INT(alarm_tls);
    C_STR(aoa_scenario_id); C_STR(input_port); C_STR(alarm_host); C_STR(alarm_port);
    C_STR(alarm_duration); C_STR(alarm_user); C_STR(alarm_pass); C_STR(alarm_pin);
    C_STR(alarm_url); C_STR(alarm_method); C_STR(alarm_payload); C_STR(alarm_header);
#undef C_INT
#undef C_STR
}

static bool settings_apply_locked(const JsonObject *req, GString *updated,
                                  char *err, size_t err_len,
                                  Settings *cur, Settings *nw)
{
    static const char *const allowed[] = {
        P_TTL, P_AOA, P_INPUT, P_CLEAR, P_TYPE, P_TLS, P_HOST, P_PORT,
        P_DURATION, P_USER, P_PASS, P_PIN, P_URL, P_METHOD, P_PAYLOAD,
        P_HEADER, K_CLEAR_PASS, K_CLEAR_HEADER, K_CLEAR_PIN, NULL
    };
    if (!json_object_only_keys(req, allowed, err, err_len))
        return false;

    settings_get(cur);
    *nw = *cur;

    /* ---- Phase 1: validate everything into nw; persist nothing yet ---- */
    int r;

    r = json_get_int(req, P_TTL, 1, 3600, &nw->token_ttl, err, err_len);
    if (r < 0) return false;

    r = json_get_int(req, P_CLEAR, 1, 60, &nw->alarm_clear_seconds, err, err_len);
    if (r < 0) return false;

    r = apply_str(req, P_AOA, validate_scenario_id,
                  nw->aoa_scenario_id, sizeof nw->aoa_scenario_id, err, err_len);
    if (r < 0) return false;

    {   /* input port: "none" or a decimal; empty becomes "none" */
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_INPUT, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1) {
            const char *pv = v[0] ? v : "none";
            if (!input_port_ok(pv)) {
                snprintf(err, err_len, "Field '%s' must be \"none\" or a port index "
                         "0-65535", P_INPUT);
                return false;
            }
            g_strlcpy(nw->input_port, pv, sizeof nw->input_port);
        }
    }
    {
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_TYPE, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1 && !alarm_type_from_str(v, &nw->alarm_type)) {
            snprintf(err, err_len, "Field '%s' must be none, virtual_input, "
                     "a9210_output, or custom_http", P_TYPE);
            return false;
        }
    }
    {
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_TLS, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1 && !alarm_tls_from_str(v, &nw->alarm_tls)) {
            snprintf(err, err_len, "Field '%s' must be verify, pin, noverify, "
                     "or http", P_TLS);
            return false;
        }
    }

    r = apply_str(req, P_HOST, validate_host, nw->alarm_host, sizeof nw->alarm_host, err, err_len);
    if (r < 0) return false;

    {
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_PORT, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1) {
            if (!validate_numeric_str(v, 1, 65535, P_PORT, err, err_len)) return false;
            if (v[0]) g_strlcpy(nw->alarm_port, v, sizeof nw->alarm_port);
        }
    }
    {
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_DURATION, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1) {
            if (!validate_numeric_str(v, 1, 3600, P_DURATION, err, err_len)) return false;
            if (v[0]) g_strlcpy(nw->alarm_duration, v, sizeof nw->alarm_duration);
        }
    }

    r = apply_str(req, P_USER, validate_pass, nw->alarm_user, sizeof nw->alarm_user, err, err_len);
    if (r < 0) return false;

    r = apply_str(req, P_URL, validate_url, nw->alarm_url, sizeof nw->alarm_url, err, err_len);
    if (r < 0) return false;

    {
        const char *v = NULL;
        int rr = json_get_scalar_str(req, P_METHOD, &v, err, err_len);
        if (rr < 0) return false;
        if (rr == 1) {
            if (strcmp(v, "GET") && strcmp(v, "POST") && strcmp(v, "PUT")) {
                snprintf(err, err_len, "Field '%s' must be GET, POST, or PUT", P_METHOD);
                return false;
            }
            g_strlcpy(nw->alarm_method, v, sizeof nw->alarm_method);
        }
    }

    r = apply_str(req, P_PAYLOAD, validate_payload, nw->alarm_payload, sizeof nw->alarm_payload, err, err_len);
    if (r < 0) return false;

    /* Keep-if-blank secrets and the pin: a plain Save from a form whose
     * secret inputs are blank must never erase them. */
    bool pass_sup, pass_clr, hdr_sup, hdr_clr, pin_sup, pin_clr;
    if (apply_secret(req, P_PASS, K_CLEAR_PASS, validate_pass,
                     nw->alarm_pass, sizeof nw->alarm_pass, &pass_sup, &pass_clr,
                     err, err_len) < 0) return false;
    if (apply_secret(req, P_HEADER, K_CLEAR_HEADER, validate_header,
                     nw->alarm_header, sizeof nw->alarm_header, &hdr_sup, &hdr_clr,
                     err, err_len) < 0) return false;
    if (apply_secret(req, P_PIN, K_CLEAR_PIN, validate_pinned_key,
                     nw->alarm_pin, sizeof nw->alarm_pin, &pin_sup, &pin_clr,
                     err, err_len) < 0) return false;

    if (!check_consistency(cur, nw, pass_sup, pass_clr, hdr_sup, hdr_clr, err, err_len))
        return false;

    /* ---- Phase 2: persist changed fields.  A field that fails to persist
     * is reverted in nw so the snapshot never claims a value AXParameter
     * does not hold; the request then fails with 500. ---- */
    const char *failed = NULL;
#define ADD_UPDATED(pname) \
    g_string_append_printf(updated, "%s\"%s\"", updated->len ? "," : "", pname)
#define P_STR(field, pname) do { \
        if (strcmp(cur->field, nw->field) != 0) { \
            if (config_set(pname, nw->field)) ADD_UPDATED(pname); \
            else { g_strlcpy(nw->field, cur->field, sizeof nw->field); failed = pname; } \
        } } while (0)
#define P_INT(field, pname, tostr) do { \
        if (cur->field != nw->field) { \
            if (config_set(pname, tostr)) ADD_UPDATED(pname); \
            else { nw->field = cur->field; failed = pname; } \
        } } while (0)

    /* Secrets first.  If one cannot be written, stop there: saving the new
     * destination anyway would pair it with the old credential. */
    P_STR(alarm_pass, P_PASS);
    P_STR(alarm_header, P_HEADER);
    P_STR(alarm_pin, P_PIN);
    if (failed) {
        Settings keep = *cur;
        g_strlcpy(keep.alarm_pass, nw->alarm_pass, sizeof keep.alarm_pass);
        g_strlcpy(keep.alarm_header, nw->alarm_header, sizeof keep.alarm_header);
        g_strlcpy(keep.alarm_pin, nw->alarm_pin, sizeof keep.alarm_pin);
        *nw = keep;             /* the remaining writes become no-ops */
        settings_wipe(&keep);
    }

    char ttl_s[16], clr_s[16];
    snprintf(ttl_s, sizeof ttl_s, "%d", nw->token_ttl);
    snprintf(clr_s, sizeof clr_s, "%d", nw->alarm_clear_seconds);
    P_INT(token_ttl, P_TTL, ttl_s);
    P_INT(alarm_clear_seconds, P_CLEAR, clr_s);
    P_STR(aoa_scenario_id, P_AOA);
    P_STR(input_port, P_INPUT);
    P_INT(alarm_type, P_TYPE, alarm_type_to_str(nw->alarm_type));
    P_INT(alarm_tls, P_TLS, alarm_tls_to_str(nw->alarm_tls));
    P_STR(alarm_host, P_HOST);
    P_STR(alarm_port, P_PORT);
    P_STR(alarm_duration, P_DURATION);
    P_STR(alarm_user, P_USER);
    P_STR(alarm_url, P_URL);
    P_STR(alarm_method, P_METHOD);
    P_STR(alarm_payload, P_PAYLOAD);
#undef P_INT
#undef P_STR
#undef ADD_UPDATED

    /* Refresh the snapshot directly so a GET right after this POST is
     * current, without waiting for the deferred change callback. */
    g_mutex_lock(&g_settings_lock);
    commit_changed_locked(cur, nw);
    g_mutex_unlock(&g_settings_lock);

    if (cur->token_ttl != nw->token_ttl)
        token_set_expiration(nw->token_ttl);
    if (strcmp(cur->aoa_scenario_id, nw->aoa_scenario_id) != 0)
        marshal_resub_aoa(nw->aoa_scenario_id);
    if (strcmp(cur->input_port, nw->input_port) != 0)
        marshal_resub_input(nw->input_port);

    if (failed) {
        snprintf(err, err_len, "Failed to persist %s; not all changes were saved", failed);
        syslog(LOG_ERR, "aoa_entryverify: %s", err);
        return false;
    }
    return true;
}

int settings_apply(const JsonObject *req, GString *updated,
                   char *err, size_t err_len)
{
    Settings cur, nw;
    g_mutex_lock(&g_apply_lock);
    err[0] = '\0';
    bool ok = settings_apply_locked(req, updated, err, err_len, &cur, &nw);
    g_mutex_unlock(&g_apply_lock);
    settings_wipe(&cur);
    settings_wipe(&nw);
    if (ok) return 200;
    return (strncmp(err, "Failed to persist", 17) == 0) ? 500 : 400;
}

bool settings_reset_defaults(void)
{
    Settings d;
    fill_defaults(&d);

    static const struct { const char *name, *value; } defs[] = {
        { P_PASS, "" },       { P_HEADER, "" },      { P_PIN, "" },
        { P_TYPE, "none" },   { P_TLS, "verify" },   { P_HOST, "" },
        { P_PORT, "1" },      { P_DURATION, "5" },   { P_USER, "" },
        { P_URL, "" },        { P_METHOD, "GET" },   { P_PAYLOAD, "" },
        { P_TTL, "7" },       { P_AOA, "1" },        { P_INPUT, "none" },
        { P_CLEAR, "2" },
    };
    bool ok = true;

    g_mutex_lock(&g_apply_lock);
    for (size_t i = 0; i < G_N_ELEMENTS(defs); i++)
        if (!config_set(defs[i].name, defs[i].value))   /* logs the failure */
            ok = false;

    g_mutex_lock(&g_settings_lock);
    settings_wipe(&g_settings);
    g_settings = d;
    g_mutex_unlock(&g_settings_lock);
    g_mutex_unlock(&g_apply_lock);

    token_set_expiration(d.token_ttl);
    marshal_resub_aoa("1");
    marshal_resub_input("none");
    return ok;
}

bool settings_build_alarm_urls(const Settings *s,
                               char *url, size_t url_len,
                               char *err, size_t err_len)
{
    url[0] = '\0';
    const char *scheme = (s->alarm_tls == TLS_HTTP) ? "http" : "https";

    if (s->alarm_type != ALARM_NONE && s->alarm_tls == TLS_PIN && !s->alarm_pin[0]) {
        snprintf(err, err_len, "TLS mode 'pin' but no pinned key is configured");
        return false;
    }

    if (s->alarm_type == ALARM_VIRTUAL_INPUT) {
        if (!s->alarm_host[0]) { snprintf(err, err_len, "virtual_input requires a host"); return false; }
        snprintf(url, url_len,
                 "%s://%s/axis-cgi/virtualinput/activate.cgi"
                 "?schemaversion=1&port=%s&duration=%s",
                 scheme, s->alarm_host, s->alarm_port, s->alarm_duration);
        return true;
    }
    if (s->alarm_type == ALARM_A9210_OUTPUT) {
        if (!s->alarm_host[0]) { snprintf(err, err_len, "a9210_output requires a host"); return false; }
        /* One request with a device-side timed pulse: action=<port>:/<ms>\
         * so the relay drops even if we crash or shut down mid-pulse. */
        long secs = g_ascii_strtoll(s->alarm_duration[0] ? s->alarm_duration : "5", NULL, 10);
        long ms = secs * 1000;
        if (ms < 1) ms = 1000;
        if (ms > 3600000) ms = 3600000;
        snprintf(url, url_len,
                 "%s://%s/axis-cgi/io/port.cgi?action=%s%%3A%%2F%ld%%5C",
                 scheme, s->alarm_host, s->alarm_port, ms);
        return true;
    }
    if (s->alarm_type == ALARM_CUSTOM_HTTP) {
        if (!s->alarm_url[0]) { snprintf(err, err_len, "custom_http requires a URL"); return false; }
        bool is_https = g_ascii_strncasecmp(s->alarm_url, "https://", 8) == 0;
        if (s->alarm_tls != TLS_HTTP && !is_https) {
            snprintf(err, err_len, "URL is http:// but TLS mode is not 'http'");
            return false;
        }
        if (s->alarm_tls == TLS_HTTP && is_https) {
            snprintf(err, err_len, "TLS mode 'http' with an https:// URL");
            return false;
        }
        g_strlcpy(url, s->alarm_url, url_len);
        return true;
    }
    snprintf(err, err_len, "no alarm action configured");
    return false;
}
