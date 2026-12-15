#define DMOD_ENABLE_REGISTRATION ON
#define ENABLE_DIF_REGISTRATIONS
#include "libsystemd_core.h"
#include "libsystemd.h"
#include "libsystemd_service.h"
#include <errno.h>
#include <string.h>
#include "dmini.h"
#include "dmosi.h"
#include "dmfsi.h"
// Not pulled in by libsystemd.h: the public API deliberately keeps dmlist out of
// its surface (see the libsystemd_services_t doc in libsystemd_types.h), so the
// registry's own list handling includes it here instead.
#include "dmlist.h"
#include "stoprequest.h"

/**
 * @brief Default for a unit's "stop_timeout_ms" key
 *
 * How long libsystemd_core_stop_service() waits for a service that registered for
 * stop requests (libsystemd_core_set_stop_semaphore()) to exit on its own before
 * it falls back to dmosi_process_kill().
 */
#define LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS  3000u

/**
 * @brief How long libsystemd_core_notify_device_removed() waits for each unit a rule's "remove" key started
 *
 * A device is going away - a file system is being unmounted - and the unit has to be done before that goes on. Long
 * enough for stopping a few services (each may take its stop_timeout_ms); the unit is left running after that.
 */
#define LIBSYSTEMD_REMOVE_WAIT_MS           20000u

/**
 * @brief Poll period while waiting for a stopping service to exit
 */
#define LIBSYSTEMD_STOP_POLL_MS             10u

/**
 * @brief Full definition of the opaque @ref libsystemd_service_t handle
 *
 * The public API only ever hands out this structure behind the opaque
 * `libsystemd_service_t` pointer declared in libsystemd_types.h, so callers outside
 * this file cannot read or modify its fields directly - they must go through
 * libsystemd_core_start_service()/libsystemd_core_stop_service()/libsystemd_core_status()/libsystemd_core_list().
 *
 * A `libsystemd_service_t` is created by libsystemd_parse_unit_internal()
 * (called from libsystemd_core_parse_dir(), via the public libsystemd_core_parse_file()
 * for a non-templated unit) and lives inside the global service registry
 * (@ref g_services) until it is replaced by a new libsystemd_core_scan() or the
 * module is unloaded (libsystemd_serviceapi_deinit()).
 */
struct libsystemd_service
{
    char* unit_name;                    //!< Unit name, derived from the ini file name (without the ".ini" suffix). Owned copy.
    char* description;                  //!< From the optional "description" key, or NULL if unset. Owned copy.
    libsystemd_service_type_t type;                    //!< From the optional "type" key ("simple"/"oneshot"). Defaults to ::LIBSYSTEMD_SERVICE_TYPE_SIMPLE.
    libsystemd_restart_policy_t restart_policy;         //!< From the optional "restart" key ("no"/"always"/"on-failure"). Defaults to ::LIBSYSTEMD_RESTART_NO.
    uint32_t stop_timeout_ms;           //!< From the optional "stop_timeout_ms" key: how long a stop waits for a service registered for stop requests to exit on its own before killing it. 0 = kill at once. Defaults to ::LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS.
    bool from_template;                // Allows a stopped device unit to receive a fresh event value.
    bool library_started;              // Callback-backed unit instance, independent of module enabled state.
    char* exec;                         //!< Module name (or file path) to spawn, from the "exec" key. Owned copy.
    int argc;                           //!< Number of entries in argv (always >= 1, argv[0] == exec).
    char** argv;                        //!< NULL-terminated argument vector (argc+1 entries, each an owned copy).
    Dmod_StreamRedirections_t streams;  //!< Stream redirections built from the optional "stdin"/"stdout"/"stderr"/"stdlog" keys.
    int starting_order;                 //!< Relative start order computed by libsystemd_resolve_starting_order() (lower starts first).
    dmlist_context_t* required;         //!< List of owned `char*` unit names this service requires (from "requires").
    dmlist_context_t* after;            //!< List of owned `char*` unit names this service must start after (from "after").
    Dmod_Pid_t pid;                     //!< PID of the process currently tracked for this unit, or <= 0 if never started/not running.
    Dmod_Pid_t last_pid;                //!< PID of the most recent run, retained after `pid` is released so status can tell "never started" from "exited"; <= 0 only if the unit has never run.
    dmosi_process_exit_callback_handle_t exit_callback_handle;  //!< Handle of the dmosi exit callback registered for the current run (see libsystemd_attach_exit_callback()), or NULL if none is registered (not currently running, or registration failed/unsupported).
    char status_message[LIBSYSTEMD_STATUS_MESSAGE_MAX + 1];  //!< What the unit reports it is doing (see libsystemd_core_set_status_message()); empty = nothing. Changed only under the registry lock.
    char* source;                       //!< Mount point whose configuration directory the unit (or its template) comes from (see libsystemd_add_config_dir()), or NULL for the units directory of libsystemd_core_scan(). Owned copy.
};

/**
 * @brief One bare template ("<prefix>@.ini") discovered by libsystemd_parse_dir_walk()
 *
 * Templates are never parsed/started during the scan itself (see
 * ::LIBSYSTEMD_UNIT_TEMPLATE), but their prefix -> directory mapping is kept
 * so libsystemd_instantiate_service_on_demand() can later find "<prefix>@.ini"
 * again even when it lives in a subdirectory of the scanned units directory
 * rather than directly inside it (units are scanned recursively, but a
 * template only applies within the subdirectory it was found in).
 */
typedef struct
{
    char* prefix;    //!< Template prefix, e.g. "console" for "console@.ini". Owned copy.
    char* dir_path;  //!< Directory "<prefix>@.ini" was found in (may be nested under the scanned units directory). Owned copy.
    char* source;    //!< Mount point of the configuration directory it comes from, or NULL (see libsystemd_service::source). Owned copy.
} libsystemd_template_t;

/**
 * @brief Full definition of the opaque @ref libsystemd_services_t handle
 *
 * A thin wrapper around a dmlist of `libsystemd_service_t` pointers. Kept as its
 * own type (rather than exposing the dmlist directly) so the public API
 * surface in libsystemd.h never needs to depend on dmlist.h.
 */
struct libsystemd_services
{
    dmlist_context_t* services;         //!< List of `libsystemd_service_t` entries (list data pointers are libsystemd_service_t).
    dmlist_context_t* templates;        //!< List of `libsystemd_template_t` entries for every bare template found by the scan.
};

/**
 * @brief Global service registry populated by libsystemd_core_scan()
 *
 * Owns every `libsystemd_service_t` currently known to this module instance.
 * Allocated by libsystemd_serviceapi_init() (called automatically from dmod_init()
 * when the module is loaded), repopulated on every successful libsystemd_core_scan(),
 * and released by libsystemd_serviceapi_deinit() (called automatically from
 * dmod_deinit() when the module is unloaded).
 *
 * NULL before the module has finished initializing, or after it has been
 * deinitialized - every API entry point that reads it (libsystemd_core_start_service(),
 * libsystemd_core_stop_service(), libsystemd_core_status(), libsystemd_core_list()) tolerates that and
 * reports "not found" rather than crashing.
 *
 * @note This module is not designed for concurrent access from multiple
 *       threads: there is no locking around @ref g_services, so callers that
 *       run their own worker threads must serialize their own calls into this
 *       module's API.
 */
static libsystemd_services_t g_services = NULL;

/**
 * @brief Units directory of the last successful libsystemd_core_scan(), or NULL
 *
 * Remembered purely so libsystemd_core_start_service() can resolve an on-demand
 * template instance (e.g. "getty@tty1", with no matching file ever having
 * been scanned) by looking for "<prefix>@.ini" in the same directory - see
 * libsystemd_instantiate_service_on_demand(). NULL before the first
 * successful libsystemd_core_scan(), or after libsystemd_serviceapi_deinit().
 */
static char* g_units_dir = NULL;

/**
 * @brief One device-class rule loaded by libsystemd_core_load_rules(), e.g. from `[class=tty]` / `start=getty@%name`
 */
typedef struct
{
    char* class_name;      //!< Device class this rule applies to (the part after "class=" in its `[class=...]` section name). Owned copy.
    char* start_template;  //!< Value of that section's "start" key (started when a device of the class appears), with "%name" substituted for the device name at match time, or NULL. Owned copy.
    char* remove_template; //!< Value of that section's "remove" key (started when a device of the class goes away - see libsystemd_core_notify_device_removed()), "%name" substituted as above, or NULL. Owned copy.
    char* source;          //!< Mount point of the configuration directory it comes from, or NULL (see libsystemd_service::source). Owned copy.
} libsystemd_rule_t;

/**
 * @brief Device-class rules loaded by the last successful libsystemd_core_load_rules(), or NULL
 *
 * A plain dmlist of `libsystemd_rule_t*` entries (unlike @ref g_services,
 * there is no need for a public opaque wrapper type - rules are never handed
 * back to callers, only matched internally by libsystemd_core_notify_device_added()/
 * libsystemd_core_notify_device_removed()). NULL before the first successful
 * libsystemd_core_load_rules(), or after libsystemd_serviceapi_deinit().
 */
static dmlist_context_t* g_rules = NULL;

/**
 * @brief One device reported via libsystemd_core_notify_device_added() and not yet removed
 */
typedef struct
{
    char* device_class;  //!< Device class as reported to libsystemd_core_notify_device_added(). Owned copy.
    char* device_name;   //!< Device name as reported to libsystemd_core_notify_device_added(). Owned copy.
    char* user_value;    //!< Value as reported to libsystemd_core_notify_device_added(), substituted for `%v` on instantiation, or NULL if none was given. Owned copy.
} libsystemd_device_t;

/**
 * @brief Currently-known devices reported via libsystemd_core_notify_device_added(), or NULL
 *
 * Drivers are typically loaded (and start reporting devices) before
 * libsystemd_core_scan()/libsystemd_core_load_rules() ever run, so
 * libsystemd_core_notify_device_added() cannot assume a matching rule - or even a
 * units directory to resolve a template instance against - exists yet at the
 * time it is called. Every reported device is remembered here
 * (libsystemd_remember_device(), deduplicated by (class, name)) regardless of
 * whether it could be started immediately, and forgotten again
 * (libsystemd_forget_device()) by a matching libsystemd_core_notify_device_removed().
 * Both libsystemd_core_scan() and libsystemd_core_load_rules() replay every entry still
 * here against the current rules/units state afterwards
 * (libsystemd_replay_pending_devices()), so a device reported before either
 * one ran still ends up started once both are in place, regardless of call
 * order. NULL until the first libsystemd_core_notify_device_added() call, or after
 * libsystemd_serviceapi_deinit().
 */
static dmlist_context_t* g_devices = NULL;

/**
 * @brief Name of the configuration directory a mount point may have
 *
 * `<mount point>/cfg/services` holds units and `<mount point>/cfg/rules` device
 * rules, the same layout as the firmware's own `/cfg` (see libsystemd_add_config_dir()).
 */
#define LIBSYSTEMD_CONFIG_DIR_NAME  "cfg"

/**
 * @brief Mount points whose configuration directory is loaded (owned `char*` each), or NULL
 *
 * Added by libsystemd_add_config_dir() and removed by libsystemd_remove_config_dir() -
 * when a file system is mounted or unmounted (see the _mount_changed dif). Kept so
 * that a full reload (libsystemd_core_scan(), libsystemd_core_load_rules()) loads their units
 * and rules again instead of dropping them.
 */
static dmlist_context_t* g_config_dirs = NULL;

/**
 * @brief Guards the registry lists - @ref g_services (units and templates), @ref g_rules,
 *        @ref g_devices, @ref g_config_dirs - against concurrent threads
 *
 * libsystemd is called from several threads: dmdevfs's hot-plug thread
 * (device notifications and configuration directories), the shell
 * (`service`), systemd at boot. Two of them instantiating the same unit at
 * once registered it twice. Recursive, and held only while a list is read or
 * changed: never while a unit is spawned, a module enabled or disabled, or a
 * stopping unit waited for - those may need another thread that calls into
 * libsystemd (a stopping automount unmounts, which unloads that mount's
 * units). The fields of one service (pid, ...) are not guarded by it.
 */
static dmosi_mutex_t g_registry_lock = NULL;

/*
 * The API of libsystemd.h is offered by the module libsystemd, which passes the calls on to the dif implemented at the end of
 * this file. The functions it calls are defined further on.
 */
int libsystemd_core_start_service(const char* unit_name, const char* user_value);
int libsystemd_core_stop_service(const char* unit_name);
int libsystemd_core_notify_main_pid(const char* unit_name, Dmod_Pid_t pid);
int libsystemd_core_set_stop_semaphore(dmosi_semaphore_t wakeup);
bool libsystemd_core_stop_requested(void);
int libsystemd_core_status(const char* unit_name, libsystemd_service_status_t* out_status);
int libsystemd_core_set_status_message(const char* unit_name, const char* message);
int libsystemd_core_list(libsystemd_visitor_t visitor, void* user_ptr);
int libsystemd_core_scan(const char* path);
int libsystemd_core_parse_file(const char* file_path, libsystemd_service_t* service);
int libsystemd_core_parse_dir(const char* dir_path, libsystemd_services_t* services);
int libsystemd_core_load_rules(const char* rules_dir);
int libsystemd_core_notify_device_added(const char* device_class, const char* device_name, const char* user_value);
int libsystemd_core_notify_device_removed(const char* device_class, const char* device_name);
void libsystemd_core_mount_changed(const char* mount_point, bool mounted);

static void libsystemd_lock(void)
{
    if (g_registry_lock != NULL)
    {
        dmosi_mutex_lock(g_registry_lock);
    }
}

static void libsystemd_unlock(void)
{
    if (g_registry_lock != NULL)
    {
        dmosi_mutex_unlock(g_registry_lock);
    }
}

/**
 * @brief Forget the status message of a unit (it started, stopped or exited)
 *
 * Takes the registry lock itself (it is recursive), only for the moment of the write.
 */
static void libsystemd_clear_status_message(libsystemd_service_t service)
{
    libsystemd_lock();
    service->status_message[0] = '\0';
    libsystemd_unlock();
}

// Defined with the configuration directory API at the end of this file.
static int libsystemd_parse_dir_from(const char* dir_path, const char* source, libsystemd_services_t* services);
static void libsystemd_merge_config_dirs_units(void);
static void libsystemd_merge_config_dirs_rules(void);
static void libsystemd_destroy_config_dirs(void);
static int libsystemd_add_config_dir(const char* mount_point);
static int libsystemd_remove_config_dir(const char* mount_point);

/**
 * @brief Closure passed to libsystemd_dependency_order_visitor() while walking one service's dependency lists
 */
typedef struct
{
    dmlist_context_t* services;  //!< The full service list, searched by unit name for each dependency.
    int max_order;               //!< Highest `(dependency->starting_order + 1)` seen so far.
} libsystemd_order_ctx_t;

/**
 * @brief Closure passed to libsystemd_resolve_service_order_visitor() while walking the whole service list
 */
typedef struct
{
    dmlist_context_t* services;  //!< The full service list (forwarded into @ref libsystemd_order_ctx_t for each service).
    bool changed;                //!< Set to true if any service's starting_order was raised during this pass.
} libsystemd_pass_ctx_t;

/**
 * @brief Closure passed to libsystemd_list_visitor() while walking the service list for libsystemd_core_list()
 */
typedef struct
{
    libsystemd_visitor_t visitor;  //!< Caller-supplied visitor to invoke for each service.
    void* user_ptr;             //!< Caller-supplied opaque pointer, forwarded verbatim to the visitor.
} libsystemd_list_ctx_t;

/**
 * @brief Free every element of a dependency name list and then the list itself
 *
 * Used to tear down the `required`/`after` lists of a `libsystemd_service_t`, both
 * of which hold heap-allocated `char*` unit names (see libsystemd_parse_name_list()).
 *
 * @param list List of owned `char*` entries to free, or NULL (no-op).
 *
 * @return Nothing.
 *
 * @note Safe to call with `list == NULL`; simply returns immediately.
 *
 * @par Example
 * @code
 * libsystemd_destroy_name_list(service->required);
 * service->required = NULL;
 * @endcode
 */
static void libsystemd_destroy_name_list(dmlist_context_t* list)
{
    if (list == NULL)
    {
        return;
    }

    char* name = dmlist_pop_front(list);
    while (name != NULL)
    {
        Dmod_Free(name);
        name = dmlist_pop_front(list);
    }

    dmlist_destroy(list);
}

/**
 * @brief Free a single service and every resource it owns
 *
 * Releases `unit_name`, `exec`, every `argv` entry and the `argv` array itself,
 * every stream redirection path and the `streams.Entries` array, and both the
 * `required` and `after` dependency lists, before finally freeing the
 * `libsystemd_service_t` itself. Does **not** stop the service's process first -
 * callers that may be destroying a running service should call
 * libsystemd_stop_service_internal() beforehand (see libsystemd_stop_all_services()).
 *
 * @param service Service to destroy, or NULL (no-op).
 *
 * @return Nothing.
 *
 * @note Every field is checked for NULL before use, so this is safe to call on
 *       a partially-initialized service (e.g. cleanup after a failed parse).
 *
 * @par Example
 * @code
 * libsystemd_service_t service = NULL;
 * if (libsystemd_core_parse_file("/etc/services/foo.ini", &service) != 0) {
 *     // parsing failed, nothing to destroy
 * } else if (some_validation_failed) {
 *     libsystemd_destroy_service(service);
 * }
 * @endcode
 */
static void libsystemd_destroy_service(libsystemd_service_t service)
{
    if (service == NULL)
    {
        return;
    }

    Dmod_Free(service->unit_name);
    Dmod_Free(service->description);
    Dmod_Free(service->exec);

    if (service->argv != NULL)
    {
        for (int i = 0; i < service->argc; i++)
        {
            Dmod_Free(service->argv[i]);
        }
        Dmod_Free(service->argv);
    }

    if (service->streams.Entries != NULL)
    {
        for (size_t i = 0; i < service->streams.Count; i++)
        {
            Dmod_Free((void*)service->streams.Entries[i].Path);
        }
        Dmod_Free((void*)service->streams.Entries);
    }

    libsystemd_destroy_name_list(service->required);
    libsystemd_destroy_name_list(service->after);
    Dmod_Free(service->source);

    Dmod_Free(service);
}

/**
 * @brief Free every service in a registry and then the registry itself
 *
 * Pops and destroys (via libsystemd_destroy_service()) every entry from
 * `services->services`, destroys the now-empty dmlist, and finally frees the
 * `libsystemd_services_t` wrapper.
 *
 * @param services Registry to destroy, or NULL (no-op).
 *
 * @return Nothing.
 *
 * @note This does **not** stop any running processes associated with the
 *       services first - see libsystemd_stop_all_services(), which callers such
 *       as libsystemd_serviceapi_deinit() and libsystemd_core_scan() call beforehand.
 *
 * @par Example
 * @code
 * libsystemd_services_t parsed = NULL;
 * libsystemd_core_parse_dir("/etc/services", &parsed);
 * // ... use parsed ...
 * libsystemd_destroy_services(parsed);
 * @endcode
 */
static void libsystemd_destroy_services(libsystemd_services_t services)
{
    if (services == NULL)
    {
        return;
    }

    if (services->services != NULL)
    {
        libsystemd_service_t service = (libsystemd_service_t)dmlist_pop_front(services->services);
        while (service != NULL)
        {
            libsystemd_destroy_service(service);
            service = (libsystemd_service_t)dmlist_pop_front(services->services);
        }
        dmlist_destroy(services->services);
    }

    if (services->templates != NULL)
    {
        libsystemd_template_t* tmpl = dmlist_pop_front(services->templates);
        while (tmpl != NULL)
        {
            Dmod_Free(tmpl->prefix);
            Dmod_Free(tmpl->dir_path);
            Dmod_Free(tmpl->source);
            Dmod_Free(tmpl);
            tmpl = dmlist_pop_front(services->templates);
        }
        dmlist_destroy(services->templates);
    }

    Dmod_Free(services);
}

/**
 * @brief dmlist_find() comparator matching a template by its prefix
 *
 * @param data1 Node data, actually a `libsystemd_template_t*`.
 * @param data2 Query data, actually a `const char*` prefix.
 *
 * @retval 0    The template's prefix equals the queried prefix.
 * @retval <0/>0 `strcmp()` order, otherwise.
 */
static int libsystemd_compare_template_by_prefix(const void* data1, const void* data2)
{
    const libsystemd_template_t* tmpl = (const libsystemd_template_t*)data1;
    const char* prefix = (const char*)data2;
    return strcmp(tmpl->prefix, prefix);
}

/**
 * @brief Free every rule in a registry and then the registry itself
 *
 * @param rules Registry to destroy, or NULL (no-op).
 *
 * @return Nothing.
 */
static void libsystemd_destroy_rules(dmlist_context_t* rules)
{
    if (rules == NULL)
    {
        return;
    }

    libsystemd_rule_t* rule = dmlist_pop_front(rules);
    while (rule != NULL)
    {
        Dmod_Free(rule->class_name);
        Dmod_Free(rule->start_template);
        Dmod_Free(rule->remove_template);
        Dmod_Free(rule->source);
        Dmod_Free(rule);
        rule = dmlist_pop_front(rules);
    }

    dmlist_destroy(rules);
}

/**
 * @brief Free every device in @ref g_devices and then the registry itself
 *
 * @param devices Registry to destroy, or NULL (no-op).
 *
 * @return Nothing.
 */
static void libsystemd_destroy_devices(dmlist_context_t* devices)
{
    if (devices == NULL)
    {
        return;
    }

    libsystemd_device_t* device = dmlist_pop_front(devices);
    while (device != NULL)
    {
        Dmod_Free(device->device_class);
        Dmod_Free(device->device_name);
        Dmod_Free(device->user_value);
        Dmod_Free(device);
        device = dmlist_pop_front(devices);
    }

    dmlist_destroy(devices);
}

/**
 * @brief Query key for matching a device by (class, name), used with libsystemd_compare_device()
 */
typedef struct
{
    const char* device_class;
    const char* device_name;
} libsystemd_device_key_t;

/**
 * @brief Comparator matching a device against a (class, name) key
 *
 * Intended for use with dmlist_find()/dmlist_remove() - @p data1 is a
 * `libsystemd_device_t*` taken from the list, @p data2 is a
 * `const libsystemd_device_key_t*` being searched for. A device matches only
 * if both its class and name equal the key's - either field differing means
 * a different device (e.g. the same tty class with a different port name).
 *
 * @param data1 Node data, actually a `libsystemd_device_t*`.
 * @param data2 Query data, actually a `const libsystemd_device_key_t*`.
 *
 * @retval 0    Both `device_class` and `device_name` match.
 * @retval <0/>0 `strcmp()` order on whichever field differs first (class, then name).
 */
static int libsystemd_compare_device(const void* data1, const void* data2)
{
    const libsystemd_device_t* device = (const libsystemd_device_t*)data1;
    const libsystemd_device_key_t* key = (const libsystemd_device_key_t*)data2;

    int class_cmp = strcmp(device->device_class, key->device_class);
    if (class_cmp != 0)
    {
        return class_cmp;
    }

    return strcmp(device->device_name, key->device_name);
}

/**
 * @brief Remember a device as currently present, for later libsystemd_replay_pending_devices() passes
 *
 * Lazily creates @ref g_devices on first use. Deduplicated by (class, name) -
 * calling this again for a device already tracked is a no-op, so a driver
 * that reports the same device more than once does not grow the registry
 * unbounded. Best-effort: if @ref g_devices cannot be created, or the new
 * entry cannot be allocated/pushed, the device is simply not remembered -
 * this does not fail the caller's libsystemd_core_notify_device_added(), it only
 * means the device will not be retried by a later libsystemd_core_scan()/
 * libsystemd_core_load_rules() call.
 *
 * @param device_class Device class to remember (must not be NULL).
 * @param device_name  Device name to remember (must not be NULL).
 * @param user_value   Value to remember alongside the device, replayed as the
 *                       `%v` substitution on a later retry (see
 *                       libsystemd_replay_pending_devices()), or NULL if none was given.
 *
 * @return Nothing.
 */
