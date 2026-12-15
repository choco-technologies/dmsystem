#define ENABLE_DIF_REGISTRATIONS    ON
#define DMOD_ENABLE_REGISTRATION ON
#include "dmod_test.h"
#include "libsystemd.h"
#include "libsystemd_core.h"
#include "dmtestlibrary.h"
#include "dmfsi.h"
#include "dmosi.h"
#include <errno.h>
#include <string.h>

#ifndef LIBSYSTEMD_EXAMPLES_DIR
#define LIBSYSTEMD_EXAMPLES_DIR "../examples"
#endif

#ifndef LIBSYSTEMD_TEST_FIXTURES_DIR
#define LIBSYSTEMD_TEST_FIXTURES_DIR "fixtures"
#endif

/**
 * @brief Runs before every DMOD_TEST_STEP - (re)scans the shipped example
 *        units so every step can assume the registry is populated,
 *        regardless of the order test steps happen to run in.
 */
void dmod_test_setup(void)
{
    libsystemd_scan(LIBSYSTEMD_EXAMPLES_DIR);
}

/**
 * @brief Closure used by count_units_visitor() to summarize a libsystemd_list() pass
 */
typedef struct
{
    int count;
    bool found_networking;
    bool found_webserver;
    bool found_monitoring;
} unit_summary_t;

static bool count_units_visitor(const libsystemd_service_info_t* info, void* user_ptr)
{
    unit_summary_t* summary = (unit_summary_t*)user_ptr;

    summary->count++;
    if (strcmp(info->unit_name, "networking") == 0)
    {
        summary->found_networking = true;
    }
    else if (strcmp(info->unit_name, "webserver") == 0)
    {
        summary->found_webserver = true;
    }
    else if (strcmp(info->unit_name, "monitoring") == 0)
    {
        summary->found_monitoring = true;
    }

    return true;
}

static bool stop_after_first_visitor(const libsystemd_service_info_t* info, void* user_ptr)
{
    (void)info;
    int* visits = (int*)user_ptr;
    (*visits)++;
    return false;
}

DMOD_TEST_STEP(core_is_loaded)
{
    DMOD_TEST_EXPECT(libsystemd_core_is_ready());
}

DMOD_TEST_STEP(parse_file_rejects_null_arguments)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_file(NULL, NULL), -EINVAL);

    libsystemd_service_t service = NULL;
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_file(NULL, &service), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_file(LIBSYSTEMD_EXAMPLES_DIR "/networking.ini", NULL), -EINVAL);
}

DMOD_TEST_STEP(parse_file_rejects_missing_file)
{
    libsystemd_service_t service = NULL;
    int result = libsystemd_parse_file(LIBSYSTEMD_EXAMPLES_DIR "/does-not-exist.ini", &service);
    DMOD_TEST_EXPECT(result < 0);
    DMOD_TEST_EXPECT_NULL(service);
}

DMOD_TEST_STEP(parse_file_rejects_unit_without_exec_key)
{
    libsystemd_service_t service = NULL;
    int result = libsystemd_parse_file(LIBSYSTEMD_TEST_FIXTURES_DIR "/invalid-no-exec.ini", &service);
    DMOD_TEST_EXPECT_EQ(result, -EINVAL);
    DMOD_TEST_EXPECT_NULL(service);
}

DMOD_TEST_STEP(parse_dir_rejects_null_arguments)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_dir(NULL, NULL), -EINVAL);

    libsystemd_services_t services = NULL;
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_dir(NULL, &services), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_dir(LIBSYSTEMD_EXAMPLES_DIR, NULL), -EINVAL);
}

DMOD_TEST_STEP(parse_dir_rejects_missing_directory)
{
    libsystemd_services_t services = NULL;
    DMOD_TEST_EXPECT_EQ(libsystemd_parse_dir("/this/path/does/not/exist", &services), -ENOENT);
}

DMOD_TEST_STEP(scan_rejects_null_path)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(NULL), -EINVAL);
}

DMOD_TEST_STEP(scan_rejects_missing_directory)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan("/this/path/does/not/exist"), -ENOENT);
}

DMOD_TEST_STEP(scan_parses_example_units)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_EXAMPLES_DIR), 0);
}

DMOD_TEST_STEP(list_reports_all_example_units)
{
    unit_summary_t summary = { 0 };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(count_units_visitor, &summary), 0);

    /* networking, webserver, monitoring, plus getty@tty1/getty@tty2 (two
     * instances of the getty@.ini template - the bare template itself is
     * never started, so it does not count towards this total). */
    DMOD_TEST_EXPECT_EQ(summary.count, 5);
    DMOD_TEST_EXPECT_TRUE(summary.found_networking);
    DMOD_TEST_EXPECT_TRUE(summary.found_webserver);
    DMOD_TEST_EXPECT_TRUE(summary.found_monitoring);
}

DMOD_TEST_STEP(list_rejects_null_visitor)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_list(NULL, NULL), -EINVAL);
}

DMOD_TEST_STEP(list_stops_early_when_visitor_returns_false)
{
    int visits = 0;
    DMOD_TEST_EXPECT_EQ(libsystemd_list(stop_after_first_visitor, &visits), 0);
    DMOD_TEST_EXPECT_EQ(visits, 1);
}

DMOD_TEST_STEP(status_rejects_unknown_unit)
{
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("does-not-exist", &status), -ENOENT);
}

DMOD_TEST_STEP(status_rejects_null_arguments)
{
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status(NULL, &status), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("networking", NULL), -EINVAL);
}

DMOD_TEST_STEP(status_reports_known_unit)
{
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("networking", &status), 0);
}

DMOD_TEST_STEP(start_service_rejects_unknown_unit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("does-not-exist", NULL), -ENOENT);
}

DMOD_TEST_STEP(start_service_rejects_null_unit_name)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service(NULL, NULL), -EINVAL);
}

DMOD_TEST_STEP(stop_service_rejects_unknown_unit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("does-not-exist"), -ENOENT);
}

DMOD_TEST_STEP(stop_service_rejects_null_unit_name)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service(NULL), -EINVAL);
}

DMOD_TEST_STEP(stop_service_reports_not_running_for_unspawnable_unit)
{
    /* "networking"'s exec (dmnetd) is a placeholder module name from the
     * example unit file and is never actually loadable in this environment,
     * so libsystemd_scan()'s best-effort auto-start always leaves it stopped. */
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("networking"), -ESRCH);
}

/**
 * @brief PID of the process running these tests - the only PID guaranteed to
 *        be alive here, so the one to use whenever a step needs to name a
 *        live process (see the libsystemd_notify_main_pid steps below).
 *
 * @return Own PID, or 0 if dmosi cannot resolve the current process (in which
 *         case the steps that need it are skipped rather than made to fail on
 *         an unrelated platform limitation).
 */
