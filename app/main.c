#include "config.h"
#include "version.h"
#include "settings.h"
#include "token_manager.h"
#include "event_subscriber.h"
#include "event_publisher.h"
#include "input_trigger.h"
#include "web_server.h"
#include "alarm_handler.h"

#include <glib.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>
#include <unistd.h>

#define APP_NAME      "antitailgate"
#define WEB_PORT      8080

static GMainLoop *g_loop = NULL;

/* ------------------------------------------------------------------ */
/* GLib timer: expire tokens every second                              */
/* ------------------------------------------------------------------ */

static gboolean on_expire_timer(gpointer user_data)
{
    (void)user_data;
    token_expire_tick();
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Signal handlers                                                     */
/* ------------------------------------------------------------------ */

static gboolean on_signal(gpointer user_data)
{
    (void)user_data;
    syslog(LOG_INFO, "antitailgate: signal received, shutting down");
    if (g_loop)
        g_main_loop_quit(g_loop);
    /* CONTINUE keeps GLib's handler installed: removing the last source
     * restores SIG_DFL, so a second SIGTERM during teardown would kill us
     * mid-cleanup. */
    return G_SOURCE_CONTINUE;
}

/* SIGALRM handler: last-chance escape if the cleanup chain wedges (usually
 * on ax_event_handler_free or ax_parameter_free blocking on D-Bus).  Only
 * uses async-signal-safe operations: _exit and write. */
static void on_cleanup_alarm(int sig)
{
    (void)sig;
    static const char msg[] =
        "antitailgate: cleanup exceeded watchdog, forcing exit\n";
    /* Best-effort write to stderr; ignore return. */
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    _exit(0);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    openlog(APP_NAME, LOG_PID | LOG_CONS, LOG_USER);
    syslog(LOG_INFO, "antitailgate: starting v" APP_VERSION);

    /* One unsignaled SIGPIPE from libcurl on a half-closed connection would
     * terminate the whole ACAP.  Ignore it here; libcurl's per-handle
     * CURLOPT_NOSIGNAL=1L keeps its own alarm() calls out of our way. */
    signal(SIGPIPE, SIG_IGN);

    /* 1. Configuration + validated snapshot (snapshot reads params once and
     *    registers change callbacks; all later reads hit memory, not D-Bus). */
    if (!config_init(APP_NAME)) {
        syslog(LOG_ERR, "antitailgate: config_init failed");
        return 1;
    }
    settings_init();

    Settings s;
    settings_get(&s);
    settings_wipe(&s);   /* only non-secret fields are used below */

    /* 2. Token manager */
    token_manager_init(s.token_ttl);

    /* 3. Alarm handler (libcurl) */
    alarm_handler_init();

    /* 4a. Event publisher (declare outbound Axis event).  Non-fatal, but a
     * failure means alarms are counted without ever reaching action rules
     * or the VMS, so say so loudly; /admin/status reports it too. */
    if (!event_publisher_init())
        syslog(LOG_ERR, "antitailgate: TailgatingAlarm event could not be declared; "
               "alarms will not be published to the event system");

    /* 4. Web server */
    if (!web_server_init(WEB_PORT)) {
        syslog(LOG_ERR, "antitailgate: web_server_init failed");
        event_publisher_cleanup();
        alarm_handler_cleanup();
        token_manager_cleanup();
        config_cleanup();
        return 1;
    }

    /* 5. GLib main loop */
    g_loop = g_main_loop_new(NULL, FALSE);

    /* Register signal handlers via GLib for clean shutdown */
    g_unix_signal_add(SIGTERM, on_signal, NULL);
    g_unix_signal_add(SIGINT,  on_signal, NULL);

    /* Token expiry timer: fires every 1 second */
    g_timeout_add_seconds(1, on_expire_timer, NULL);

    /* 6. AOA event subscription (non-fatal if AOA not installed) */
    bool aoa_ok = event_subscriber_init(s.aoa_scenario_id);
    if (!aoa_ok) {
        syslog(LOG_WARNING,
               "antitailgate: AOA subscription failed; "
               "HTTP threshold-crossing remains available");
    }

    /* 7. I/O input trigger (non-fatal) */
    bool io_ok = input_trigger_init(s.input_port);
    if (!io_ok) {
        syslog(LOG_WARNING,
               "antitailgate: I/O input trigger failed for port '%s'",
               s.input_port);
    }

    syslog(LOG_INFO,
           "antitailgate: running (port=%d, TTL=%ds, scenario=%s, aoa=%s, io=%s)",
           WEB_PORT, s.token_ttl, s.aoa_scenario_id, aoa_ok ? "yes" : "no",
           io_ok ? s.input_port : "failed");

    /* 8. Block until signal */
    g_main_loop_run(g_loop);

    /* 9. Cleanup — order matters.
     *
     *  - web_server_cleanup FIRST: closes all incoming requests before we
     *    start freeing modules whose state those requests might touch
     *    (AXEvent handlers via resubscribe, AXParameter via config POST).
     *  - alarm_handler_drain BEFORE the modules the workers depend on
     *    (config / token_manager) are torn down; a still-running worker
     *    would otherwise UAF on config_get_string or alarm_record_update.
     *  - AXEvent free calls (via input_trigger, event_subscriber,
     *    event_publisher) can block on D-Bus for 10+ seconds; the SIGALRM
     *    watchdog below caps the total teardown at 5 s so systemd does not
     *    SIGKILL us mid-cleanup.
     */
    syslog(LOG_INFO, "antitailgate: cleaning up");

    /* SIGALRM watchdog: if the cleanup chain wedges (typically inside
     * ax_event_handler_free on a stuck D-Bus), exit cleanly rather than
     * getting SIGKILL'd. */
    signal(SIGALRM, on_cleanup_alarm);
    alarm(5);

    alarm_handler_begin_shutdown();  /* abort in-flight workers promptly */
    web_server_cleanup();
    bool drained = alarm_handler_drain(2000);
    input_trigger_cleanup();
    event_subscriber_cleanup();
    event_publisher_cleanup();
    alarm_handler_cleanup();         /* skips curl teardown if !drained */
    if (!drained) {
        /* A worker is still inside libcurl and may touch the token history
         * or settings when it returns.  Exit without freeing what it uses. */
        syslog(LOG_WARNING, "antitailgate: exiting with alarm worker(s) in flight");
        closelog();
        _exit(0);
    }
    token_manager_cleanup();
    config_cleanup();

    alarm(0);

    g_main_loop_unref(g_loop);
    closelog();
    return 0;
}