static void libsystemd_remember_device(const char* device_class, const char* device_name, const char* user_value)
{
    libsystemd_lock();
    if (g_devices == NULL)
    {
        g_devices = dmlist_create();
        if (g_devices == NULL)
        {
            libsystemd_unlock();
            return;
        }
    }

    libsystemd_device_key_t key = { .device_class = device_class, .device_name = device_name };
    if (dmlist_find(g_devices, &key, libsystemd_compare_device) != NULL)
    {
        libsystemd_unlock();
        return;
    }

    libsystemd_device_t* device = Dmod_Malloc(sizeof(libsystemd_device_t));
    if (device == NULL)
    {
        libsystemd_unlock();
        return;
    }

    device->device_class = Dmod_StrDup(device_class);
    device->device_name = Dmod_StrDup(device_name);
    device->user_value = (user_value != NULL) ? Dmod_StrDup(user_value) : NULL;
    if (device->device_class == NULL || device->device_name == NULL || (user_value != NULL && device->user_value == NULL) ||
        !dmlist_push_back(g_devices, device))
    {
        Dmod_Free(device->device_class);
        Dmod_Free(device->device_name);
        Dmod_Free(device->user_value);
        Dmod_Free(device);
    }
    libsystemd_unlock();
}

/**
 * @brief Forget a device previously remembered by libsystemd_remember_device()
 *
 * Called from libsystemd_core_notify_device_removed() so a device that is gone
 * for good is not resurrected by some later libsystemd_core_scan()/
 * libsystemd_core_load_rules() replay pass. A no-op if @ref g_devices is NULL or
 * the (class, name) pair was never remembered (e.g. it was reported, matched
 * a rule and started immediately, and is now being removed - it was still
 * remembered in that case too, so this covers it either way).
 *
 * @param device_class Device class to forget (must not be NULL).
 * @param device_name  Device name to forget (must not be NULL).
 *
 * @return Nothing.
 */
static void libsystemd_forget_device(const char* device_class, const char* device_name)
{
    libsystemd_lock();
    libsystemd_device_key_t key = { .device_class = device_class, .device_name = device_name };
    libsystemd_device_t* device = (g_devices != NULL)
        ? dmlist_find(g_devices, &key, libsystemd_compare_device) : NULL;
    if (device != NULL)
    {
        dmlist_remove(g_devices, &key, libsystemd_compare_device);
    }
    libsystemd_unlock();

    if (device != NULL)
    {
        Dmod_Free(device->device_class);
        Dmod_Free(device->device_name);
        Dmod_Free(device->user_value);
        Dmod_Free(device);
    }
}

/**
 * @brief Comparator matching a service against a unit name string
 *
 * Intended for use with dmlist_find()/dmlist_find_next(), which invoke the
 * comparator as `compare_func(node_data, query_data)` - so @p data1 is always
 * a `libsystemd_service_t` taken from the list, and @p data2 is always the
 * `const char*` unit name being searched for.
 *
 * @param data1 Node data, actually a `libsystemd_service_t` (`const struct libsystemd_service*`).
 * @param data2 Query data, actually a `const char*` unit name.
 *
 * @retval 0    The service's unit_name equals the queried name.
 * @retval <0   The service's unit_name sorts before the queried name (strcmp order).
 * @retval >0   The service's unit_name sorts after the queried name (strcmp order).
 *
 * @note Not meant to be called directly - pass it as the `compare_func`
 *       argument to dmlist_find()/dmlist_find_next(), as done in
 *       libsystemd_find_service() and libsystemd_dependency_order_visitor().
 */
static int libsystemd_compare_by_unit_name(const void* data1, const void* data2)
{
    const struct libsystemd_service* service = (const struct libsystemd_service*)data1;
    const char* name = (const char*)data2;
    return strcmp(service->unit_name, name);
}

/**
 * @brief dmlist_find() comparator matching a service by its current main PID
 *
 * Counterpart of libsystemd_compare_by_unit_name() for the one lookup that
 * cannot go by name: libsystemd_core_notify_main_pid() called with a NULL unit
 * name, where the caller identifies itself simply by being the unit's current
 * main process (see libsystemd_find_service_by_pid()).
 *
 * @param data1 Node data, actually a `libsystemd_service_t`.
 * @param data2 Query data, actually a `const Dmod_Pid_t*`.
 *
 * @retval 0     The service's `pid` equals the queried PID.
 * @retval <0/>0 Numeric order, otherwise.
 *
 * @note A service that is not running carries `pid <= 0`, so a query for a
 *       non-positive PID must never reach here - libsystemd_find_service_by_pid()
 *       rejects those up front, otherwise every stopped unit would match.
 */
static int libsystemd_compare_by_pid(const void* data1, const void* data2)
{
    const struct libsystemd_service* service = (const struct libsystemd_service*)data1;
    const Dmod_Pid_t* pid = (const Dmod_Pid_t*)data2;

    if (service->pid == *pid)
    {
        return 0;
    }
    return (service->pid < *pid) ? -1 : 1;
}

/**
 * @brief Comparator ordering two services by their computed starting_order
 *
 * Intended for use with dmlist_sort(), which sorts ascending - services with
 * a smaller starting_order end up earlier in the list, which is exactly what
 * libsystemd_core_scan() relies on when it starts services in list order.
 *
 * @param data1 First service, actually a `libsystemd_service_t` (`const struct libsystemd_service*`).
 * @param data2 Second service, actually a `libsystemd_service_t` (`const struct libsystemd_service*`).
 *
 * @retval <0 `data1` should be started before `data2`.
 * @retval 0  `data1` and `data2` have the same starting_order.
 * @retval >0 `data1` should be started after `data2`.
 *
 * @note Not meant to be called directly - pass it as the `compare_func`
 *       argument to dmlist_sort(), as done in libsystemd_core_scan().
 */
static int libsystemd_compare_by_starting_order(const void* data1, const void* data2)
{
    const struct libsystemd_service* service1 = (const struct libsystemd_service*)data1;
    const struct libsystemd_service* service2 = (const struct libsystemd_service*)data2;
    return service1->starting_order - service2->starting_order;
}

/**
 * @brief Look up a service in a registry by its unit name
 *
 * @param services  Registry to search, may be NULL.
 * @param unit_name Unit name to search for (e.g. "webserver"), must not be NULL.
 *
 * @return Matching `libsystemd_service_t`, or NULL if @p services is NULL/empty
 *         or no service with that unit name exists.
 *
 * @note The returned pointer is borrowed from the registry - it stays valid
 *       until the registry is replaced/destroyed (e.g. by the next
 *       libsystemd_core_scan()), and must not be freed by the caller.
 *
 * @par Example
 * @code
 * libsystemd_service_t service = libsystemd_find_service(g_services, "webserver");
 * if (service != NULL) {
 *     // service->exec, service->pid, ... are readable here
 * }
 * @endcode
 */
static libsystemd_service_t libsystemd_find_service(libsystemd_services_t services, const char* unit_name)
{
    if (services == NULL || services->services == NULL)
    {
        return NULL;
    }

    libsystemd_lock();
    libsystemd_service_t service = (libsystemd_service_t)dmlist_find(services->services, unit_name, libsystemd_compare_by_unit_name);
    libsystemd_unlock();
    return service;
}

/**
 * @brief Look up a service in a registry by the PID it is currently tracking
 *
 * Used by libsystemd_core_notify_main_pid() to resolve "the unit the caller is the
 * main process of" without making every launcher unit thread its own unit name
 * through its argv - see that function.
 *
 * @param services Registry to search, may be NULL.
 * @param pid      PID to search for; a non-positive value never matches.
 *
 * @return Matching `libsystemd_service_t`, or NULL if @p services is NULL/empty,
 *         @p pid is non-positive, or no service currently tracks that PID.
 *
 * @note Like libsystemd_find_service(), the returned pointer is borrowed from
 *       the registry and must not be freed by the caller.
 */
static libsystemd_service_t libsystemd_find_service_by_pid(libsystemd_services_t services, Dmod_Pid_t pid)
{
    if (services == NULL || services->services == NULL || pid <= 0)
    {
        return NULL;
    }

    libsystemd_lock();
    libsystemd_service_t service = (libsystemd_service_t)dmlist_find(services->services, &pid, libsystemd_compare_by_pid);
    libsystemd_unlock();
    return service;
}

/**
 * @brief dmlist_foreach() visitor that folds one dependency name into the running max starting_order
 *
 * Called once per entry of a service's `required`/`after` list (see
 * libsystemd_resolve_service_order_visitor()). Looks the dependency up by name in
 * the full service list and, if found, raises `ctx->max_order` to
 * `dependency->starting_order + 1` when that is higher than what was seen so far.
 *
 * @param data      Dependency unit name, actually a `char*`/`const char*` list entry.
 * @param user_data Fold state, actually a `libsystemd_order_ctx_t*`.
 *
 * @retval true Always - every dependency in the list must be inspected.
 *
 * @note Dependencies that are not found in the service list (e.g. a typo in
 *       "requires"/"after", or a unit that was never scanned) are silently
 *       ignored rather than treated as an error.
 */
static bool libsystemd_dependency_order_visitor(void* data, void* user_data)
{
    const char* dep_name = (const char*)data;
    libsystemd_order_ctx_t* ctx = (libsystemd_order_ctx_t*)user_data;

    libsystemd_service_t dependency = (libsystemd_service_t)dmlist_find(ctx->services, dep_name, libsystemd_compare_by_unit_name);
    if (dependency != NULL)
    {
        int candidate = dependency->starting_order + 1;
        if (candidate > ctx->max_order)
        {
            ctx->max_order = candidate;
        }
    }

    return true;
}

/**
 * @brief dmlist_foreach() visitor that recomputes one service's starting_order for a single relaxation pass
 *
 * Folds over `service->required` and `service->after` (via
 * libsystemd_dependency_order_visitor()) to find the highest
 * `(dependency->starting_order + 1)` among this service's dependencies, and
 * raises `service->starting_order` to that value if it is currently lower.
 *
 * @param data      Service being processed, actually a `libsystemd_service_t`.
 * @param user_data Pass state, actually a `libsystemd_pass_ctx_t*`.
 *
 * @retval true Always - every service in the list must be visited each pass.
 *
 * @note Sets `pass_ctx->changed = true` whenever it actually raises a
 *       starting_order, which is how libsystemd_resolve_starting_order() detects
 *       that fixed point has not yet been reached.
 */
static bool libsystemd_resolve_service_order_visitor(void* data, void* user_data)
{
    libsystemd_service_t service = (libsystemd_service_t)data;
    libsystemd_pass_ctx_t* pass_ctx = (libsystemd_pass_ctx_t*)user_data;

    libsystemd_order_ctx_t order_ctx = { .services = pass_ctx->services, .max_order = 0 };

    if (service->required != NULL)
    {
        dmlist_foreach(service->required, libsystemd_dependency_order_visitor, &order_ctx);
    }
    if (service->after != NULL)
    {
        dmlist_foreach(service->after, libsystemd_dependency_order_visitor, &order_ctx);
    }

    if (order_ctx.max_order > service->starting_order)
    {
        service->starting_order = order_ctx.max_order;
        pass_ctx->changed = true;
    }

    return true;
}

/**
 * @brief Propagate each service's starting_order past every service it requires/comes after
 *
 * Runs Bellman-Ford-style relaxation passes over @p services: a dependency may
 * appear later in the list than its dependent, so a single top-to-bottom pass
 * is not enough to fully propagate the order. Each pass calls
 * libsystemd_resolve_service_order_visitor() for every service; the function
 * stops early as soon as a pass makes no further changes.
 *
 * @param services List of `libsystemd_service_t` entries to reorder in place (starting_order is mutated).
 *
 * @return Nothing. On return, every service's `starting_order` reflects the
 *         longest dependency chain reachable from it (or a partially-resolved
 *         value if a dependency cycle exists - see the note below).
 *
 * @note Bounded to at most `dmlist_size(services)` passes. A dependency cycle
 *       (e.g. two services that "require" each other) simply exhausts every
 *       pass without reaching a fixed point; this is harmless here since the
 *       resulting order is merely used to pick a start sequence, not to
 *       detect/reject invalid configurations.
 *
 * @par Example
 * @code
 * libsystemd_resolve_starting_order(g_services->services);
 * dmlist_sort(g_services->services, libsystemd_compare_by_starting_order);
 * @endcode
 */
static void libsystemd_resolve_starting_order(dmlist_context_t* services)
{
    size_t service_count = dmlist_size(services);

    for (size_t i = 0; i < service_count; i++)
    {
        libsystemd_pass_ctx_t pass_ctx = { .services = services, .changed = false };
        dmlist_foreach(services, libsystemd_resolve_service_order_visitor, &pass_ctx);
        if (!pass_ctx.changed)
        {
            break;
        }
    }
}

/**
 * @brief dmosi process-exit callback that applies a unit's "restart" policy
 *
 * Forward-declared here so libsystemd_start_service_internal() can register
 * it; defined further down (it calls back into
 * libsystemd_start_service_internal() itself to actually perform a restart -
 * see the definition for the full behavior).
 */
static void libsystemd_service_exit_callback(dmosi_process_t process, int exit_status, void* arg);

/**
 * @brief Register libsystemd_service_exit_callback() on the process a service currently tracks
 *
 * Registered for *every* unit, not just one with a "restart" policy: the
 * callback is also what clears `service->pid` back to the "not running"
 * sentinel when a process exits on its own (see libsystemd_service_exit_callback()).
 * Without it, a `restart=no` unit kept a stale PID forever, so
 * libsystemd_core_status() reported a corpse as running and a later
 * libsystemd_core_stop_service() aimed dmosi_process_kill() at an ID that no longer
 * belonged to it.
 *
 * Best-effort: silently does nothing if the PID no longer resolves, or if
 * registration itself fails - `exit_callback_handle` is then simply left NULL,
 * exactly as it is for a unit that is not running.
 *
 * @param service Service whose `pid` names the process to supervise (must not be NULL).
 *
 * @return Nothing - failure is not fatal to starting/adopting a unit.
 *
 * @note Overwrites `service->exit_callback_handle` without unregistering a
 *       previous registration; callers that may already have one (e.g.
 *       libsystemd_core_notify_main_pid()) must detach it first.
 */
static void libsystemd_attach_exit_callback(libsystemd_service_t service)
{
    service->exit_callback_handle = NULL;

    dmosi_process_t process = dmosi_process_find_by_id((dmosi_process_id_t)service->pid);
    if (process == NULL)
    {
        return;
    }

    service->exit_callback_handle = dmosi_process_register_exit_callback(process, libsystemd_service_exit_callback, service);
}

/**
 * @brief Unregister a service's exit callback, if one is currently registered
 *
 * Counterpart of libsystemd_attach_exit_callback(), shared by
 * libsystemd_stop_service_internal() (which must not let a "restart" policy
 * respawn a deliberately stopped unit) and libsystemd_core_notify_main_pid() (which
 * moves supervision from the launcher process to the one it spawned).
 *
 * @param service Service to detach the callback from (must not be NULL).
 * @param process Process the callback was registered on, or NULL to resolve it
 *                from `service->pid`.
 *
 * @return Nothing - `exit_callback_handle` is cleared either way, so a handle
 *         whose process is already gone is simply forgotten.
 */
static void libsystemd_detach_exit_callback(libsystemd_service_t service, dmosi_process_t process)
{
    if (service->exit_callback_handle == NULL)
    {
        return;
    }

    if (process == NULL)
    {
        process = dmosi_process_find_by_id((dmosi_process_id_t)service->pid);
    }

    if (process != NULL)
    {
        dmosi_process_unregister_exit_callback(process, service->exit_callback_handle);
    }

    service->exit_callback_handle = NULL;
}

/**
 * Start a Library unit. Modules implementing the paired service START/STOP DIF
 * are enabled once and receive expanded argv per unit instance. Module enable
 * alone does not mean a callback-backed unit is running; API dependencies may
 * have enabled the library before its device arrived. Plain libraries keep
 * the original load/enable lifecycle and EALREADY behavior.
 */
static int libsystemd_start_library_service_internal(libsystemd_service_t service)
{
    bool enabled = Dmod_IsModuleEnabled(service->exec);
    bool already_loaded = Dmod_IsModuleLoaded(service->exec);
    if (!already_loaded && Dmod_LoadModuleByName(service->exec) == NULL) return -ENOENT;
    // DIF resolution is only valid on an enabled module. The very first
    // device event must work, not just a retry after another API enabled it.
    if (!Dmod_EnableModule(service->exec, false, NULL)) {
        if (!already_loaded) Dmod_UnloadModule(service->exec, true);
        return -EIO;
    }
    Dmod_Context_t* module = Dmod_GetModuleContext(service->exec);
    dmod_libsystemd_service_start_t start = Dmod_GetDifFunction(module, dmod_libsystemd_service_start_sig);
    dmod_libsystemd_service_stop_t stop = Dmod_GetDifFunction(module, dmod_libsystemd_service_stop_sig);
    if ((start == NULL) != (stop == NULL)) {
        if (!already_loaded && Dmod_DisableModule(service->exec, false))
            Dmod_UnloadModule(service->exec, false);
        return -ENOTSUP;
    }
    if (start == NULL) return enabled ? -EALREADY : 0;
    if (service->library_started && enabled) return -EALREADY;
    libsystemd_clear_status_message(service);
    service->library_started = false;
    int rc = start(service->unit_name, service->argc, (const char* const*)service->argv);
    if (rc != 0) return rc;
    service->library_started = true;
    return 0;
}

/**
 * Stop only the callback-backed unit's resources, keeping shared module code
 * available to other units/API consumers. STOP errors preserve active state.
 * A plain library without lifecycle DIF retains disable/unload behavior.
 */
static int libsystemd_stop_library_service_internal(libsystemd_service_t service)
{
    bool loaded = Dmod_IsModuleLoaded(service->exec);
    bool enabled = Dmod_IsModuleEnabled(service->exec);
    if (!loaded && !enabled) {
        bool active = service->library_started;
        service->library_started = false;
        return active ? 0 : -ESRCH;
    }
    if (!enabled) {
        if (service->library_started) {service->library_started = false; return 0;}
        return Dmod_UnloadModule(service->exec, false) ? 0 : -EIO;
    }
    Dmod_Context_t* module = Dmod_GetModuleContext(service->exec);
    dmod_libsystemd_service_stop_t stop = Dmod_GetDifFunction(module, dmod_libsystemd_service_stop_sig);
    if (stop != NULL) {
        if (!service->library_started) return -ESRCH;
        int rc = enabled ? stop(service->unit_name) : 0;
        if (rc != 0) return rc;
        service->library_started = false;
        // The library may still serve other units or API consumers. The unit
        // owns its callback state, not the lifetime of shared module code.
        return 0;
    }
    if (enabled && !Dmod_DisableModule(service->exec, false)) return -EIO;
    if (loaded && !Dmod_UnloadModule(service->exec, false)) return -EIO;
    return 0;
}

/**
 * @brief Actually spawn a service's process, without looking it up by name first
 *
 * Shared by libsystemd_core_start_service() (which looks the service up by unit name
 * first) and libsystemd_start_service_visitor() (which already has a direct
 * pointer while walking the registry in libsystemd_core_scan()), so the spawn logic
 * itself lives in exactly one place. Also the sole place that (re-)registers
 * the restart-supervision exit callback, so an automatic restart
 * (libsystemd_service_exit_callback()) is supervised exactly the same way as
 * the initial start.
 *
 * Does nothing process-related for a ::LIBSYSTEMD_SERVICE_TYPE_LIBRARY unit -
 * delegates to libsystemd_start_library_service_internal() instead, before any
 * of the process-spawning logic below runs.
 *
 * Spawns `service->exec` as a module via `Dmod_RunModuleDetached()` (not
 * `Dmod_SpawnModule()` - see the comment at its call site), passing
 * `service->argc`/`service->argv` and, if any stream redirections were parsed,
 * `&service->streams`. On success, records the returned PID in `service->pid`
 * so later libsystemd_core_stop_service()/libsystemd_core_status() calls can find the process.
 *
 * Also registers libsystemd_service_exit_callback() on the newly spawned
 * process via libsystemd_attach_exit_callback(), so the unit's PID is released
 * when that process exits on its own and - if `service->restart_policy` calls
 * for it - the unit is restarted. See libsystemd_stop_service_internal() for
 * how a *deliberate* stop avoids triggering the restart, and
 * libsystemd_core_notify_main_pid() for how a launcher unit hands supervision over
 * to the process it spawned.
 *
 * @param service Service to start (must not be NULL).
 *
 * @retval 0        The service was spawned successfully; `service->pid` now holds its PID.
 * @retval -EALREADY The service already has a live process associated with it.
 * @retval -ENOSYS  `Dmod_RunModuleDetached` is not connected on this build/platform (see @ref DMOD_SAL_PROC).
 * @retval <0       Any other negative value is the errno-style error returned by `Dmod_RunModuleDetached`
 *                   (e.g. -ENOENT if `service->exec` could not be found/loaded as a module).
 *
 * @note `service->pid` is left untouched when spawning fails, so a failed
 *       restart attempt never clobbers the bookkeeping of a still-running
 *       previous instance.
 */
static int libsystemd_start_service_internal(libsystemd_service_t service)
{
    if (service->type == LIBSYSTEMD_SERVICE_TYPE_LIBRARY)
    {
        return libsystemd_start_library_service_internal(service);
    }

    if (service->pid > 0 && dmosi_process_find_by_id((dmosi_process_id_t)service->pid) != NULL)
    {
        return -EALREADY;
    }

    libsystemd_clear_status_message(service);

    DMOD_LOG_INFO("Starting service '%s'\n", service->unit_name);

    // Dmod_RunModuleDetached(), not Dmod_SpawnModule(): the latter parents the new
    // process under whoever calls it (here, whichever unit's process happens to be
    // running libsystemd_core_scan()/_notify_device_added() at the time - typically
    // `systemd` itself during the initial boot pass). Every spawned module's main()
    // returning triggers Dmod_Exit() -> dmosi_process_kill() on itself, which
    // recursively kills its *entire* parented subtree - so a unit spawned via
    // Dmod_SpawnModule would be torn down the instant its parent's own main()
    // returns, even though units are meant to keep running independently (see
    // systemd.c's main() doc comment). Dmod_RunModuleDetached() spawns with no
    // parent, so a unit's lifetime is never tied to whichever process happened to
    // start it.
    const Dmod_StreamRedirections_t* streams = (service->streams.Count > 0) ? &service->streams : NULL;
    int spawn_result = Dmod_RunModuleDetached(service->exec, service->argc, service->argv, streams);
    if (spawn_result < 0)
    {
        return spawn_result;
    }

    service->pid = (Dmod_Pid_t)spawn_result;
    service->last_pid = service->pid;
    libsystemd_attach_exit_callback(service);

    return 0;
}

/**
 * @brief dmosi process-exit callback: applies a unit's "restart" policy when its process terminates on its own
 *
 * Registered on every process a unit currently tracks (see
 * libsystemd_attach_exit_callback()), and unregistered before a deliberate
 * libsystemd_core_stop_service() kill (libsystemd_stop_service_internal()) - so this
 * only ever runs for a process that terminated on its own, never for one this
 * module killed itself. Releasing `service->pid` here is what keeps a
 * `restart=no` unit from carrying a stale PID once its process is gone.
 *
 * Logs the exit (DMOD_LOG_INFO() for an expected ::LIBSYSTEMD_SERVICE_TYPE_ONESHOT
 * completion, DMOD_LOG_WARN() for anything else), then re-spawns the unit via
 * libsystemd_start_service_internal() if the policy calls for it:
 * ::LIBSYSTEMD_RESTART_ALWAYS restarts unconditionally,
 * ::LIBSYSTEMD_RESTART_ON_FAILURE only if @p exit_status is non-zero. A
 * restart failure (e.g. `exec` no longer resolvable) is logged and otherwise
 * ignored - there is no further retry until the process exits again, mirroring
 * how libsystemd_start_service_visitor() handles a failed initial start.
 *
 * @param process     Process that terminated (unused - @p arg already identifies the owning service).
 * @param exit_status Exit status the process terminated with.
 * @param arg         The `libsystemd_service_t` this callback was registered for (see libsystemd_start_service_internal()).
 *
 * @return Nothing.
 *
 * @note Invoked from whatever context the dmosi backend detects process
 *       termination in, not necessarily the thread that called
 *       libsystemd_core_scan()/libsystemd_core_start_service()/libsystemd_core_stop_service().
 *       Like the rest of this module (see @ref g_services), no locking is done
 *       here - a caller enabling "restart" from a multi-threaded environment
 *       must serialize its own calls into this module's API.
 */
