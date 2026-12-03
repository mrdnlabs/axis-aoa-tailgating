#include "event_subscriber.h"
#include "token_manager.h"
#include "alarm_handler.h"

#include <axsdk/axevent.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

/*
 * AOA line-crossing subscription.  Every function here runs on the GLib main
 * loop (callers marshal onto it); only the health snapshot is read from other
 * threads, under g_health_lock.
 */

#define RETRY_INTERVAL_S     30
/* A stateful topic redelivers its current value right after subscribe.  Only
 * an active=true delivery arriving this soon after (re)subscribe is treated
 * as that baseline; anything later is a real crossing.  The window must be
 * time-bounded: if the baseline is active=false, or never arrives, the old
 * "ignore the first delivery" flag swallowed the first genuine crossing. */
#define BASELINE_WINDOW_US   (G_GINT64_CONSTANT(1000) * 1000)

static AXEventHandler *g_event_handler   = NULL;
static guint           g_subscription_id = 0;
static char            g_current_id[65]  = "";
static char            g_desired_id[65]  = "";
static gint64          g_subscribed_at_us = 0;
static gboolean        g_baseline_pending = FALSE;
static guint           g_retry_source     = 0;

static GMutex          g_health_lock;
static bool            g_h_subscribed     = false;
static gint64          g_h_last_event_unix = 0;

static void health_set(bool subscribed)
{
    g_mutex_lock(&g_health_lock);
    g_h_subscribed = subscribed;
    g_mutex_unlock(&g_health_lock);
}

void event_subscriber_health(bool *subscribed, gint64 *last_event_unix)
{
    g_mutex_lock(&g_health_lock);
    if (subscribed)      *subscribed = g_h_subscribed;
    if (last_event_unix) *last_event_unix = g_h_last_event_unix;
    g_mutex_unlock(&g_health_lock);
}

/* ------------------------------------------------------------------ */
/* AXEvent callback                                                    */
/* ------------------------------------------------------------------ */

static void on_line_crossing(guint subscription, AXEvent *event, gpointer user_data)
{
    (void)subscription;
    (void)user_data;

    /* Fence/crossline (non-counting) scenarios fire on the rising edge
     * (active=true) and the falling edge (active=false); only the rising
     * edge is a crossing.  CrosslineCounting scenarios have no 'active' key
     * and fire once per crossing, so they are always processed. */
    bool has_active = false;
    gboolean active_val = FALSE;
    AXEventKeyValueSet *kv = (AXEventKeyValueSet *)ax_event_get_key_value_set(event);
    if (kv) {
        GError *err = NULL;
        if (ax_event_key_value_set_get_boolean(kv, "active", NULL, &active_val, &err))
            has_active = true;
        if (err) g_error_free(err);
    }

    g_mutex_lock(&g_health_lock);
    g_h_last_event_unix = g_get_real_time() / G_USEC_PER_SEC;
    g_mutex_unlock(&g_health_lock);

    /* Baseline: consumed by the FIRST delivery after subscribe, whatever its
     * value, and only honoured inside the short window. */
    bool is_baseline = false;
    if (g_baseline_pending) {
        g_baseline_pending = FALSE;
        if (has_active && active_val &&
            g_get_monotonic_time() - g_subscribed_at_us < BASELINE_WINDOW_US)
            is_baseline = true;
    }

    if (has_active && !active_val) {   /* falling edge */
        ax_event_free(event);
        return;
    }
    if (is_baseline) {
        syslog(LOG_INFO, "antitailgate: AOA baseline (active on subscribe) ignored");
        ax_event_free(event);
        return;
    }

    syslog(LOG_INFO, "antitailgate: AOA crossing event received");

    bool authorized = token_consume("aoa");
    if (!authorized)
        alarm_handler_notify(false);

    ax_event_free(event);
}

/* ------------------------------------------------------------------ */
/* Subscription                                                        */
/*   tnsaxis:CameraApplicationPlatform/ObjectAnalytics/Device1Scenario<id> */
/* ------------------------------------------------------------------ */

