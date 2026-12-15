#include <stdbool.h>
#include <pbnjson.h>
#include "service.h"
#include "daemon.h"
#include "log.h"

bool service_method_start(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();
    int res = daemon_start(service);

    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(res == 0));
    switch (res) {
        case 0:
            jobject_set(jobj, j_cstr_to_buffer("status"), jstring_create("Daemon started successfully"));
            break;
        case 1:
            jobject_set(jobj, j_cstr_to_buffer("status"), jstring_create("Precondition fail: Not running elevated!"));
            break;
        case 2:
            jobject_set(jobj, j_cstr_to_buffer("status"), jstring_create("Daemon is already running"));
            break;
        case 3:
            jobject_set(jobj, j_cstr_to_buffer("status"), jstring_create("Daemon failed to start, posix_spawn failed"));
            break;
        default:
            jobject_set(jobj, j_cstr_to_buffer("status"), jstring_create("Daemon failed to start, reason: Unknown"));
    }
    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);

    return true;
}

static gboolean quit_main_loop(gpointer data)
{
    g_main_loop_quit(data);
    return G_SOURCE_REMOVE;
}

static bool shutdown_reply(LSHandle *handle, LSMessage *message, bool success, const char *status)
{
    LSError error;
    LSErrorInit(&error);
    jvalue_ref reply = jobject_create();
    jobject_set(reply, j_cstr_to_buffer("returnValue"), jboolean_create(success));
    jobject_set(reply, j_cstr_to_buffer("status"), jstring_create(status));
    LSMessageReply(handle, message, jvalue_tostring_simple(reply), &error);
    j_release(&reply);
    LSErrorFree(&error);
    return true;
}

static void finish_shutdown(service_t *service, bool success, const char *status)
{
    shutdown_reply(service->shutdown_handle, service->shutdown_message, success, status);
    LSMessageUnref(service->shutdown_message);
    service->shutdown_message = NULL;
    service->terminate_requested = false;
}

static gboolean shutdown_timed_out(gpointer data)
{
    service_t *service = data;
    service->shutdown_timeout = 0;
    WARN("Timed out waiting for HyperHDR to stop (PID %d)", service->daemon_pid);
    finish_shutdown(service, false, "Timed out waiting for HyperHDR to stop");
    return G_SOURCE_REMOVE;
}

static void resume_daemon(service_t *service)
{
    if (service->power_active && service->power_paused && !is_running(service->daemon_pid)) {
        service->power_paused = false;
        daemon_start(service);
    }
}

void service_daemon_exited(service_t *service)
{
    if (service->shutdown_message) {
        bool terminate = service->terminate_requested;
        g_source_remove(service->shutdown_timeout);
        service->shutdown_timeout = 0;
        finish_shutdown(service, true, "Daemon stopped successfully");
        if (terminate) {
            /* Let Luna flush the shutdown reply before unregistering the service. */
            g_timeout_add(100, quit_main_loop, gmainLoop);
            return;
        }
    }
    resume_daemon(service);
}

static bool request_shutdown(LSHandle *handle, LSMessage *message, service_t *service, bool terminate)
{
    if (service->shutdown_message)
        return shutdown_reply(handle, message, false, "Shutdown already pending");

    if (terminate && !is_running(service->daemon_pid)) {
        shutdown_reply(handle, message, true, "Daemon is not running");
        g_timeout_add(100, quit_main_loop, gmainLoop);
        return true;
    }

    switch (daemon_stop(service)) {
        case 0:
            service->power_paused = false;
            service->shutdown_handle = handle;
            service->shutdown_message = message;
            LSMessageRef(message);
            service->terminate_requested = terminate;
            service->shutdown_timeout = g_timeout_add(3000, shutdown_timed_out, service);
            return true;
        case 1:
            return shutdown_reply(handle, message, false, "Precondition fail: Not running elevated!");
        case 2:
            return shutdown_reply(handle, message, false, "Daemon is not running");
        default:
            return shutdown_reply(handle, message, false, "Failed to signal HyperHDR to stop");
    }
}

bool service_method_stop(LSHandle* sh, LSMessage* msg, void* data)
{
    return request_shutdown(sh, msg, data, false);
}

bool service_method_version(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();
    int res = daemon_version(service);
    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(res == 0));
    jobject_set(jobj, j_cstr_to_buffer("returnCode"), jnumber_create_i32(res));
    switch (res) {
        case 0:
            jobject_set(jobj, j_cstr_to_buffer("version"), jstring_create(service->daemon_version));
            break;
        default:
            jobject_set(jobj, j_cstr_to_buffer("version"), jstring_create("Error while fetching"));
            break;
    }
    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);

    return true;
}