static void libsystemd_service_exit_callback(dmosi_process_t process, int exit_status, void* arg)
{
    (void)process;

    libsystemd_service_t service = (libsystemd_service_t)arg;
    service->exit_callback_handle = NULL;
    service->pid = -1;
    libsystemd_clear_status_message(service);

    if (service->type == LIBSYSTEMD_SERVICE_TYPE_ONESHOT && exit_status == 0)
    {
        DMOD_LOG_INFO("Unit '%s' completed (exit=%d)\n", service->unit_name, exit_status);
    }
    else
    {
        DMOD_LOG_WARN("Unit '%s' exited unexpectedly (exit=%d)\n", service->unit_name, exit_status);
    }

    bool should_restart = (service->restart_policy == LIBSYSTEMD_RESTART_ALWAYS) ||
                           (service->restart_policy == LIBSYSTEMD_RESTART_ON_FAILURE && exit_status != 0);
    if (!should_restart)
    {
        return;
    }

    int result = libsystemd_start_service_internal(service);
    if (result != 0)
    {
        DMOD_LOG_WARN("Failed to restart unit '%s' (%d)\n", service->unit_name, result);
    }
}

/**
 * @brief dmlist_foreach() visitor that starts one service, logging (but not propagating) failures
 *
 * Used by libsystemd_core_scan() to start every service in the freshly sorted
 * registry in order. Failures are logged via DMOD_LOG_WARN() and otherwise
 * ignored, so one misconfigured/missing service does not prevent the rest of
 * the registry from starting.
 *
 * @param data      Service to start, actually a `libsystemd_service_t`.
 * @param user_data Unused (pass NULL).
 *
 * @retval true Always - iteration continues regardless of whether the start succeeded.
 */
static bool libsystemd_start_service_visitor(void* data, void* user_data)
{
    (void)user_data;

    libsystemd_service_t service = (libsystemd_service_t)data;
    int result = libsystemd_start_service_internal(service);
    if (result != 0)
    {
        DMOD_LOG_WARN("Failed to start service '%s' (%d)\n", service->unit_name, result);
    }

    return true;
}

/**
 * @brief Wait until a process has terminated (or can no longer be found)
 *
 * The process is looked up by PID on every poll rather than held as a
 * `dmosi_process_t`, so its structure going away while waiting is harmless.
 *
 * @param pid        Process to wait for.
 * @param timeout_ms Upper bound of the wait.
 *
 * @retval true  The process is gone.
 * @retval false It is still running after @p timeout_ms.
 */
static bool libsystemd_wait_for_exit(dmosi_process_id_t pid, uint32_t timeout_ms)
{
    uint32_t waited = 0;
    for (;;)
    {
        dmosi_process_t process = dmosi_process_find_by_id(pid);
        if (process == NULL || dmosi_process_get_state(process) == DMOSI_PROCESS_STATE_TERMINATED)
        {
            return true;
        }
        if (waited >= timeout_ms)
        {
            return false;
        }
        dmosi_thread_sleep(LIBSYSTEMD_STOP_POLL_MS);
        waited += LIBSYSTEMD_STOP_POLL_MS;
    }
}

/**
 * @brief Ask a service's process to exit on its own, through a stop request
 *
 * Skipped (returns false at once) when the unit's `stop_timeout_ms` is 0, when
 * the process did not register with libsystemd_core_set_stop_semaphore(), and
 * when the process is the caller itself - waiting for our own exit could only
 * ever time out.
 *
 * @param service Service whose tracked `pid` is being stopped (must not be NULL).
 *
 * @retval true  The process exited on its own within `stop_timeout_ms`.
 * @retval false It has to be killed (not registered, disabled, or it did not exit in time).
 */
static bool libsystemd_request_graceful_stop(libsystemd_service_t service)
{
    dmosi_process_id_t pid = (dmosi_process_id_t)service->pid;
    dmosi_process_t self = dmosi_process_current();

    if (service->stop_timeout_ms == 0 || (self != NULL && dmosi_process_get_id(self) == pid))
    {
        return false;
    }
    if (!libsystemd_stoprequest_send(pid))
    {
        return false;
    }
    if (libsystemd_wait_for_exit(pid, service->stop_timeout_ms))
    {
        return true;
    }

    DMOD_LOG_WARN("Service '%s' did not stop within %u ms, killing it\n",
                  service->unit_name, (unsigned)service->stop_timeout_ms);
    return false;
}

/**
 * @brief Actually stop a service's process, without looking it up by name first
 *
 * Shared by libsystemd_core_stop_service() (which looks the service up by unit name
 * first) and libsystemd_stop_all_services_visitor() (which already has a direct
 * pointer while walking a registry that is about to be replaced/torn down).
 *
 * Resolves `service->pid` to a live `dmosi_process_t`. If that process
 * registered for stop requests (libsystemd_core_set_stop_semaphore()), it is asked
 * to exit on its own first and given up to the unit's `stop_timeout_ms`
 * (libsystemd_request_graceful_stop()) - this blocks the caller for at most
 * that long. Otherwise, or if it does not exit in time, it is killed via
 * `dmosi_process_kill()`. Always clears `service->pid` back to the "not
 * running" sentinel (-1) once the process is confirmed gone or killed, so a
 * subsequent libsystemd_core_start_service() call is never blocked by stale state.
 *
 * If a restart-supervision exit callback is currently registered for this
 * service (see libsystemd_start_service_internal()), unregisters it *before*
 * killing the process - otherwise a "restart=always"/"restart=on-failure"
 * unit would immediately respawn itself in response to this deliberate stop,
 * which is never the intent of an explicit libsystemd_core_stop_service() call.
 *
 * @param service Service to stop (must not be NULL).
 *
 * @retval 0      The service's process was found and exited on request or was killed successfully.
 * @retval -ESRCH The service had no running process to stop (`pid` was already
 *                 <= 0, or the process it pointed to could no longer be found -
 *                 e.g. it already exited on its own).
 * @retval <0     Any other negative value is the errno-style error returned by
 *                 `dmosi_process_kill()`.
 *
 * @par Example
 * @code
 * libsystemd_service_t service = libsystemd_find_service(g_services, "webserver");
 * if (service != NULL) {
 *     int result = libsystemd_stop_service_internal(service);
 * }
 * @endcode
 */
static int libsystemd_stop_service_unit(libsystemd_service_t service)
{
    if (service->type == LIBSYSTEMD_SERVICE_TYPE_LIBRARY)
    {
        return libsystemd_stop_library_service_internal(service);
    }

    if (service->pid <= 0)
    {
        return -ESRCH;
    }

    dmosi_process_t process = dmosi_process_find_by_id((dmosi_process_id_t)service->pid);
    if (process == NULL)
    {
        service->pid = -1;
        return -ESRCH;
    }

    libsystemd_detach_exit_callback(service, process);

    DMOD_LOG_INFO("Stopping service '%s'\n", service->unit_name);

    if (libsystemd_request_graceful_stop(service))
    {
        service->pid = -1;
        return 0;
    }

    // Looked up again: after a graceful attempt the old handle may be stale.
    process = dmosi_process_find_by_id((dmosi_process_id_t)service->pid);
    if (process == NULL)
    {
        service->pid = -1;
        return 0;
    }

    int result = dmosi_process_kill(process, 0);
    if (result != 0)
    {
        return result;
    }

    service->pid = -1;

    return 0;
}

/**
 * @brief Stop a unit (see libsystemd_stop_service_unit()) and forget its status message when it is stopped
 */
static int libsystemd_stop_service_internal(libsystemd_service_t service)
{
    int result = libsystemd_stop_service_unit(service);
    if (result == 0 || result == -ESRCH)
    {
        libsystemd_clear_status_message(service);
    }
    return result;
}

/**
 * @brief dmlist_foreach() visitor that stops one service if it currently looks like it is running
 *
 * Used by libsystemd_stop_all_services() to shut down every service in a
 * registry that is about to be discarded (a rescan via libsystemd_core_scan(), or
 * module teardown via libsystemd_serviceapi_deinit()). Failures are ignored -
 * there is no registry left afterwards to report status through, and the
 * registry is being destroyed regardless.
 *
 * @param data      Service to stop, actually a `libsystemd_service_t`.
 * @param user_data Unused (pass NULL).
 *
 * @retval true Always - iteration continues regardless of whether the stop succeeded.
 */
static bool libsystemd_stop_all_services_visitor(void* data, void* user_data)
{
    (void)user_data;

    libsystemd_service_t service = (libsystemd_service_t)data;
    if (service->type == LIBSYSTEMD_SERVICE_TYPE_LIBRARY)
    {
        if (Dmod_IsModuleLoaded(service->exec) || Dmod_IsModuleEnabled(service->exec))
        {
            libsystemd_stop_service_internal(service);
        }
    }
    else if (service->pid > 0)
    {
        libsystemd_stop_service_internal(service);
    }

    return true;
}

/**
 * @brief Stop every currently-running service in a registry
 *
 * @param services Registry to walk, or NULL (no-op).
 *
 * @return Nothing.
 *
 * @note Called before a registry is discarded (see libsystemd_core_scan() and
 *       libsystemd_serviceapi_deinit()) so that replacing/unloading the service
 *       list never leaves orphaned, untracked processes running.
 *
 * @par Example
 * @code
 * libsystemd_stop_all_services(g_services);
 * libsystemd_destroy_services(g_services);
 * g_services = NULL;
 * @endcode
 */
static void libsystemd_stop_all_services(libsystemd_services_t services)
{
    if (services == NULL || services->services == NULL)
    {
        return;
    }

    dmlist_foreach(services->services, libsystemd_stop_all_services_visitor, NULL);
}

/**
 * @brief Compute a service's current status from its tracked PID
 *
 * Shared by libsystemd_core_status() and libsystemd_list_visitor() so both report status
 * identically. If the service has never been started (`last_pid <= 0`), reports
 * `DMOSI_PROCESS_STATE_CREATED` with a PID of 0. If it ran but its process is
 * gone - whether it exited on its own or was stopped through
 * libsystemd_core_stop_service() - reports `DMOSI_PROCESS_STATE_TERMINATED` with the
 * last known PID. Otherwise reports the live process's actual state and PID.
 *
 * A ::LIBSYSTEMD_SERVICE_TYPE_LIBRARY unit has no process/PID at all - its
 * status is instead read live from the module's own loaded/enabled state
 * (`Dmod_IsModuleEnabled()`), reported as `DMOSI_PROCESS_STATE_RUNNING` when
 * enabled and `DMOSI_PROCESS_STATE_CREATED` otherwise (whether it was never
 * started or has since been stopped - unlike a process-backed unit, there is
 * no tracked "last" identity to tell those two apart), always with `pid == 0`.
 *
 * @param service    Service to inspect (must not be NULL).
 * @param out_status Status structure to fill in (must not be NULL).
 *
 * @return Nothing; always fills in `*out_status`.
 *
 * @par Example
 * @code
 * libsystemd_service_status_t status;
 * libsystemd_fill_status(service, &status);
 * if (status.state == DMOSI_PROCESS_STATE_RUNNING) { ... }
 * @endcode
 */
static void libsystemd_fill_status(libsystemd_service_t service, libsystemd_service_status_t* out_status)
{
    if (service->type == LIBSYSTEMD_SERVICE_TYPE_LIBRARY)
    {
        bool running = Dmod_IsModuleEnabled(service->exec);
        Dmod_Context_t* module = Dmod_GetModuleContext(service->exec);
        if (running && module != NULL && (Dmod_GetDifFunction(module, dmod_libsystemd_service_start_sig) != NULL ||
            Dmod_GetDifFunction(module, dmod_libsystemd_service_stop_sig) != NULL))
            running = running && service->library_started;
        out_status->state = running ? DMOSI_PROCESS_STATE_RUNNING : DMOSI_PROCESS_STATE_CREATED;
        out_status->pid = 0;
        return;
    }

    if (service->pid <= 0)
    {
        // Released PID: either the unit never ran, or its process is gone and
        // libsystemd_service_exit_callback()/libsystemd_stop_service_internal()
        // cleared `pid`. `last_pid` is what still tells those two apart.
        if (service->last_pid <= 0)
        {
            out_status->state = DMOSI_PROCESS_STATE_CREATED;
            out_status->pid = 0;
        }
        else
        {
            out_status->state = DMOSI_PROCESS_STATE_TERMINATED;
            out_status->pid = (dmosi_process_id_t)service->last_pid;
        }
        return;
    }

    dmosi_process_t process = dmosi_process_find_by_id((dmosi_process_id_t)service->pid);
    if (process == NULL)
    {
        out_status->state = DMOSI_PROCESS_STATE_TERMINATED;
        out_status->pid = (dmosi_process_id_t)service->pid;
        return;
    }

    out_status->state = dmosi_process_get_state(process);
    out_status->pid = dmosi_process_get_id(process);
}

/**
 * @brief dmlist_foreach() visitor that reports one service to a caller-supplied libsystemd_visitor_t
 *
 * Builds a `libsystemd_service_info_t` (unit name, description, type, restart
 * policy and status, via libsystemd_fill_status()) for the current service and
 * forwards it to the user's visitor, propagating whatever the visitor returns
 * so libsystemd_core_list() can be stopped early exactly like dmlist_foreach()
 * itself supports.
 *
 * @param data      Service being visited, actually a `libsystemd_service_t`.
 * @param user_data Fold state, actually a `libsystemd_list_ctx_t*`.
 *
 * @retval true  Continue iterating (the user's visitor returned true).
 * @retval false Stop iterating (the user's visitor returned false).
 */
static bool libsystemd_list_visitor(void* data, void* user_data)
{
    libsystemd_service_t service = (libsystemd_service_t)data;
    libsystemd_list_ctx_t* ctx = (libsystemd_list_ctx_t*)user_data;

    libsystemd_service_info_t info;
    info.unit_name = service->unit_name;
    info.description = service->description;
    info.type = service->type;
    info.restart_policy = service->restart_policy;
    libsystemd_fill_status(service, &info.status);
    info.status_message = (service->status_message[0] != '\0') ? service->status_message : NULL;

    return ctx->visitor(&info, ctx->user_ptr);
}

/**
 * @brief Build a service's argv array from its "exec" and "args" ini keys
 *
 * Allocates `service->argv` as `service->argc + 1` entries: `argv[0]` is an
 * owned copy of @p exec, followed by one owned copy per whitespace-separated
 * token of @p args (consecutive spaces/tabs are treated as a single
 * separator), and a trailing NULL sentinel at `argv[service->argc]`.
 *
 * @param service Service being built; `argc`/`argv` are set on success (must not be NULL).
 * @param exec    Value of the "exec" key, used verbatim as argv[0] (must not be NULL).
 * @param args    Value of the "args" key, or NULL/empty if there are no extra arguments.
 *
 * @retval true  `service->argc`/`service->argv` were populated successfully.
 * @retval false Allocation failed; `service->argv` is left NULL and `service->argc` is left 0.
 *
 * @par Example
 * @code
 * // ini file: exec=dmhttpd
 * //           args=--port 8080
 * libsystemd_build_argv(service, "dmhttpd", "--port 8080");
 * // service->argc == 3
 * // service->argv == { "dmhttpd", "--port", "8080", NULL }
 * @endcode
 */
static bool libsystemd_build_argv(libsystemd_service_t service, const char* exec, const char* args)
{
    int token_count = 0;
    char* args_copy = NULL;

    if (args != NULL && args[0] != '\0')
    {
        args_copy = Dmod_StrDup(args);
        if (args_copy == NULL)
        {
            return false;
        }

        const char* scan = args_copy;
        while (*scan != '\0')
        {
            while (*scan == ' ' || *scan == '\t')
            {
                scan++;
            }
            if (*scan == '\0')
            {
                break;
            }
            token_count++;
            while (*scan != '\0' && *scan != ' ' && *scan != '\t')
            {
                scan++;
            }
        }
    }

    service->argc = 1 + token_count;
    service->argv = Dmod_Malloc(sizeof(char*) * (service->argc + 1));
    if (service->argv == NULL)
    {
        Dmod_Free(args_copy);
        return false;
    }

    service->argv[0] = Dmod_StrDup(exec);
    if (service->argv[0] == NULL)
    {
        Dmod_Free(service->argv);
        service->argv = NULL;
        Dmod_Free(args_copy);
        return false;
    }

    if (args_copy != NULL)
    {
        char* scan = args_copy;
        int index = 1;
        while (*scan != '\0')
        {
            while (*scan == ' ' || *scan == '\t')
            {
                scan++;
            }
            if (*scan == '\0')
            {
                break;
            }
            char* token_start = scan;
            while (*scan != '\0' && *scan != ' ' && *scan != '\t')
            {
                scan++;
            }
            if (*scan != '\0')
            {
                *scan = '\0';
                scan++;
            }
            service->argv[index] = Dmod_StrDup(token_start);
            index++;
        }
        Dmod_Free(args_copy);
    }

    service->argv[service->argc] = NULL;

    return true;
}

// Relocated by the module loader (.got) - a pointer initialized with a
// string literal elsewhere keeps its link-time address on target.
static const char* libsystemd_key_stdin  DMOD_GLOBAL_POINTER = "stdin";
static const char* libsystemd_key_stdout DMOD_GLOBAL_POINTER = "stdout";
static const char* libsystemd_key_stderr DMOD_GLOBAL_POINTER = "stderr";
static const char* libsystemd_key_stdlog DMOD_GLOBAL_POINTER = "stdlog";

/**
 * @brief Build a service's stream redirection table from its "stdin"/"stdout"/"stderr"/"stdlog" ini keys
 *
 * Allocates up to 4 `Dmod_StreamRedirection_t` entries, one for each of
 * "stdin", "stdout", "stderr", "stdlog" that is present in @p ctx, mapping it
 * to `DMOD_STDIN`/`DMOD_STDOUT`/`DMOD_STDERR`/`DMOD_STDLOG` respectively with
 * an owned copy of its path. Keys that are absent are simply skipped -
 * `service->streams.Count` reflects only the keys that were actually present.
 *
 * @param ctx     Parsed ini context to read the keys from (must not be NULL).
 * @param service Service being built; `streams` is set on success (must not be NULL).
 *
 * @retval true  `service->streams` was populated successfully (possibly with `Count == 0`
 *                and `Entries == NULL` if none of the four keys were present).
 * @retval false Allocation of the entries array failed; `service->streams` is left zeroed.
 *
 * @par Example
 * @code
 * // ini file: stdout=/var/log/webserver.log
 * //           stderr=/var/log/webserver.log
 * libsystemd_build_streams(ctx, service);
 * // service->streams.Count == 2
 * @endcode
 */
static bool libsystemd_build_streams(dmini_context_t ctx, libsystemd_service_t service)
{
    struct
    {
        void* handle;
        const char* key;
    } candidates[4] = {
        { DMOD_STDIN,  libsystemd_key_stdin  },
        { DMOD_STDOUT, libsystemd_key_stdout },
        { DMOD_STDERR, libsystemd_key_stderr },
        { DMOD_STDLOG, libsystemd_key_stdlog },
    };

    Dmod_StreamRedirection_t* entries = Dmod_Malloc(sizeof(Dmod_StreamRedirection_t) * 4);
    if (entries == NULL)
    {
        return false;
    }

    size_t count = 0;
    for (size_t i = 0; i < 4; i++)
    {
        const char* path = dmini_get_string(ctx, NULL, candidates[i].key, NULL);
        if (path != NULL)
        {
            entries[count].StdHandle = candidates[i].handle;
            entries[count].Path = Dmod_StrDup(path);
            count++;
        }
    }

    if (count == 0)
    {
        Dmod_Free(entries);
        entries = NULL;
    }

    service->streams.Entries = entries;
    service->streams.Count = count;

    return true;
}

/**
 * @brief Parse a comma/whitespace separated list of unit names into an owned dmlist
 *
 * Used for both the "requires" and "after" ini keys. Always creates a
 * (possibly empty) dmlist on success, even if @p key is absent from @p ctx.
 *
 * @param ctx      Parsed ini context to read the key from (must not be NULL).
 * @param key      Ini key to read (e.g. "requires" or "after").
 * @param out_list Receives the newly created list on success (must not be NULL).
 *
 * @retval true  `*out_list` now holds a valid (possibly empty) dmlist of owned `char*` unit names.
 * @retval false Allocation failed; `*out_list` is left untouched.
 *
 * @par Example
 * @code
 * // ini file: requires=networking
 * dmlist_context_t* required = NULL;
 * libsystemd_parse_name_list(ctx, "requires", &required);
 * // dmlist_size(required) == 1, dmlist_front(required) == "networking"
 * @endcode
 */
static bool libsystemd_parse_name_list(dmini_context_t ctx, const char* key, dmlist_context_t** out_list)
{
    dmlist_context_t* list = dmlist_create();
    if (list == NULL)
    {
        return false;
    }

    const char* value = dmini_get_string(ctx, NULL, key, NULL);
    if (value != NULL)
    {
        char* value_copy = Dmod_StrDup(value);
        if (value_copy == NULL)
        {
            dmlist_destroy(list);
            return false;
        }

        char* scan = value_copy;
        while (*scan != '\0')
        {
            while (*scan == ' ' || *scan == '\t' || *scan == ',')
            {
                scan++;
            }
            if (*scan == '\0')
            {
                break;
            }
            char* token_start = scan;
            while (*scan != '\0' && *scan != ' ' && *scan != '\t' && *scan != ',')
            {
                scan++;
            }
            if (*scan != '\0')
            {
                *scan = '\0';
                scan++;
            }

            char* name_copy = Dmod_StrDup(token_start);
            if (name_copy != NULL)
            {
                dmlist_push_back(list, name_copy);
            }
        }

        Dmod_Free(value_copy);
    }

    *out_list = list;

    return true;
}

/**
 * @brief Check whether a file name ends in the ".ini" extension (case-sensitive)
 *
 * @param file_name Bare file name to check (e.g. "webserver.ini"), must not be NULL.
 *
 * @retval true  @p file_name is longer than ".ini" and ends with it.
 * @retval false Otherwise (including names that are exactly ".ini", which would
 *                yield an empty unit name if accepted).
 *
 * @par Example
 * @code
 * libsystemd_has_ini_extension("webserver.ini"); // true
 * libsystemd_has_ini_extension("README.md");     // false
 * @endcode
 */
static bool libsystemd_has_ini_extension(const char* file_name)
{
    size_t len = strlen(file_name);
    return (len > 4) && (strcmp(file_name + len - 4, ".ini") == 0);
}

/**
 * @brief Check whether a file name ends in the ".ini" or ".rules" extension (case-sensitive)
 *
 * Rule files accept both extensions - ".ini" for consistency with unit files,
 * ".rules" (the udev-style convention) as an alternative some deployments
 * prefer. Used only for scanning a rules directory; unit files still only
 * accept ".ini" (libsystemd_has_ini_extension()).
 *
 * @param file_name Bare file name to check (e.g. "devices.rules"), must not be NULL.
 *
 * @retval true  @p file_name ends in ".ini" (libsystemd_has_ini_extension()) or is
 *                longer than ".rules" and ends with it.
 * @retval false Otherwise (including a name that is exactly ".rules").
 *
 * @par Example
 * @code
 * libsystemd_has_rules_extension("devices.rules"); // true
 * libsystemd_has_rules_extension("devices.ini");   // true
 * libsystemd_has_rules_extension("README.md");     // false
 * @endcode
 */