static Dmod_Pid_t own_pid(void)
{
    dmosi_process_t self = dmosi_process_current();
    return (self != NULL) ? (Dmod_Pid_t)dmosi_process_get_id(self) : 0;
}

DMOD_TEST_STEP(notify_main_pid_rejects_non_positive_pid)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid("networking", 0), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid("networking", -1), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid(NULL, 0), -EINVAL);
}

DMOD_TEST_STEP(notify_main_pid_rejects_dead_pid)
{
    /* A PID far beyond anything this short-lived test run can have handed out,
     * so it is guaranteed not to resolve to a live process. */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid("networking", 0x7000000), -ESRCH);
}

DMOD_TEST_STEP(notify_main_pid_rejects_unknown_unit)
{
    Dmod_Pid_t pid = own_pid();
    if (pid <= 0)
    {
        return; /* no resolvable current process on this platform */
    }

    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid("does-not-exist", pid), -ENOENT);
}

DMOD_TEST_STEP(notify_main_pid_rejects_caller_that_is_not_a_unit)
{
    /* NULL unit name means "the unit whose main PID I am". The test runner was
     * not started by libsystemd, so no unit tracks it and there is nothing to
     * re-point - the self-identifying path must report that rather than
     * picking some arbitrary unit (or dereferencing NULL). */
    Dmod_Pid_t pid = own_pid();
    if (pid <= 0)
    {
        return;
    }

    DMOD_TEST_EXPECT_EQ(libsystemd_notify_main_pid(NULL, pid), -ENOENT);
}

/**
 * Fixture directory for these steps: tests/fixtures/templates/, containing
 * a template "app@.ini" (exec=dmapp, args="--name %i --literal %%") and two
 * instances: "app@one.ini" (empty - fully inherited) and "app@two.ini"
 * (overrides "args" but still inherits "exec"/"description").
 */
#define LIBSYSTEMD_TEMPLATE_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/templates"
#define LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/template_only"

DMOD_TEST_STEP(scan_expands_template_instances)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;

    /* Both instances were found, named "<prefix>@<instance>", and parsed
     * successfully (a failure to inherit "exec" from the template would
     * have made libsystemd_parse_file() reject them with -EINVAL, and they
     * would not be in the registry at all). */
    DMOD_TEST_EXPECT_EQ(libsystemd_status("app@one", &status), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("app@two", &status), 0);

    /* Neither the bare template nor the un-instantiated prefix is ever
     * registered as a startable unit. */
    DMOD_TEST_EXPECT_EQ(libsystemd_status("app@", &status), -ENOENT);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("app", &status), -ENOENT);
}

DMOD_TEST_STEP(scan_lists_exactly_the_two_template_instances)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_FIXTURES_DIR), 0);

    unit_summary_t summary = { 0 };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(count_units_visitor, &summary), 0);
    DMOD_TEST_EXPECT_EQ(summary.count, 2);
}

DMOD_TEST_STEP(scan_does_not_start_a_bare_template_without_instances)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    /* Not asserting the registry is completely empty here: libsystemd_scan()
     * also replays any device reported (and still pending) from an earlier
     * test step in this same process (libsystemd_replay_pending_devices()) -
     * see notify_device_added_is_replayed_once_units_directory_is_scanned().
     * The actual invariant under test is that a bare template contributes
     * nothing *on its own* via the directory scan. */
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@", &status), -ENOENT);
}

/**
 * Fixture directory: tests/fixtures/template_only/, containing only
 * "bare@.ini" (exec=dmbare) - no instance file on disk anywhere. These steps
 * exercise libsystemd_start_service()'s on-demand instantiation
 * (libsystemd_instantiate_service_on_demand()): starting "bare@one" (never
 * scanned, no file for it) should still create and register it purely from
 * the template, the same way `systemctl start foo@bar` would in real systemd.
 */
DMOD_TEST_STEP(start_service_instantiates_template_on_demand)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@one", &status), -ENOENT);

    /* "dmbare" is not a loadable module in this test environment, so the
     * spawn itself fails - what this step checks is that the instance was
     * still resolved from the template and registered, exactly like a unit
     * whose exec module can't be found at libsystemd_scan() time still ends
     * up in the registry (see stop_service_reports_not_running_for_unspawnable_unit). */
    libsystemd_start_service("bare@one", NULL);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@one", &status), 0);

    unit_summary_t summary = { 0 };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(count_units_visitor, &summary), 0);

    /* A second start_service() call finds the now-registered instance
     * directly - it must not be instantiated (or registered) twice. Compared
     * as a delta (not an absolute count): libsystemd_scan()'s device-replay
     * pass can have injected other "bare@<instance>" entries left pending by
     * earlier test steps in this same process (see
     * notify_device_added_is_replayed_once_units_directory_is_scanned()). */
    libsystemd_start_service("bare@one", NULL);
    unit_summary_t summary_again = { 0 };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(count_units_visitor, &summary_again), 0);
    DMOD_TEST_EXPECT_EQ(summary_again.count, summary.count);
}

DMOD_TEST_STEP(start_service_rejects_instance_with_no_matching_template)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    /* "other@.ini" does not exist anywhere in the scanned directory. */
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("other@one", NULL), -ENOENT);
}

/**
 * Fixture directory: tests/fixtures/template_only_nested/, containing only
 * "console/bare@.ini" - the exact shape produced by units organized into
 * subdirectories (libsystemd_parse_dir_walk() scans recursively). Regression
 * test for on-demand instantiation assuming a bare template always sits
 * directly under the scanned units directory: it must resolve "<prefix>@.ini"
 * in whatever (possibly nested) directory it was actually found in.
 */
#define LIBSYSTEMD_TEMPLATE_ONLY_NESTED_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/template_only_nested"

DMOD_TEST_STEP(start_service_instantiates_template_found_in_nested_directory)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_NESTED_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@one", &status), -ENOENT);

    libsystemd_start_service("bare@one", NULL);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@one", &status), 0);
}

/**
 * Regression fixture for libsystemd_build_streams(): "all-streams.ini" sets
 * all four of stdin/stdout/stderr/stdlog at once. Its entries array must be
 * sized for 4 candidates, not 3 - a unit setting all four used to overflow
 * the allocated array by one `Dmod_StreamRedirection_t` entry.
 */
#define LIBSYSTEMD_STREAMS_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/streams"

DMOD_TEST_STEP(scan_parses_unit_with_all_four_stream_keys)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_STREAMS_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("all-streams", &status), 0);
}

