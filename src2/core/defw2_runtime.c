/*
 * Joining and leaving a DEFw v2 deployment.
 *
 * defw2_init starts one Margo instance, generates the runtime identity and
 * installs the logging sink. The Margo instance is created through
 * margo_init_ext with a JSON configuration, so pools, execution streams and
 * the profiling switches are deployment settings rather than code. The
 * progress loop always gets its own execution stream. That is a design rule
 * and not a tuning choice, because it is what keeps a foreign runtime, such
 * as an embedded Python interpreter, away from the network.
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>	/* strcasecmp */
#include <time.h>
#include <unistd.h>

#include <uuid/uuid.h>

#include "defw2_internal.h"
#include "defw2_bulk_pool.h"
#include "defw2_trace.h"

#define DEFW2_JSON_MAX	4096

/* How long finalize waits for Margo's last handler before giving up. */
#define DEFW2_FINALIZE_WAIT_MS	30000

/* The most pools finalize wakes on one execution stream. */
#define DEFW2_STREAM_POOLS_MAX	16

static char *read_file(const struct defw2_rt *rt, const char *path)
{
	long size;
	char *text;
	FILE *stream = fopen(path, "r");

	if (stream == NULL) {
		defw2_log(rt, DEFW2_LOG_ERROR, "cannot read %s", path);
		return NULL;
	}
	if (fseek(stream, 0, SEEK_END) != 0 || (size = ftell(stream)) < 0) {
		fclose(stream);
		defw2_log(rt, DEFW2_LOG_ERROR, "cannot size %s", path);
		return NULL;
	}
	rewind(stream);
	text = malloc((size_t)size + 1);
	if (text != NULL) {
		size_t got = fread(text, 1, (size_t)size, stream);

		text[got] = '\0';
	}
	fclose(stream);
	return text;
}

/*
 * Margo's own monitor is opt-in.
 *
 * It is the only source of Margo's per-RPC counts and call paths, so the
 * design wants it. Before Margo 0.24.3 the default monitor read freed
 * memory in __margo_default_monitor_on_respond_cb and took a service down
 * under concurrent load, mochi-hpc/mochi-margo issue 322:
 * https://github.com/mochi-hpc/mochi-margo/issues/322
 * 0.24.3 fixes it, but a site may still have an older Margo, and our own
 * spans cover the same ground, so the monitor waits behind
 * DEFW2_MARGO_MONITOR.
 */
static bool want_margo_monitor(const defw2_config_t *cfg)
{
	const char *value = getenv("DEFW2_MARGO_MONITOR");

	if (!cfg->profile || value == NULL)
		return false;
	return strcmp(value, "0") != 0 && strcasecmp(value, "false") != 0 &&
	       value[0] != '\0';
}

/*
 * A server always gets at least one handler execution stream.
 *
 * Margo runs handlers in the primary pool when it is asked for no handler
 * threads, which means a server only serves while its main thread is donated
 * to Margo. v2 cannot promise that thread: a Python service holds it, and so
 * does anything embedding the runtime. So this is a rule rather than a
 * setting, the same way the progress loop always gets its own stream.
 */
static int handler_threads(const struct defw2_rt *rt,
			   const defw2_config_t *cfg)
{
	if (cfg->role != DEFW2_ROLE_SERVER || cfg->rpc_thread_count >= 1)
		return cfg->rpc_thread_count;

	defw2_log(rt, DEFW2_LOG_DEBUG,
		  "a server needs handler streams, raising %d to %d",
		  cfg->rpc_thread_count, DEFW2_DEFAULT_RPC_THREADS);
	return DEFW2_DEFAULT_RPC_THREADS;
}

/*
 * The built-in configuration. A deployment that needs more than this, such
 * as pinned execution streams, supplies its own through DEFW2_MARGO_CONFIG.
 */
/*
 * How long Margo's progress loop spins after it has handled something, or
 * -1 to leave Margo's own default. Margo spins after any handler, and a
 * process that listens, a service or a client taking events, has handlers
 * often enough to spin all the time, which costs a whole CPU. So a server
 * does not spin unless told to. A client's progress loop handles only the
 * answers to its own calls, and spinning there shortens a call made right
 * after another.
 */