static bool libsystemd_has_rules_extension(const char* file_name)
{
    size_t len = strlen(file_name);
    return libsystemd_has_ini_extension(file_name) || ((len > 6) && (strcmp(file_name + len - 6, ".rules") == 0));
}

/**
 * @brief Derive a unit name from a ".ini" file name by stripping the extension
 *
 * @param file_name Bare file name to derive from (e.g. "webserver.ini"); must
 *                    already satisfy libsystemd_has_ini_extension().
 *
 * @return Newly heap-allocated, NUL-terminated unit name (e.g. "webserver"),
 *         owned by the caller (free with Dmod_Free()), or NULL if allocation failed.
 *
 * @par Example
 * @code
 * char* unit_name = libsystemd_make_unit_name("webserver.ini");
 * // unit_name == "webserver"
 * Dmod_Free(unit_name);
 * @endcode
 */
static char* libsystemd_make_unit_name(const char* file_name)
{
    size_t len = strlen(file_name) - 4; /* strip trailing ".ini" */

    char* unit_name = Dmod_Malloc(len + 1);
    if (unit_name == NULL)
    {
        return NULL;
    }

    memcpy(unit_name, file_name, len);
    unit_name[len] = '\0';

    return unit_name;
}

/**
 * @brief Join a directory path and a file name with a single '/' separator
 *
 * @param dir_path  Directory path, with or without a trailing '/' (must not be NULL).
 * @param file_name File name to append (must not be NULL).
 *
 * @return Newly heap-allocated, NUL-terminated joined path, owned by the
 *         caller (free with Dmod_Free()), or NULL if allocation failed.
 *
 * @par Example
 * @code
 * char* path = libsystemd_join_path("/etc/services", "webserver.ini");
 * // path == "/etc/services/webserver.ini"
 * Dmod_Free(path);
 * @endcode
 */
static char* libsystemd_join_path(const char* dir_path, const char* file_name)
{
    size_t dir_len = strlen(dir_path);
    bool needs_separator = (dir_len > 0) && (dir_path[dir_len - 1] != '/');
    size_t file_len = strlen(file_name);
    size_t total_len = dir_len + (needs_separator ? 1 : 0) + file_len;

    char* joined = Dmod_Malloc(total_len + 1);
    if (joined == NULL)
    {
        return NULL;
    }

    memcpy(joined, dir_path, dir_len);
    size_t offset = dir_len;
    if (needs_separator)
    {
        joined[offset++] = '/';
    }
    memcpy(joined + offset, file_name, file_len);
    joined[offset + file_len] = '\0';

    return joined;
}

/**
 * @brief Classification of a ".ini" unit file name with respect to systemd-style `@` templating
 */
typedef enum
{
    LIBSYSTEMD_UNIT_PLAIN,     //!< No '@' in the name (e.g. "webserver.ini") - parsed as-is, no specifier substitution.
    LIBSYSTEMD_UNIT_TEMPLATE,  //!< '@' immediately followed by ".ini" (e.g. "getty@.ini") - never parsed/started on its own.
    LIBSYSTEMD_UNIT_INSTANCE,  //!< '@' followed by a non-empty instance (e.g. "getty@tty1.ini") - merged with its template, if any.
} libsystemd_unit_kind_t;

/**
 * @brief Split a ".ini" unit file name into its template prefix/instance, systemd-`@`-style
 *
 * Looks for the first `@` before the ".ini" suffix. `"foo.ini"` (no `@`) is
 * ::LIBSYSTEMD_UNIT_PLAIN. `"foo@.ini"` (empty instance) is
 * ::LIBSYSTEMD_UNIT_TEMPLATE - the bare template, never started on its own.
 * `"foo@bar.ini"` is ::LIBSYSTEMD_UNIT_INSTANCE with prefix `"foo"` and
 * instance `"bar"`.
 *
 * @param file_name   Bare file name to classify; must already satisfy
 *                      libsystemd_has_ini_extension().
 * @param out_prefix  Receives an owned copy of the part before `@` for
 *                      ::LIBSYSTEMD_UNIT_TEMPLATE/::LIBSYSTEMD_UNIT_INSTANCE,
 *                      or NULL for ::LIBSYSTEMD_UNIT_PLAIN (must not be NULL).
 * @param out_instance Receives an owned copy of the part between `@` and
 *                      ".ini" for ::LIBSYSTEMD_UNIT_INSTANCE, or NULL otherwise
 *                      (must not be NULL).
 *
 * @return The file's ::libsystemd_unit_kind_t. On allocation failure, falls
 *         back to ::LIBSYSTEMD_UNIT_PLAIN with both output pointers NULL,
 *         which simply causes the file to be parsed without template
 *         expansion rather than aborting the whole directory scan.
 *
 * @par Example
 * @code
 * char* prefix = NULL;
 * char* instance = NULL;
 * libsystemd_classify_unit_file("getty@tty1.ini", &prefix, &instance);
 * // kind == LIBSYSTEMD_UNIT_INSTANCE, prefix == "getty", instance == "tty1"
 * @endcode
 */
static libsystemd_unit_kind_t libsystemd_classify_unit_file(const char* file_name, char** out_prefix, char** out_instance)
{
    *out_prefix = NULL;
    *out_instance = NULL;

    size_t base_len = strlen(file_name) - 4; /* strip trailing ".ini" */

    const char* at = NULL;
    for (size_t i = 0; i < base_len; i++)
    {
        if (file_name[i] == '@')
        {
            at = file_name + i;
            break;
        }
    }
    if (at == NULL)
    {
        return LIBSYSTEMD_UNIT_PLAIN;
    }

    size_t prefix_len = (size_t)(at - file_name);
    size_t instance_len = base_len - prefix_len - 1;

    char* prefix = Dmod_Malloc(prefix_len + 1);
    if (prefix == NULL)
    {
        return LIBSYSTEMD_UNIT_PLAIN;
    }
    memcpy(prefix, file_name, prefix_len);
    prefix[prefix_len] = '\0';

    if (instance_len == 0)
    {
        *out_prefix = prefix;
        return LIBSYSTEMD_UNIT_TEMPLATE;
    }

    char* instance = Dmod_Malloc(instance_len + 1);
    if (instance == NULL)
    {
        Dmod_Free(prefix);
        return LIBSYSTEMD_UNIT_PLAIN;
    }
    memcpy(instance, at + 1, instance_len);
    instance[instance_len] = '\0';

    *out_prefix = prefix;
    *out_instance = instance;
    return LIBSYSTEMD_UNIT_INSTANCE;
}

/**
 * @brief Build the file path of a template's own unit file ("<prefix>@.ini") inside a directory
 *
 * @param dir_path Directory the instance file was found in (must not be NULL).
 * @param prefix   Template prefix, as produced by libsystemd_classify_unit_file() (must not be NULL).
 *
 * @return Newly heap-allocated path (e.g. "/etc/units/getty@.ini"), owned by
 *         the caller (free with Dmod_Free()), or NULL if allocation failed.
 */
static char* libsystemd_build_template_path(const char* dir_path, const char* prefix)
{
    size_t prefix_len = strlen(prefix);

    char* file_name = Dmod_Malloc(prefix_len + 5 /* "@.ini" */ + 1);
    if (file_name == NULL)
    {
        return NULL;
    }
    memcpy(file_name, prefix, prefix_len);
    memcpy(file_name + prefix_len, "@.ini", 5);
    file_name[prefix_len + 5] = '\0';

    char* path = libsystemd_join_path(dir_path, file_name);
    Dmod_Free(file_name);

    return path;
}

/**
 * @brief Build an instantiated unit's full name ("<prefix>@<instance>") from its parts
 *
 * @param prefix   Template prefix (must not be NULL).
 * @param instance Instance name (must not be NULL).
 *
 * @return Newly heap-allocated, NUL-terminated unit name, owned by the caller
 *         (free with Dmod_Free()), or NULL if allocation failed.
 */
static char* libsystemd_build_unit_name(const char* prefix, const char* instance)
{
    size_t prefix_len = strlen(prefix);
    size_t instance_len = strlen(instance);

    char* unit_name = Dmod_Malloc(prefix_len + 1 + instance_len + 1);
    if (unit_name == NULL)
    {
        return NULL;
    }

    memcpy(unit_name, prefix, prefix_len);
    unit_name[prefix_len] = '@';
    memcpy(unit_name + prefix_len + 1, instance, instance_len);
    unit_name[prefix_len + 1 + instance_len] = '\0';

    return unit_name;
}

/**
 * @brief The text `%m` expands to for a unit from @p source
 *
 * The mount point the unit's configuration directory is on, without a
 * trailing '/', so "%m/bin/app.dmfc" is a path on that file system:
 * "/mnt/SD" for a unit from /mnt/SD/cfg/services, "" for one from the root
 * file system or from the units directory of libsystemd_core_scan() (@p source NULL).
 * Only the first libsystemd_mount_specifier_length() characters count.
 *
 * @param source Mount point (libsystemd_service::source), or NULL.
 *
 * @return The text, never NULL.
 */
static const char* libsystemd_mount_specifier_value(const char* source)
{
    return (source != NULL) ? source : "";
}

/**
 * @brief Length of the text `%m` expands to (see libsystemd_mount_specifier_value())
 */
static size_t libsystemd_mount_specifier_length(const char* source)
{
    const char* value = libsystemd_mount_specifier_value(source);
    size_t len = strlen(value);
    while (len > 0 && value[len - 1] == '/')
    {
        len--;
    }
    return len;
}

/**
 * @brief Expand only `%m` in a single string
 *
 * For a unit that is not a template instance, whose keys are otherwise taken
 * verbatim (see libsystemd_parse_unit_internal()): `%m` is the only specifier
 * that means something for it. Every other `%` sequence, `%%` included, is
 * copied through unchanged.
 *
 * @param value  String to expand (must not be NULL).
 * @param source Mount point the unit comes from, or NULL (see libsystemd_mount_specifier_value()).
 *
 * @return Newly heap-allocated expanded string, owned by the caller (free
 *         with Dmod_Free()), or NULL if allocation failed.
 */
static char* libsystemd_substitute_mount_specifier(const char* value, const char* source)
{
    const char* mount_point = libsystemd_mount_specifier_value(source);
    size_t mount_point_len = libsystemd_mount_specifier_length(source);

    size_t out_len = 0;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (scan[0] == '%' && scan[1] == 'm')
        {
            out_len += mount_point_len;
            scan += 2;
            continue;
        }
        out_len += 1;
        scan += 1;
    }

    char* result = Dmod_Malloc(out_len + 1);
    if (result == NULL)
    {
        return NULL;
    }

    char* dst = result;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (scan[0] == '%' && scan[1] == 'm')
        {
            memcpy(dst, mount_point, mount_point_len);
            dst += mount_point_len;
            scan += 2;
            continue;
        }
        *dst++ = *scan++;
    }
    *dst = '\0';

    return result;
}

/**
 * @brief Expand systemd-style `%`-specifiers in a single string
 *
 * Recognized specifiers: `%i`/`%I` (instance name), `%p` (template prefix),
 * `%n` (full instantiated unit name, "<prefix>@<instance>"), `%v` (caller-supplied
 * user value, see @ref libsystemd_core_notify_device_added/@ref libsystemd_core_start_service),
 * `%m` (mount point the unit's configuration directory is on, see
 * libsystemd_mount_specifier_value()), `%%` (a literal `%`). An unrecognized
 * `%<char>` sequence (or a trailing `%` at the end of the string) is copied
 * through verbatim, unexpanded.
 *
 * @param value      String to expand (must not be NULL).
 * @param prefix     Template prefix, substituted for `%p` (must not be NULL).
 * @param instance   Instance name, substituted for `%i`/`%I` (must not be NULL).
 * @param unit_name  Full "<prefix>@<instance>" unit name, substituted for `%n` (must not be NULL).
 * @param user_value Caller-supplied value, substituted for `%v`, or NULL to expand `%v` to an empty string.
 * @param source     Mount point the unit comes from (libsystemd_service::source), or NULL - see libsystemd_mount_specifier_value().
 *
 * @return Newly heap-allocated expanded string, owned by the caller (free
 *         with Dmod_Free()), or NULL if allocation failed.
 *
 * @par Example
 * @code
 * char* expanded = libsystemd_substitute_specifiers("--tty %i", "getty", "tty1", "getty@tty1", NULL, NULL);
 * // expanded == "--tty tty1"
 * @endcode
 */
static char* libsystemd_substitute_specifiers(const char* value, const char* prefix, const char* instance, const char* unit_name, const char* user_value, const char* source)
{
    if (user_value == NULL)
    {
        user_value = "";
    }

    const char* mount_point = libsystemd_mount_specifier_value(source);
    size_t mount_point_len = libsystemd_mount_specifier_length(source);
    size_t prefix_len = strlen(prefix);
    size_t instance_len = strlen(instance);
    size_t unit_name_len = strlen(unit_name);
    size_t user_value_len = strlen(user_value);

    size_t out_len = 0;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (scan[0] == '%' && scan[1] != '\0')
        {
            switch (scan[1])
            {
                case 'i': case 'I': out_len += instance_len;    scan += 2; continue;
                case 'p':           out_len += prefix_len;      scan += 2; continue;
                case 'n':           out_len += unit_name_len;   scan += 2; continue;
                case 'v':           out_len += user_value_len;  scan += 2; continue;
                case 'm':           out_len += mount_point_len; scan += 2; continue;
                case '%':           out_len += 1;               scan += 2; continue;
                default: break; /* unknown specifier: copied through as-is below */
            }
        }
        out_len += 1;
        scan += 1;
    }

    char* result = Dmod_Malloc(out_len + 1);
    if (result == NULL)
    {
        return NULL;
    }

    char* dst = result;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (scan[0] == '%' && scan[1] != '\0')
        {
            const char* replacement = NULL;
            size_t replacement_len = 0;
            switch (scan[1])
            {
                case 'i': case 'I': replacement = instance;    replacement_len = instance_len;    break;
                case 'p':           replacement = prefix;      replacement_len = prefix_len;      break;
                case 'n':           replacement = unit_name;   replacement_len = unit_name_len;   break;
                case 'v':           replacement = user_value;  replacement_len = user_value_len;  break;
                case 'm':           replacement = mount_point; replacement_len = mount_point_len; break;
                case '%':           replacement = "%";         replacement_len = 1;               break;
                default: break;
            }

            if (replacement != NULL)
            {
                memcpy(dst, replacement, replacement_len);
                dst += replacement_len;
                scan += 2;
                continue;
            }
        }
        *dst++ = *scan++;
    }
    *dst = '\0';

    return result;
}

/**
 * @brief Expand `%`-specifiers in every key of an ini context's global section, in place
 *
 * Walks every key currently in @p ctx's global section (via
 * dmini_key_count()/dmini_key_name()) and, for any value containing a `%`,
 * replaces it with its libsystemd_substitute_specifiers() expansion
 * (dmini_set_string() updates the existing key in place - see
 * `set_pair_in_section()` in dmini - so this does not disturb key order/count
 * while iterating by index).
 *
 * @param ctx        Ini context to expand in place (must not be NULL).
 * @param prefix     Template prefix, forwarded to libsystemd_substitute_specifiers().
 * @param instance   Instance name, forwarded to libsystemd_substitute_specifiers().
 * @param unit_name  Full unit name, forwarded to libsystemd_substitute_specifiers().
 * @param user_value Caller-supplied value, forwarded to libsystemd_substitute_specifiers() (may be NULL).
 * @param source     Mount point the unit comes from, forwarded to libsystemd_substitute_specifiers() (may be NULL).
 *
 * @retval true  Every key was expanded successfully.
 * @retval false Allocation failed part-way through; @p ctx is left with
 *                whatever subset of keys had already been expanded.
 */
static bool libsystemd_apply_specifiers(dmini_context_t ctx, const char* prefix, const char* instance, const char* unit_name, const char* user_value, const char* source)
{
    int count = dmini_key_count(ctx, NULL);

    for (int i = 0; i < count; i++)
    {
        const char* key = dmini_key_name(ctx, NULL, i);
        if (key == NULL)
        {
            continue;
        }

        const char* value = dmini_get_string(ctx, NULL, key, NULL);
        if (value == NULL || strchr(value, '%') == NULL)
        {
            continue;
        }

        char* expanded = libsystemd_substitute_specifiers(value, prefix, instance, unit_name, user_value, source);
        if (expanded == NULL)
        {
            return false;
        }

        dmini_set_string(ctx, NULL, key, expanded);
        Dmod_Free(expanded);
    }

    return true;
}

/**
 * @brief Expand only `%m` in every key of an ini context's global section, in place
 *
 * The libsystemd_apply_specifiers() counterpart for a unit that is not a
 * template instance - see libsystemd_substitute_mount_specifier().
 *
 * @param ctx    Ini context to expand in place (must not be NULL).
 * @param source Mount point the unit comes from, or NULL.
 *
 * @retval true  Every key was expanded successfully.
 * @retval false Allocation failed part-way through.
 */
static bool libsystemd_apply_mount_specifier(dmini_context_t ctx, const char* source)
{
    int count = dmini_key_count(ctx, NULL);

    for (int i = 0; i < count; i++)
    {
        const char* key = dmini_key_name(ctx, NULL, i);
        const char* value = (key != NULL) ? dmini_get_string(ctx, NULL, key, NULL) : NULL;
        if (value == NULL || strchr(value, '%') == NULL)
        {
            continue;
        }

        char* expanded = libsystemd_substitute_mount_specifier(value, source);
        if (expanded == NULL)
        {
            return false;
        }

        dmini_set_string(ctx, NULL, key, expanded);
        Dmod_Free(expanded);
    }

    return true;
}

/**
 * @brief Expand every "%name" occurrence in a device rule's "start" template with a device name
 *
 * Deliberately separate from libsystemd_substitute_specifiers(): rules use
 * their own whole-word `%name` placeholder (matched literally, e.g.
 * "getty@%name"), not the single-character `%i`/%p/%n/%%` specifiers a
 * template instance's own keys are expanded for - those two expansion passes
 * happen at different times, on different strings, and must not be confused
 * with each other (in particular, `%name` is not `%n` followed by "ame").
 *
 * @param value       "start" template to expand, e.g. "getty@%name" (must not be NULL).
 * @param device_name Device name to substitute for every "%name" (must not be NULL).
 *
 * @return Newly heap-allocated expanded string, owned by the caller (free
 *         with Dmod_Free()), or NULL if allocation failed.
 *
 * @par Example
 * @code
 * char* target = libsystemd_substitute_device_name("getty@%name", "tty1");
 * // target == "getty@tty1"
 * @endcode
 */
static char* libsystemd_substitute_device_name(const char* value, const char* device_name)
{
    static const char* const TOKEN = "%name";
    const size_t token_len = 5;
    size_t name_len = strlen(device_name);

    size_t out_len = 0;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (strncmp(scan, TOKEN, token_len) == 0)
        {
            out_len += name_len;
            scan += token_len;
            continue;
        }
        out_len += 1;
        scan += 1;
    }

    char* result = Dmod_Malloc(out_len + 1);
    if (result == NULL)
    {
        return NULL;
    }

    char* dst = result;
    for (const char* scan = value; *scan != '\0'; )
    {
        if (strncmp(scan, TOKEN, token_len) == 0)
        {
            memcpy(dst, device_name, name_len);
            dst += name_len;
            scan += token_len;
            continue;
        }
        *dst++ = *scan++;
    }
    *dst = '\0';

    return result;
}

/**
 * @brief Parse a unit's "type" ini key into a ::libsystemd_service_type_t
 *
 * Recognizes "simple" (the default, also used for an absent key), "oneshot"
 * (see ::LIBSYSTEMD_SERVICE_TYPE_ONESHOT) and "library" (see
 * ::LIBSYSTEMD_SERVICE_TYPE_LIBRARY). Any other value is logged via
 * DMOD_LOG_WARN() and treated as "simple", the same "log and fall back to a
 * safe default" handling as an unrecognized "restart" value (see
 * libsystemd_parse_restart_policy()).
 *
 * @param ctx  Parsed ini context to read the key from (must not be NULL).
 * @param exec Unit's "exec" value, used only to identify the unit in the
 *               warning log - its own unit_name is not assigned yet at this
 *               point in parsing (see libsystemd_build_service_from_ctx()).
 *
 * @return The parsed (or defaulted) type.
 */
static libsystemd_service_type_t libsystemd_parse_service_type(dmini_context_t ctx, const char* exec)
{
    const char* value = dmini_get_string(ctx, NULL, "type", "simple");

    if (strcmp(value, "simple") == 0)
    {
        return LIBSYSTEMD_SERVICE_TYPE_SIMPLE;
    }
    if (strcmp(value, "oneshot") == 0)
    {
        return LIBSYSTEMD_SERVICE_TYPE_ONESHOT;
    }
    if (strcmp(value, "library") == 0)
    {
        return LIBSYSTEMD_SERVICE_TYPE_LIBRARY;
    }

    DMOD_LOG_WARN("Unit with exec '%s' has unrecognized type '%s', treating as 'simple'\n", exec, value);
    return LIBSYSTEMD_SERVICE_TYPE_SIMPLE;
}

/**
 * @brief Parse a unit's "restart" ini key into a ::libsystemd_restart_policy_t
 *
 * Recognizes "no" (the default, also used for an absent key), "always" and
 * "on-failure" (see ::libsystemd_restart_policy_t). Any other value is
 * logged via DMOD_LOG_WARN() and treated as "no" - restart supervision is a
 * deliberate opt-in (see libsystemd_start_service_internal()), so an unknown
 * value must never silently enable it.
 *
 * @param ctx  Parsed ini context to read the key from (must not be NULL).
 * @param exec Unit's "exec" value, used only to identify the unit in the
 *               warning log (see libsystemd_parse_service_type()).
 *
 * @return The parsed (or defaulted) restart policy.
 */
static libsystemd_restart_policy_t libsystemd_parse_restart_policy(dmini_context_t ctx, const char* exec)
{
    const char* value = dmini_get_string(ctx, NULL, "restart", "no");

    if (strcmp(value, "no") == 0)
    {
        return LIBSYSTEMD_RESTART_NO;
    }
    if (strcmp(value, "always") == 0)
    {
        return LIBSYSTEMD_RESTART_ALWAYS;
    }
    if (strcmp(value, "on-failure") == 0)
    {
        return LIBSYSTEMD_RESTART_ON_FAILURE;
    }

    DMOD_LOG_WARN("Unit with exec '%s' has unrecognized restart policy '%s', treating as 'no'\n", exec, value);
    return LIBSYSTEMD_RESTART_NO;
}

/**
 * @brief Parse a unit's optional "stop_timeout_ms" key
 *
 * @param ctx  Unit's ini context (must not be NULL).
 * @param exec The unit's `exec` value, used only in the warning message.
 *
 * @return The configured timeout, or ::LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS if
 *         the key is absent or negative (the latter logged as a warning).
 */
static uint32_t libsystemd_parse_stop_timeout(dmini_context_t ctx, const char* exec)
{
    int value = dmini_get_int(ctx, NULL, "stop_timeout_ms", (int)LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS);
    if (value < 0)
    {
        DMOD_LOG_WARN("Unit with exec '%s' has negative stop_timeout_ms %d, using %u\n",
                      exec, value, (unsigned)LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS);
        return LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS;
    }

    return (uint32_t)value;
}