/**
 * Fixture directory: tests/fixtures/rules/, containing "devices.ini" with
 * "[class=tty] start=bare@%name" and "[class=net] start=other@%name". "bare"
 * matches the "bare@.ini" template in LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR,
 * so scanning that as the units directory before loading these rules lets
 * "tty" devices actually resolve to an instantiable unit.
 */
#define LIBSYSTEMD_RULES_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules"

DMOD_TEST_STEP(load_rules_rejects_null_path)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(NULL), -EINVAL);
}

DMOD_TEST_STEP(load_rules_rejects_missing_directory)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules("/this/path/does/not/exist"), -ENOENT);
}

DMOD_TEST_STEP(load_rules_parses_class_sections)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);
}

DMOD_TEST_STEP(notify_device_added_rejects_null_arguments)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added(NULL, "tty1", NULL), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("tty", NULL, NULL), -EINVAL);
}

DMOD_TEST_STEP(notify_device_removed_rejects_null_arguments)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed(NULL, "tty1"), -EINVAL);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("tty", NULL), -EINVAL);
}

DMOD_TEST_STEP(notify_device_added_starts_unit_matching_class_rule)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@tty1", &status), -ENOENT);

    /* "dmbare" isn't loadable in this test environment - what matters here
     * is that "tty"+"tty1" resolved through the rule to "bare@tty1" and
     * libsystemd_start_service() instantiated+registered it from the
     * template, exactly like a direct libsystemd_start_service("bare@tty1")
     * call would (see start_service_instantiates_template_on_demand). */
    libsystemd_notify_device_added("tty", "tty1", NULL);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@tty1", &status), 0);
}

DMOD_TEST_STEP(notify_device_added_rejects_unmatched_class)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);

    /* The rules fixture only defines "tty" and "net" classes. */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("usb", "sda", NULL), -ENOENT);
}

DMOD_TEST_STEP(notify_device_removed_stops_unit_matching_class_rule)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);

    libsystemd_notify_device_added("tty", "tty1", NULL); /* registers "bare@tty1" */

    /* Never actually running ("dmbare" isn't loadable), so this mirrors
     * stop_service_reports_not_running_for_unspawnable_unit: the point is
     * that notify_device_removed() resolved the exact same target as
     * notify_device_added() did and reached libsystemd_stop_service(). */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("tty", "tty1"), -ESRCH);
}

DMOD_TEST_STEP(notify_device_removed_rejects_unmatched_class)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("usb", "sda"), -ENOENT);
}

/**
 * Fixture directory: tests/fixtures/rules_multi_class/, with two independent
 * rule files under rules/ that both declare [class=multi] (one targeting
 * "bare@%name", the other "second@%name") and two templates under units/
 * (bare@.ini, second@.ini) so both targets can actually be instantiated.
 * Regression test for libsystemd_resolve_device_targets(): more than one
 * rules file may legitimately define the same device class (e.g. dmnet's
 * own networkd.rules and another module's own rule, both matching "netif"),
 * and a single device event must start every one of them, not just
 * whichever rule happened to be scanned first.
 */
#define LIBSYSTEMD_RULES_MULTI_CLASS_UNITS_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules_multi_class/units"
#define LIBSYSTEMD_RULES_MULTI_CLASS_RULES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules_multi_class/rules"

DMOD_TEST_STEP(notify_device_added_starts_every_rule_matching_the_same_class)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_RULES_MULTI_CLASS_UNITS_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_MULTI_CLASS_RULES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@multi1", &status), -ENOENT);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("second@multi1", &status), -ENOENT);

    /* Both rules/a.ini's [class=multi] start=bare@%name and rules/b.ini's
     * [class=multi] start=second@%name must fire from this one call - not
     * just whichever file the directory walk happened to encounter first. */
    libsystemd_notify_device_added("multi", "multi1", NULL);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@multi1", &status), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("second@multi1", &status), 0);
}

DMOD_TEST_STEP(notify_device_removed_stops_every_rule_matching_the_same_class)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_RULES_MULTI_CLASS_UNITS_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_MULTI_CLASS_RULES_DIR), 0);

    libsystemd_notify_device_added("multi", "multi2", NULL);

    /* Both never actually running ("dmbare"/"dmsecond" aren't loadable) -
     * -ESRCH from this confirms notify_device_removed() reached
     * libsystemd_stop_service() at all (the first resolved target, in
     * rule-load order). */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("multi", "multi2"), -ESRCH);

    /* Symmetric check via status: both targets were still individually
     * resolved and reached (stop on an unspawned unit doesn't unregister
     * it - see stop_service_reports_not_running_for_unspawnable_unit). */
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@multi2", &status), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("second@multi2", &status), 0);
}

/**
 * Fixture directories: tests/fixtures/rules_replay_{tty,scan,forget}/, each
 * with its own class ("replay-tty"/"replay-scan"/"replay-forget", all
 * mapping to "bare@%name") unique to one test each - deliberately *not*
 * shared, since libsystemd_load_rules() replaces g_rules wholesale and
 * g_rules/g_devices are process-global state shared across every test step
 * in this binary; one combined fixture would let one test's load_rules()
 * call silently satisfy another test's "no rule loaded yet" precondition.
 * These exercise the g_devices/libsystemd_replay_pending_devices()
 * machinery: a device reported via libsystemd_notify_device_added() before a
 * matching rule or the right units directory exists must still end up
 * started once libsystemd_load_rules()/libsystemd_scan() catches up - drivers
 * are typically loaded (and start reporting devices) before either one runs.
 */
#define LIBSYSTEMD_RULES_REPLAY_TTY_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules_replay_tty"
#define LIBSYSTEMD_RULES_REPLAY_SCAN_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules_replay_scan"
#define LIBSYSTEMD_RULES_REPLAY_FORGET_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/rules_replay_forget"

DMOD_TEST_STEP(notify_device_added_is_replayed_once_matching_rules_are_loaded)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    /* No rule for "replay-tty" exists anywhere yet - remembered, not started. */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("replay-tty", "x1", NULL), -ENOENT);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@x1", &status), -ENOENT);

    /* Loading the matching rules replays every still-pending device against
     * them - "replay-tty"+"x1" now resolves to "bare@x1" and gets started. */
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_REPLAY_TTY_FIXTURES_DIR), 0);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@x1", &status), 0);
}