/* The bytes the bulk pool may hold. See defw2_bulk_pool.h. */
static uint64_t bulk_pool_budget(const defw2_config_t *cfg)
{
	int mib = cfg->has_bulk_pool_mib ? cfg->bulk_pool_mib
					 : DEFW2_BULK_POOL_DEFAULT_MIB;

	return (uint64_t)(mib > 0 ? mib : 0) << 20;
}

static int progress_spindown(const defw2_config_t *cfg)
{
	if (cfg->has_progress_spindown)
		return cfg->progress_spindown_ms;
	return cfg->role == DEFW2_ROLE_SERVER ? 0 : -1;
}

static char *margo_json(const struct defw2_rt *rt, const defw2_config_t *cfg,
			const char *dir)
{
	int spindown = progress_spindown(cfg);
	char spin[128] = "";
	char *json;

	if (cfg->margo_config != NULL)
		return read_file(rt, cfg->margo_config);

	json = malloc(DEFW2_JSON_MAX);
	if (json == NULL)
		return NULL;
	if (spindown >= 0)
		snprintf(spin, sizeof(spin), ",\"progress_spindown_msec\":%d",
			 spindown);
	/* Margo's own bound, 100 ms, unless the config gives one. */
	if (cfg->has_progress_timeout)
		snprintf(spin + strlen(spin), sizeof(spin) - strlen(spin),
			 ",\"progress_timeout_ub_msec\":%d",
			 cfg->progress_timeout_ms);
	/*
	 * Margo's own view of every RPC comes from its monitor, which writes
	 * its statistics beside our spans. Margo 0.24 replaced the
	 * breadcrumb profiler the design's telemetry table names, so
	 * enable_profiling alone produces nothing.
	 */
	if (want_margo_monitor(cfg) && dir != NULL)
		snprintf(json, DEFW2_JSON_MAX,
			 "{\"use_progress_thread\":true,"
			 "\"rpc_thread_count\":%d%s,"
			 "\"monitoring\":{\"config\":"
			 "{\"filename_prefix\":\"%.300s/margo-%.150s\","
			 "\"enable_statistics\":true,"
			 "\"pretty_json\":true}}}",
			 handler_threads(rt, cfg), spin, dir, rt->node_name);
	else
		snprintf(json, DEFW2_JSON_MAX,
			 "{\"use_progress_thread\":true,"
			 "\"rpc_thread_count\":%d%s}",
			 handler_threads(rt, cfg), spin);
	return json;
}

static defw2_rc_t record_address(struct defw2_rt *rt)
{
	hg_addr_t self = HG_ADDR_NULL;
	hg_size_t size = 0;
	hg_return_t hret;

	hret = margo_addr_self(rt->mid, &self);
	if (hret != HG_SUCCESS) {
		defw2_log(rt, DEFW2_LOG_ERROR, "margo_addr_self: %s",
			  HG_Error_to_string(hret));
		return DEFW2_ERR_TRANSPORT;
	}
	hret = margo_addr_to_string(rt->mid, NULL, &size, self);
	if (hret == HG_SUCCESS) {
		rt->address = malloc(size);
		if (rt->address == NULL)
			hret = HG_NOMEM;
		else
			hret = margo_addr_to_string(rt->mid, rt->address,
						    &size, self);
	}
	margo_addr_free(rt->mid, self);
	if (hret != HG_SUCCESS) {
		defw2_log(rt, DEFW2_LOG_ERROR, "margo_addr_to_string: %s",
			  HG_Error_to_string(hret));
		return DEFW2_ERR_TRANSPORT;
	}
	return DEFW2_OK;
}

static void record_identity(struct defw2_rt *rt, const defw2_config_t *cfg)
{
	uuid_t raw;

	uuid_generate(raw);
	uuid_unparse_lower(raw, rt->runtime_id);

	rt->pid = (int)getpid();
	if (gethostname(rt->hostname, sizeof(rt->hostname)) != 0)
		snprintf(rt->hostname, sizeof(rt->hostname), "unknown");
	rt->hostname[sizeof(rt->hostname) - 1] = '\0';

	if (cfg->node_name != NULL)
		snprintf(rt->node_name, sizeof(rt->node_name), "%s",
			 cfg->node_name);
	else
		snprintf(rt->node_name, sizeof(rt->node_name), "%.200s-%d",
			 rt->hostname, rt->pid);
}