bool service_method_status(LSHandle* sh, LSMessage* msg, void* data)
{
    service_t* service = (service_t*)data;
    LSError lserror;
    LSErrorInit(&lserror);

    jvalue_ref jobj = jobject_create();
    jobject_set(jobj, j_cstr_to_buffer("returnValue"), jboolean_create(true));
    jobject_set(jobj, j_cstr_to_buffer("running"), jboolean_create(is_running(service->daemon_pid)));
    jobject_set(jobj, j_cstr_to_buffer("elevated"), jboolean_create(is_elevated()));
    jobject_set(jobj, j_cstr_to_buffer("pid"), jnumber_create_i32(service->daemon_pid));
    jobject_set(jobj, j_cstr_to_buffer("daemon"), jstring_create(DAEMON_NAME));

    LSMessageReply(sh, msg, jvalue_tostring_simple(jobj), &lserror);

    j_release(&jobj);

    return true;
}

bool service_method_terminate(LSHandle* sh, LSMessage* msg, void* data)
{
    return request_shutdown(sh, msg, data, true);
}

LSMethod methods[] = {
    {"start", service_method_start, LUNA_METHOD_FLAGS_NONE },
    {"stop", service_method_stop, LUNA_METHOD_FLAGS_NONE },
    {"status", service_method_status, LUNA_METHOD_FLAGS_NONE },
    {"version", service_method_version, LUNA_METHOD_FLAGS_NONE },
    {"terminate", service_method_terminate, LUNA_METHOD_FLAGS_NONE },
    { 0, 0, 0 }
};

static bool power_callback(LSHandle* sh __attribute__((unused)), LSMessage* msg, void* data)
{
    JSchemaInfo schema;
    jvalue_ref parsed;
    service_t* service = (service_t*)data;

    INFO("Power status callback message: %s", LSMessageGetPayload(msg));

    jschema_info_init(&schema, jschema_all(), NULL, NULL);
    parsed = jdom_parse(j_cstr_to_buffer(LSMessageGetPayload(msg)), DOMOPT_NOOPT, &schema);

    // Parsing failed
    if (jis_null(parsed)) {
        j_release(&parsed);
        return true;
    }

    jvalue_ref state_ref = jobject_get(parsed, j_cstr_to_buffer("state"));
    if (!jis_valid(state_ref)) {
        DBG("power_callback: luna-reply does not contain 'state'");
        j_release(&parsed);
        return true;
    }

    raw_buffer state_buf = jstring_get(state_ref);
    const char* state_str = state_buf.m_str;
    service->power_active = strcmp(state_str, "Active") == 0;

    if (service->power_active) {
        resume_daemon(service);
    } else if (is_running(service->daemon_pid) && !service->power_paused && !service->shutdown_message) {
        INFO("Shutting down service due to power event...");
        service->power_paused = daemon_stop(service) == 0;
    }

    jstring_free_buffer(state_buf);
    j_release(&parsed);

    return true;
}

bool service_destroy(LSHandle *handle, service_t *service, LSError *lserror)
{
    DBG("Cleaning up service...");
    if (service->shutdown_timeout)
        g_source_remove(service->shutdown_timeout);
    if (service->shutdown_message)
        LSMessageUnref(service->shutdown_message);
    daemon_terminate(service);

    if (handle) {
        DBG("Unregistering service...");
        LSUnregister(handle, lserror);
    }

    return true;
}

bool service_init(LSHandle *handle, GMainLoop* loop, service_t *service, LSError *lserror)
{
    bool ret = false;

    if (&LSRegisterPubPriv != 0) {
        ret = LSRegisterPubPriv(SERVICE_NAME, &handle, true, lserror);
    } else {
        ret = LSRegister(SERVICE_NAME, &handle, lserror);
    }

    if (!ret) {
        ERR("Unable to register on Luna bus: %s", lserror->message);
        return false;
    }

    if ((ret = LSRegisterCategory(handle, "/", methods, NULL, NULL, lserror)) && !ret ) {
        ERR("Unable to register category on Luna bus: %s", lserror->message);
        return false;
    }

    if ((ret = LSCategorySetData(handle, "/", service, lserror)) && !ret ) {
        ERR("Unable to set category data on Luna bus: %s", lserror->message);
        return false;
    }

    if ((ret = LSGmainAttach(handle, loop, lserror)) && !ret ) {
        ERR("Unable to attach main loop: %s", lserror->message);
        return false;
    }

    if (!LSCall(handle, "luna://com.webos.service.tvpower/power/getPowerState", "{\"subscribe\":true}", power_callback, (void*)service, NULL, lserror)) {
        WARN("Power state monitoring call failed: %s", lserror->message);
    }

    return true;
}