/**
 * @brief Build a fresh `libsystemd_service_t` from an already-parsed ini context
 *
 * Shared tail end of both libsystemd_parse_unit_internal() (file-backed
 * parsing) and libsystemd_instantiate_from_template() (on-demand template
 * instantiation with no file of its own) - everything from here on only
 * cares about the fully-resolved `dmini_context_t`, not where it came from.
 *
 * @param ctx     Fully-parsed (and, for a template instance, already
 *                  specifier-expanded) ini context to read from (must not be NULL).
 * @param service Receives the newly allocated service on success (must not
 *                  be NULL). `unit_name` is left NULL - callers set it themselves,
 *                  since neither of this function's two callers has one single
 *                  obvious source for it (a file name vs. a synthesized "<prefix>@<instance>").
 *
 * @retval 0       `*service` now points to a fully populated service (unit_name is NULL,
 *                   starting_order is 0, pid is -1).
 * @retval -EINVAL @p ctx has no "exec" key.
 * @retval -ENOMEM Allocation failed at some point; nothing is leaked.
 */
static int libsystemd_build_service_from_ctx(dmini_context_t ctx, libsystemd_service_t* service)
{
    const char* exec = dmini_get_string(ctx, NULL, "exec", NULL);
    if (exec == NULL)
    {
        return -EINVAL;
    }

    libsystemd_service_t new_service = Dmod_Malloc(sizeof(struct libsystemd_service));
    if (new_service == NULL)
    {
        return -ENOMEM;
    }

    new_service->unit_name = NULL;
    new_service->description = NULL;
    new_service->type = LIBSYSTEMD_SERVICE_TYPE_SIMPLE;
    new_service->restart_policy = LIBSYSTEMD_RESTART_NO;
    new_service->stop_timeout_ms = LIBSYSTEMD_DEFAULT_STOP_TIMEOUT_MS;
    new_service->from_template = false;
    new_service->library_started = false;
    new_service->exec = NULL;
    new_service->argc = 0;
    new_service->argv = NULL;
    new_service->streams.Entries = NULL;
    new_service->streams.Count = 0;
    new_service->starting_order = 0;
    new_service->required = NULL;
    new_service->after = NULL;
    new_service->pid = -1;
    new_service->last_pid = -1;
    new_service->exit_callback_handle = NULL;
    new_service->source = NULL;

    const char* args = dmini_get_string(ctx, NULL, "args", NULL);
    const char* description = dmini_get_string(ctx, NULL, "description", NULL);

    new_service->type = libsystemd_parse_service_type(ctx, exec);
    new_service->restart_policy = libsystemd_parse_restart_policy(ctx, exec);
    new_service->stop_timeout_ms = libsystemd_parse_stop_timeout(ctx, exec);

    bool ok = (new_service->exec = Dmod_StrDup(exec)) != NULL;
    ok = ok && libsystemd_build_argv(new_service, exec, args);
    ok = ok && libsystemd_build_streams(ctx, new_service);
    ok = ok && libsystemd_parse_name_list(ctx, "requires", &new_service->required);
    ok = ok && libsystemd_parse_name_list(ctx, "after", &new_service->after);
    ok = ok && (description == NULL || (new_service->description = Dmod_StrDup(description)) != NULL);

    if (!ok)
    {
        libsystemd_destroy_service(new_service);
        return -ENOMEM;
    }

    *service = new_service;

    return 0;
}

/**
 * @brief Split a unit *name* (not a file name - no ".ini") into its `@` template prefix/instance
 *
 * Used by libsystemd_instantiate_service_on_demand() to decide whether a
 * unit name that was not found in the registry could still be resolved as a
 * template instance (e.g. "getty@tty1" -> prefix "getty", instance "tty1").
 * Unlike libsystemd_classify_unit_file(), a name with an `@` but an empty
 * prefix or instance (e.g. "@foo", "foo@") is rejected outright - there is no
 * such thing as "starting" a bare template.
 *
 * @param unit_name   Unit name to split (must not be NULL).
 * @param out_prefix  Receives an owned copy of the part before `@` on success (must not be NULL).
 * @param out_instance Receives an owned copy of the part after `@` on success (must not be NULL).
 *
 * @retval true  @p unit_name is "<prefix>@<instance>" with both non-empty; `*out_prefix`/`*out_instance` are set.
 * @retval false @p unit_name has no `@`, an empty prefix, an empty instance, or allocation failed;
 *                both output pointers are left NULL.
 */
static bool libsystemd_split_instance_name(const char* unit_name, char** out_prefix, char** out_instance)
{
    *out_prefix = NULL;
    *out_instance = NULL;

    size_t len = strlen(unit_name);

    const char* at = NULL;
    for (size_t i = 0; i < len; i++)
    {
        if (unit_name[i] == '@')
        {
            at = unit_name + i;
            break;
        }
    }
    if (at == NULL)
    {
        return false;
    }

    size_t prefix_len = (size_t)(at - unit_name);
    size_t instance_len = len - prefix_len - 1;
    if (prefix_len == 0 || instance_len == 0)
    {
        return false;
    }

    char* prefix = Dmod_Malloc(prefix_len + 1);
    if (prefix == NULL)
    {
        return false;
    }
    memcpy(prefix, unit_name, prefix_len);
    prefix[prefix_len] = '\0';

    char* instance = Dmod_Malloc(instance_len + 1);
    if (instance == NULL)
    {
        Dmod_Free(prefix);
        return false;
    }
    memcpy(instance, at + 1, instance_len);
    instance[instance_len] = '\0';

    *out_prefix = prefix;
    *out_instance = instance;
    return true;
}

/**
 * @brief Synthesize a service purely from a template, with no on-disk instance file
 *
 * Parses `<units_dir>/<prefix>@.ini` and expands `%i`/`%I`/`%p`/`%n`/`%v`/`%%`
 * for the given @p instance, exactly like libsystemd_core_parse_dir() would for an
 * on-disk instance file - the difference is that no such file needs to
 * exist. This is the "systemctl start foo@bar" analog: unlike the directory
 * scan (which only starts instances that already have their own `*.ini`
 * file), this lets any instance name be started as long as its template
 * exists.
 *
 * @param units_dir  Directory to look for "<prefix>@.ini" in (must not be NULL).
 * @param prefix     Template prefix, e.g. "getty" (must not be NULL).
 * @param instance   Instance name, e.g. "tty1" (must not be NULL).
 * @param user_value Caller-supplied value substituted for `%v`, or NULL to expand `%v` to an empty string.
 * @param source     Mount point the template comes from (libsystemd_template_t::source), substituted
 *                     for `%m` and kept as the instance's own source, or NULL.
 * @param service    Receives the newly allocated service on success, with
 *                     `unit_name` already set to "<prefix>@<instance>" (must not be NULL).
 *
 * @retval 0       `*service` is fully populated and owns its `unit_name`.
 * @retval -ENOMEM Allocation failed.
 * @retval -EINVAL The resolved template has no "exec" key.
 * @retval <0      Any other negative value is a `DMINI_ERR_*` code forwarded
 *                   from `dmini_parse_file` on the template (e.g.
 *                   `DMINI_ERR_FILE` if "<prefix>@.ini" does not exist).
 */
static int libsystemd_instantiate_from_template(const char* units_dir, const char* prefix, const char* instance, const char* user_value, const char* source, libsystemd_service_t* service)
{
    char* template_path = libsystemd_build_template_path(units_dir, prefix);
    if (template_path == NULL)
    {
        return -ENOMEM;
    }

    dmini_context_t ctx = dmini_create();
    if (ctx == NULL)
    {
        Dmod_Free(template_path);
        return -ENOMEM;
    }

    int result = dmini_parse_file(ctx, template_path);
    Dmod_Free(template_path);
    if (result != DMINI_OK)
    {
        dmini_destroy(ctx);
        return result;
    }

    char* unit_name = libsystemd_build_unit_name(prefix, instance);
    if (unit_name == NULL)
    {
        dmini_destroy(ctx);
        return -ENOMEM;
    }

    if (!libsystemd_apply_specifiers(ctx, prefix, instance, unit_name, user_value, source))
    {
        dmini_destroy(ctx);
        Dmod_Free(unit_name);
        return -ENOMEM;
    }

    libsystemd_service_t new_service = NULL;
    result = libsystemd_build_service_from_ctx(ctx, &new_service);
    dmini_destroy(ctx);

    if (result != 0)
    {
        Dmod_Free(unit_name);
        return result;
    }

    new_service->unit_name = unit_name;
    new_service->from_template = true;
    if (source != NULL && (new_service->source = Dmod_StrDup(source)) == NULL)
    {
        libsystemd_destroy_service(new_service);
        return -ENOMEM;
    }
    *service = new_service;

    return 0;
}

/**
 * @brief Resolve a unit name that was not found in @ref g_services as an on-demand template instance
 *
 * Called from libsystemd_core_start_service() when @p unit_name isn't already
 * registered. If @p unit_name is "<prefix>@<instance>"-shaped
 * (libsystemd_split_instance_name()) and a units directory is known (@ref
 * g_units_dir, set by the last successful libsystemd_core_scan()), looks up
 * "<prefix>" in @ref g_services's template registry (populated by
 * libsystemd_parse_dir_walk() with the actual, possibly nested, directory
 * "<prefix>@.ini" was found in - the scan is recursive, so that directory is
 * not necessarily @ref g_units_dir itself) and, if found, instantiates it
 * (libsystemd_instantiate_from_template()) and adds it to @ref g_services so
 * it behaves exactly like any other unit from then on (found by
 * libsystemd_core_status()/libsystemd_core_stop_service()/libsystemd_core_list(), and not
 * re-instantiated on a later libsystemd_core_start_service() call).
 *
 * @param unit_name  Unit name that was not found by libsystemd_find_service() (must not be NULL).
 * @param user_value Caller-supplied value substituted for `%v` in the template's keys, or NULL.
 *
 * @return The newly instantiated and registered service, or NULL if
 *         @p unit_name is not template-shaped, no units directory is known
 *         yet, no matching template exists, or allocation failed.
 */
static libsystemd_service_t libsystemd_instantiate_service_on_demand(const char* unit_name, const char* user_value)
{
    if (g_units_dir == NULL || g_services == NULL || g_services->services == NULL || g_services->templates == NULL)
    {
        return NULL;
    }

    char* prefix = NULL;
    char* instance = NULL;
    if (!libsystemd_split_instance_name(unit_name, &prefix, &instance))
    {
        return NULL;
    }

    libsystemd_template_t* tmpl = dmlist_find(g_services->templates, prefix, libsystemd_compare_template_by_prefix);
    if (tmpl == NULL)
    {
        Dmod_Free(prefix);
        Dmod_Free(instance);
        return NULL;
    }

    libsystemd_service_t service = NULL;
    int result = libsystemd_instantiate_from_template(tmpl->dir_path, prefix, instance, user_value, tmpl->source, &service);

    Dmod_Free(prefix);
    Dmod_Free(instance);

    if (result != 0)
    {
        return NULL;
    }

    if (!dmlist_push_back(g_services->services, service))
    {
        libsystemd_destroy_service(service);
        return NULL;
    }

    return service;
}

/* A removed/re-added device may retain its unit name but report a different
 * absolute path. Re-expand an inactive library template with the new event;
 * never reuse the old %v or change an active instance behind its callback. */
static int libsystemd_refresh_library_instance(libsystemd_service_t service, const char* user_value)
{
    if (!service->from_template || service->type != LIBSYSTEMD_SERVICE_TYPE_LIBRARY ||
        service->library_started || user_value == NULL) return 0;
    if (Dmod_IsModuleEnabled(service->exec)) {
        Dmod_Context_t* module = Dmod_GetModuleContext(service->exec);
        if (Dmod_GetDifFunction(module, dmod_libsystemd_service_start_sig) == NULL) return 0;
    }
    char* prefix = NULL; char* instance = NULL;
    if (!libsystemd_split_instance_name(service->unit_name, &prefix, &instance)) return -ENOMEM;
    libsystemd_template_t* tmpl = dmlist_find(g_services->templates, prefix, libsystemd_compare_template_by_prefix);
    libsystemd_service_t fresh = NULL;
    int rc = tmpl == NULL ? -ENOENT : libsystemd_instantiate_from_template(tmpl->dir_path, prefix, instance, user_value, tmpl->source, &fresh);
    Dmod_Free(prefix); Dmod_Free(instance);
    if (rc != 0) return rc;
    struct libsystemd_service old = *service;
    *service = *fresh; *fresh = old;
    libsystemd_destroy_service(fresh);
    return 0;
}

/**
 * @brief Parse one rules file's (".ini" or ".rules", same INI syntax either way) "[class=...]" sections into @p rules
 *
 * Every section named `class=<something>` (e.g. `[class=tty]`) contributes
 * one `libsystemd_rule_t` to @p rules, built from that section's "start" key.
 * Any other section - including the global (unnamed) section, and a
 * malformed `[class=]` with nothing after "class=" - is silently ignored, as
 * is a `[class=...]` section with no "start" key. A file that fails to parse
 * at all is logged via DMOD_LOG_WARN() and skipped, same as an unparseable
 * unit file in libsystemd_core_parse_dir().
 *
 * @param file_path Path to the rules file to parse (must not be NULL).
 * @param source    Mount point the rules come from (libsystemd_rule_t::source), or NULL.
 * @param rules     Registry to append newly parsed rules to (must not be NULL, already created).
 *
 * @return Nothing - failures (parse errors, individual allocation failures)
 *         are non-fatal to the overall libsystemd_core_load_rules() pass, exactly
 *         like a single bad unit file doesn't abort libsystemd_core_parse_dir().
 */
static void libsystemd_parse_rules_file(const char* file_path, const char* source, dmlist_context_t* rules)
{
    DMOD_LOG_INFO("Analyzing rules file '%s'\n", file_path);

    dmini_context_t ctx = dmini_create();
    if (ctx == NULL)
    {
        return;
    }

    int result = dmini_parse_file(ctx, file_path);
    if (result != DMINI_OK)
    {
        DMOD_LOG_WARN("Failed to parse rules file '%s' (%d)\n", file_path, result);
        dmini_destroy(ctx);
        return;
    }

    static const char* const CLASS_PREFIX = "class=";
    const size_t class_prefix_len = 6;

    int section_count = dmini_section_count(ctx);
    for (int i = 0; i < section_count; i++)
    {
        const char* section_name = dmini_section_name(ctx, i);
        if (section_name == NULL || strncmp(section_name, CLASS_PREFIX, class_prefix_len) != 0)
        {
            continue;
        }

        const char* class_name = section_name + class_prefix_len;
        if (*class_name == '\0')
        {
            continue;
        }

        const char* start_template = dmini_get_string(ctx, section_name, "start", NULL);
        const char* remove_template = dmini_get_string(ctx, section_name, "remove", NULL);
        if (start_template == NULL && remove_template == NULL)
        {
            continue;
        }

        libsystemd_rule_t* rule = Dmod_Malloc(sizeof(libsystemd_rule_t));
        if (rule == NULL)
        {
            continue;
        }

        rule->class_name = Dmod_StrDup(class_name);
        rule->start_template = (start_template != NULL) ? Dmod_StrDup(start_template) : NULL;
        rule->remove_template = (remove_template != NULL) ? Dmod_StrDup(remove_template) : NULL;
        rule->source = (source != NULL) ? Dmod_StrDup(source) : NULL;
        if (rule->class_name == NULL || (start_template != NULL && rule->start_template == NULL) ||
            (remove_template != NULL && rule->remove_template == NULL) || (source != NULL && rule->source == NULL) ||
            !dmlist_push_back(rules, rule))
        {
            Dmod_Free(rule->class_name);
            Dmod_Free(rule->start_template);
        Dmod_Free(rule->remove_template);
            Dmod_Free(rule->source);
            Dmod_Free(rule);
        }
    }

    dmini_destroy(ctx);
}

/**
 * @brief Recursively walk one directory, parsing every ".ini"/".rules" file into @p rules
 *
 * Worker behind libsystemd_parse_rules_dir(): opens @p rules_dir and, for
 * each entry, either walks a subdirectory (other than "." / "..")
 * recursively, or calls libsystemd_parse_rules_file() on an entry ending in
 * ".ini" or ".rules" (libsystemd_has_rules_extension()).
 *
 * @param rules_dir Directory to scan (recursively).
 * @param source    Mount point the rules come from, or NULL (see libsystemd_parse_rules_file()).
 * @param rules     Registry to append parsed rules to (must already be allocated).
 *
 * @retval 0       @p rules_dir was scanned (possibly zero rules were found/parsed).
 * @retval -ENOENT @p rules_dir does not exist / cannot be opened.
 *
 * @note A subdirectory that fails to open is logged via DMOD_LOG_WARN() and
 *       skipped - one bad subdirectory must not abort the whole scan.
 */
static int libsystemd_parse_rules_dir_walk(const char* rules_dir, const char* source, dmlist_context_t* rules)
{
    void* dir = Dmod_OpenDir(rules_dir);
    if (dir == NULL)
    {
        return -ENOENT;
    }

    const Dmod_DirEntry_t* entry = Dmod_ReadDirEx(dir);
    while (entry != NULL)
    {
        if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0)
        {
            entry = Dmod_ReadDirEx(dir);
            continue;
        }

        if (entry->type == Dmod_DirEntryType_Dir)
        {
            char* sub_dir_path = libsystemd_join_path(rules_dir, entry->name);
            if (sub_dir_path != NULL)
            {
                int result = libsystemd_parse_rules_dir_walk(sub_dir_path, source, rules);
                if (result != 0)
                {
                    DMOD_LOG_WARN("Failed to scan rules subdirectory '%s' (%d)\n", sub_dir_path, result);
                }
                Dmod_Free(sub_dir_path);
            }

            entry = Dmod_ReadDirEx(dir);
            continue;
        }

        if (libsystemd_has_rules_extension(entry->name))
        {
            char* file_path = libsystemd_join_path(rules_dir, entry->name);
            if (file_path != NULL)
            {
                DMOD_LOG_INFO("Detected rules file '%s'\n", file_path);
                libsystemd_parse_rules_file(file_path, source, rules);
                Dmod_Free(file_path);
            }
        }

        entry = Dmod_ReadDirEx(dir);
    }

    Dmod_CloseDir(dir);

    return 0;
}

/**
 * @brief Parse every ".ini"/".rules" file in a directory tree into a newly allocated rules registry
 *
 * The rules analog of libsystemd_core_parse_dir(): recursively walks @p rules_dir
 * (libsystemd_parse_rules_dir_walk()) and calls libsystemd_parse_rules_file()
 * on every entry ending in ".ini" or ".rules" (libsystemd_has_rules_extension())
 * found anywhere in the tree. Any other entry is ignored, same as for a units
 * directory.
 *
 * @param rules_dir Directory to scan, recursively (e.g. "/etc/dmsystem/rules").
 * @param source    Mount point the rules come from, or NULL (see libsystemd_parse_rules_file()).
 * @param out_rules Receives the newly allocated (possibly empty) registry on success (must not be NULL).
 *
 * @retval 0       `*out_rules` now holds every rule successfully parsed from @p rules_dir.
 * @retval -ENOENT @p rules_dir does not exist / cannot be opened.
 * @retval -ENOMEM Allocation of the registry or its underlying dmlist failed.
 */
static int libsystemd_parse_rules_dir(const char* rules_dir, const char* source, dmlist_context_t** out_rules)
{
    dmlist_context_t* rules = dmlist_create();
    if (rules == NULL)
    {
        return -ENOMEM;
    }

    int result = libsystemd_parse_rules_dir_walk(rules_dir, source, rules);
    if (result != 0)
    {
        libsystemd_destroy_rules(rules);
        return result;
    }

    *out_rules = rules;

    return 0;
}

/**
 * @brief Free every resolved target string in a list returned by
 *        libsystemd_resolve_device_targets() and then the list itself
 *
 * @param targets List to destroy, or NULL (no-op).
 *
 * @return Nothing.
 */
static void libsystemd_destroy_targets(dmlist_context_t* targets)
{
    if (targets == NULL)
    {
        return;
    }

    char* target = dmlist_pop_front(targets);
    while (target != NULL)
    {
        Dmod_Free(target);
        target = dmlist_pop_front(targets);
    }

    dmlist_destroy(targets);
}

/**
 * @brief Closure for libsystemd_collect_matching_rule_targets_visitor()
 */
typedef struct
{
    bool removal;              //!< true: collect the "remove" templates (a device went away), false: the "start" ones.
    const char* device_class;  //!< Class being matched against every rule (borrowed).
    const char* device_name;   //!< Device name to substitute for "%name" (borrowed).
    dmlist_context_t* targets; //!< Collects one newly allocated target `char*` per matching rule (borrowed).
    int error;                 //!< Set to a negative errno if a substitution allocation fails; 0 otherwise.
} libsystemd_rule_match_ctx_t;

/**
 * @brief dmlist_foreach() visitor collecting every rule matching a device class into a target list
 *
 * Unlike a dmlist_find()-based lookup, this walks every rule in @ref g_rules
 * rather than stopping at the first match - more than one rules file may
 * legitimately define a `[class=...]` section for the same device class
 * (e.g. two independent modules each shipping their own rule for the same
 * "netif" class), and every one of them should get to start/stop its own
 * unit for the same device event.
 *
 * @param data      Rule being checked, actually a `libsystemd_rule_t*`.
 * @param user_data Actually a `libsystemd_rule_match_ctx_t*`.
 *
 * @retval true Always - one rule failing to substitute must not stop the
 *               rest from being collected; the failure is reported via
 *               `ctx->error` instead.
 */
static bool libsystemd_collect_matching_rule_targets_visitor(void* data, void* user_data)
{
    libsystemd_rule_t* rule = (libsystemd_rule_t*)data;
    libsystemd_rule_match_ctx_t* ctx = (libsystemd_rule_match_ctx_t*)user_data;

    const char* unit_template = ctx->removal ? rule->remove_template : rule->start_template;
    if (strcmp(rule->class_name, ctx->device_class) != 0 || unit_template == NULL)
    {
        return true;
    }

    char* target = libsystemd_substitute_device_name(unit_template, ctx->device_name);
    if (target == NULL)
    {
        ctx->error = -ENOMEM;
        return true;
    }

    if (!dmlist_push_back(ctx->targets, target))
    {
        Dmod_Free(target);
        ctx->error = -ENOMEM;
    }

    return true;
}

/**
 * @brief Resolve a device (class, name) pair to every matching unit name via the loaded rules
 *
 * Looks @p device_class up against every rule in @ref g_rules (not just the
 * first match - see libsystemd_collect_matching_rule_targets_visitor()) and,
 * for each one that matches, expands its "start" template's "%name"
 * placeholders with @p device_name (libsystemd_substitute_device_name()).
 * Shared by libsystemd_core_notify_device_added() and
 * libsystemd_core_notify_device_removed() - both resolve the exact same set of
 * target unit names from the same rules, they just do different things with
 * them (start vs. stop).
 *
 * @param device_class Device class to look up (must not be NULL).
 * @param device_name  Device name to substitute for "%name" (must not be NULL).
 * @param out_targets  Receives a newly allocated dmlist of newly allocated
 *                       `char*` target unit names (one per matching rule, in
 *                       rule-load order), owned by the caller - free with
 *                       libsystemd_destroy_targets() (must not be NULL).
 *
 * @retval 0       `*out_targets` holds at least one resolved unit name.
 * @retval -ENOENT No rules have been loaded yet, or none of them match @p device_class.
 * @retval -ENOMEM Allocation failed.
 */
static int libsystemd_resolve_device_targets(const char* device_class, const char* device_name, bool removal, dmlist_context_t** out_targets)
{
    if (g_rules == NULL)
    {
        return -ENOENT;
    }

    dmlist_context_t* targets = dmlist_create();
    if (targets == NULL)
    {
        return -ENOMEM;
    }

    libsystemd_rule_match_ctx_t ctx = {
        .removal = removal,
        .device_class = device_class,
        .device_name = device_name,
        .targets = targets,
        .error = 0,
    };
    libsystemd_lock();
    if (g_rules != NULL)
    {
        dmlist_foreach(g_rules, libsystemd_collect_matching_rule_targets_visitor, &ctx);
    }
    libsystemd_unlock();

    if (ctx.error != 0)
    {
        libsystemd_destroy_targets(targets);
        return ctx.error;
    }

    if (dmlist_size(targets) == 0)
    {
        dmlist_destroy(targets);
        return -ENOENT;
    }

    *out_targets = targets;

    return 0;
}