static AXEventKeyValueSet *build_key_set(const char *scenario_id)
{
    AXEventKeyValueSet *kv = ax_event_key_value_set_new();

    ax_event_key_value_set_add_key_value(kv,
        "topic0", "tnsaxis", "CameraApplicationPlatform",
        AX_VALUE_TYPE_STRING, NULL);
    ax_event_key_value_set_add_key_value(kv,
        "topic1", "tnsaxis", "ObjectAnalytics",
        AX_VALUE_TYPE_STRING, NULL);

    char scenario_topic[96];
    snprintf(scenario_topic, sizeof(scenario_topic),
             "Device1Scenario%s", scenario_id);
    ax_event_key_value_set_add_key_value(kv,
        "topic2", "tnsaxis", scenario_topic,
        AX_VALUE_TYPE_STRING, NULL);

    return kv;
}

static bool do_subscribe(const char *scenario_id)
{
    GError *err = NULL;
    AXEventKeyValueSet *kv = build_key_set(scenario_id);

    if (!ax_event_handler_subscribe(g_event_handler, kv, &g_subscription_id,
                                    on_line_crossing, NULL, &err)) {
        syslog(LOG_WARNING,
               "antitailgate: AOA subscribe to scenario '%s' failed (%s); "
               "retrying every %ds", scenario_id,
               err ? err->message : "unknown", RETRY_INTERVAL_S);
        if (err) g_error_free(err);
        ax_event_key_value_set_free(kv);
        g_subscription_id = 0;
        return false;
    }

    ax_event_key_value_set_free(kv);
    g_strlcpy(g_current_id, scenario_id, sizeof g_current_id);
    g_subscribed_at_us = g_get_monotonic_time();
    g_baseline_pending = TRUE;
    health_set(true);
    syslog(LOG_INFO, "antitailgate: subscribed to AOA scenario '%s'", scenario_id);
    return true;
}

/* Bring the live subscription in line with g_desired_id.  Keeps the handler
 * across scenario changes (freeing it can block on D-Bus). */
static bool reconcile(void)
{
    if (!g_desired_id[0])
        return false;
    if (g_event_handler && g_subscription_id &&
        strcmp(g_desired_id, g_current_id) == 0)
        return true;   /* idempotent: already on the wanted scenario */

    if (!g_event_handler) {
        g_event_handler = ax_event_handler_new();
        if (!g_event_handler) {
            syslog(LOG_WARNING, "antitailgate: ax_event_handler_new() failed for AOA; "
                   "retrying every %ds", RETRY_INTERVAL_S);
            return false;
        }
    }
    if (g_subscription_id) {
        ax_event_handler_unsubscribe(g_event_handler, g_subscription_id, NULL);
        g_subscription_id = 0;
    }
    g_current_id[0] = '\0';
    health_set(false);
    return do_subscribe(g_desired_id);
}

static gboolean retry_cb(gpointer data)
{
    (void)data;
    if (reconcile()) {
        g_retry_source = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void ensure_retry(bool ok)
{
    if (ok) {
        if (g_retry_source) { g_source_remove(g_retry_source); g_retry_source = 0; }
    } else if (!g_retry_source) {
        g_retry_source = g_timeout_add_seconds(RETRY_INTERVAL_S, retry_cb, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Public API — all calls run on the GLib main loop                    */
/* ------------------------------------------------------------------ */

bool event_subscriber_init(const char *scenario_id)
{
    g_strlcpy(g_desired_id, scenario_id ? scenario_id : "", sizeof g_desired_id);
    bool ok = reconcile();
    ensure_retry(ok);
    return ok;
}

bool event_subscriber_resubscribe(const char *scenario_id)
{
    if (!scenario_id || !scenario_id[0])
        return false;
    g_strlcpy(g_desired_id, scenario_id, sizeof g_desired_id);
    bool ok = reconcile();
    ensure_retry(ok);
    return ok;
}

void event_subscriber_cleanup(void)
{
    if (g_retry_source) { g_source_remove(g_retry_source); g_retry_source = 0; }
    if (g_event_handler) {
        if (g_subscription_id)
            ax_event_handler_unsubscribe(g_event_handler, g_subscription_id, NULL);
        ax_event_handler_free(g_event_handler);
        g_event_handler = NULL;
    }
    g_subscription_id = 0;
    g_current_id[0] = '\0';
    health_set(false);
}