defw2_rc_t defw2_init(const defw2_config_t *cfg, defw2_rt_t **out)
{
	struct defw2_rt *rt;
	struct margo_init_info args = MARGO_INIT_INFO_INITIALIZER;
	char *json;
	defw2_rc_t rc;

	if (cfg == NULL || out == NULL || cfg->address == NULL)
		return DEFW2_ERR_INVALID;

	rt = calloc(1, sizeof(*rt));
	if (rt == NULL)
		return DEFW2_ERR_NOMEM;
	rt->bulk_pool = defw2_bulk_pool_create(bulk_pool_budget(cfg));
	if (rt->bulk_pool == NULL) {
		free(rt);
		return DEFW2_ERR_NOMEM;
	}
	pthread_mutex_init(&rt->log_lock, NULL);
	pthread_mutex_init(&rt->rpc_lock, NULL);
	rt->role = cfg->role;
	rt->log_level = cfg->log_level;
	rt->profile = cfg->profile;
	defw2_log_open(rt, cfg->log_dir);
	record_identity(rt, cfg);

	json = margo_json(rt, cfg, defw2_telemetry_dir(cfg));
	if (json == NULL) {
		rc = cfg->margo_config ? DEFW2_ERR_CONFIG : DEFW2_ERR_NOMEM;
		goto fail;
	}
	args.json_config = json;
	if (want_margo_monitor(cfg))
		args.monitor = margo_default_monitor;

	/* Server mode listens, which is what a process serving RPCs or
	 * receiving events needs. A pure client does not. */
	rt->mid = margo_init_ext(cfg->address,
				 cfg->role == DEFW2_ROLE_SERVER ?
					 MARGO_SERVER_MODE : MARGO_CLIENT_MODE,
				 &args);
	free(json);
	if (rt->mid == MARGO_INSTANCE_NULL) {
		defw2_log(rt, DEFW2_LOG_ERROR,
			  "margo_init_ext failed for address %s",
			  cfg->address);
		rc = DEFW2_ERR_TRANSPORT;
		goto fail;
	}
	defw2_log_attach_margo(rt);

	rc = record_address(rt);
	if (rc != DEFW2_OK)
		goto fail_margo;

	if (cfg->dirsvc != NULL) {
		rt->dirsvc = strdup(cfg->dirsvc);
		if (rt->dirsvc == NULL) {
			rc = DEFW2_ERR_NOMEM;
			goto fail_margo;
		}
	}

	rc = defw2_telemetry_open(rt, cfg);
	if (rc != DEFW2_OK)
		goto fail_margo;

	/*
	 * Hold the instance, so that Margo finalizing it does not free it.
	 * defw2_finalize releases it once Margo is done. See there for why.
	 */
	margo_instance_ref_incr(rt->mid);

	defw2_log(rt, DEFW2_LOG_MESSAGE,
		  "defw2 %s up as %s at %s, runtime %s, role %s",
		  defw2_version(), rt->node_name, rt->address, rt->runtime_id,
		  rt->role == DEFW2_ROLE_SERVER ? "server" : "client");
	*out = rt;
	return DEFW2_OK;

fail_margo:
	defw2_telemetry_close(rt);
	margo_finalize(rt->mid);
	defw2_telemetry_free(rt);
fail:
	free(rt->address);
	defw2_log_close(rt);
	pthread_mutex_destroy(&rt->rpc_lock);
	pthread_mutex_destroy(&rt->log_lock);
	defw2_bulk_pool_destroy(rt->bulk_pool);
	free(rt);
	return rc;
}

/*
 * margo_finalize waits for handlers that are already running and must not
 * run twice, so the first caller wins and the rest return.
 */
