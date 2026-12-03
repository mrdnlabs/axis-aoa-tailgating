#include "event_publisher.h"
#include "settings.h"

#include <axsdk/axevent.h>
#include <glib.h>
#include <stdbool.h>
#include <syslog.h>

static AXEventHandler *g_pub_handler   = NULL;
static guint           g_declaration_id = 0;
static gint            g_initialized    = 0;     /* atomic; read off-loop */
static guint           g_clear_source_id = 0;
static bool            g_alarm_active    = false; /* main loop only */

bool event_publisher_ready(void)
{
    return g_atomic_int_get(&g_initialized) != 0;
}

/* ------------------------------------------------------------------ */
/* Init: declare the stateful alarm event                             */
/* ------------------------------------------------------------------ */

bool event_publisher_init(void)
{
    GError *err = NULL;

    g_pub_handler = ax_event_handler_new();
    if (!g_pub_handler) {
        syslog(LOG_WARNING, "antitailgate: event_publisher: ax_event_handler_new() failed");
        return false;
    }

    /* Build the event key-value schema.
     * Topic path:
     *   tnsaxis:CameraApplicationPlatform/antitailgate/TailgatingAlarm
     * Data key: active (bool, stateful)
     */
    AXEventKeyValueSet *kv = ax_event_key_value_set_new();

    ax_event_key_value_set_add_key_value(kv,
        "topic0", "tnsaxis", "CameraApplicationPlatform",
        AX_VALUE_TYPE_STRING, NULL);

    ax_event_key_value_set_add_key_value(kv,
        "topic1", "tnsaxis", "antitailgate",
        AX_VALUE_TYPE_STRING, NULL);

    ax_event_key_value_set_add_key_value(kv,
        "topic2", "tnsaxis", "TailgatingAlarm",
        AX_VALUE_TYPE_STRING, NULL);

    /* Mark topic1 as the application data namespace */
    ax_event_key_value_set_mark_as_user_defined(kv,
        "topic1", "tnsaxis", "isApplicationData", NULL);

    /* The stateful data key: active (initially false) */
    ax_event_key_value_set_add_key_value(kv,
        "active", NULL, "0",
        AX_VALUE_TYPE_BOOL, NULL);

    ax_event_key_value_set_mark_as_data(kv, "active", NULL, NULL);

    /* Declare as a stateful (property) event */
    if (!ax_event_handler_declare(g_pub_handler,
                                  kv,
                                  TRUE,   /* stateful */
                                  &g_declaration_id,
                                  NULL,   /* no send callback needed */
                                  NULL,
                                  &err)) {
        syslog(LOG_WARNING,
               "antitailgate: event_publisher: declare failed: %s",
               err ? err->message : "unknown");
        if (err) g_error_free(err);
        ax_event_key_value_set_free(kv);
        ax_event_handler_free(g_pub_handler);
        g_pub_handler = NULL;
        return false;
    }

    ax_event_key_value_set_free(kv);
    g_atomic_int_set(&g_initialized, 1);
    syslog(LOG_INFO,
           "antitailgate: event_publisher: declared TailgatingAlarm event (id=%u)",
           g_declaration_id);
    return true;
}

/* ------------------------------------------------------------------ */
/* Send: fire the alarm event on the main loop                        */
/* ------------------------------------------------------------------ */

/* Idle callback payload */
typedef struct { bool active; } SendPayload;

static void send_event_now(bool active)
{
    AXEventKeyValueSet *kv = ax_event_key_value_set_new();
    ax_event_key_value_set_add_key_value(kv,
        "active", NULL, active ? "1" : "0",
        AX_VALUE_TYPE_BOOL, NULL);

    AXEvent *event = ax_event_new2(kv, NULL);
    ax_event_key_value_set_free(kv);

    if (!ax_event_handler_send_event(g_pub_handler, g_declaration_id, event, NULL)) {
        syslog(LOG_WARNING,
               "antitailgate: event_publisher: send_event failed (active=%d)", active);
    } else {
        g_alarm_active = active;
        syslog(LOG_INFO,
               "antitailgate: TailgatingAlarm event sent (active=%d)", active);
    }

    ax_event_free(event);
}

static gboolean clear_alarm_timeout(gpointer user_data)
{
    (void)user_data;
    g_clear_source_id = 0;
    if (event_publisher_ready())
        send_event_now(false);
    return G_SOURCE_REMOVE;
}

static gboolean do_send_event(gpointer data)
{
    const SendPayload *p = data;   /* freed by the GDestroyNotify */

    if (!event_publisher_ready())
        return G_SOURCE_REMOVE;

    if (g_clear_source_id != 0) {
        g_source_remove(g_clear_source_id);
        g_clear_source_id = 0;
    }

    if (p->active) {
        /* A second tailgate while the alarm is still raised must produce a
         * NEW rising edge: re-sending active=1 on an active property is not
         * a transition, so action rules and the VMS would never see it. */
        if (g_alarm_active)
            send_event_now(false);
        send_event_now(true);

        g_clear_source_id = g_timeout_add_seconds(
            (guint)settings_alarm_clear_seconds(), clear_alarm_timeout, NULL);
    } else if (g_alarm_active) {
        send_event_now(false);
    }
    return G_SOURCE_REMOVE;
}

void event_publisher_send_alarm(bool active)
{
    if (!event_publisher_ready())
        return;

    /* Schedule on the GLib main loop so axevent stays single-threaded.  The
     * destroy notify frees the payload even if the loop has already quit and
     * the idle never runs. */
    SendPayload *p = g_new0(SendPayload, 1);
    p->active = active;
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, do_send_event, p, g_free);
}

/* ------------------------------------------------------------------ */
/* Cleanup                                                            */
/* ------------------------------------------------------------------ */

void event_publisher_cleanup(void)
{
    if (g_clear_source_id != 0) {
        g_source_remove(g_clear_source_id);
        g_clear_source_id = 0;
    }
    if (g_pub_handler) {
        if (g_declaration_id)
            ax_event_handler_undeclare(g_pub_handler, g_declaration_id, NULL);
        ax_event_handler_free(g_pub_handler);
        g_pub_handler = NULL;
        g_declaration_id = 0;
    }
    g_atomic_int_set(&g_initialized, 0);
    g_alarm_active = false;
}