DMOD_TEST_STEP(notify_device_added_is_replayed_once_units_directory_is_scanned)
{
    /* dmod_test_setup() has already scanned LIBSYSTEMD_EXAMPLES_DIR before
     * this step runs - it has no "bare@.ini" template, so resolving
     * "replay-scan" (which the rules below map to "bare@%name") finds a
     * matching rule but cannot instantiate a unit from it yet. */
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_REPLAY_SCAN_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_NE(libsystemd_notify_device_added("replay-scan", "x2", NULL), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@x2", &status), -ENOENT);

    /* Scanning the units directory that actually has "bare@.ini" replays
     * every still-pending device - "replay-scan"+"x2" now instantiates and
     * starts successfully. */
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@x2", &status), 0);
}

/**
 * Fixture directory: tests/fixtures/metadata/, exercising the
 * "description"/"type"/"restart" ini keys added on top of the pre-existing
 * exec/args/after/requires/stdin/stdout/stderr/stdlog set - see
 * libsystemd_parse_service_type()/libsystemd_parse_restart_policy() in
 * serviceapi.c and app/libsystemd/docs/configuration.md#restart-supervision.
 * "library.ini" (type=library) additionally exercises
 * ::LIBSYSTEMD_SERVICE_TYPE_LIBRARY - see the test steps below that use it.
 */
#define LIBSYSTEMD_METADATA_FIXTURES_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/metadata"

/**
 * @brief Closure for find_info_visitor(), used by the metadata test steps below
 */
typedef struct
{
    const char* unit_name;
    bool found;
    libsystemd_service_info_t info;
} find_info_state_t;

static bool find_info_visitor(const libsystemd_service_info_t* info, void* user_ptr)
{
    find_info_state_t* state = (find_info_state_t*)user_ptr;

    if (strcmp(info->unit_name, state->unit_name) == 0)
    {
        state->info = *info;
        state->found = true;
        return false;
    }

    return true;
}

DMOD_TEST_STEP(scan_defaults_type_and_restart_when_keys_absent)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    find_info_state_t state = { .unit_name = "defaults", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_NULL(state.info.description);
    DMOD_TEST_EXPECT_EQ(state.info.type, LIBSYSTEMD_SERVICE_TYPE_SIMPLE);
    DMOD_TEST_EXPECT_EQ(state.info.restart_policy, LIBSYSTEMD_RESTART_NO);
}

DMOD_TEST_STEP(scan_parses_oneshot_type_and_on_failure_restart)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    find_info_state_t state = { .unit_name = "oneshot", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_NOT_NULL(state.info.description);
    DMOD_TEST_EXPECT_EQ(strcmp(state.info.description, "Runs once and exits"), 0);
    DMOD_TEST_EXPECT_EQ(state.info.type, LIBSYSTEMD_SERVICE_TYPE_ONESHOT);
    DMOD_TEST_EXPECT_EQ(state.info.restart_policy, LIBSYSTEMD_RESTART_ON_FAILURE);
}

DMOD_TEST_STEP(scan_parses_always_restart_policy)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    find_info_state_t state = { .unit_name = "always-restart", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_EQ(state.info.restart_policy, LIBSYSTEMD_RESTART_ALWAYS);
}

DMOD_TEST_STEP(scan_falls_back_to_defaults_for_unrecognized_type_and_restart_values)
{
    /* "unknown-values.ini" sets type=forking and restart=on-success - neither
     * is a recognized value, so both must fall back to their defaults
     * (simple/no) rather than failing the parse or silently enabling restart
     * supervision. */
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    find_info_state_t state = { .unit_name = "unknown-values", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_EQ(state.info.type, LIBSYSTEMD_SERVICE_TYPE_SIMPLE);
    DMOD_TEST_EXPECT_EQ(state.info.restart_policy, LIBSYSTEMD_RESTART_NO);
}

/**
 * Fixture: tests/fixtures/metadata/library.ini (exec=dmmetalibrary, type=library).
 * "dmmetalibrary" is not a real, loadable module in this test environment
 * (same reasoning as "dmnetd"/"dmbare" elsewhere in this file) - these steps
 * exercise the ::LIBSYSTEMD_SERVICE_TYPE_LIBRARY plumbing itself (parsing,
 * status reporting, and the load/enable-vs-disable/unload error paths in
 * libsystemd_start_library_service_internal()/libsystemd_stop_library_service_internal()),
 * not an actual successful load+enable.
 */
DMOD_TEST_STEP(scan_parses_library_type)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    find_info_state_t state = { .unit_name = "library", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_EQ(state.info.type, LIBSYSTEMD_SERVICE_TYPE_LIBRARY);
}

DMOD_TEST_STEP(status_reports_created_for_unstarted_library_unit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("library", &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_CREATED);
    DMOD_TEST_EXPECT_EQ(status.pid, 0);
}

DMOD_TEST_STEP(start_service_reports_module_not_found_for_unloadable_library_unit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    /* "dmmetalibrary" cannot be found/loaded in this environment - mirrors
     * stop_service_reports_not_running_for_unspawnable_unit for the
     * type=library load/enable path instead of the process-spawn one. */
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("library", NULL), -ENOENT);
}

DMOD_TEST_STEP(stop_service_reports_not_running_for_library_unit_never_started)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    /* Never loaded/enabled - nothing for libsystemd_stop_library_service_internal()
     * to disable/unload. */
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("library"), -ESRCH);
}

DMOD_TEST_STEP(notify_device_removed_forgets_a_pending_device)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    /* No rule for "replay-forget" exists yet - remembered. */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("replay-forget", "y1", NULL), -ENOENT);

    /* Removed again before any matching rule was ever loaded - forgotten,
     * so it must not be resurrected by the load_rules() below. */
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("replay-forget", "y1"), -ENOENT);

    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_REPLAY_FORGET_FIXTURES_DIR), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("bare@y1", &status), -ENOENT);
}

/**
 * The following steps exercise the `%v` specifier ("bare@.ini" sets
 * "description=%v", see tests/fixtures/template_only/bare@.ini) - the
 * caller-supplied value threaded through libsystemd_start_service()'s and
 * libsystemd_notify_device_added()'s optional last argument, all the way to
 * on-demand template instantiation (libsystemd_instantiate_from_template()).
 */

DMOD_TEST_STEP(start_service_substitutes_user_value_specifier_when_provided)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    /* "dmbare" isn't loadable in this test environment (see
     * start_service_instantiates_template_on_demand) - what matters here is
     * that the instance was still resolved from the template with "%v"
     * substituted for the given user_value. */
    libsystemd_start_service("bare@withvalue", "/dev/ttyS9");

    find_info_state_t state = { .unit_name = "bare@withvalue", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_NOT_NULL(state.info.description);
    DMOD_TEST_EXPECT_EQ(strcmp(state.info.description, "/dev/ttyS9"), 0);
}