/**
 * @brief dmlist_foreach() visitor that retries starting one pending device against the current rules/units state
 *
 * Used by libsystemd_replay_pending_devices() to walk @ref g_devices. A
 * device with no currently-matching rule (libsystemd_resolve_device_targets()
 * returns `-ENOENT`) is silently left pending - that is the expected,
 * frequent case (not every remembered device has a rule loaded yet) and is
 * not logged. A device that *does* resolve but fails to start (e.g. its
 * template still doesn't exist in the current units directory either) is
 * logged, mirroring libsystemd_start_service_visitor()'s handling of a unit
 * that fails to spawn during libsystemd_core_scan(). `-EALREADY` (the device was
 * already started by an earlier replay pass or a direct
 * libsystemd_core_notify_device_added() call) is not logged - it is the normal
 * steady state, not a failure.
 *
 * @param data      Device being retried, actually a `libsystemd_device_t*`.
 * @param user_data Unused (pass NULL).
 *
 * @retval true Always - one device failing to resolve/start must not stop the rest.
 */
static bool libsystemd_replay_device_visitor(void* data, void* user_data)
{
    (void)user_data;

    libsystemd_device_t* device = (libsystemd_device_t*)data;

    DMOD_LOG_INFO("Replaying remembered device (class=%s, name=%s)\n", device->device_class, device->device_name);

    dmlist_context_t* targets = NULL;
    int result = libsystemd_resolve_device_targets(device->device_class, device->device_name, false, &targets);
    if (result != 0)
    {
        return true;
    }

    /* More than one rule may match the same class (see
     * libsystemd_resolve_device_targets()) - replay every one of them. */
    char* target = dmlist_pop_front(targets);
    while (target != NULL)
    {
        result = libsystemd_core_start_service(target, device->user_value);
        if (result != 0 && result != -EALREADY)
        {
            DMOD_LOG_WARN("Failed to start '%s' for device (class=%s, name=%s) (%d)\n", target, device->device_class, device->device_name, result);
        }
        Dmod_Free(target);
        target = dmlist_pop_front(targets);
    }
    dmlist_destroy(targets);

    return true;
}

/**
 * @brief Retry starting every currently-remembered device against the current rules/units state
 *
 * Called at the end of both libsystemd_core_scan() and libsystemd_core_load_rules(),
 * since either one can be what makes a previously-unresolvable device
 * (reported via libsystemd_core_notify_device_added() before rules were loaded,
 * or before its template's units directory was scanned) resolvable. A device
 * that resolves and starts successfully stays in @ref g_devices - it is only
 * removed by a matching libsystemd_core_notify_device_removed() - so a later
 * libsystemd_core_scan()/libsystemd_core_load_rules() call simply finds it already
 * running (`-EALREADY`, not logged) and moves on.
 *
 * @return Nothing.
 */
static void libsystemd_replay_pending_devices(void)
{
    // A copy, taken under the lock: starting a unit is never done holding it (see g_registry_lock)
    dmlist_context_t* devices = dmlist_create();
    if (devices == NULL)
    {
        return;
    }

    libsystemd_lock();
    size_t count = (g_devices != NULL) ? dmlist_size(g_devices) : 0;
    for (size_t i = 0; i < count; i++)
    {
        const libsystemd_device_t* device = dmlist_get(g_devices, i);
        libsystemd_device_t* copy = Dmod_Malloc(sizeof(libsystemd_device_t));
        if (copy == NULL)
        {
            continue;
        }
        copy->device_class = Dmod_StrDup(device->device_class);
        copy->device_name = Dmod_StrDup(device->device_name);
        copy->user_value = (device->user_value != NULL) ? Dmod_StrDup(device->user_value) : NULL;
        if (copy->device_class == NULL || copy->device_name == NULL ||
            (device->user_value != NULL && copy->user_value == NULL) || !dmlist_push_back(devices, copy))
        {
            Dmod_Free(copy->device_class);
            Dmod_Free(copy->device_name);
            Dmod_Free(copy->user_value);
            Dmod_Free(copy);
        }
    }
    libsystemd_unlock();

    dmlist_foreach(devices, libsystemd_replay_device_visitor, NULL);
    libsystemd_destroy_devices(devices);
}

/**
 * @brief Allocate and initialize the global service registry (@ref g_services)
 *
 * Idempotent: if @ref g_services is already allocated, returns 0 immediately
 * without touching it. Called automatically by dmod_init() when the module is
 * loaded, and defensively by libsystemd_core_scan() in case it ever runs before
 * dmod_init() (e.g. from a test harness that calls API functions directly).
 *
 * @return 0 on success (including the "already initialized" case), or a
 *         negative error code on failure.
 *
 * @retval 0       @ref g_services is now a valid, usable (possibly still empty) registry.
 * @retval -ENOMEM Allocation of the registry or its underlying dmlist failed;
 *                  @ref g_services is left NULL.
 *
 * @par Example
 * @code
 * int result = libsystemd_serviceapi_init();
 * if (result != 0) {
 *     // g_services is still NULL, nothing else in this file will work
 * }
 * @endcode
 */
static int libsystemd_serviceapi_init(void)
{
    if (g_registry_lock == NULL && (g_registry_lock = dmosi_mutex_create(true)) == NULL)
    {
        return -ENOMEM;
    }

    if (g_services != NULL)
    {
        return 0;
    }

    libsystemd_services_t services = Dmod_Malloc(sizeof(struct libsystemd_services));
    if (services == NULL)
    {
        return -ENOMEM;
    }

    services->services = dmlist_create();
    services->templates = dmlist_create();
    if (services->services == NULL || services->templates == NULL)
    {
        libsystemd_destroy_services(services);
        return -ENOMEM;
    }

    int result = libsystemd_stoprequest_init();
    if (result != 0)
    {
        libsystemd_destroy_services(services);
        return result;
    }

    g_services = services;

    return 0;
}

/**
 * @brief Stop every running service and release the global service registry (@ref g_services)
 *
 * Stops every currently-running service (via libsystemd_stop_all_services()) so
 * that tearing down the registry never leaves orphaned processes behind,
 * destroys every service and the registry itself (via
 * libsystemd_destroy_services()), and resets @ref g_services back to NULL. Called
 * automatically by dmod_deinit() when the module is unloaded.
 *
 * @return Nothing.
 *
 * @note Safe to call when @ref g_services is already NULL (both helper calls
 *       tolerate a NULL registry).
 *
 * @par Example
 * @code
 * libsystemd_serviceapi_deinit();
 * // g_services is now NULL again; libsystemd_core_start_service() etc. will report -ENOENT
 * @endcode
 */
static void libsystemd_serviceapi_deinit(void)
{
    libsystemd_destroy_config_dirs();

    libsystemd_stop_all_services(g_services);
    libsystemd_destroy_services(g_services);
    g_services = NULL;

    Dmod_Free(g_units_dir);
    g_units_dir = NULL;

    libsystemd_destroy_rules(g_rules);
    g_rules = NULL;

    libsystemd_destroy_devices(g_devices);
    g_devices = NULL;

    // Last: stopping services above may still send stop requests.
    libsystemd_stoprequest_deinit();

    if (g_registry_lock != NULL)
    {
        dmosi_mutex_destroy(g_registry_lock);
        g_registry_lock = NULL;
    }
}

/**
 * @brief Module lifecycle hook: prepares the global service registry when this module is loaded
 *
 * Recognized by name by the DMOD loader (see `Dmod_Init_t` in dmod_types.h) -
 * every module may optionally define a function with this exact name and
 * signature, and the loader calls it once right after loading the module and
 * before running its `main()`. This module uses it to allocate @ref g_services
 * via libsystemd_serviceapi_init(), so the registry is always ready before any
 * of libsystemd_core_scan()/libsystemd_core_start_service()/libsystemd_core_stop_service()/
 * libsystemd_core_status()/libsystemd_core_list() can possibly be called.
 *
 * @param Config Module configuration blob passed by the loader; unused by this module.
 *
 * @retval 0       Initialization succeeded.
 * @retval -ENOMEM Initialization failed (see libsystemd_serviceapi_init()); the
 *                  loader is expected to treat this as a failed module load.
 *
 * @note Not meant to be called directly by application code - it is invoked
 *       automatically by the DMOD loader.
 */

/**
 * @brief The dif of libsystemd.h: what the front (module libsystemd) passes on to the units
 */
dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_start_service, ( const char* unit_name, const char* user_value ))
{
    return libsystemd_core_start_service(unit_name, user_value);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_stop_service, ( const char* unit_name ))
{
    return libsystemd_core_stop_service(unit_name);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_notify_main_pid, ( const char* unit_name, Dmod_Pid_t pid ))
{
    return libsystemd_core_notify_main_pid(unit_name, pid);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_set_stop_semaphore, ( dmosi_semaphore_t wakeup ))
{
    return libsystemd_core_set_stop_semaphore(wakeup);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, bool, _impl_stop_requested, ( void ))
{
    return libsystemd_core_stop_requested();
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_status, ( const char* unit_name, libsystemd_service_status_t* out_status ))
{
    return libsystemd_core_status(unit_name, out_status);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_set_status_message, ( const char* unit_name, const char* message ))
{
    return libsystemd_core_set_status_message(unit_name, message);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_list, (libsystemd_visitor_t visitor, void* user_ptr))
{
    return libsystemd_core_list(visitor, user_ptr);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_scan, (const char* path))
{
    return libsystemd_core_scan(path);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_parse_file, ( const char* file_path, libsystemd_service_t* service ))
{
    return libsystemd_core_parse_file(file_path, service);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_parse_dir, ( const char* dir_path, libsystemd_services_t* services ))
{
    return libsystemd_core_parse_dir(dir_path, services);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_load_rules, (const char* rules_dir))
{
    return libsystemd_core_load_rules(rules_dir);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_notify_device_added, (const char* device_class, const char* device_name, const char* user_value))
{
    return libsystemd_core_notify_device_added(device_class, device_name, user_value);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, int, _impl_notify_device_removed, (const char* device_class, const char* device_name))
{
    return libsystemd_core_notify_device_removed(device_class, device_name);
}

dmod_libsystemd_dif_api_declaration(1.0, libsystemd_core, void, _impl_mount_changed, (const char* mount_point, bool mounted))
{
    libsystemd_core_mount_changed(mount_point, mounted);
}

static bool g_attached = false;

dmod_libsystemd_core_api_declaration(1.0, bool, _is_ready, (void))
{
    return g_attached;
}

int dmod_init(const Dmod_Config_t* Config)
{
    (void)Config;

    int result = libsystemd_serviceapi_init();
    if (result != 0)
    {
        return result;
    }

    // The front (module libsystemd) finds this module when a call comes, or when a service manager asks it to hand over the
    // reports it kept (libsystemd_deliver_reports()): a module is found once it is enabled, which is after this function.
    g_attached = true;
    return result;
}

/**
 * @brief Module lifecycle hook: stops every running service and releases the global service registry when this module is unloaded
 *
 * Recognized by name by the DMOD loader (see `Dmod_Deinit_t` in
 * dmod_types.h) - called once when the module is being unloaded. Delegates to
 * libsystemd_serviceapi_deinit(), so no process spawned by this module instance
 * is left running untracked after unload.
 *
 * @return 0 always (this hook has no failure mode of its own).
 *
 * @note Not meant to be called directly by application code - it is invoked
 *       automatically by the DMOD loader.
 */
int dmod_deinit(void)
{
    g_attached = false;
    libsystemd_serviceapi_deinit();

    return 0;
}

/**
 * @brief Start a previously scanned service by unit name, instantiating it from a template on demand if needed
 *
 * Looks @p unit_name up in the global registry (@ref g_services, populated by
 * libsystemd_core_scan()) and, if found, spawns it via libsystemd_start_service_internal().
 *
 * If @p unit_name is not already known, but is "<prefix>@<instance>"-shaped
 * and a matching "<prefix>@.ini" template exists in the last-scanned units
 * directory, it is instantiated on the fly
 * (libsystemd_instantiate_service_on_demand()) - this is the
 * `systemctl start foo@bar` analog: an instance does not need its own `*.ini`
 * file to be started, only its template does. The newly instantiated service
 * is added to the registry, so a later libsystemd_core_status()/
 * libsystemd_core_stop_service()/libsystemd_core_list() sees it exactly like any unit
 * that was already on disk at the last libsystemd_core_scan().
 *
 * @param unit_name  Unit name to start (e.g. "webserver", or "getty@tty1" for
 *                     a template instance), as derived by libsystemd_core_parse_dir()
 *                     from the ini file name, or synthesized as "<prefix>@<instance>".
 * @param user_value Optional caller-supplied value, substituted for `%v` in
 *                     the template's keys if @p unit_name is instantiated
 *                     on demand (see above) - pass NULL if not needed. Has no
 *                     effect on active/concrete units. An inactive library
 *                     template instance is refreshed with a new device value
 *                     so a re-added device cannot reuse a stale %v path.
 *
 * @retval 0         The service was found (or instantiated) and spawned successfully.
 * @retval -EINVAL   @p unit_name was NULL.
 * @retval -ENOENT   No service with that unit name exists in the registry, and it
 *                     could not be instantiated from a template either (not
 *                     "<prefix>@<instance>"-shaped, no units directory known yet,
 *                     no matching template, or allocation failed).
 * @retval -EALREADY The service already has a live process associated with it.
 * @retval -ENOSYS   Module spawning is not available on this build/platform.
 * @retval <0        Any other negative value forwarded from `Dmod_RunModuleDetached`.
 *
 * @par Example
 * @code
 * libsystemd_core_scan("/etc/services"); // only has getty@.ini, no getty@tty1.ini
 * int result = libsystemd_core_start_service("getty@tty1", NULL); // instantiated on the fly
 * if (result != 0) {
 *     Dmod_Printf("failed to start getty@tty1: %d\n", result);
 * }
 * @endcode
 */
int libsystemd_core_start_service ( const char* unit_name, const char* user_value )
{
    if (unit_name == NULL)
    {
        return -EINVAL;
    }

    // Looked up and, if need be, instantiated in one go - two threads starting
    // the same instance must not register it twice
    libsystemd_lock();
    libsystemd_service_t service = libsystemd_find_service(g_services, unit_name);
    bool existed = service != NULL;
    if (service == NULL)
    {
        service = libsystemd_instantiate_service_on_demand(unit_name, user_value);
    }
    int rc = (service == NULL) ? -ENOENT : (existed ? libsystemd_refresh_library_instance(service, user_value) : 0);
    libsystemd_unlock();
    if (rc != 0) return rc;
    return libsystemd_start_service_internal(service);
}

/**
 * @brief Stop a previously started service by unit name
 *
 * Looks @p unit_name up in the global registry (@ref g_services) and, if
 * found, kills its tracked process via libsystemd_stop_service_internal().
 *
 * @param unit_name Unit name to stop (e.g. "webserver").
 *
 * @retval 0       The service's process was found and killed successfully.
 * @retval -EINVAL @p unit_name was NULL.
 * @retval -ENOENT No service with that unit name exists in the registry.
 * @retval -ESRCH  The service exists but has no running process to stop.
 * @retval <0      Any other negative value forwarded from `dmosi_process_kill`.
 *
 * @par Example
 * @code
 * int result = libsystemd_core_stop_service("webserver");
 * if (result == -ESRCH) {
 *     // webserver was not running
 * }
 * @endcode
 */
int libsystemd_core_stop_service ( const char* unit_name )
{
    if (unit_name == NULL)
    {
        return -EINVAL;
    }

    libsystemd_service_t service = libsystemd_find_service(g_services, unit_name);
    if (service == NULL)
    {
        return -ENOENT;
    }

    return libsystemd_stop_service_internal(service);
}

/**
 * @brief Set the text telling what a unit is doing now
 *
 * @param unit_name Unit name, or NULL for the unit whose tracked PID is the calling process.
 * @param message   Text to copy (cut to ::LIBSYSTEMD_STATUS_MESSAGE_MAX characters), NULL or "" clears it.
 *
 * @retval 0       Set (also when the text was cut).
 * @retval -ENOENT No such unit, or the caller is not a unit (no log: services not run by systemd call this too).
 */
int libsystemd_core_set_status_message(const char* unit_name, const char* message)
{
    libsystemd_lock();

    libsystemd_service_t service = NULL;
    if (unit_name != NULL)
    {
        service = libsystemd_find_service(g_services, unit_name);
    }
    else
    {
        dmosi_process_t current = dmosi_process_current();
        if (current != NULL)
        {
            service = libsystemd_find_service_by_pid(g_services, (Dmod_Pid_t)dmosi_process_get_id(current));
        }
    }

    if (service == NULL)
    {
        libsystemd_unlock();
        return -ENOENT;
    }

    size_t length = 0;
    while (message != NULL && length < LIBSYSTEMD_STATUS_MESSAGE_MAX && message[length] != '\0')
    {
        length++;
    }
    if (length > 0)
    {
        memcpy(service->status_message, message, length);
    }
    service->status_message[length] = '\0';

    libsystemd_unlock();
    return 0;
}

/**
 * @brief Re-point a unit at another process as its main PID
 *
 * The unit-side half of the "launcher" pattern: a unit whose `exec` only sets
 * something else up and then exits (dmtty's `console`, which binds a tty's
 * streams and starts `$DMOD_SHELL` on it) must hand its identity over to the
 * process it spawned, or libsystemd would keep tracking the launcher - a PID
 * that is gone moments later. After this call, libsystemd_core_status() reports the
 * adopted process, libsystemd_core_stop_service() kills *it*, and its exit (not the
 * launcher's) is what drives the unit's "restart" policy.
 *
 * The launcher must spawn the adopted process detached
 * (`Dmod_RunModuleDetached()`, not `Dmod_SpawnModule()`): a spawned child is
 * parented under its spawner, and a process exiting takes its whole parented
 * subtree down with it (dmosi_process_kill() -> kill_process_tree()), so a
 * launcher that exits right after adopting would kill exactly the process it
 * just handed the unit to.
 *
 * Supervision is moved as well: the exit callback registered on the previous
 * process (see libsystemd_attach_exit_callback()) is unregistered and a fresh
 * one is registered on @p pid. The previous process is *not* killed - it is
 * expected to be the caller, on its way out.
 *
 * @param unit_name Unit to re-point, or NULL to mean "the unit whose current
 *                  main PID is the calling process" - the usual case, since a
 *                  launcher was itself started by libsystemd and so is already
 *                  that unit's tracked PID.
 * @param pid       PID of the process adopting the unit; must be positive and
 *                  currently alive.
 *
 * @retval 0        The unit now tracks @p pid.
 * @retval -EINVAL  @p pid was not positive.
 * @retval -ENOENT  No unit matches @p unit_name, or (for a NULL @p unit_name)
 *                   the caller is not any unit's tracked main process.
 * @retval -ESRCH   @p pid does not resolve to a live process.
 *
 * @note Not serialized against the rest of this module (see @ref g_services).
 *
 * @par Example
 * @code
 * // inside a launcher unit, after spawning the real payload detached:
 * int pid = Dmod_RunModuleDetached("dmell", 0, NULL, &streams);
 * if (pid > 0) {
 *     libsystemd_core_notify_main_pid(NULL, (Dmod_Pid_t)pid);
 * }
 * return 0;   // launcher exits; the unit lives on as the payload
 * @endcode
 */
int libsystemd_core_notify_main_pid ( const char* unit_name, Dmod_Pid_t pid )
{
    if (pid <= 0)
    {
        return -EINVAL;
    }

    if (dmosi_process_find_by_id((dmosi_process_id_t)pid) == NULL)
    {
        return -ESRCH;
    }

    libsystemd_service_t service;
    if (unit_name != NULL)
    {
        service = libsystemd_find_service(g_services, unit_name);
    }
    else
    {
        // No name given: the caller is telling us "I am the unit" - which is
        // only answerable while it still *is* the tracked PID, i.e. before it
        // returns from its own main(). dmosi_process_current() is NULL for a
        // thread dmosi never registered (a driver-owned thread, early boot),
        // in which case there is simply no unit to re-point.
        dmosi_process_t current = dmosi_process_current();
        service = (current != NULL)
                ? libsystemd_find_service_by_pid(g_services, (Dmod_Pid_t)dmosi_process_get_id(current))
                : NULL;
    }

    if (service == NULL)
    {
        // Worth a log rather than a silent errno: the NULL-unit_name path fails
        // here whenever the caller is not (yet) any unit's tracked PID, which
        // from the caller's side looks identical to "no such unit".
        DMOD_LOG_WARN("No unit to re-point to PID %d (requested: %s)\n",
                      (int)pid, (unit_name != NULL) ? unit_name : "<caller's own unit>");
        return -ENOENT;
    }

    if (service->pid == pid)
    {
        return 0;
    }

    // Detach from the old process before overwriting the PID the handle is
    // associated with, or libsystemd_detach_exit_callback() would look the
    // handle up on the new process and leave the old registration dangling on
    // a service pointer that is about to be reused.
    libsystemd_detach_exit_callback(service, NULL);

    DMOD_LOG_INFO("Unit '%s' main PID moved to %d\n", service->unit_name, (int)pid);

    service->pid = pid;
    service->last_pid = pid;
    libsystemd_attach_exit_callback(service);

    return 0;
}

/**
 * @brief Query the current status of a previously scanned service by unit name
 *
 * Looks @p unit_name up in the global registry (@ref g_services) and, if
 * found, fills in @p out_status via libsystemd_fill_status().
 *
 * @param unit_name  Unit name to query (e.g. "webserver").
 * @param out_status Receives the service's current process state and PID on success.
 *
 * @retval 0       @p out_status now reflects the service's current status.
 * @retval -EINVAL @p unit_name or @p out_status was NULL.
 * @retval -ENOENT No service with that unit name exists in the registry.
 *
 * @par Example
 * @code
 * libsystemd_service_status_t status;
 * if (libsystemd_core_status("webserver", &status) == 0) {
 *     Dmod_Printf("webserver pid=%u state=%d\n", status.pid, status.state);
 * }
 * @endcode
 */
int libsystemd_core_status ( const char* unit_name, libsystemd_service_status_t* out_status )
{
    if (unit_name == NULL || out_status == NULL)
    {
        return -EINVAL;
    }

    libsystemd_service_t service = libsystemd_find_service(g_services, unit_name);
    if (service == NULL)
    {
        return -ENOENT;
    }

    libsystemd_fill_status(service, out_status);

    return 0;
}

/**
 * @brief Visit every service currently in the global registry
 *
 * Walks the global registry (@ref g_services) in its current order (the
 * dependency-resolved start order after libsystemd_core_scan(), unless the registry
 * is empty/uninitialized) and calls @p visitor once per service with a
 * `libsystemd_service_info_t` describing it, until either the registry is
 * exhausted or @p visitor returns false.
 *
 * @param visitor  Callback invoked once per service; return false from it to stop early.
 * @param user_ptr Opaque pointer forwarded verbatim to every @p visitor call.
 *
 * @retval 0       Iteration completed (whether it ran to the end or was
 *                   stopped early by the visitor, and even if the registry
 *                   was empty/uninitialized - there is simply nothing to visit).
 * @retval -EINVAL @p visitor was NULL.
 *
 * @par Example
 * @code
 * static bool print_service(const libsystemd_service_info_t* info, void* user_ptr)
 * {
 *     Dmod_Printf("%s: state=%d\n", info->unit_name, info->status.state);
 *     return true; // keep going
 * }
 *
 * libsystemd_core_list(print_service, NULL);
 * @endcode
 */
int libsystemd_core_list (libsystemd_visitor_t visitor, void* user_ptr)
{
    if (visitor == NULL)
    {
        return -EINVAL;
    }

    if (g_services == NULL || g_services->services == NULL)
    {
        return 0;
    }

    libsystemd_list_ctx_t ctx = { .visitor = visitor, .user_ptr = user_ptr };
    libsystemd_lock();
    dmlist_foreach(g_services->services, libsystemd_list_visitor, &ctx);
    libsystemd_unlock();

    return 0;
}

