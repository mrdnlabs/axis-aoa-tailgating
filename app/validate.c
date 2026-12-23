#include "validate.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool has_control_chars(const char *v)
{
    for (const unsigned char *p = (const unsigned char *)v; *p; p++)
        if (*p < 0x20 || *p == 0x7f)
            return true;
    return false;
}

/* Text after "host:" — a decimal port 1..65535, not empty. */
static bool port_suffix_ok(const char *p, const char *field, char *err, size_t err_len)
{
    size_t n = strspn(p, "0123456789");
    if (n == 0 || p[n] != '\0') {
        snprintf(err, err_len, "Field '%s' has a non-numeric port", field);
        return false;
    }
    if (n > 5 || atol(p) < 1 || atol(p) > 65535) {
        snprintf(err, err_len, "Field '%s' port must be between 1 and 65535", field);
        return false;
    }
    return true;
}

bool validate_host(const char *v, const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    if (strlen(v) > 255) {
        snprintf(err, err_len, "Field '%s' is too long", field);
        return false;
    }
    /* Bracketed IPv6: [....]:port */
    if (v[0] == '[') {
        const char *close = strchr(v, ']');
        if (!close || close == v + 1) {
            snprintf(err, err_len, "Field '%s' has an empty or unclosed IPv6 bracket", field);
            return false;
        }
        for (const char *p = v + 1; p < close; p++)
            if (!(isxdigit((unsigned char)*p) || *p == ':' || *p == '.')) {
                snprintf(err, err_len, "Field '%s' is not a valid IPv6 address", field);
                return false;
            }
        if (close[1] == '\0')
            return true;
        if (close[1] != ':') {
            snprintf(err, err_len, "Field '%s' has junk after the IPv6 address", field);
            return false;
        }
        return port_suffix_ok(close + 2, field, err, err_len);
    }
    /* hostname or IPv4, optional :port.  Letters, digits, '.', '-', '_'. */
    for (const char *p = v; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ':' && p != v)
            return port_suffix_ok(p + 1, field, err, err_len);
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_')) {
            snprintf(err, err_len,
                     "Field '%s' must be a hostname or IP (letters, digits, '.', '-', '_', optional ':port')",
                     field);
            return false;
        }
    }
    return true;
}

bool validate_url(const char *v, const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    if (strlen(v) > VALIDATE_URL_MAX) {
        snprintf(err, err_len, "Field '%s' exceeds %d characters", field, VALIDATE_URL_MAX);
        return false;
    }
    if (strncmp(v, "http://", 7) != 0 && strncmp(v, "https://", 8) != 0) {
        snprintf(err, err_len, "Field '%s' must start with http:// or https://", field);
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)v; *p; p++)
        if (*p <= 0x20 || *p == 0x7f) {
            snprintf(err, err_len, "Field '%s' contains a space or control character", field);
            return false;
        }
    /* Reject userinfo: a '@' in the authority (before the first '/' after
     * the scheme) means embedded credentials. */
    const char *authority = strstr(v, "://") + 3;
    if (!*authority || strchr("/?#:", *authority)) {
        snprintf(err, err_len, "Field '%s' has no host", field);
        return false;
    }
    const char *slash = strchr(authority, '/');
    const char *at = strchr(authority, '@');
    if (at && (!slash || at < slash)) {
        snprintf(err, err_len, "Field '%s' must not contain embedded credentials (user@host)", field);
        return false;
    }
    return true;
}

bool validate_header(const char *v, const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    if (strlen(v) > VALIDATE_HEADER_MAX) {
        snprintf(err, err_len, "Field '%s' exceeds %d characters", field, VALIDATE_HEADER_MAX);
        return false;
    }
    if (has_control_chars(v)) {
        snprintf(err, err_len, "Field '%s' contains a control character", field);
        return false;
    }
    const char *colon = strchr(v, ':');
    if (!colon || colon == v) {
        snprintf(err, err_len, "Field '%s' must have the form 'Name: value'", field);
        return false;
    }
    for (const char *p = v; p < colon; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) {
            snprintf(err, err_len, "Field '%s' header name has an invalid character", field);
            return false;
        }
    }
    return true;
}