DMOD_TEST_STEP(start_service_expands_user_value_specifier_to_empty_when_omitted)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);

    libsystemd_start_service("bare@novalue", NULL);

    find_info_state_t state = { .unit_name = "bare@novalue", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_NOT_NULL(state.info.description);
    DMOD_TEST_EXPECT_EQ(strcmp(state.info.description, ""), 0);
}

DMOD_TEST_STEP(notify_device_added_substitutes_user_value_specifier)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEMPLATE_ONLY_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_RULES_FIXTURES_DIR), 0);

    /* [class=tty] start=bare@%name (see LIBSYSTEMD_RULES_FIXTURES_DIR) resolves
     * "tty"+"path1" to "bare@path1", instantiated from "bare@.ini" with the
     * given user_value substituted for its "description=%v" key. */
    libsystemd_notify_device_added("tty", "path1", "/dev/ttyPATH1");

    find_info_state_t state = { .unit_name = "bare@path1", .found = false };
    DMOD_TEST_EXPECT_EQ(libsystemd_list(find_info_visitor, &state), 0);
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_NOT_NULL(state.info.description);
    DMOD_TEST_EXPECT_EQ(strcmp(state.info.description, "/dev/ttyPATH1"), 0);
}

/*
 * Graceful stop (libsystemd_set_stop_semaphore() + "stop_timeout_ms").
 *
 * tests/fixtures/stop/ holds four units running the helper Application
 * tests/stoppable (test_stoppable), which libsystemd_scan() starts right away:
 * "cooperative" leaves main() when asked (exit status
 * LIBSYSTEMD_TEST_STOPPABLE_EXIT), "hung" registers and then hangs without
 * ever looking at the request, "plain" never registers, and "no-grace" is
 * cooperative but has stop_timeout_ms=0.
 */
#define LIBSYSTEMD_STOP_FIXTURES_DIR    LIBSYSTEMD_TEST_FIXTURES_DIR "/stop"
#define LIBSYSTEMD_TEST_STOPPABLE_EXIT  42
#define LIBSYSTEMD_TEST_HUNG_TIMEOUT_MS 300
/** Generous upper bound for "the stop did not hang": timeout plus polling and kill overhead. */
#define LIBSYSTEMD_TEST_HUNG_BOUND_MS   (LIBSYSTEMD_TEST_HUNG_TIMEOUT_MS + 1000)

/**
 * @brief Wait until @p unit_name's process is running (the helper got as far as main())
 */
static bool wait_until_running(const char* unit_name)
{
    for (int i = 0; i < 100; i++)
    {
        libsystemd_service_status_t status;
        if (libsystemd_status(unit_name, &status) == 0 && status.state == DMOSI_PROCESS_STATE_RUNNING)
        {
            dmosi_thread_sleep(100);    /* let it reach its stop request registration */
            return true;
        }
        dmosi_thread_sleep(20);
    }
    return false;
}

/**
 * @brief Stop @p unit_name and report how long libsystemd_stop_service() took
 */
static uint64_t stop_and_measure(const char* unit_name, int* result)
{
    uint64_t start = (uint64_t)Dmod_GetUptime();
    *result = libsystemd_stop_service(unit_name);
    return (uint64_t)Dmod_GetUptime() - start;
}

/**
 * @brief Exit status of the unit's last process, or -1 if it is no longer known to dmosi
 */
static int last_exit_status(const char* unit_name)
{
    libsystemd_service_status_t status;
    if (libsystemd_status(unit_name, &status) != 0)
    {
        return -1;
    }
    dmosi_process_t process = dmosi_process_find_by_id(status.pid);
    return (process != NULL) ? dmosi_process_get_exit_status(process) : -1;
}

/**
 * @brief Expect @p unit_name to have left main() on its own after a stop request
 */
static void expect_clean_exit(const char* unit_name)
{
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status(unit_name, &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_TERMINATED);
    DMOD_TEST_EXPECT_EQ(last_exit_status(unit_name), LIBSYSTEMD_TEST_STOPPABLE_EXIT);
}

DMOD_TEST_STEP(stop_service_lets_cooperative_service_exit_on_its_own)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_STOP_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_TRUE(wait_until_running("cooperative"));

    int result = -1;
    uint64_t elapsed = stop_and_measure("cooperative", &result);
    DMOD_TEST_EXPECT_EQ(result, 0);
    DMOD_TEST_EXPECT_TRUE(elapsed < 2000);
    expect_clean_exit("cooperative");   /* main() returned - it was not killed */
}

DMOD_TEST_STEP(stop_service_kills_hung_service_after_timeout)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_STOP_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_TRUE(wait_until_running("hung"));
    DMOD_TEST_EXPECT_TRUE(wait_until_running("cooperative"));

    int result = -1;
    uint64_t elapsed = stop_and_measure("hung", &result);
    DMOD_TEST_EXPECT_EQ(result, 0);
    DMOD_TEST_EXPECT_TRUE(elapsed >= LIBSYSTEMD_TEST_HUNG_TIMEOUT_MS);
    DMOD_TEST_EXPECT_TRUE(elapsed < LIBSYSTEMD_TEST_HUNG_BOUND_MS);   /* bounded by the timeout */

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("hung", &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_TERMINATED);
    DMOD_TEST_EXPECT_TRUE(last_exit_status("hung") != LIBSYSTEMD_TEST_STOPPABLE_EXIT);

    /* The hung service left nothing behind that holds up the next stop. */
    elapsed = stop_and_measure("cooperative", &result);
    DMOD_TEST_EXPECT_EQ(result, 0);
    DMOD_TEST_EXPECT_TRUE(elapsed < LIBSYSTEMD_TEST_HUNG_TIMEOUT_MS);
    expect_clean_exit("cooperative");
}

DMOD_TEST_STEP(stop_service_kills_unregistered_service_at_once)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_STOP_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_TRUE(wait_until_running("plain"));

    int result = -1;
    uint64_t elapsed = stop_and_measure("plain", &result);
    DMOD_TEST_EXPECT_EQ(result, 0);
    DMOD_TEST_EXPECT_TRUE(elapsed < LIBSYSTEMD_TEST_HUNG_TIMEOUT_MS);
    DMOD_TEST_EXPECT_TRUE(last_exit_status("plain") != LIBSYSTEMD_TEST_STOPPABLE_EXIT);
}

DMOD_TEST_STEP(stop_service_skips_request_when_stop_timeout_is_zero)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_STOP_FIXTURES_DIR), 0);
    DMOD_TEST_EXPECT_TRUE(wait_until_running("no-grace"));

    int result = -1;
    stop_and_measure("no-grace", &result);
    DMOD_TEST_EXPECT_EQ(result, 0);
    DMOD_TEST_EXPECT_TRUE(last_exit_status("no-grace") != LIBSYSTEMD_TEST_STOPPABLE_EXIT);
}