/**
 * @brief Scan a directory of ".ini" unit files, replace the global registry, and start every service
 *
 * The full pipeline described for this module:
 * 1. Ensures the registry exists (libsystemd_serviceapi_init(), idempotent).
 * 2. Parses every "*.ini" file in @p path into a fresh registry (libsystemd_core_parse_dir()).
 * 3. Resolves each service's starting_order from its "requires"/"after"
 *    dependencies (libsystemd_resolve_starting_order()).
 * 4. Sorts the fresh registry by starting_order (dmlist_sort() with
 *    libsystemd_compare_by_starting_order()).
 * 5. Stops every service in the *previous* registry and destroys it
 *    (libsystemd_stop_all_services() + libsystemd_destroy_services()), so a rescan
 *    never leaves the old generation's processes running untracked.
 * 6. Installs the fresh, sorted registry as the new @ref g_services, and
 *    remembers @p path as @ref g_units_dir for later on-demand template
 *    instantiation (see libsystemd_core_start_service()) - best-effort, a failure
 *    to remember it does not fail the scan.
 * 7. Starts every service in the new registry, in order
 *    (libsystemd_start_service_visitor() via dmlist_foreach()) - failures for
 *    individual services are logged and do not abort the scan.
 * 8. Retries every still-pending device reported via
 *    libsystemd_core_notify_device_added() (libsystemd_replay_pending_devices()) -
 *    a device reported before this units directory was ever scanned (drivers
 *    are typically loaded before libsystemd_core_scan() runs) may only now be able
 *    to resolve its template instance.
 *
 * @param path Directory to scan for "*.ini" unit files (e.g. "/etc/services").
 *
 * @retval 0       The directory was scanned and the registry replaced; individual
 *                   service start failures are logged, not reflected in the return value.
 * @retval -EINVAL @p path was NULL.
 * @retval -ENOMEM Registry (re-)initialization or parsing failed to allocate memory.
 * @retval -ENOENT @p path does not exist / cannot be opened.
 * @retval <0      Any other negative value forwarded from libsystemd_core_parse_dir().
 *
 * @note Calling this again later is a full reload: unit files that disappeared
 *       since the last scan are dropped, and every service - even ones whose
 *       ini file did not change - is stopped and restarted. The units of the
 *       loaded configuration directories of mount points (libsystemd_add_config_dir())
 *       are loaded again with them.
 *
 * @par Example
 * @code
 * int result = libsystemd_core_scan("/etc/services");
 * if (result != 0) {
 *     Dmod_Printf("service scan failed: %d\n", result);
 * }
 * @endcode
 */
int libsystemd_core_scan (const char* path)
{
    if (path == NULL)
    {
        return -EINVAL;
    }

    DMOD_LOG_INFO("Starting scan of units directory '%s'\n", path);

    int result = libsystemd_serviceapi_init();
    if (result != 0)
    {
        return result;
    }

    libsystemd_services_t parsed = NULL;
    result = libsystemd_core_parse_dir(path, &parsed);
    if (result != 0)
    {
        return result;
    }

    // The new generation replaces the previous one at once - the registry is
    // never missing for another thread - and the previous one is stopped
    // outside the lock (see g_registry_lock), before the new one starts.
    libsystemd_lock();
    libsystemd_services_t previous = g_services;
    g_services = parsed;

    char* units_dir = Dmod_StrDup(path);
    if (units_dir != NULL)
    {
        Dmod_Free(g_units_dir);
        g_units_dir = units_dir;
    }

    // A full reload, but of this directory only: the mount points' units stay.
    libsystemd_merge_config_dirs_units();

    libsystemd_resolve_starting_order(g_services->services);
    dmlist_sort(g_services->services, libsystemd_compare_by_starting_order);
    size_t count = dmlist_size(g_services->services);
    libsystemd_unlock();

    libsystemd_stop_all_services(previous);
    libsystemd_destroy_services(previous);

    // By index, over the services there are now: a unit started here may load a
    // configuration directory, which appends its own units and starts them itself.
    for (size_t i = 0; i < count; i++)
    {
        libsystemd_lock();
        libsystemd_service_t service = (libsystemd_service_t)dmlist_get(g_services->services, i);
        libsystemd_unlock();
        libsystemd_start_service_visitor(service, NULL);
    }

    libsystemd_replay_pending_devices();

    return 0;
}

/**
 * @brief Load device-class rules from a directory, replacing any previously loaded rules
 *
 * Parses every ".ini"/".rules" file found anywhere under @p rules_dir,
 * recursively (libsystemd_parse_rules_dir()), for `[class=<device-class>]`
 * sections with a "start" key, e.g.:
 *
 * @code
 * [class=tty]
 * start=getty@%name
 *
 * [class=net]
 * start=dhcpd@%name
 * @endcode
 *
 * These rules are consulted by libsystemd_core_notify_device_added()/
 * libsystemd_core_notify_device_removed() to turn a `(device_class, device_name)`
 * pair reported at runtime (e.g. by a `dmtty`/`dmdevfs`-style driver) into a
 * unit name to start/stop - "%name" in a "start" template is replaced with
 * the reported device name. This is independent of libsystemd_core_scan(): rules
 * and units are loaded separately.
 *
 * After the new rules are installed, every still-pending device reported via
 * libsystemd_core_notify_device_added() before now is retried against them
 * (libsystemd_replay_pending_devices()) - drivers commonly report devices
 * before libsystemd_core_load_rules() has ever run (they are typically loaded
 * before services are), so this is what makes a device reported early still
 * end up started once its rule is finally loaded.
 *
 * @param rules_dir Directory to scan, recursively, for rule ".ini"/".rules" files (e.g. "/etc/dmsystem/rules").
 *
 * @retval 0       Rules were (re-)loaded; @ref g_rules now reflects @p rules_dir and
 *                   the loaded configuration directories of mount points (any
 *                   previously loaded rules, from a different directory or the
 *                   same one, are discarded first).
 * @retval -EINVAL @p rules_dir was NULL.
 * @retval -ENOENT @p rules_dir does not exist / cannot be opened.
 * @retval -ENOMEM Allocation failed.
 *
 * @par Example
 * @code
 * libsystemd_core_scan("/etc/dmsystem/units");
 * libsystemd_core_load_rules("/etc/dmsystem/rules");
 * @endcode
 */
int libsystemd_core_load_rules (const char* rules_dir)
{
    if (rules_dir == NULL)
    {
        return -EINVAL;
    }

    DMOD_LOG_INFO("Starting scan of rules directory '%s'\n", rules_dir);

    dmlist_context_t* parsed = NULL;
    int result = libsystemd_parse_rules_dir(rules_dir, NULL, &parsed);
    if (result != 0)
    {
        return result;
    }

    libsystemd_lock();
    dmlist_context_t* previous = g_rules;
    g_rules = parsed;

    // The rules of the mount points' configuration directories stay.
    libsystemd_merge_config_dirs_rules();
    libsystemd_unlock();
    libsystemd_destroy_rules(previous);

    libsystemd_replay_pending_devices();

    return 0;
}

/**
 * @brief Notify libsystemd that a device of a given class appeared, starting every rule that matches it
 *
 * Resolves `(device_class, device_name)` to every target unit name via the
 * rules loaded by the last libsystemd_core_load_rules() call
 * (libsystemd_resolve_device_targets() - not just the first rule that
 * matches @p device_class, since more than one rules file may independently
 * define a `[class=...]` section for the same class) and starts each one
 * (libsystemd_core_start_service() - which transparently instantiates it from a
 * template on demand if it is not already registered, e.g. "getty@tty1" from
 * a "getty@.ini" template).
 *
 * The device is remembered (libsystemd_remember_device()) regardless of
 * whether it could be resolved/started right now - drivers are typically
 * loaded (and start reporting devices) before libsystemd_core_scan()/
 * libsystemd_core_load_rules() ever run, so there may be no matching rule, or no
 * units directory to resolve a template against, yet. A later
 * libsystemd_core_scan()/libsystemd_core_load_rules() call retries it
 * (libsystemd_replay_pending_devices()), so this call's return value only
 * reflects whether the device could be started *right now* - a non-zero
 * result here does not mean the device was dropped.
 *
 * @param device_class Device class to match against loaded rules' `[class=...]`
 *                        sections (e.g. "tty") (must not be NULL).
 * @param device_name  Device name substituted for "%name" in each matching
 *                        rule's "start" template (e.g. "tty1") (must not be NULL).
 * @param user_value   Optional caller-supplied value, substituted for `%v` in
 *                        each resolved unit's own template keys if it is
 *                        instantiated on demand (see libsystemd_core_start_service()) -
 *                        pass NULL if not needed. Remembered alongside the
 *                        device so a later replay (see below) still has it.
 *
 * @retval 0       Every resolved unit was found (or instantiated from a
 *                   template) and spawned successfully.
 * @retval -EINVAL @p device_class or @p device_name was NULL.
 * @retval -ENOENT No rules have been loaded yet, no rule currently matches
 *                   @p device_class, or the resolved unit could not be found/
 *                   instantiated yet (see libsystemd_core_start_service()) - in every
 *                   case, the device is still remembered for a later retry.
 * @retval -ENOMEM Allocation failed while resolving a target or instantiating it.
 * @retval <0      Any other negative value forwarded from libsystemd_core_start_service() -
 *                   if more than one rule matched and only some of them failed
 *                   to start, this is the first failure encountered (in
 *                   rule-load order); every matching rule is still attempted
 *                   regardless.
 *
 * @par Example
 * @code
 * libsystemd_core_notify_device_added("tty", "tty1", "/dev/ttyS1"); // no rules loaded yet - remembered, returns -ENOENT
 * libsystemd_core_load_rules("/etc/dmsystem/rules");  // [class=tty] start=getty@%name - replays it, starts "getty@tty1"
 * @endcode
 */
int libsystemd_core_notify_device_added (const char* device_class, const char* device_name, const char* user_value)
{
    if (device_class == NULL || device_name == NULL)
    {
        return -EINVAL;
    }

    DMOD_LOG_INFO("Device added (class=%s, name=%s)\n", device_class, device_name);

    libsystemd_remember_device(device_class, device_name, user_value);

    dmlist_context_t* targets = NULL;
    int result = libsystemd_resolve_device_targets(device_class, device_name, false, &targets);
    if (result != 0)
    {
        return result;
    }

    int first_error = 0;
    char* target = dmlist_pop_front(targets);
    while (target != NULL)
    {
        int target_result = libsystemd_core_start_service(target, user_value);
        if (target_result != 0 && first_error == 0)
        {
            first_error = target_result;
        }
        Dmod_Free(target);
        target = dmlist_pop_front(targets);
    }
    dmlist_destroy(targets);

    return first_error;
}

/**
 * @brief Notify libsystemd that a device of a given class disappeared, stopping every rule that matches it
 *
 * Resolves `(device_class, device_name)` to every target unit name exactly
 * like libsystemd_core_notify_device_added() does - the same rules, the same
 * "%name" substitution, the same resulting unit names - and stops each one
 * (libsystemd_core_stop_service()) instead of starting it.
 *
 * The device is also forgotten (libsystemd_forget_device()), regardless of
 * whether it could be resolved/stopped right now, so it is not resurrected
 * by some later libsystemd_core_scan()/libsystemd_core_load_rules() replay pass (e.g.
 * a device added, then removed again before any matching rule was ever
 * loaded, must not still get started once one finally is).
 *
 * @param device_class Device class to match against loaded rules' `[class=...]`
 *                        sections (e.g. "tty") (must not be NULL).
 * @param device_name  Device name substituted for "%name" in each matching
 *                        rule's "start" template (e.g. "tty1") (must not be NULL).
 *
 * @retval 0       Every resolved unit was found and stopped successfully.
 * @retval -EINVAL @p device_class or @p device_name was NULL.
 * @retval -ENOENT No rules have been loaded, no rule matches @p device_class, or no unit
 *                   with the resolved name is currently registered.
 * @retval -ESRCH  The resolved unit exists but has no running process to stop.
 * @retval -ENOMEM Allocation failed while resolving a target.
 * @retval <0      If more than one rule matched and only some of them failed
 *                   to stop, this is the first failure encountered (in
 *                   rule-load order); every matching rule is still attempted
 *                   regardless.
 *
 * @par Example
 * @code
 * libsystemd_core_notify_device_removed("tty", "tty1"); // stops "getty@tty1"
 * @endcode
 */
int libsystemd_core_notify_device_removed (const char* device_class, const char* device_name)
{
    if (device_class == NULL || device_name == NULL)
    {
        return -EINVAL;
    }

    DMOD_LOG_INFO("Device removed (class=%s, name=%s)\n", device_class, device_name);

    // The value it was reported with, for the "remove" units (they get it as %v): read before the device is forgotten.
    char* user_value = NULL;
    libsystemd_lock();
    {
        libsystemd_device_key_t key = { .device_class = device_class, .device_name = device_name };
        const libsystemd_device_t* device = (g_devices != NULL)
            ? dmlist_find(g_devices, &key, libsystemd_compare_device) : NULL;
        if (device != NULL && device->user_value != NULL)
        {
            user_value = Dmod_StrDup(device->user_value);
        }
    }
    libsystemd_unlock();

    libsystemd_forget_device(device_class, device_name);

    int first_error = 0;
    dmlist_context_t* targets = NULL;
    int result = libsystemd_resolve_device_targets(device_class, device_name, false, &targets);
    if (result != 0)
    {
        first_error = result;
    }
    else
    {
        char* target = dmlist_pop_front(targets);
        while (target != NULL)
        {
            int target_result = libsystemd_core_stop_service(target);
            if (target_result != 0 && first_error == 0)
            {
                first_error = target_result;
            }
            Dmod_Free(target);
            target = dmlist_pop_front(targets);
        }
        dmlist_destroy(targets);
    }

    // What the rules want done when such a device goes away (e.g. a service cleaning up after a file system). The
    // caller is still inside the removal - an unmount, say - so each unit is waited for, up to
    // LIBSYSTEMD_REMOVE_WAIT_MS.
    targets = NULL;
    if (libsystemd_resolve_device_targets(device_class, device_name, true, &targets) == 0)
    {
        char* target = dmlist_pop_front(targets);
        while (target != NULL)
        {
            int target_result = libsystemd_core_start_service(target, user_value);
            libsystemd_service_status_t status;
            if (target_result == 0 && libsystemd_core_status(target, &status) == 0 && status.pid > 0)
            {
                if (!libsystemd_wait_for_exit((dmosi_process_id_t)status.pid, LIBSYSTEMD_REMOVE_WAIT_MS))
                {
                    DMOD_LOG_WARN("Unit '%s' started for the removal of %s/%s did not finish within %u ms\n",
                                  target, device_class, device_name, (unsigned)LIBSYSTEMD_REMOVE_WAIT_MS);
                }
            }
            else if (target_result != 0 && target_result != -EALREADY)
            {
                DMOD_LOG_WARN("Failed to start '%s' for the removal of device (class=%s, name=%s) (%d)\n",
                              target, device_class, device_name, target_result);
            }
            Dmod_Free(target);
            target = dmlist_pop_front(targets);
        }
        dmlist_destroy(targets);
    }
    Dmod_Free(user_value);

    return first_error;
}

/**
 * @brief Device class mounts are reported under (see the _mount_changed dif below)
 */
#define LIBSYSTEMD_MOUNT_CLASS  "mount"

/**
 * @brief Build the device name of a mount point: the path without its leading '/' and with '/' replaced by '_'
 *
 * Unit names cannot contain '/': "/ext" -> "ext", "/mnt/SD" -> "mnt_SD", "/" -> "root".
 *
 * @return Newly heap-allocated name, owned by the caller (free with Dmod_Free()), or NULL if allocation failed.
 */
static char* libsystemd_mount_device_name(const char* mount_point)
{
    while (*mount_point == '/')
    {
        mount_point++;
    }
    if (*mount_point == '\0')
    {
        return Dmod_StrDup("root");
    }

    char* name = Dmod_StrDup(mount_point);
    if (name == NULL)
    {
        return NULL;
    }
    size_t len = strlen(name);
    while (len > 0 && name[len - 1] == '/')
    {
        name[--len] = '\0';
    }
    for (char* c = name; *c != '\0'; c++)
    {
        if (*c == '/')
        {
            *c = '_';
        }
    }
    return name;
}

/**
 * @brief dmfsi's _mount_changed dif (called by dmvfs): a file system was mounted or is about to be unmounted
 *
 * Two things happen:
 *
 *  - the configuration directory of the mount point - `<mount point>/cfg/services` and `<mount point>/cfg/rules`,
 *    the layout of the firmware's own `/cfg` - is loaded when it is mounted, and unloaded when it is about to be
 *    unmounted (libsystemd_add_config_dir(), libsystemd_remove_config_dir());
 *  - the mount is reported as a device of class "mount" - named after the mount point ("/mnt/SD" -> "mnt_SD"),
 *    with the mount point as its value (%v) - and the rules, the firmware's and the ones of the mount point,
 *    decide what that means:
 *
 *        [class=mount]
 *        start=devscan@%name             # when it is mounted
 *        remove=devscan-remove@%name     # when it is about to be unmounted
 *
 * The call comes in the thread that mounts or unmounts. On a mount the configuration comes first, so the device
 * is matched against the rules that came with it. On an unmount the "remove" units are done first (they, and the
 * units a rule started, may still need files of the file system - an unmount does not go on until they are done,
 * see libsystemd_core_notify_device_removed()), and the units of the configuration directory stop last.
 */
void libsystemd_core_mount_changed(const char* mount_point, bool mounted)
{
    if (mount_point == NULL)
    {
        return;
    }

    char* name = libsystemd_mount_device_name(mount_point);
    if (name == NULL)
    {
        return;
    }

    if (mounted)
    {
        // The new file system may hold modules (/mnt/<label>/bin is on the module search path, which is cached):
        // the units of its cfg/services start right now, before the one that mounted it (automount) gets to it.
        Dmod_InvalidateModuleSearchPaths();
        int result = libsystemd_add_config_dir(mount_point);
        if (result != 0 && result != -ENOENT && result != -EALREADY)      // -ENOENT: there is no cfg/ there
        {
            DMOD_LOG_WARN("Cannot load the configuration directory of '%s' (%d)\n", mount_point, result);
        }
        libsystemd_core_notify_device_added(LIBSYSTEMD_MOUNT_CLASS, name, mount_point);
    }
    else
    {
        libsystemd_core_notify_device_removed(LIBSYSTEMD_MOUNT_CLASS, name);
        libsystemd_remove_config_dir(mount_point);
    }
    Dmod_Free(name);
}

/**
 * @brief Parse a single ".ini" unit file into a newly allocated service, optionally merged with a template
 *
 * Shared implementation behind both the public libsystemd_core_parse_file() (which
 * always passes @p template_path/@p prefix/@p instance as NULL - a plain,
 * non-templated parse) and libsystemd_core_parse_dir()'s handling of
 * ::LIBSYSTEMD_UNIT_INSTANCE files.
 *
 * When @p template_path is non-NULL, it is parsed into the same `dmini`
 * context *first* - best-effort, a missing/invalid template file is not an
 * error, it just means the instance file's own keys are all there is - so
 * that @p file_path's own keys are layered on top and override the
 * template's for any key present in both (`dmini_parse_file`/
 * `dmini_set_string` update an existing key's value in place - see
 * `set_pair_in_section()` in dmini). When @p prefix/@p instance are both
 * non-NULL, every key's value is then run through
 * libsystemd_apply_specifiers() to expand `%i`/`%I`/`%p`/`%n`/`%%`.
 *
 * Otherwise behaves exactly like the original single-file parse: copies
 * "exec" (required), "args" (optional, tokenized into argv),
 * "stdin"/"stdout"/"stderr"/"stdlog" (optional, stream redirections), and
 * "requires"/"after" (optional, dependency name lists) into a fresh
 * `libsystemd_service_t`. Does **not** set `unit_name` or `starting_order` -
 * those are the caller's responsibility (see libsystemd_core_parse_dir()). Does
 * not touch the global registry.
 *
 * @param file_path     Path to the ".ini" file to parse (must not be NULL).
 * @param template_path Path to the file's `<prefix>@.ini` template, or NULL
 *                        for a non-templated parse.
 * @param prefix        Template prefix (e.g. "getty"), or NULL.
 * @param instance      Instance name (e.g. "tty1"), or NULL.
 * @param source        Mount point the unit comes from (libsystemd_service::source) - substituted for
 *                        `%m` (in a plain unit `%m` is the only specifier expanded) and kept by the
 *                        service - or NULL.
 * @param service       Receives the newly allocated service on success (must not be NULL).
 *
 * @retval 0       `*service` now points to a fully populated service (unit_name is NULL,
 *                   starting_order is 0, pid is -1).
 * @retval -EINVAL @p file_path or @p service was NULL, or the merged result has no "exec" key.
 * @retval -ENOMEM Allocation failed at some point during parsing; nothing is
 *                   leaked, and `*service` is left untouched.
 * @retval <0      Any other negative value is a `DMINI_ERR_*` code forwarded
 *                   from `dmini_parse_file` on @p file_path itself (e.g.
 *                   `DMINI_ERR_FILE` if the file could not be opened) - a
 *                   failure to parse @p template_path is never propagated.
 */
static int libsystemd_parse_unit_internal(const char* file_path, const char* template_path, const char* prefix, const char* instance, const char* source, libsystemd_service_t* service)
{
    if (file_path == NULL || service == NULL)
    {
        return -EINVAL;
    }

    dmini_context_t ctx = dmini_create();
    if (ctx == NULL)
    {
        return -ENOMEM;
    }

    if (template_path != NULL)
    {
        dmini_parse_file(ctx, template_path);
    }

    int result = dmini_parse_file(ctx, file_path);
    if (result != DMINI_OK)
    {
        dmini_destroy(ctx);
        return result;
    }

    if (prefix != NULL && instance != NULL)
    {
        char* unit_name = libsystemd_build_unit_name(prefix, instance);
        if (unit_name == NULL || !libsystemd_apply_specifiers(ctx, prefix, instance, unit_name, NULL, source))
        {
            Dmod_Free(unit_name);
            dmini_destroy(ctx);
            return -ENOMEM;
        }
        Dmod_Free(unit_name);
    }
    else if (!libsystemd_apply_mount_specifier(ctx, source))
    {
        dmini_destroy(ctx);
        return -ENOMEM;
    }

    result = libsystemd_build_service_from_ctx(ctx, service);
    dmini_destroy(ctx);

    if (result == 0 && source != NULL && ((*service)->source = Dmod_StrDup(source)) == NULL)
    {
        libsystemd_destroy_service(*service);
        *service = NULL;
        return -ENOMEM;
    }

    return result;
}

/**
 * @brief Parse a single ".ini" unit file into a newly allocated service
 *
 * Thin wrapper around libsystemd_parse_unit_internal() with no template - see
 * that function for the full behavior. Kept as the public entry point so
 * templated instance parsing (only reachable from libsystemd_core_parse_dir(),
 * which knows a file's `<prefix>@.ini` template path and instance name)
 * stays an internal implementation detail.
 *
 * @param file_path Path to the ".ini" file to parse.
 * @param service   Receives the newly allocated service on success (must not be NULL).
 *
 * @retval 0       `*service` now points to a fully populated service (unit_name is NULL,
 *                   starting_order is 0, pid is -1).
 * @retval -EINVAL @p file_path or @p service was NULL, or the file has no "exec" key.
 * @retval -ENOMEM Allocation failed at some point during parsing; nothing is
 *                   leaked, and `*service` is left untouched.
 * @retval <0      Any other negative value is a `DMINI_ERR_*` code forwarded
 *                   from `dmini_parse_file` (e.g. `DMINI_ERR_FILE` if the file
 *                   could not be opened).
 *
 * @par Example
 * @code
 * libsystemd_service_t service = NULL;
 * int result = libsystemd_core_parse_file("/etc/services/webserver.ini", &service);
 * if (result == 0) {
 *     // service->exec, service->argc/argv, service->streams, ... are populated
 *     libsystemd_destroy_service(service); // if not handed off to a registry
 * }
 * @endcode
 */