void defw2_runtime_stop(struct defw2_rt *rt)
{
	int idle = 0;

	if (rt == NULL || rt->mid == MARGO_INSTANCE_NULL)
		return;
	if (!__atomic_compare_exchange_n(&rt->stopping, &idle, 1, false,
					 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return;
	margo_finalize(rt->mid);
}

/*
 * Has Margo finished? margo_finalize does nothing while a handler is still
 * running. The last handler to finish runs it instead, from its own ULT, so
 * the call can return long before the instance is finalized.
 */
static bool margo_done(struct defw2_rt *rt)
{
	struct timespec pause = { 0, 1000000 };
	uint64_t deadline = defw2_mono_ns() +
			    (uint64_t)DEFW2_FINALIZE_WAIT_MS * 1000000ull;
	bool done = false;

	while (margo_instance_is_finalized(rt->mid, &done) == HG_SUCCESS &&
	       !done) {
		if (defw2_mono_ns() > deadline)
			return false;
		nanosleep(&pause, NULL);
	}
	return done;
}

/* Runs once in each stream's pool, which is what ends the stream's wait. */
static void wake(void *arg)
{
	(void)arg;
}

/*
 * Ask each of Margo's execution streams to stop, and wake it, so that they
 * all stop at once.
 *
 * margo_instance_release joins Margo's streams one after another, and a
 * join only sets a request on the stream's scheduler. Margo's schedulers
 * are Argobots' basic_wait, which waits on an empty pool for up to 0.1 s at
 * a time and reads the request only between waits. So each join waited for
 * its stream's next timeout: about 100 ms a stream, which is 100 ms for a
 * client's one stream and 300 ms for a server's three, however little the
 * process did. Margo is done by now and no handler is left, so every stream
 * is idle. A stream told to finish stops once its pools are empty, and
 * something pushed into a pool ends the wait at once. The joins then find
 * the streams stopped. A stream that misses the wake, by taking the push
 * before it waits, stops at its next timeout, as it did before.
 *
 * The primary stream is the caller's own, and Margo does not join it.
 */
static ABT_sched stream_sched(struct defw2_rt *rt, size_t i)
{
	struct margo_xstream_info stream;
	ABT_bool primary = ABT_TRUE;
	ABT_sched sched = ABT_SCHED_NULL;

	if (margo_find_xstream_by_index(rt->mid, (uint32_t)i, &stream) !=
		    HG_SUCCESS ||
	    ABT_xstream_is_primary(stream.xstream, &primary) != ABT_SUCCESS ||
	    primary ||
	    ABT_xstream_get_main_sched(stream.xstream, &sched) != ABT_SUCCESS)
		return ABT_SCHED_NULL;
	return sched;
}

static void streams_finish(struct defw2_rt *rt)
{
	size_t i, count = margo_get_num_xstreams(rt->mid);

	/*
	 * Every stream is told first and woken after, because streams can
	 * share a pool, as a server's handler streams do: a stream woken
	 * before the others were told would take their wakes.
	 */
	for (i = 0; i < count; i++) {
		ABT_sched sched = stream_sched(rt, i);

		if (sched != ABT_SCHED_NULL)
			ABT_sched_finish(sched);
	}
	for (i = 0; i < count; i++) {
		ABT_pool pools[DEFW2_STREAM_POOLS_MAX];
		ABT_sched sched = stream_sched(rt, i);
		int n = 0, p;

		if (sched == ABT_SCHED_NULL ||
		    ABT_sched_get_num_pools(sched, &n) != ABT_SUCCESS)
			continue;
		if (n > DEFW2_STREAM_POOLS_MAX)
			n = DEFW2_STREAM_POOLS_MAX;
		if (n < 1 || ABT_sched_get_pools(sched, n, 0, pools) !=
			     ABT_SUCCESS)
			continue;
		for (p = 0; p < n; p++)
			ABT_thread_create(pools[p], wake, NULL,
					  ABT_THREAD_ATTR_NULL, NULL);
	}
}

void defw2_finalize(defw2_rt_t *rt)
{
	int i;

	if (rt == NULL)
		return;

	defw2_log(rt, DEFW2_LOG_MESSAGE, "defw2 down, runtime %s",
		  rt->runtime_id);
	/*
	 * The spans so far are written before the network goes away, so a run
	 * that then hangs in margo_finalize still leaves them behind. A
	 * handler can still end a span until Margo has stopped, such as an
	 * event sink's, which its caller may already have, so the recorder
	 * closes only then and writes those too.
	 */
	defw2_telemetry_flush(rt);
	defw2_runtime_stop(rt);
	/*
	 * Nothing is freed until Margo is done, which is when its last handler
	 * has finished, because a handler still running can reach this
	 * runtime. An event sink's handler read it after the free before this
	 * waited. A handler that never finishes leaves the runtime allocated
	 * rather than freed under it, and ends its span unrecorded.
	 */
	if (!margo_done(rt)) {
		defw2_telemetry_close(rt);
		defw2_log(rt, DEFW2_LOG_ERROR,
			  "Margo still had a handler running after %d ms, so "
			  "the runtime is left allocated",
			  DEFW2_FINALIZE_WAIT_MS);
		return;
	}
	defw2_telemetry_close(rt);
	/* No handler is left to return a buffer, and Margo can still free
	 * the handles until the instance is released. */
	defw2_bulk_pool_drain(rt);
	streams_finish(rt);
	margo_instance_release(rt->mid);
	rt->mid = MARGO_INSTANCE_NULL;
	defw2_telemetry_free(rt);
	free(rt->address);
	free(rt->dirsvc);
	for (i = 0; i < rt->rpc_cached; i++)
		free(rt->rpc_cache[i].name);
	defw2_log_close(rt);
	pthread_mutex_destroy(&rt->rpc_lock);
	pthread_mutex_destroy(&rt->log_lock);
	defw2_bulk_pool_destroy(rt->bulk_pool);
	free(rt);
}

const char *defw2_runtime_id(const defw2_rt_t *rt)
{
	return rt ? rt->runtime_id : NULL;
}

const char *defw2_address(const defw2_rt_t *rt)
{
	return rt ? rt->address : NULL;
}

const char *defw2_node_name(const defw2_rt_t *rt)
{
	return rt ? rt->node_name : NULL;
}

const char *defw2_dirsvc(const defw2_rt_t *rt)
{
	return rt ? rt->dirsvc : NULL;
}

const char *defw2_hostname(const defw2_rt_t *rt)
{
	return rt ? rt->hostname : NULL;
}

int defw2_pid(const defw2_rt_t *rt)
{
	return rt ? rt->pid : 0;
}

defw2_role_t defw2_role(const defw2_rt_t *rt)
{
	return rt ? rt->role : DEFW2_ROLE_CLIENT;
}

void defw2_status_free(defw2_status_t *status)
{
	if (status == NULL)
		return;
	free(status->message);
	status->message = NULL;
	status->code = 0;
	status->category = DEFW2_CAT_OK;
}

const char *defw2_category_name(uint32_t category)
{
	switch (category) {
	case DEFW2_CAT_OK:
		return "ok";
	case DEFW2_CAT_TRANSPORT:
		return "transport";
	case DEFW2_CAT_TIMEOUT:
		return "timeout";
	case DEFW2_CAT_CANCELLED:
		return "cancelled";
	case DEFW2_CAT_NOT_FOUND:
		return "not-found";
	case DEFW2_CAT_VERSION_MISMATCH:
		return "version-mismatch";
	case DEFW2_CAT_INVALID_ARGUMENT:
		return "invalid-argument";
	case DEFW2_CAT_INVALID_RESERVATION:
		return "invalid-reservation";
	case DEFW2_CAT_INSUFFICIENT_ALLOWANCE:
		return "insufficient-allowance";
	case DEFW2_CAT_PENDING_CAPACITY:
		return "pending-capacity";
	case DEFW2_CAT_POLICY_DELAYED:
		return "policy-delayed";
	case DEFW2_CAT_EXPIRED_RESERVATION:
		return "expired-reservation";
	case DEFW2_CAT_SCHEDULER_FAILURE:
		return "scheduler-failure";
	case DEFW2_CAT_PROVIDER_FAILURE:
		return "provider-failure";
	default:
		return "unknown";
	}
}

const char *defw2_strerror(defw2_rc_t rc)
{
	switch (rc) {
	case DEFW2_OK:
		return "ok";
	case DEFW2_ERR_INVALID:
		return "invalid argument";
	case DEFW2_ERR_NOMEM:
		return "out of memory";
	case DEFW2_ERR_CONFIG:
		return "bad configuration";
	case DEFW2_ERR_TRANSPORT:
		return "transport failure";
	case DEFW2_ERR_TIMEOUT:
		return "timed out";
	case DEFW2_ERR_CANCELLED:
		return "cancelled";
	case DEFW2_ERR_NOT_FOUND:
		return "not found";
	case DEFW2_ERR_VERSION:
		return "version mismatch";
	case DEFW2_ERR_INTERNAL:
		return "internal error";
	case DEFW2_ERR_BUSY:
		return "at capacity";
	default:
		return "unknown error";
	}
}

const char *defw2_version(void)
{
	return DEFW2_VERSION_STRING;
}