DMOD_TEST_STEP(set_stop_semaphore_registers_and_clears_for_calling_process)
{
    if (own_pid() <= 0)
    {
        return; /* no resolvable current process on this platform */
    }

    dmosi_semaphore_t first = dmosi_semaphore_create(0, 1);
    dmosi_semaphore_t second = dmosi_semaphore_create(0, 1);
    DMOD_TEST_EXPECT_EQ(libsystemd_set_stop_semaphore(NULL), 0);    /* nothing to clear */
    DMOD_TEST_EXPECT_FALSE(libsystemd_stop_requested());            /* never registered */
    DMOD_TEST_EXPECT_EQ(libsystemd_set_stop_semaphore(first), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_set_stop_semaphore(second), 0);  /* replace */
    DMOD_TEST_EXPECT_FALSE(libsystemd_stop_requested());
    DMOD_TEST_EXPECT_TRUE(dmosi_semaphore_wait(second, 1, 0) != 0);  /* registering never posts */
    DMOD_TEST_EXPECT_EQ(libsystemd_set_stop_semaphore(NULL), 0);
    dmosi_semaphore_destroy(first);
    dmosi_semaphore_destroy(second);
}

DMOD_TEST_STEP(library_units_bind_devices_even_when_module_was_auto_enabled)
{
    /* Importing dmtestlibrary's API enables the library before its service.
     * Starting a unit must still call its lifecycle handler, not EALREADY. */
    DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestlibrary"));
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEST_FIXTURES_DIR "/lifecycle"),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("rtc","pre","/clocks/pre"),-ENOENT);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_TEST_FIXTURES_DIR "/lifecycle-rules"),0);
    DMOD_TEST_EXPECT_TRUE(dmtestlibrary_active("clock@pre"));
    char path[128];
    DMOD_TEST_EXPECT_EQ(dmtestlibrary_path("clock@pre",path,sizeof(path)),0);
    DMOD_TEST_EXPECT_EQ(strcmp(path,"/clocks/pre"),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("rtc","other","/different/rtc"),0);
    DMOD_TEST_EXPECT_TRUE(dmtestlibrary_active("clock@other"));
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("clock@pre",NULL),-EALREADY);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("clock@bad","/reject"),-EINVAL);
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("clock@bad",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_CREATED);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("clock@other",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_RUNNING);
    DMOD_TEST_EXPECT_EQ(status.pid,0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("rtc","pre"),0);
    DMOD_TEST_EXPECT_FALSE(dmtestlibrary_active("clock@pre"));
    DMOD_TEST_EXPECT_TRUE(dmtestlibrary_active("clock@other"));
    DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestlibrary"));
    DMOD_TEST_EXPECT_EQ(libsystemd_status("clock@pre",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_CREATED);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_added("rtc","pre","/clocks/moved"),0);
    DMOD_TEST_EXPECT_TRUE(dmtestlibrary_active("clock@pre"));
    DMOD_TEST_EXPECT_EQ(dmtestlibrary_path("clock@pre",path,sizeof(path)),0);
    DMOD_TEST_EXPECT_EQ(strcmp(path,"/clocks/moved"),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("rtc","pre"),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_notify_device_removed("rtc","other"),0);
    DMOD_TEST_EXPECT_FALSE(dmtestlibrary_active("clock@other"));
    DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestlibrary"));
}

DMOD_TEST_STEP(library_callbacks_start_on_first_load_and_on_restart)
{
    DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleEnabled("dmtestcold"));
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEST_FIXTURES_DIR "/lifecycle"),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("cold@rtc","/cold/clock"),0);
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("cold@rtc",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_RUNNING);
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("cold@rtc"),0);
    DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestcold"));
    DMOD_TEST_EXPECT_EQ(libsystemd_status("cold@rtc",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_CREATED);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("cold@rtc",NULL),0);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("cold@rtc",&status),0);
    DMOD_TEST_EXPECT_EQ(status.state,DMOSI_PROCESS_STATE_RUNNING);
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("cold@rtc"),0);
}

DMOD_TEST_STEP(plain_library_retains_enable_disable_unload_and_restart)
{
    DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleLoaded("dmtestplain"));
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEST_FIXTURES_DIR "/lifecycle"), 0);
    libsystemd_service_status_t status;
    for (int cycle = 0; cycle < 2; ++cycle)
    {
        DMOD_TEST_EXPECT_EQ(libsystemd_start_service("plain@legacy", "/ignored/argument"), 0);
        DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleLoaded("dmtestplain"));
        DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestplain"));
        DMOD_TEST_EXPECT_EQ(libsystemd_status("plain@legacy", &status), 0);
        DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_RUNNING);
        DMOD_TEST_EXPECT_EQ(status.pid, 0);
        DMOD_TEST_EXPECT_EQ(libsystemd_start_service("plain@legacy", NULL), -EALREADY);
        DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("plain@legacy"), 0);
        DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleEnabled("dmtestplain"));
        DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleLoaded("dmtestplain"));
        DMOD_TEST_EXPECT_EQ(libsystemd_status("plain@legacy", &status), 0);
        DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_CREATED);
        DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("plain@legacy"), -ESRCH);
    }
}

/**
 * @brief Closure of find_description_visitor(): the description of one unit
 */
typedef struct
{
    const char* unit_name;
    char description[256];
    bool found;
} unit_description_t;

static bool find_description_visitor(const libsystemd_service_info_t* info, void* user_ptr)
{
    unit_description_t* query = (unit_description_t*)user_ptr;
    if (strcmp(info->unit_name, query->unit_name) != 0)
    {
        return true;
    }
    query->found = true;
    Dmod_SnPrintf(query->description, sizeof(query->description), "%s", info->description != NULL ? info->description : "");
    return false;
}

/*
 * Mounts as devices: dmvfs calls dmfsi's _mount_changed dif in every module implementing it, libsystemd reports the
 * mount point as a device of class "mount" and the rules decide what that means - "start" for a mount, the new
 * "remove" key for an unmount (fixtures/mount_events). The modules the units name are not loadable here, so what is
 * checked is that the right instances were resolved and registered, with the mount point as %v.
 */
#define LIBSYSTEMD_MOUNT_EVENTS_DIR LIBSYSTEMD_TEST_FIXTURES_DIR "/mount_events"

static void call_mount_changed(const char* mount_point, bool mounted)
{
    dmod_dmfsi_mount_changed_t mount_changed =
        Dmod_GetDifFunction(Dmod_GetModuleContext("libsystemd"), dmod_dmfsi_mount_changed_sig);
    if (mount_changed != NULL)
    {
        mount_changed(mount_point, mounted);
    }
}