int libsystemd_core_parse_file ( const char* file_path, libsystemd_service_t* service )
{
    return libsystemd_parse_unit_internal(file_path, NULL, NULL, NULL, NULL, service);
}

/**
 * @brief Recursively walk one directory, parsing every ".ini" unit file into @p services
 *
 * Worker behind libsystemd_core_parse_dir(): opens @p dir_path and, for each entry:
 * - a subdirectory (other than "." / "..") is walked recursively, so unit
 *   files may be organized into nested directories under the units directory;
 * - a ".ini" file is parsed exactly as documented on libsystemd_core_parse_dir().
 *
 * @param dir_path Directory to scan (recursively).
 * @param source   Mount point the units come from (libsystemd_service::source), or NULL.
 * @param services Registry to append parsed units to (must already be allocated).
 *
 * @retval 0       @p dir_path was scanned (possibly zero units were found/parsed).
 * @retval -ENOENT @p dir_path does not exist / cannot be opened.
 *
 * @note A subdirectory that fails to open is logged via DMOD_LOG_WARN() and
 *       skipped, exactly like a unit file that fails to parse - one bad
 *       subdirectory must not abort the whole scan.
 */
static int libsystemd_parse_dir_walk(const char* dir_path, const char* source, libsystemd_services_t services)
{
    void* dir = Dmod_OpenDir(dir_path);
    if (dir == NULL)
    {
        return -ENOENT;
    }

    const Dmod_DirEntry_t* entry = Dmod_ReadDirEx(dir);
    while (entry != NULL)
    {
        if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0)
        {
            entry = Dmod_ReadDirEx(dir);
            continue;
        }

        if (entry->type == Dmod_DirEntryType_Dir)
        {
            char* sub_dir_path = libsystemd_join_path(dir_path, entry->name);
            if (sub_dir_path != NULL)
            {
                int result = libsystemd_parse_dir_walk(sub_dir_path, source, services);
                if (result != 0)
                {
                    DMOD_LOG_WARN("Failed to scan units subdirectory '%s' (%d)\n", sub_dir_path, result);
                }
                Dmod_Free(sub_dir_path);
            }

            entry = Dmod_ReadDirEx(dir);
            continue;
        }

        if (libsystemd_has_ini_extension(entry->name))
        {
            DMOD_LOG_INFO("Detected unit file '%s'\n", entry->name);

            char* prefix = NULL;
            char* instance = NULL;
            libsystemd_unit_kind_t kind = libsystemd_classify_unit_file(entry->name, &prefix, &instance);

            if (kind == LIBSYSTEMD_UNIT_TEMPLATE)
            {
                libsystemd_template_t* tmpl = Dmod_Malloc(sizeof(libsystemd_template_t));
                if (tmpl != NULL)
                {
                    tmpl->prefix = prefix;
                    tmpl->dir_path = Dmod_StrDup(dir_path);
                    tmpl->source = (source != NULL) ? Dmod_StrDup(source) : NULL;
                    if (tmpl->dir_path == NULL || (source != NULL && tmpl->source == NULL) ||
                        !dmlist_push_back(services->templates, tmpl))
                    {
                        Dmod_Free(tmpl->dir_path);
                        Dmod_Free(tmpl->source);
                        Dmod_Free(tmpl);
                    }
                    else
                    {
                        prefix = NULL; /* ownership moved into tmpl */
                    }
                }
            }
            else
            {
                char* file_path = libsystemd_join_path(dir_path, entry->name);
                if (file_path != NULL)
                {
                    char* template_path = (kind == LIBSYSTEMD_UNIT_INSTANCE) ? libsystemd_build_template_path(dir_path, prefix) : NULL;

                    libsystemd_service_t service = NULL;
                    int result = libsystemd_parse_unit_internal(file_path, template_path, prefix, instance, source, &service);
                    if (result == 0)
                    {
                        service->unit_name = libsystemd_make_unit_name(entry->name);
                        if (service->unit_name == NULL || !dmlist_push_back(services->services, service))
                        {
                            libsystemd_destroy_service(service);
                        }
                    }
                    else
                    {
                        DMOD_LOG_WARN("Failed to parse service file '%s' (%d)\n", file_path, result);
                    }

                    Dmod_Free(template_path);
                    Dmod_Free(file_path);
                }
            }

            Dmod_Free(prefix);
            Dmod_Free(instance);
        }

        entry = Dmod_ReadDirEx(dir);
    }

    Dmod_CloseDir(dir);

    return 0;
}

/**
 * @brief Parse every ".ini" unit file in a directory tree into a newly allocated registry
 *
 * Recursively walks @p dir_path (libsystemd_parse_dir_walk()) and, for each
 * entry whose name ends in ".ini" (libsystemd_has_ini_extension()) anywhere
 * in the tree, classifies it via libsystemd_classify_unit_file():
 * - ::LIBSYSTEMD_UNIT_TEMPLATE (e.g. "getty@.ini") is skipped entirely - a
 *   bare template is never parsed or started on its own, exactly like
 *   `systemctl start foo@.service` is refused in real systemd.
 * - ::LIBSYSTEMD_UNIT_PLAIN and ::LIBSYSTEMD_UNIT_INSTANCE are parsed via
 *   libsystemd_parse_unit_internal() - for an instance (e.g. "getty@tty1.ini"),
 *   its `<prefix>@.ini` template (if any exists next to it) is merged in as
 *   defaults first and `%i`/`%I`/`%p`/`%n`/`%%` specifiers are expanded, so a
 *   near-empty instance file can inherit everything from the template and
 *   override only what differs (see [configuration.md](../docs/configuration.md#templates)).
 *   A template is only merged with an instance found in the very same
 *   subdirectory - templates do not apply across subdirectory boundaries.
 *
 * On success, sets the resulting service's `unit_name`
 * (libsystemd_make_unit_name() - "getty@tty1.ini" becomes "getty@tty1") and
 * appends it to the new registry's list. Files that fail to parse, and
 * subdirectories that fail to open, are logged via DMOD_LOG_WARN() and
 * skipped rather than aborting the whole scan.
 * Does not resolve `starting_order`, sort, or start anything - see
 * libsystemd_core_scan() for the full pipeline built on top of this function.
 *
 * @param dir_path Directory to scan, recursively (e.g. "/etc/services").
 * @param services Receives the newly allocated registry on success (must not be NULL).
 *
 * @retval 0       `*services` now holds every successfully parsed ".ini" file found
 *                   under @p dir_path (possibly zero services if none were found/parsed).
 * @retval -EINVAL @p dir_path or @p services was NULL.
 * @retval -ENOENT @p dir_path does not exist / cannot be opened.
 * @retval -ENOMEM Allocation of the registry or its underlying dmlist failed.
 *
 * @note This function is atomic with respect to its own allocations: on
 *       failure it always cleans up whatever it allocated itself and leaves
 *       `*services` untouched, so callers never need to clean up after a
 *       failed call.
 *
 * @par Example
 * @code
 * libsystemd_services_t services = NULL;
 * int result = libsystemd_core_parse_dir("/etc/services", &services);
 * if (result == 0) {
 *     // services now owns every parsed unit; hand it to g_services or destroy it
 * }
 * @endcode
 */
int libsystemd_core_parse_dir ( const char* dir_path, libsystemd_services_t* services )
{
    return libsystemd_parse_dir_from(dir_path, NULL, services);
}

/**
 * @brief libsystemd_core_parse_dir() for the units of a mount point's configuration directory
 *
 * Every unit and template parsed gets @p source (see libsystemd_service::source),
 * which `%m` expands to.
 *
 * @param dir_path Directory to scan, recursively.
 * @param source   Mount point the units come from, or NULL.
 * @param services Receives the newly allocated registry on success (must not be NULL).
 *
 * @return As libsystemd_core_parse_dir().
 */
static int libsystemd_parse_dir_from(const char* dir_path, const char* source, libsystemd_services_t* services)
{
    if (dir_path == NULL || services == NULL)
    {
        return -EINVAL;
    }

    libsystemd_services_t new_services = Dmod_Malloc(sizeof(struct libsystemd_services));
    if (new_services == NULL)
    {
        return -ENOMEM;
    }

    new_services->services = dmlist_create();
    new_services->templates = dmlist_create();
    if (new_services->services == NULL || new_services->templates == NULL)
    {
        libsystemd_destroy_services(new_services);
        return -ENOMEM;
    }

    int result = libsystemd_parse_dir_walk(dir_path, source, new_services);
    if (result != 0)
    {
        libsystemd_destroy_services(new_services);
        return result;
    }

    *services = new_services;

    return 0;
}

// ============================================================================
//                Configuration directories of mount points
// ============================================================================

/**
 * @brief Build "<mount point>/cfg/<sub_dir>" (see LIBSYSTEMD_CONFIG_DIR_NAME)
 *
 * @return Newly heap-allocated path, owned by the caller, or NULL if allocation failed.
 */
static char* libsystemd_config_dir_path(const char* mount_point, const char* sub_dir)
{
    char* config_dir = libsystemd_join_path(mount_point, LIBSYSTEMD_CONFIG_DIR_NAME);
    if (config_dir == NULL)
    {
        return NULL;
    }

    char* path = libsystemd_join_path(config_dir, sub_dir);
    Dmod_Free(config_dir);

    return path;
}

/**
 * @brief Whether two paths name the same directory, trailing '/' aside
 */
static bool libsystemd_same_path(const char* path1, const char* path2)
{
    size_t len1 = strlen(path1);
    size_t len2 = strlen(path2);
    while (len1 > 1 && path1[len1 - 1] == '/')
    {
        len1--;
    }
    while (len2 > 1 && path2[len2 - 1] == '/')
    {
        len2--;
    }

    return len1 == len2 && strncmp(path1, path2, len1) == 0;
}

/**
 * @brief dmlist_find() comparator matching a `char*` entry by its text
 */
static int libsystemd_compare_string(const void* data1, const void* data2)
{
    return strcmp((const char*)data1, (const char*)data2);
}

/**
 * @brief dmlist_remove() comparator matching an entry by its address
 */
static int libsystemd_compare_pointer(const void* data1, const void* data2)
{
    return (data1 == data2) ? 0 : 1;
}

/**
 * @brief Whether something comes from the configuration directory of @p mount_point
 *
 * @param source A libsystemd_service::source / libsystemd_template_t::source / libsystemd_rule_t::source.
 */
static bool libsystemd_is_from(const char* source, const char* mount_point)
{
    return source != NULL && strcmp(source, mount_point) == 0;
}

/**
 * @brief Add the units and templates of `<mount_point>/cfg/services` to @ref g_services, without starting them
 *
 * A unit or template whose name is taken already - by the units directory of
 * libsystemd_core_scan() or by a mount point loaded before - is logged and ignored:
 * the first one stays.
 *
 * @retval 0       The directory was read (possibly with no units in it).
 * @retval -ENOENT There is no such directory.
 * @retval -ENOMEM Allocation failed (some units may have been added).
 */
static int libsystemd_merge_config_dir_units(const char* mount_point)
{
    char* units_dir = libsystemd_config_dir_path(mount_point, "services");
    if (units_dir == NULL)
    {
        return -ENOMEM;
    }

    libsystemd_services_t parsed = NULL;
    int result = libsystemd_parse_dir_from(units_dir, mount_point, &parsed);
    Dmod_Free(units_dir);
    if (result != 0)
    {
        return result;
    }

    libsystemd_service_t service = (libsystemd_service_t)dmlist_pop_front(parsed->services);
    while (service != NULL)
    {
        if (libsystemd_find_service(g_services, service->unit_name) != NULL)
        {
            DMOD_LOG_WARN("Unit '%s' of '%s' is defined already - ignored\n", service->unit_name, mount_point);
            libsystemd_destroy_service(service);
        }
        else if (!dmlist_push_back(g_services->services, service))
        {
            libsystemd_destroy_service(service);
            result = -ENOMEM;
        }
        service = (libsystemd_service_t)dmlist_pop_front(parsed->services);
    }

    libsystemd_template_t* tmpl = dmlist_pop_front(parsed->templates);
    while (tmpl != NULL)
    {
        bool taken = dmlist_find(g_services->templates, tmpl->prefix, libsystemd_compare_template_by_prefix) != NULL;
        if (taken)
        {
            DMOD_LOG_WARN("Template '%s@' of '%s' is defined already - ignored\n", tmpl->prefix, mount_point);
        }
        if (taken || !dmlist_push_back(g_services->templates, tmpl))
        {
            result = taken ? result : -ENOMEM;
            Dmod_Free(tmpl->prefix);
            Dmod_Free(tmpl->dir_path);
            Dmod_Free(tmpl->source);
            Dmod_Free(tmpl);
        }
        tmpl = dmlist_pop_front(parsed->templates);
    }

    libsystemd_destroy_services(parsed);

    return result;
}

/**
 * @brief Add the rules of `<mount_point>/cfg/rules` to @ref g_rules
 *
 * @retval 0       The directory was read (possibly with no rules in it).
 * @retval -ENOENT There is no such directory.
 * @retval -ENOMEM Allocation failed (some rules may have been added).
 */
static int libsystemd_merge_config_dir_rules(const char* mount_point)
{
    char* rules_dir = libsystemd_config_dir_path(mount_point, "rules");
    if (rules_dir == NULL)
    {
        return -ENOMEM;
    }

    dmlist_context_t* parsed = NULL;
    int result = libsystemd_parse_rules_dir(rules_dir, mount_point, &parsed);
    Dmod_Free(rules_dir);
    if (result != 0)
    {
        return result;
    }

    if (g_rules == NULL)
    {
        g_rules = parsed;
        return 0;
    }

    libsystemd_rule_t* rule = dmlist_pop_front(parsed);
    while (rule != NULL)
    {
        if (!dmlist_push_back(g_rules, rule))
        {
            Dmod_Free(rule->class_name);
            Dmod_Free(rule->start_template);
        Dmod_Free(rule->remove_template);
            Dmod_Free(rule->source);
            Dmod_Free(rule);
            result = -ENOMEM;
        }
        rule = dmlist_pop_front(parsed);
    }
    dmlist_destroy(parsed);

    return result;
}

/**
 * @brief Add the units of every loaded configuration directory again - after libsystemd_core_scan() replaced @ref g_services
 */
static void libsystemd_merge_config_dirs_units(void)
{
    size_t count = (g_config_dirs != NULL) ? dmlist_size(g_config_dirs) : 0;
    for (size_t i = 0; i < count; i++)
    {
        libsystemd_merge_config_dir_units(dmlist_get(g_config_dirs, i));
    }
}

/**
 * @brief Add the rules of every loaded configuration directory again - after libsystemd_core_load_rules() replaced @ref g_rules
 */
static void libsystemd_merge_config_dirs_rules(void)
{
    size_t count = (g_config_dirs != NULL) ? dmlist_size(g_config_dirs) : 0;
    for (size_t i = 0; i < count; i++)
    {
        libsystemd_merge_config_dir_rules(dmlist_get(g_config_dirs, i));
    }
}

/**
 * @brief Start the units of one configuration directory, in their dependency order
 *
 * Their starting_order is resolved against the whole registry (a unit may come
 * after one of the firmware's), but the registry itself is not reordered - this
 * may run while libsystemd_core_scan() is walking it (see libsystemd_add_config_dir()).
 *
 * @param mount_point Mount point whose units are started.
 */
static void libsystemd_start_config_dir_services(const char* mount_point)
{
    dmlist_context_t* to_start = dmlist_create();
    if (to_start == NULL)
    {
        return;
    }

    libsystemd_lock();
    libsystemd_resolve_starting_order(g_services->services);
    size_t count = dmlist_size(g_services->services);
    for (size_t i = 0; i < count; i++)
    {
        libsystemd_service_t service = (libsystemd_service_t)dmlist_get(g_services->services, i);
        if (libsystemd_is_from(service->source, mount_point) && !dmlist_push_back(to_start, service))
        {
            DMOD_LOG_WARN("Cannot start service '%s' - out of memory\n", service->unit_name);
        }
    }
    libsystemd_unlock();

    dmlist_sort(to_start, libsystemd_compare_by_starting_order);
    dmlist_foreach(to_start, libsystemd_start_service_visitor, NULL);
    dmlist_destroy(to_start);
}

/**
 * @brief Free every entry of @ref g_config_dirs and the list itself
 */
static void libsystemd_destroy_config_dirs(void)
{
    if (g_config_dirs == NULL)
    {
        return;
    }

    char* mount_point = dmlist_pop_front(g_config_dirs);
    while (mount_point != NULL)
    {
        Dmod_Free(mount_point);
        mount_point = dmlist_pop_front(g_config_dirs);
    }
    dmlist_destroy(g_config_dirs);
    g_config_dirs = NULL;
}

/**
 * @brief Load the configuration directory of a mount point
 *
 * A mount point may have a configuration directory with the same layout as the
 * firmware's own: units in `<mount_point>/cfg/services` and device rules in
 * `<mount_point>/cfg/rules`. They are added to what libsystemd_core_scan() and
 * libsystemd_core_load_rules() loaded - nothing is reloaded or restarted - and the
 * new units are started, in their dependency order. A unit or template whose
 * name is taken already is logged and ignored: the first one stays.
 *
 * In every unit of the directory, `%m` expands to @p mount_point (without a
 * trailing '/'), so a unit can name the module and the files on its own file
 * system: `exec=%m/bin/app.dmfc`, `args=%m/views/app/app.dmv`. Units and
 * template instances started from it keep that binding, and
 * libsystemd_remove_config_dir() stops exactly them - even with several cards
 * carrying the same module.
 *
 * Called by the _mount_changed dif when a file system is mounted (libsystemd
 * does not depend on dmvfs). The configuration directory of the root file system
 * is the units directory of libsystemd_core_scan() itself, so it is not loaded twice.
 * Safe to call from a unit libsystemd_core_scan() is starting: the units already
 * there keep their place, the new ones are appended.
 *
 * @param mount_point Mount point of the file system (e.g. "/mnt/SD").
 *
 * @retval 0         Loaded.
 * @retval -EINVAL   @p mount_point is NULL.
 * @retval -EALREADY Loaded already, or it is the units directory of libsystemd_core_scan().
 * @retval -ENOENT   Neither `cfg/services` nor `cfg/rules` is there - nothing is loaded.
 * @retval -ENOMEM   Allocation failed.
 *
 * @note Like the rest of this module, not serialized against other calls into it.
 */
static int libsystemd_add_config_dir(const char* mount_point)
{
    if (mount_point == NULL)
    {
        return -EINVAL;
    }

    int result = libsystemd_serviceapi_init();
    if (result != 0)
    {
        return result;
    }

    char* units_dir = libsystemd_config_dir_path(mount_point, "services");
    if (units_dir == NULL)
    {
        return -ENOMEM;
    }

    libsystemd_lock();
    bool is_scanned = g_units_dir != NULL && libsystemd_same_path(units_dir, g_units_dir);
    Dmod_Free(units_dir);
    if (is_scanned || (g_config_dirs != NULL && dmlist_find(g_config_dirs, mount_point, libsystemd_compare_string) != NULL))
    {
        libsystemd_unlock();
        return -EALREADY;
    }

    if (g_config_dirs == NULL && (g_config_dirs = dmlist_create()) == NULL)
    {
        libsystemd_unlock();
        return -ENOMEM;
    }
    char* entry = Dmod_StrDup(mount_point);
    if (entry == NULL || !dmlist_push_back(g_config_dirs, entry))
    {
        libsystemd_unlock();
        Dmod_Free(entry);
        return -ENOMEM;
    }

    int units_result = libsystemd_merge_config_dir_units(entry);
    int rules_result = libsystemd_merge_config_dir_rules(entry);
    if (units_result == -ENOENT && rules_result == -ENOENT)
    {
        dmlist_remove(g_config_dirs, entry, libsystemd_compare_pointer);
        libsystemd_unlock();
        Dmod_Free(entry);
        return -ENOENT;
    }
    libsystemd_unlock();

    DMOD_LOG_INFO("Loaded the configuration directory of '%s'\n", entry);

    libsystemd_start_config_dir_services(entry);

    // Its rules may match devices reported before.
    libsystemd_replay_pending_devices();

    return (units_result == -ENOMEM || rules_result == -ENOMEM) ? -ENOMEM : 0;
}

/**
 * @brief Unload the configuration directory of a mount point
 *
 * Stops (gracefully, so this may block for up to their stop_timeout_ms) and
 * removes every unit that came from the configuration directory of
 * @p mount_point - template instances too - and removes its templates and
 * rules. What came from anywhere else stays as it is.
 *
 * Called by the _mount_changed dif before @p mount_point is unmounted: the
 * units stop while their files are still there.
 *
 * @param mount_point Mount point given to libsystemd_add_config_dir().
 *
 * @retval 0       Unloaded.
 * @retval -EINVAL @p mount_point is NULL.
 * @retval -ENOENT Its configuration directory is not loaded.
 *
 * @note Like the rest of this module, not serialized against other calls into it.
 */
static int libsystemd_remove_config_dir(const char* mount_point)
{
    if (mount_point == NULL)
    {
        return -EINVAL;
    }

    dmlist_context_t* removed = dmlist_create();
    if (removed == NULL)
    {
        return -ENOMEM;
    }

    libsystemd_lock();
    char* entry = (g_config_dirs != NULL) ? dmlist_find(g_config_dirs, mount_point, libsystemd_compare_string) : NULL;
    if (entry == NULL)
    {
        libsystemd_unlock();
        dmlist_destroy(removed);
        return -ENOENT;
    }
    dmlist_remove(g_config_dirs, entry, libsystemd_compare_pointer);

    DMOD_LOG_INFO("Unloading the configuration directory of '%s'\n", entry);

    if (g_services != NULL)
    {
        // Backwards: the units started last stop first. Taken out of the registry
        // here, stopped below - outside the lock (see g_registry_lock).
        for (size_t i = dmlist_size(g_services->services); i-- > 0; )
        {
            libsystemd_service_t service = (libsystemd_service_t)dmlist_get(g_services->services, i);
            if (libsystemd_is_from(service->source, entry) && dmlist_push_back(removed, service))
            {
                dmlist_remove_at(g_services->services, i);
            }
        }

        for (size_t i = dmlist_size(g_services->templates); i-- > 0; )
        {
            libsystemd_template_t* tmpl = dmlist_get(g_services->templates, i);
            if (!libsystemd_is_from(tmpl->source, entry))
            {
                continue;
            }
            dmlist_remove_at(g_services->templates, i);
            Dmod_Free(tmpl->prefix);
            Dmod_Free(tmpl->dir_path);
            Dmod_Free(tmpl->source);
            Dmod_Free(tmpl);
        }
    }

    for (size_t i = (g_rules != NULL) ? dmlist_size(g_rules) : 0; i-- > 0; )
    {
        libsystemd_rule_t* rule = dmlist_get(g_rules, i);
        if (!libsystemd_is_from(rule->source, entry))
        {
            continue;
        }
        dmlist_remove_at(g_rules, i);
        Dmod_Free(rule->class_name);
        Dmod_Free(rule->start_template);
        Dmod_Free(rule->remove_template);
        Dmod_Free(rule->source);
        Dmod_Free(rule);
    }
    libsystemd_unlock();
    Dmod_Free(entry);

    libsystemd_service_t service = (libsystemd_service_t)dmlist_pop_front(removed);
    while (service != NULL)
    {
        libsystemd_stop_all_services_visitor(service, NULL);
        libsystemd_destroy_service(service);
        service = (libsystemd_service_t)dmlist_pop_front(removed);
    }
    dmlist_destroy(removed);

    return 0;
}
