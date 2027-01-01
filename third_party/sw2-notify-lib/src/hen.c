#include "hen.h"

#include <kaihen.h>
#include <string.h>

#include "clock.h"
#include "trace.h"

#define RESULT_NOT_FOUND MAKERESULT(Module_Libnx, LibnxError_NotFound)

_Static_assert(sizeof(((HenPlugin*)NULL)->name) == sizeof(HenPluginName), "same names");

static Result openHen(Service* out_hen) {
    const u64 start_ms = clockNowMs();
    // An NRO must use the session that its loader opened, and must not attach it again.
    Service ro = {0};
    Result rc = kaihenGetRoSession(&ro);
    if (R_FAILED(rc)) {
        rc = smGetService(&ro, "ldr:ro");
        if (R_SUCCEEDED(rc)) {
            rc = kaihenAttachProcess(&ro);
        }
    }
    if (R_SUCCEEDED(rc)) {
        rc = kaihenOpenHomebrewSession(&ro, out_hen);
    }
    // RO accepts few sessions, and the one to HEN works without it. This leaves the
    // loader's session open.
    serviceClose(&ro);
    TRACE("hen: opened in %llu ms, rc=0x%08x", (unsigned long long)clockMsSince(start_ms),
          (unsigned)rc);
    return rc;
}

static HenPluginName nameOf(const HenPlugin* plugin) {
    HenPluginName name;
    memcpy(name.name, plugin->name, sizeof(name.name));
    return name;
}

/* Returns zero when the plugin does not run. */
static u64 findPid(Service* hen, const HenPluginName* name) {
    HenPluginProcess process = {0};
    const Result rc = henGetPluginProcess(hen, name, &process);
    return R_SUCCEEDED(rc) && process.state == HenPluginState_Running ? process.process_id : 0;
}

/* Lists the running plugins that publish a service, the oldest first: process IDs
 * only grow. The list can change meanwhile, so a failed entry is skipped. */
static u32 listPlugins(Service* hen, HenPlugin plugins[HEN_MAX_PLUGINS]) {
    u32 published = 0;
    if (R_FAILED(henGetPluginCount(hen, &published))) {
        return 0;
    }
    u32 count = 0;
    for (u32 i = 0; i < published && count < HEN_MAX_PLUGINS; i++) {
        HenPluginName name = {0};
        if (R_FAILED(henGetPluginName(hen, i, &name))) {
            continue;
        }
        HenPlugin plugin = {.pid = findPid(hen, &name)};
        if (plugin.pid == 0) {
            continue;
        }
        memcpy(plugin.name, name.name, sizeof(plugin.name));
        u32 position = count++;
        for (; position > 0 && plugins[position - 1].pid > plugin.pid; position--) {
            plugins[position] = plugins[position - 1];
        }
        plugins[position] = plugin;
    }
    return count;
}

static Result openAccepted(Service* hen, const HenPlugin* plugin, HenAcceptPlugin accept,
                           Service* out_session) {
    const u64 start_ms = clockNowMs();
    const HenPluginName name = nameOf(plugin);
    Service session = {0};
    Result rc = henOpenPlugin(hen, &name, &session);
    if (R_SUCCEEDED(rc)) {
        if (accept(&session)) {
            *out_session = session;
        } else {
            serviceClose(&session);
            rc = RESULT_NOT_FOUND;
        }
    }
    TRACE("hen: asked %s in %llu ms, rc=0x%08x", plugin->name,
          (unsigned long long)clockMsSince(start_ms), (unsigned)rc);
    return rc;
}

Result henFindFirstPlugin(HenAcceptPlugin accept, Service* out_session, HenPlugin* out_plugin) {
    Service hen = {0};
    Result rc = openHen(&hen);
    if (R_FAILED(rc)) {
        return rc;
    }
    const u64 start_ms = clockNowMs();
    HenPlugin plugins[HEN_MAX_PLUGINS];
    const u32 count = listPlugins(&hen, plugins);
    TRACE("hen: listed %u plugins in %llu ms", (unsigned)count,
          (unsigned long long)clockMsSince(start_ms));
    rc = RESULT_NOT_FOUND;
    for (u32 i = 0; i < count && R_FAILED(rc); i++) {
        rc = openAccepted(&hen, &plugins[i], accept, out_session);
        if (R_SUCCEEDED(rc)) {
            *out_plugin = plugins[i];
        }
    }
    serviceClose(&hen);
    return rc;
}

Result henReopenPlugin(const HenPlugin* plugin, HenAcceptPlugin accept, Service* out_session) {
    Service hen = {0};
    Result rc = openHen(&hen);
    if (R_FAILED(rc)) {
        return rc;
    }
    const HenPluginName name = nameOf(plugin);
    rc = findPid(&hen, &name) == plugin->pid ? openAccepted(&hen, plugin, accept, out_session)
                                             : RESULT_NOT_FOUND;
    serviceClose(&hen);
    return rc;
}

bool henIsUltrahandRunning(void) {
    static const HenPluginName loader = {.name = "nx-ovlloader"};
    Service hen = {0};
    if (R_FAILED(openHen(&hen))) {
        return false;
    }
    HenPluginProcess process = {0};
    const Result rc = henGetPluginProcess(&hen, &loader, &process);
    serviceClose(&hen);
    return R_SUCCEEDED(rc) && process.state != HenPluginState_Stopped;
}

Result henOpenServiceManager(Handle* out_manager) {
    Service hen = {0};
    Result rc = openHen(&hen);
    if (R_SUCCEEDED(rc)) {
        rc = henGetServiceManager(&hen, out_manager);
        serviceClose(&hen);
    }
    return rc;
}

Result henOpenSystemService(Handle manager, const char* name, Handle* out_session) {
    Service sm = {.session = manager};
    const SmServiceName service_name = smEncodeName(name);
    return serviceDispatchIn(&sm, 1, service_name,  // GetServiceHandle
                             .out_handle_attrs = {SfOutHandleAttr_HipcMove},
                             .out_handles = out_session);
}