static const char* description_of(const char* unit)
{
    static unit_description_t query;
    memset(&query, 0, sizeof(query));
    query.unit_name = unit;
    libsystemd_list(find_description_visitor, &query);
    return query.found ? query.description : NULL;
}

DMOD_TEST_STEP(mount_changed_dif_is_implemented)
{
    DMOD_TEST_EXPECT_NOT_NULL(Dmod_GetDifFunction(Dmod_GetModuleContext("libsystemd"), dmod_dmfsi_mount_changed_sig));
}

DMOD_TEST_STEP(mount_is_reported_as_a_device_the_start_rule_matches)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_MOUNT_EVENTS_DIR "/units"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_MOUNT_EVENTS_DIR "/rules"), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted@mnt_SD", &status), -ENOENT);

    call_mount_changed("/mnt/SD", true);

    // Named after the mount point, the mount point is %v
    DMOD_TEST_EXPECT_NOT_NULL(description_of("mounted@mnt_SD"));
    DMOD_TEST_EXPECT_EQ(strcmp(description_of("mounted@mnt_SD"), "mounted /mnt/SD"), 0);

    call_mount_changed("/ext", true);
    DMOD_TEST_EXPECT_NOT_NULL(description_of("mounted@ext"));
    call_mount_changed("/", true);
    DMOD_TEST_EXPECT_NOT_NULL(description_of("mounted@root"));
}

DMOD_TEST_STEP(unmount_starts_the_remove_unit_with_the_mount_point)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_MOUNT_EVENTS_DIR "/units"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_MOUNT_EVENTS_DIR "/rules"), 0);

    call_mount_changed("/mnt/SD", true);
    DMOD_TEST_EXPECT_NULL(description_of("gone@mnt_SD"));

    // %v is what the mount was reported with, remembered until now
    call_mount_changed("/mnt/SD", false);
    DMOD_TEST_EXPECT_NOT_NULL(description_of("gone@mnt_SD"));
    DMOD_TEST_EXPECT_EQ(strcmp(description_of("gone@mnt_SD"), "gone /mnt/SD"), 0);
}

DMOD_TEST_STEP(a_rule_with_only_remove_runs_on_removal_only)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_MOUNT_EVENTS_DIR "/units"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_MOUNT_EVENTS_DIR "/rules"), 0);

    // Nothing is started when such a device appears ...
    libsystemd_notify_device_added("removeonly", "x", "/value");
    DMOD_TEST_EXPECT_NULL(description_of("gone@x"));

    // ... and the unit when it goes away
    libsystemd_notify_device_removed("removeonly", "x");
    DMOD_TEST_EXPECT_NOT_NULL(description_of("gone@x"));
    DMOD_TEST_EXPECT_EQ(strcmp(description_of("gone@x"), "gone /value"), 0);
}

/*
 * Configuration directories of mount points: a mount loads <mount point>/cfg/services and <mount point>/cfg/rules, an
 * unmount drops them. The fixture directories tests/fixtures/mount_a, mount_b, ... stand for mounted file systems
 * (their paths are the mount points): mount_a and mount_b have cfg/services (and mount_a cfg/rules), mount_empty
 * has no cfg/ at all. Every step unmounts what it mounted - dmod_test_setup() rescans the examples, which keeps
 * loaded configuration directories.
 */
#define LIBSYSTEMD_MOUNT_A      LIBSYSTEMD_TEST_FIXTURES_DIR "/mount_a"
#define LIBSYSTEMD_MOUNT_B      LIBSYSTEMD_TEST_FIXTURES_DIR "/mount_b"
#define LIBSYSTEMD_MOUNT_EMPTY  LIBSYSTEMD_TEST_FIXTURES_DIR "/mount_empty"
#define LIBSYSTEMD_MOUNT_ROOT   LIBSYSTEMD_TEST_FIXTURES_DIR "/mount_root"

static int count_units(void)
{
    unit_summary_t summary = { 0 };
    libsystemd_list(count_units_visitor, &summary);
    return summary.count;
}

DMOD_TEST_STEP(a_mount_without_cfg_changes_nothing)
{
    int units = count_units();
    call_mount_changed(LIBSYSTEMD_MOUNT_EMPTY, true);
    DMOD_TEST_EXPECT_EQ(count_units(), units);
    call_mount_changed(LIBSYSTEMD_MOUNT_EMPTY, false);
    DMOD_TEST_EXPECT_EQ(count_units(), units);
}

DMOD_TEST_STEP(mount_adds_starts_and_unmount_removes_the_units_of_cfg_services)
{
    int units = count_units();
    DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleEnabled("dmtestplain"));

    call_mount_changed(LIBSYSTEMD_MOUNT_A, true);
    call_mount_changed(LIBSYSTEMD_MOUNT_A, true);       // reported twice: loaded once

    // Added to the units there were (the template is not a unit), and started
    DMOD_TEST_EXPECT_EQ(count_units(), units + 1);
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted", &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_RUNNING);
    DMOD_TEST_EXPECT_TRUE(Dmod_IsModuleEnabled("dmtestplain"));

    // %m is the mount point
    DMOD_TEST_EXPECT_NOT_NULL(description_of("mounted"));
    DMOD_TEST_EXPECT_EQ(strcmp(description_of("mounted"), "from " LIBSYSTEMD_MOUNT_A), 0);

    // Unmounted: stopped and gone, the rest untouched
    call_mount_changed(LIBSYSTEMD_MOUNT_A, false);
    DMOD_TEST_EXPECT_FALSE(Dmod_IsModuleEnabled("dmtestplain"));
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted", &status), -ENOENT);
    DMOD_TEST_EXPECT_EQ(count_units(), units);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("networking", &status), 0);
    call_mount_changed(LIBSYSTEMD_MOUNT_A, false);      // again: nothing to do
    DMOD_TEST_EXPECT_EQ(count_units(), units);
}

DMOD_TEST_STEP(a_unit_of_two_mount_points_stays_the_first_one)
{
    call_mount_changed(LIBSYSTEMD_MOUNT_A, true);
    call_mount_changed(LIBSYSTEMD_MOUNT_B, true);

    DMOD_TEST_EXPECT_EQ(strcmp(description_of("mounted"), "from " LIBSYSTEMD_MOUNT_A), 0);

    // mount_b's copy was never loaded, so unmounting mount_b leaves mount_a's
    call_mount_changed(LIBSYSTEMD_MOUNT_B, false);
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted", &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_RUNNING);

    call_mount_changed(LIBSYSTEMD_MOUNT_A, false);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted", &status), -ENOENT);
}

