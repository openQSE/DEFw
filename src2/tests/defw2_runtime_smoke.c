/*
 * Does the runtime come up and go down cleanly?
 *
 * The test joins as a client and as a server, checks that each has an
 * identity and a usable address, and finalizes, and that a client
 * finalizes at once. It uses na+sm, so it needs
 * no network and no port and says nothing about the machine it runs on.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <defw2/defw2.h>
#include <defw2/defw2_echo.h>
#include <margo.h>

#include "defw2_internal.h"	/* the Margo instance, to read its config */

static int check(const char *what, bool ok)
{
	printf("%-28s %s\n", what, ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

/*
 * Mercury fills in the rest of the address, so the check is that the
 * runtime came up on the provider that was asked for rather than on some
 * exact string. That keeps the test true whatever DEFW2_ADDRESS says.
 */
static bool address_matches(const char *requested, const char *actual)
{
	const char *separator = strstr(requested, "://");
	size_t prefix = separator ? (size_t)(separator - requested) + 3
				  : strlen(requested);

	return actual != NULL && strncmp(actual, requested, prefix) == 0;
}

static int round_trip(defw2_role_t role, const char *label)
{
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	int failures = 0;
	defw2_rc_t rc;

	rc = defw2_config_from_env(&cfg);
	failures += check("config from env", rc == DEFW2_OK);
	cfg.role = role;

	rc = defw2_init(&cfg, &rt);
	if (rc != DEFW2_OK) {
		printf("%-28s FAILED (%s)\n", label, defw2_strerror(rc));
		return 1;
	}

	failures += check("runtime id", defw2_runtime_id(rt) != NULL &&
				strlen(defw2_runtime_id(rt)) == 36);
	failures += check("address",
			  address_matches(cfg.address, defw2_address(rt)));
	failures += check("node name", defw2_node_name(rt) != NULL &&
				defw2_node_name(rt)[0] != '\0');
	failures += check("hostname", defw2_hostname(rt) != NULL);
	failures += check("pid", defw2_pid(rt) > 0);
	failures += check("role", defw2_role(rt) == role);
	printf("  %s at %s\n", label, defw2_address(rt));

	defw2_finalize(rt);
	return failures;
}

/*
 * A number in the configuration Margo runs with, such as how long its
 * progress loop spins, or -1 when it does not say.
 */
static long margo_value(defw2_rt_t *rt, const char *key)
{
	char *json = margo_get_config(rt->mid);
	const char *at = NULL;
	long ms = -1;

	if (json != NULL)
		at = strstr(json, key);
	if (at != NULL && (at = strchr(at, ':')) != NULL)
		ms = strtol(at + 1, NULL, 10);
	free(json);
	return ms;
}

static long spindown_of(defw2_rt_t *rt)
{
	return margo_value(rt, "\"progress_spindown_msec\"");
}

/* A runtime of role from the environment, and its spindown. */
static long spindown_for(defw2_role_t role, int set_ms)
{
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	long ms = -2;

	if (defw2_config_from_env(&cfg) != DEFW2_OK)
		return -3;
	cfg.role = role;
	if (set_ms >= 0) {
		cfg.has_progress_spindown = true;
		cfg.progress_spindown_ms = set_ms;
	}
	if (defw2_init(&cfg, &rt) == DEFW2_OK) {
		ms = spindown_of(rt);
		defw2_finalize(rt);
	}
	return ms;
}

/*
 * A server does not spin unless told to, since a process that listens has
 * handlers often enough to spin all the time. A client keeps Margo's own
 * default, 10 ms in Margo 0.24. DEFW2_PROGRESS_SPINDOWN_MS sets both, and
 * the config's own field sets one runtime.
 */
static int spindown(void)
{
	defw2_config_t cfg;
	int failures = 0;

	unsetenv("DEFW2_PROGRESS_SPINDOWN_MS");
	failures += check("a server does not spin",
			  spindown_for(DEFW2_ROLE_SERVER, -1) == 0);
	failures += check("a client keeps Margo's spindown",
			  spindown_for(DEFW2_ROLE_CLIENT, -1) == 10);
	failures += check("a runtime takes the one it is given",
			  spindown_for(DEFW2_ROLE_SERVER, 7) == 7 &&
			  spindown_for(DEFW2_ROLE_CLIENT, 0) == 0);
	setenv("DEFW2_PROGRESS_SPINDOWN_MS", "3", 1);
	failures += check("DEFW2_PROGRESS_SPINDOWN_MS sets both",
			  spindown_for(DEFW2_ROLE_SERVER, -1) == 3 &&
			  spindown_for(DEFW2_ROLE_CLIENT, -1) == 3);
	setenv("DEFW2_PROGRESS_SPINDOWN_MS", "-1", 1);
	failures += check("and a spindown that is not one is refused",
			  defw2_config_from_env(&cfg) == DEFW2_ERR_CONFIG);
	unsetenv("DEFW2_PROGRESS_SPINDOWN_MS");
	return failures;
}

/* A client's progress timeout, as Margo runs with it. */
static long progress_timeout_for(int set_ms)
{
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	long ms = -2;

	if (defw2_config_from_env(&cfg) != DEFW2_OK)
		return -3;
	cfg.role = DEFW2_ROLE_CLIENT;
	if (set_ms >= 0) {
		cfg.has_progress_timeout = true;
		cfg.progress_timeout_ms = set_ms;
	}
	if (defw2_init(&cfg, &rt) == DEFW2_OK) {
		ms = margo_value(rt, "\"progress_timeout_ub_msec\"");
		defw2_finalize(rt);
	}
	return ms;
}

/*
 * Margo waits on the network for up to 100 ms at a time unless told
 * otherwise. DEFW2_PROGRESS_TIMEOUT_MS tells it, and so does the config's
 * own field, for one runtime.
 */
static int progress_timeout(void)
{
	defw2_config_t cfg;
	int failures = 0;

	unsetenv("DEFW2_PROGRESS_TIMEOUT_MS");
	failures += check("a runtime keeps Margo's progress timeout",
			  progress_timeout_for(-1) == 100);
	failures += check("or takes the one it is given",
			  progress_timeout_for(7) == 7);
	setenv("DEFW2_PROGRESS_TIMEOUT_MS", "3", 1);
	failures += check("DEFW2_PROGRESS_TIMEOUT_MS sets it",
			  progress_timeout_for(-1) == 3);
	setenv("DEFW2_PROGRESS_TIMEOUT_MS", "-1", 1);
	failures += check("and refuses one that is not one",
			  defw2_config_from_env(&cfg) == DEFW2_ERR_CONFIG);
	unsetenv("DEFW2_PROGRESS_TIMEOUT_MS");
	return failures;
}

static double mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* How long defw2_finalize took for a runtime that did nothing. */
static double finalize_ms(defw2_role_t role)
{
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	double t0;

	if (defw2_config_from_env(&cfg) != DEFW2_OK)
		return -1;
	cfg.role = role;
	if (defw2_init(&cfg, &rt) != DEFW2_OK)
		return -1;
	t0 = mono_ms();
	defw2_finalize(rt);
	return mono_ms() - t0;
}

/*
 * A short-lived client, such as one Slurm runs for each step of a job,
 * pays for finalize every time. Margo's streams each waited up to 100 ms
 * to notice they were being joined, so a client that did nothing took
 * 100 ms to finalize and a server 300. Now a client finalizes at once. The
 * best of three is checked, so one slow run on a busy machine does not
 * fail it, and the bound is half the old wait.
 */
static int finalize_time(void)
{
	double best = -1;
	int i;

	for (i = 0; i < 3; i++) {
		double ms = finalize_ms(DEFW2_ROLE_CLIENT);

		if (ms >= 0 && (best < 0 || ms < best))
			best = ms;
	}
	printf("  a client finalized in %.1f ms\n", best);
	return check("a client finalizes at once", best >= 0 && best < 50);
}

/*
 * How long a client took to finalize right after a call, with the progress
 * timeout given, or Margo's own when it is negative. Its progress loop is
 * then waiting on the network, and finalize waits for it to look again.
 */
static double finalize_after_call_ms(const char *server, int timeout_ms)
{
	defw2_call_opts_t opts = { .timeout_ms = 5000 };
	defw2_buffer_t reply = { 0 };
	defw2_status_t status = { 0 };
	defw2_binding_t *echo = NULL;
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	defw2_rc_t rc = DEFW2_ERR_INVALID;
	double t0;

	if (defw2_config_from_env(&cfg) != DEFW2_OK)
		return -1;
	cfg.role = DEFW2_ROLE_CLIENT;
	if (timeout_ms >= 0) {
		cfg.has_progress_timeout = true;
		cfg.progress_timeout_ms = timeout_ms;
	}
	if (defw2_init(&cfg, &rt) != DEFW2_OK)
		return -1;
	if (defw2_binding_create(rt, server, DEFW2_PROVIDER_ECHO, &echo) ==
	    DEFW2_OK)
		rc = defw2_echo(echo, "hello", 5, &opts, &reply, &status);
	defw2_buffer_free(&reply);
	defw2_status_free(&status);
	defw2_binding_free(echo);
	t0 = mono_ms();
	defw2_finalize(rt);
	return rc == DEFW2_OK ? mono_ms() - t0 : -1;
}

/*
 * A client that finalizes right after its last call, as a short-lived one
 * does, waits for its progress loop: up to 100 ms with Margo's own
 * timeout, and no longer than the timeout it is given.
 */
static int finalize_after_call(void)
{
	defw2_service_t *svc = NULL;
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;
	double best = -1, plain;
	int failures = 0, i;

	if (defw2_config_from_env(&cfg) != DEFW2_OK)
		return check("a server for the call", false);
	cfg.role = DEFW2_ROLE_SERVER;
	if (defw2_init(&cfg, &rt) != DEFW2_OK ||
	    defw2_service_create(rt, "echo-finalize", DEFW2_API_ECHO,
				 DEFW2_PROVIDER_ECHO, &svc) != DEFW2_OK ||
	    defw2_echo_bind(svc, NULL) != DEFW2_OK) {
		defw2_finalize(rt);
		return check("a server for the call", false);
	}
	plain = finalize_after_call_ms(defw2_address(rt), -1);
	for (i = 0; i < 3; i++) {
		double ms = finalize_after_call_ms(defw2_address(rt), 10);

		if (ms >= 0 && (best < 0 || ms < best))
			best = ms;
	}
	printf("  after a call a client finalized in %.1f ms, and in %.1f "
	       "ms with a 10 ms progress timeout\n", plain, best);
	failures += check("a client calls and finalizes", plain >= 0);
	failures += check("and a progress timeout bounds the wait",
			  best >= 0 && best < 50);
	defw2_service_shutdown(svc);
	defw2_service_destroy(svc);
	defw2_finalize(rt);
	return failures;
}

static int status_helpers(void)
{
	defw2_status_t status = {
		.code = DEFW2_ERR_TIMEOUT,
		.category = DEFW2_CAT_TIMEOUT,
		.message = strdup("took too long"),
	};
	int failures = 0;

	failures += check("category name",
			  strcmp(defw2_category_name(DEFW2_CAT_PENDING_CAPACITY),
				 "pending-capacity") == 0);
	failures += check("unknown category",
			  strcmp(defw2_category_name(4242), "unknown") == 0);
	failures += check("strerror",
			  strcmp(defw2_strerror(DEFW2_ERR_NOT_FOUND),
				 "not found") == 0);
	defw2_status_free(&status);
	failures += check("status free",
			  status.message == NULL &&
			  status.category == DEFW2_CAT_OK);
	return failures;
}

int main(void)
{
	int failures = 0;

	printf("defw2 version %s\n", defw2_version());
	failures += round_trip(DEFW2_ROLE_CLIENT, "client");
	failures += round_trip(DEFW2_ROLE_SERVER, "server");
	failures += spindown();
	failures += finalize_time();
	failures += progress_timeout();
	failures += finalize_after_call();
	failures += status_helpers();

	printf("%s\n", failures ? "SMOKE FAILED" : "SMOKE PASSED");
	return failures ? 1 : 0;
}