bool validate_scenario_id(const char *v, const char *field, char *err, size_t err_len)
{
    if (!v || !v[0]) {
        snprintf(err, err_len, "Field '%s' must not be empty", field);
        return false;
    }
    size_t n = strlen(v);
    if (n > 64) {
        snprintf(err, err_len, "Field '%s' is too long", field);
        return false;
    }
    for (const char *p = v; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-')) {
            snprintf(err, err_len, "Field '%s' must be letters, digits, or '-'", field);
            return false;
        }
    }
    return true;
}

bool validate_numeric_str(const char *v, long min, long max,
                          const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    for (const char *p = v; *p; p++)
        if (!isdigit((unsigned char)*p)) {
            snprintf(err, err_len, "Field '%s' must be numeric", field);
            return false;
        }
    errno = 0;
    char *end = NULL;
    long val = strtol(v, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || val < min || val > max) {
        snprintf(err, err_len, "Field '%s' must be between %ld and %ld", field, min, max);
        return false;
    }
    return true;
}

bool validate_pinned_key(const char *v, const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    if (strlen(v) > VALIDATE_PIN_MAX) {
        snprintf(err, err_len, "Field '%s' is too long", field);
        return false;
    }
    /* One or more ';'-separated "sha256//<base64>" entries. */
    const char *p = v;
    while (*p) {
        if (strncmp(p, "sha256//", 8) != 0) {
            snprintf(err, err_len, "Field '%s' entries must begin with 'sha256//'", field);
            return false;
        }
        p += 8;
        const char *start = p;
        while (*p && *p != ';') {
            unsigned char c = (unsigned char)*p;
            if (!(isalnum(c) || c == '+' || c == '/' || c == '=')) {
                snprintf(err, err_len, "Field '%s' has a non-base64 character", field);
                return false;
            }
            p++;
        }
        if (p == start) {
            snprintf(err, err_len, "Field '%s' has an empty hash", field);
            return false;
        }
        if (*p == ';')
            p++;
    }
    return true;
}

bool validate_text(const char *v, size_t max_len,
                   const char *field, char *err, size_t err_len)
{
    if (!v || !v[0])
        return true;
    if (strlen(v) > max_len) {
        snprintf(err, err_len, "Field '%s' exceeds %zu characters", field, max_len);
        return false;
    }
    if (has_control_chars(v)) {
        snprintf(err, err_len, "Field '%s' contains a control character", field);
        return false;
    }
    return true;
}

bool axis_response_error(const char *body, char *msg, size_t msg_len)
{
    if (msg && msg_len)
        msg[0] = '\0';
    if (!body)
        return false;

    const char *text = NULL;
    size_t n = 0;
    const char *tag = strstr(body, "<ErrorDescription>");
    if (tag) {
        text = tag + strlen("<ErrorDescription>");
        n = strcspn(text, "<");
    } else if (strstr(body, "<Error>") || strstr(body, "<GeneralError")) {
        text = "unspecified error";
        n = strlen(text);
    } else {
        const char *p = body + strspn(body, " \t\r\n");
        if (strncmp(p, "# Error", 7) != 0 && strncmp(p, "Error", 5) != 0)
            return false;
        text = p;
        n = strcspn(text, "\r\n");
    }
    while (n && isspace((unsigned char)*text)) { text++; n--; }
    while (n && isspace((unsigned char)text[n - 1])) n--;
    if (msg && msg_len) {
        size_t o = 0;
        for (size_t i = 0; i < n && o + 1 < msg_len; i++) {
            unsigned char c = (unsigned char)text[i];
            msg[o++] = (c < 0x20 || c >= 0x7f) ? ' ' : (char)c;
        }
        msg[o] = '\0';
    }
    return true;
}