DMOD_TEST_STEP(rules_of_a_mount_point_start_instances_bound_to_it)
{
    call_mount_changed(LIBSYSTEMD_MOUNT_A, true);

    // mount_a's rule, mount_a's template ("dmtool" is not loadable: the
    // instance is registered, its start fails)
    libsystemd_notify_device_added("mountdev", "dev1", NULL);
    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("tool@dev1", &status), 0);
    DMOD_TEST_EXPECT_NOT_NULL(description_of("tool@dev1"));
    DMOD_TEST_EXPECT_EQ(strcmp(description_of("tool@dev1"), LIBSYSTEMD_MOUNT_A " dev1"), 0);

    // The instance, the template and the rule go away with the unmount
    call_mount_changed(LIBSYSTEMD_MOUNT_A, false);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("tool@dev1", &status), -ENOENT);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("tool@dev2", NULL), -ENOENT);
    libsystemd_notify_device_added("mountdev", "dev3", NULL);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("tool@dev3", &status), -ENOENT);

    libsystemd_notify_device_removed("mountdev", "dev1");
    libsystemd_notify_device_removed("mountdev", "dev3");
}

DMOD_TEST_STEP(the_cfg_of_a_mount_point_survives_a_full_reload)
{
    call_mount_changed(LIBSYSTEMD_MOUNT_A, true);

    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_EXAMPLES_DIR), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_load_rules(LIBSYSTEMD_TEST_FIXTURES_DIR "/rules"), 0);

    libsystemd_service_status_t status;
    DMOD_TEST_EXPECT_EQ(libsystemd_status("mounted", &status), 0);
    DMOD_TEST_EXPECT_EQ(status.state, DMOSI_PROCESS_STATE_RUNNING);
    libsystemd_notify_device_added("mountdev", "dev4", NULL);
    DMOD_TEST_EXPECT_EQ(libsystemd_status("tool@dev4", &status), 0);

    call_mount_changed(LIBSYSTEMD_MOUNT_A, false);
    libsystemd_notify_device_removed("mountdev", "dev4");
}

DMOD_TEST_STEP(the_scanned_units_directory_is_not_loaded_twice_as_a_mount)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_MOUNT_ROOT "/cfg/services/"), 0);
    call_mount_changed(LIBSYSTEMD_MOUNT_ROOT, true);
    DMOD_TEST_EXPECT_EQ(count_units(), 1);
    call_mount_changed(LIBSYSTEMD_MOUNT_ROOT, false);
    DMOD_TEST_EXPECT_EQ(count_units(), 1);
}

/**
 * @brief Closure for status_message_visitor(): the message the unit reports in the list (copied - it is valid only in the visitor)
 */
typedef struct
{
    const char* unit_name;
    bool found;
    bool has_message;
    char message[LIBSYSTEMD_STATUS_MESSAGE_MAX + 8];
} status_message_state_t;

static bool status_message_visitor(const libsystemd_service_info_t* info, void* user_ptr)
{
    status_message_state_t* state = (status_message_state_t*)user_ptr;
    if (strcmp(info->unit_name, state->unit_name) != 0)
    {
        return true;
    }
    state->found = true;
    state->has_message = (info->status_message != NULL);
    state->message[0] = '\0';
    if (info->status_message != NULL)
    {
        strncpy(state->message, info->status_message, sizeof(state->message) - 1);
        state->message[sizeof(state->message) - 1] = '\0';
    }
    return false;
}

/** Message of @p unit_name as `service list` sees it; has_message is false when there is none. */
static status_message_state_t read_status_message(const char* unit_name)
{
    status_message_state_t state = { .unit_name = unit_name };
    libsystemd_list(status_message_visitor, &state);
    return state;
}

DMOD_TEST_STEP(status_message_is_set_listed_and_cleared)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    status_message_state_t state = read_status_message("defaults");
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_FALSE(state.has_message);

    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", "Listening"), 0);
    state = read_status_message("defaults");
    DMOD_TEST_EXPECT_TRUE(state.has_message);
    DMOD_TEST_EXPECT_EQ(strcmp(state.message, "Listening"), 0);

    /* the text is copied, a next message replaces it */
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", "Requesting IP"), 0);
    state = read_status_message("defaults");
    DMOD_TEST_EXPECT_EQ(strcmp(state.message, "Requesting IP"), 0);

    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", NULL), 0);
    DMOD_TEST_EXPECT_FALSE(read_status_message("defaults").has_message);

    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", "Active"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", ""), 0);
    DMOD_TEST_EXPECT_FALSE(read_status_message("defaults").has_message);
}

DMOD_TEST_STEP(status_message_is_cut_to_the_limit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_METADATA_FIXTURES_DIR), 0);

    char longer[101];
    memset(longer, 'x', sizeof(longer) - 1);
    longer[sizeof(longer) - 1] = '\0';

    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", longer), 0);
    status_message_state_t state = read_status_message("defaults");
    DMOD_TEST_EXPECT_EQ((int)strlen(state.message), LIBSYSTEMD_STATUS_MESSAGE_MAX);
    DMOD_TEST_EXPECT_EQ(state.message[LIBSYSTEMD_STATUS_MESSAGE_MAX - 1], 'x');
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("defaults", NULL), 0);
}

DMOD_TEST_STEP(status_message_rejects_unknown_unit_and_caller_that_is_not_a_unit)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("does-not-exist", "x"), -ENOENT);
    /* the test runner was not started by libsystemd, so no unit is "the caller" */
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message(NULL, "x"), -ENOENT);
}

DMOD_TEST_STEP(status_message_of_a_library_unit_is_cleared_by_stop_and_start)
{
    DMOD_TEST_EXPECT_EQ(libsystemd_scan(LIBSYSTEMD_TEST_FIXTURES_DIR "/lifecycle"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("clock@msg", "/clocks/msg"), 0);

    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("clock@msg", "Tracking"), 0);
    status_message_state_t state = read_status_message("clock@msg");
    DMOD_TEST_EXPECT_TRUE(state.found);
    DMOD_TEST_EXPECT_EQ(strcmp(state.message, "Tracking"), 0);

    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("clock@msg"), 0);
    DMOD_TEST_EXPECT_FALSE(read_status_message("clock@msg").has_message);

    /* a message set while stopped does not survive the next start */
    DMOD_TEST_EXPECT_EQ(libsystemd_set_status_message("clock@msg", "Stale"), 0);
    DMOD_TEST_EXPECT_EQ(libsystemd_start_service("clock@msg", "/clocks/msg"), 0);
    DMOD_TEST_EXPECT_FALSE(read_status_message("clock@msg").has_message);
    DMOD_TEST_EXPECT_EQ(libsystemd_stop_service("clock@msg"), 0);
}
