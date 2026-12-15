/* Build with the loader's SDK flags and libraries, replacing the source list
 * with this file, src/log.c and src/utils.c.
 * Add -Wl,--wrap=LSMessageReply,--wrap=LSMessageRef,--wrap=LSMessageUnref.
 * Run as root on webOS. Uses only forked dummy children; no Luna registration.
 */
#include "../src/daemon.c"
#include "../src/service.c"
#include <assert.h>

GMainLoop *gmainLoop;
static LSMessage *const stop_message = (LSMessage *)1;
static LSMessage *const status_message = (LSMessage *)2;
static char stop_reply[256], status_reply[256];
static int references;

void __wrap_LSMessageRef(LSMessage *message)
{
    assert(message == stop_message);
    ++references;
}

void __wrap_LSMessageUnref(LSMessage *message)
{
    assert(message == stop_message);
    --references;
}

bool __wrap_LSMessageReply(LSHandle *handle, LSMessage *message, const char *reply, LSError *error)
{
    (void)handle;
    (void)error;
    assert(message == stop_message || message == status_message);
    snprintf(message == stop_message ? stop_reply : status_reply, sizeof(stop_reply), "%s", reply);
    return true;
}

static pid_t dummy_child(service_t *service, bool ignore_term)
{
    void (*old_handler)(int) = signal(SIGTERM, ignore_term ? SIG_IGN : SIG_DFL);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        alarm(10);
        for (;;)
            pause();
    }
    signal(SIGTERM, old_handler);
    service->daemon_pid = pid;
    g_child_watch_add(pid, daemon_exited, service);
    return pid;
}

static gboolean query_status(gpointer data)
{
    service_method_status(NULL, status_message, data);
    return G_SOURCE_REMOVE;
}

static void dispatch_until(service_t *service, const char *reply)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (reply ? !reply[0] : service->daemon_pid != 0) {
        assert(g_get_monotonic_time() < deadline);
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

static gboolean fail_if_loop_stays_open(gpointer data)
{
    (void)data;
    g_error("Terminate did not quit the main loop");
    return G_SOURCE_REMOVE;
}

int main(void)
{
    assert(is_elevated());
    log_init(LOG_NAME);
    service_t service = {0};

    pid_t stalled = dummy_child(&service, true);
    assert(service_method_stop(NULL, stop_message, &service));
    assert(!stop_reply[0] && references == 1);
    assert(service_method_terminate(NULL, status_message, &service));
    assert(strstr(status_reply, "Shutdown already pending") && references == 1);
    status_reply[0] = '\0';
    g_idle_add(query_status, &service);
    dispatch_until(&service, status_reply);
    assert(strstr(status_reply, "\"running\":true") && !stop_reply[0]);
    dispatch_until(&service, stop_reply);
    assert(strstr(stop_reply, "Timed out") && references == 0);
    assert(service.daemon_pid == stalled && daemon_start(&service) == 2);

    stop_reply[0] = '\0';
    assert(service_method_terminate(NULL, stop_message, &service));
    dispatch_until(&service, stop_reply);
    assert(strstr(stop_reply, "Timed out") && references == 0 && !service.terminate_requested);
    assert(kill(stalled, SIGKILL) == 0);
    dispatch_until(&service, NULL);

    stop_reply[0] = '\0';
    dummy_child(&service, false);
    assert(service_method_stop(NULL, stop_message, &service));
    assert(!stop_reply[0] && references == 1);
    dispatch_until(&service, stop_reply);
    assert(strstr(stop_reply, "\"returnValue\":true") && references == 0 && service.daemon_pid == 0);
    assert(service.shutdown_timeout == 0);
    stop_reply[0] = '\0';
    dummy_child(&service, false);
    gmainLoop = g_main_loop_new(NULL, FALSE);
    assert(service_method_terminate(NULL, stop_message, &service));
    guint watchdog = g_timeout_add_seconds(5, fail_if_loop_stays_open, NULL);
    g_main_loop_run(gmainLoop);
    g_source_remove(watchdog);
    g_main_loop_unref(gmainLoop);
    assert(strstr(stop_reply, "\"returnValue\":true") && references == 0 && service.daemon_pid == 0);
    puts("Shutdown timeouts, responsive status, PID retention, and normal stop/terminate passed");
    return 0;
}
