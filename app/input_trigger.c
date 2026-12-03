#include "input_trigger.h"
#include "token_manager.h"

#include <axsdk/axevent.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

/*
 * Digital input trigger.
 *
 * Subscribes to the device's input-port state topic:
 *   tns1:Device / tnsaxis:IO / Port
 *     source key "port"  (xsd:int, 0-based: 0 = "Port 1", -1 = "Any")
 *     data   key "state" (xsd:boolean, property state)
 *
 * The configured port value is the DEVICE-NATIVE 0-based index, matching
 * both this event's "port" key and the root.IOPort.I<n> parameters.  The
 * settings UI shows a friendly "Port <n+1>" label but stores <n>.
 *
 * All functions except input_trigger_health run on the GLib main loop.
 */

#define BASELINE_WINDOW_US  (G_GINT64_CONSTANT(1000) * 1000)
/* A door-controller relay can chatter; one physical grant must mint exactly
 * one token.  Rising edges closer together than this are treated as bounce. */
#define DEBOUNCE_US         (G_GINT64_CONSTANT(500) * 1000)

static AXEventHandler *g_event_handler    = NULL;
static guint           g_subscription_id  = 0;
static int             g_current_port     = -2;   /* -2 = not subscribed */
static gint64          g_subscribed_at_us = 0;
static gint64          g_last_edge_us     = 0;
static gboolean        g_baseline_pending = FALSE;

static GMutex          g_health_lock;
static int             g_h_port = -2;

void input_trigger_health(int *port)
{
    g_mutex_lock(&g_health_lock);
    if (port) *port = g_h_port;
    g_mutex_unlock(&g_health_lock);
}

static void health_set(int port)
{
    g_mutex_lock(&g_health_lock);
    g_h_port = port;
    g_mutex_unlock(&g_health_lock);
}

/* "none"/"disabled"/empty = off.  A bare "0" is a valid port (Port 1). */
static bool is_disabled(const char *port)
{
    return (!port || !port[0] ||
            strcmp(port, "none") == 0 ||
            strcmp(port, "disabled") == 0);
}

/* Strict decimal 0..65535; returns -1 if invalid. */
static int parse_port(const char *port)
{
    if (!port || !port[0])
        return -1;
    char *end = NULL;
    long p = strtol(port, &end, 10);
    if (!end || *end != '\0' || p < 0 || p > 65535)
        return -1;
    return (int)p;
}

static void on_digital_input(guint subscription, AXEvent *event, gpointer user_data)
{
    (void)subscription;
    (void)user_data;

    AXEventKeyValueSet *kv = (AXEventKeyValueSet *)ax_event_get_key_value_set(event);
    if (!kv) { ax_event_free(event); return; }

    /* Re-check the port (the subscription filters too). */
    gint port_val = 0;
    GError *err = NULL;
    if (ax_event_key_value_set_get_integer(kv, "port", NULL, &port_val, &err) &&
        port_val != g_current_port) {
        if (err) g_error_free(err);
        ax_event_free(event);
        return;
    }
    if (err) { g_error_free(err); err = NULL; }

    gboolean state = FALSE;
    bool have_state = ax_event_key_value_set_get_boolean(kv, "state", NULL, &state, &err);
    if (err) { g_error_free(err); err = NULL; }

    gint64 now = g_get_monotonic_time();
    bool is_baseline = false;
    if (g_baseline_pending) {
        g_baseline_pending = FALSE;
        if (have_state && state && now - g_subscribed_at_us < BASELINE_WINDOW_US)
            is_baseline = true;
    }

    if ((have_state && !state) || is_baseline) {   /* falling edge / baseline */
        ax_event_free(event);
        return;
    }

    if (g_last_edge_us && now - g_last_edge_us < DEBOUNCE_US) {
        syslog(LOG_INFO, "antitailgate: I/O port %d edge ignored (debounce)",
               g_current_port);
        ax_event_free(event);
        return;
    }
    g_last_edge_us = now;

    syslog(LOG_INFO, "antitailgate: I/O port %d rising edge — creating token",
           g_current_port);
    char source[32];
    snprintf(source, sizeof source, "IO Port %d", g_current_port + 1);
    token_add("", source);

    ax_event_free(event);
}

static AXEventKeyValueSet *build_key_set(int port)
{
    AXEventKeyValueSet *kv = ax_event_key_value_set_new();
    ax_event_key_value_set_add_key_value(kv, "topic0", "tns1", "Device",
                                         AX_VALUE_TYPE_STRING, NULL);
    ax_event_key_value_set_add_key_value(kv, "topic1", "tnsaxis", "IO",
                                         AX_VALUE_TYPE_STRING, NULL);
    ax_event_key_value_set_add_key_value(kv, "topic2", "tnsaxis", "Port",
                                         AX_VALUE_TYPE_STRING, NULL);
    /* Filter on the port source key so we only wake for the chosen input. */
    gint p = port;
    ax_event_key_value_set_add_key_value(kv, "port", NULL, &p,
                                         AX_VALUE_TYPE_INT, NULL);
    return kv;
}

static void unsubscribe_current(void)
{
    if (g_event_handler && g_subscription_id)
        ax_event_handler_unsubscribe(g_event_handler, g_subscription_id, NULL);
    g_subscription_id = 0;
    g_current_port = -2;
    health_set(-2);
}

static bool do_subscribe(int port)
{
    if (!g_event_handler) {
        g_event_handler = ax_event_handler_new();
        if (!g_event_handler) {
            syslog(LOG_WARNING, "antitailgate: ax_event_handler_new() failed for I/O input");
            return false;
        }
    }
    GError *err = NULL;
    AXEventKeyValueSet *kv = build_key_set(port);
    if (!ax_event_handler_subscribe(g_event_handler, kv, &g_subscription_id,
                                    on_digital_input, NULL, &err)) {
        syslog(LOG_WARNING, "antitailgate: I/O input subscribe failed (%s)",
               err ? err->message : "unknown");
        if (err) g_error_free(err);
        ax_event_key_value_set_free(kv);
        g_subscription_id = 0;
        return false;
    }
    ax_event_key_value_set_free(kv);
    g_current_port = port;
    g_subscribed_at_us = g_get_monotonic_time();
    g_last_edge_us = 0;
    g_baseline_pending = TRUE;
    health_set(port);
    syslog(LOG_INFO, "antitailgate: subscribed to I/O port %d (shown as Port %d)",
           port, port + 1);
    return true;
}

/* ------------------------------------------------------------------ */
/* Public API — main loop only                                        */
/* ------------------------------------------------------------------ */

bool input_trigger_init(const char *port)
{
    return input_trigger_resubscribe(port);
}

bool input_trigger_resubscribe(const char *port)
{
    if (is_disabled(port)) {
        unsubscribe_current();   /* keep the handler; freeing can block */
        return true;
    }
    int p = parse_port(port);
    if (p < 0) {
        syslog(LOG_WARNING, "antitailgate: invalid I/O port '%s'; input trigger off",
               port);
        unsubscribe_current();
        return false;
    }
    /* Idempotent: unchanged port keeps the existing subscription. */
    if (g_event_handler && g_subscription_id && p == g_current_port)
        return true;

    unsubscribe_current();
    return do_subscribe(p);
}

void input_trigger_cleanup(void)
{
    unsubscribe_current();
    if (g_event_handler) {
        ax_event_handler_free(g_event_handler);
        g_event_handler = NULL;
    }
}
