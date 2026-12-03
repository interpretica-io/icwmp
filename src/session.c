/*
 * session.c - API for CWMP Session
 *
 * Copyright (C) 2021-2022, IOPSYS Software Solutions AB.
 *
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 * See LICENSE file for license related information.
 *
 */

#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <mxml.h>

#include "common.h"
#include "session.h"
#include "config.h"
#include "event.h"
#include "rpc.h"
#include "backupSession.h"
#include "heartbeat.h"
#include "http.h"
#include "download.h"
#include "upload.h"
#include "xml.h"
#include "log.h"
#include "notifications.h"
#include "ssl_utils.h"
#include "cwmp_event.h"
#include "diagnostic.h"
#include "heartbeat.h"
#include "sched_inform.h"
#include "cwmp_du_state.h"
#include "cwmp_http.h"
#include "uci_utils.h"
#include "ubus_utils.h"

static struct rpc *cwmp_add_session_rpc_acs_head(int type);
static int cwmp_session_rpc_destructor(struct rpc *rpc);
static void cwmp_schedule_session(struct uloop_timeout *timeout);
static void cwmp_schedule_throttle_session(struct uloop_timeout *timeout  __attribute__((unused)));
static void set_cwmp_session_status(int status, int retry_time);
static int cwmp_schedule_rpc(void);
static void cwmp_periodic_session_timer(struct uloop_timeout *timeout);

struct uloop_timeout session_timer = { .cb = cwmp_schedule_session };
struct uloop_timeout periodic_session_timer = { .cb = cwmp_periodic_session_timer };
struct uloop_timeout retry_session_timer = { .cb = cwmp_schedule_session };
struct uloop_timeout throttle_session_timer = { .cb = cwmp_schedule_throttle_session };

unsigned int end_session_flag = 0;
struct list_head *modified_uci_list = NULL;

int create_cwmp_session_structure()
{
	cwmp_ctx.session = calloc(1, sizeof(struct session));
	if (cwmp_ctx.session == NULL)
		return CWMP_GEN_ERR;
	INIT_LIST_HEAD(&(cwmp_ctx.session->events));
	INIT_LIST_HEAD(&(cwmp_ctx.session->head_rpc_acs));
	cwmp_ctx.session->session_status.is_heartbeat = false;
	cwmp_ctx.session->session_status.next_heartbeat = false;
	return CWMP_OK;
}

int cwmp_session_init()
{
	struct rpc *rpc_acs;

	cwmp_ctx.cwmp_cr_event = 0;

	/*
	 * Set Required methods as initial value of
	 */
	if (cwmp_ctx.conf.acs_getrpc) {
		rpc_acs = cwmp_add_session_rpc_acs_head(RPC_ACS_GET_RPC_METHODS);
		if (rpc_acs == NULL)
			return CWMP_GEN_ERR;
	}

	rpc_acs = cwmp_add_session_rpc_acs_head(RPC_ACS_INFORM);
	if (rpc_acs == NULL)
		return CWMP_GEN_ERR;

	modified_uci_list = (struct list_head *)malloc(sizeof(struct list_head));
	if (modified_uci_list == NULL)
		return CWMP_GEN_ERR;

	INIT_LIST_HEAD(modified_uci_list);

	cwmp_ctx.session->rpc_cpe = NULL;

	set_cwmp_session_status(SESSION_RUNNING, 0);
	return CWMP_OK;
}

int clean_cwmp_session_structure()
{
	FREE(cwmp_ctx.session);
	return 0;
}

int cwmp_session_rpc_destructor(struct rpc *rpc)
{
	if (rpc == NULL)
		return CWMP_GEN_ERR;
	list_del(&(rpc->list));
	free(rpc);
	return CWMP_OK;
}

static int cwmp_rpc_cpe_handle_message(struct rpc *rpc_cpe)
{
	if (xml_prepare_msg_out())
		return -1;
	if (rpc_cpe_methods[rpc_cpe->type].handler(rpc_cpe))
		return -1;
	if (xml_set_cwmp_id_rpc_cpe())
		return -1;

	return 0;
}

int cwmp_schedule_rpc()
{
	struct list_head *ilist;
	struct rpc *rpc_acs;

	if (icwmp_http_client_init()) {
		CWMP_LOG(INFO, "Initializing http client failed");
		goto retry;
	}

	while (1) {
		list_for_each (ilist, &(cwmp_ctx.session->head_rpc_acs)) {
			rpc_acs = list_entry(ilist, struct rpc, list);
			if (rpc_acs_methods[rpc_acs->type].acs_support == RPC_ACS_NOT_SUPPORT) {
				CWMP_LOG(WARNING, "The RPC method %s is not included in the RPCs list supported by the ACS", rpc_acs_methods[rpc_acs->type].name);
				// Step back before the free, as below, so the loop never reads the freed node
				ilist = ilist->prev;
				if (rpc_acs_methods[rpc_acs->type].extra_clean != NULL)
					rpc_acs_methods[rpc_acs->type].extra_clean(rpc_acs);
				cwmp_session_rpc_destructor(rpc_acs);
				continue;
			}
			if (!rpc_acs->type)
				goto retry;

			CWMP_LOG(INFO, "Preparing the %s RPC message to send to the ACS", rpc_acs_methods[rpc_acs->type].name);
			if (rpc_acs_methods[rpc_acs->type].prepare_message(rpc_acs))
				goto retry;

			if (xml_set_cwmp_id())
				goto retry;

			CWMP_LOG(INFO, "Send the %s RPC message to the ACS", rpc_acs_methods[rpc_acs->type].name);
			if (xml_send_message(rpc_acs))
				goto retry;

			CWMP_LOG(INFO, "Get the %sResponse message from the ACS", rpc_acs_methods[rpc_acs->type].name);
			if (rpc_acs_methods[rpc_acs->type].parse_response) {
				if (rpc_acs_methods[rpc_acs->type].parse_response(rpc_acs))
					goto retry;
			}

			ilist = ilist->prev;
			if (rpc_acs_methods[rpc_acs->type].extra_clean != NULL)
				rpc_acs_methods[rpc_acs->type].extra_clean(rpc_acs);
			cwmp_session_rpc_destructor(rpc_acs);
			MXML_DELETE(cwmp_ctx.session->tree_in);
			MXML_DELETE(cwmp_ctx.session->tree_out);
			if (cwmp_ctx.session->hold_request)
				break;
		}

		CWMP_LOG(INFO, "Send empty message to the ACS");
		if (xml_send_message(NULL))
			goto retry;
		if (!cwmp_ctx.session->tree_in)
			goto next;

		CWMP_LOG(INFO, "Receive request from the ACS");
		if (xml_handle_message())
			goto retry;

		while (cwmp_ctx.session->rpc_cpe) {
			CWMP_LOG(INFO, "Preparing the %s%s message", rpc_cpe_methods[cwmp_ctx.session->rpc_cpe->type].name, (cwmp_ctx.session->rpc_cpe->type != RPC_CPE_FAULT) ? "Response" : "");
			if (cwmp_rpc_cpe_handle_message(cwmp_ctx.session->rpc_cpe))
				goto retry;
			MXML_DELETE(cwmp_ctx.session->tree_in);

			CWMP_LOG(INFO, "Send the %s%s message to the ACS", rpc_cpe_methods[cwmp_ctx.session->rpc_cpe->type].name, (cwmp_ctx.session->rpc_cpe->type != RPC_CPE_FAULT) ? "Response" : "");
			if (xml_send_message(cwmp_ctx.session->rpc_cpe))
				goto retry;
			MXML_DELETE(cwmp_ctx.session->tree_out);
			FREE(cwmp_ctx.session->rpc_cpe);

			if (!cwmp_ctx.session->tree_in)
				break;

			CWMP_LOG(INFO, "Receive request from the ACS");
			if (xml_handle_message())
				goto retry;
		}

	next:
		if (cwmp_ctx.session->head_rpc_acs.next == &(cwmp_ctx.session->head_rpc_acs))
			break;
		MXML_DELETE(cwmp_ctx.session->tree_in);
		MXML_DELETE(cwmp_ctx.session->tree_out);
	}

	cwmp_ctx.session->error = CWMP_OK;
	goto end;

retry:
	CWMP_LOG(INFO, "RPC Failed");
	cwmp_ctx.session->error = CWMP_RETRY_SESSION;
	event_remove_noretry_event_container();

end:
	MXML_DELETE(cwmp_ctx.session->tree_in);
	MXML_DELETE(cwmp_ctx.session->tree_out);
	icwmp_http_client_exit();
	xml_exit();
	return cwmp_ctx.session->error;
}

static int cwmp_get_retry_interval(void)
{
	unsigned int retry_count = 0;
	double min = 0;
	double max = 0;
	int m = cwmp_ctx.conf.retry_min_wait_interval;
	int k = cwmp_ctx.conf.retry_interval_multiplier;
	int exp = cwmp_ctx.retry_count_session;

	if (exp == 0)
		return MAX_INT32;

	if (exp > 10)
		exp = 10;

	min = pow(((double)k / 1000), (double)(exp - 1)) * m;
	max = pow(((double)k / 1000), (double)exp) * m;

	// Keep the interval within int, the conversions below would overflow otherwise
	if (max > INT_MAX)
		max = INT_MAX;
	if (min > max)
		min = max;

	char *rand = generate_random_string(4);
	if (rand) {
		unsigned int dividend = (unsigned int)strtoul(rand, NULL, 16);
		retry_count = dividend % ((unsigned int)max + 1 - (unsigned int)min) + (unsigned int)min;
		free(rand);
	}

	return (retry_count);
}

static void set_cwmp_session_status_state(int status)
{
	const char *state = NULL;

	// Create sess_status config section
	set_uci_path_value(VARSTATE_CONFIG, "icwmp.sess_status", "sess_status");

	switch (status) {
	case SESSION_WAITING:
		state = "waiting";
		break;
	case SESSION_RUNNING:
		state = "running";
		break;
	case SESSION_FAILURE:
		state = "failure";
		break;
	case SESSION_SUCCESS:
		state = "success";
		break;
	}

	set_uci_path_value(VARSTATE_CONFIG, "icwmp.sess_status.current_status", state ? state : "N/A");
}

void set_cwmp_session_status(int status, int retry_time)
{
	cwmp_ctx.session->session_status.last_status = status;
	set_cwmp_session_status_state(status);

	if (status == SESSION_SUCCESS) {
		cwmp_ctx.session->session_status.last_end_time = time(NULL);
		cwmp_ctx.session->session_status.next_retry = 0;
		cwmp_ctx.session->session_status.success_session++;
	} else if (status == SESSION_RUNNING) {
		cwmp_ctx.session->session_status.last_end_time = 0;
		cwmp_ctx.session->session_status.next_retry = 0;
		cwmp_ctx.session->session_status.last_start_time = time(NULL);
	} else {
		cwmp_ctx.session->session_status.last_end_time = time(NULL);
		cwmp_ctx.session->session_status.next_retry = time(NULL) + retry_time;
		cwmp_ctx.session->session_status.failure_session++;
	}
}

void rpc_exit()
{
	if (cwmp_ctx.session == NULL)
		return;

	if (!list_empty(&(cwmp_ctx.session->head_rpc_acs))) {
		while (cwmp_ctx.session->head_rpc_acs.next != &(cwmp_ctx.session->head_rpc_acs)) {
			struct rpc *rpc = list_entry(cwmp_ctx.session->head_rpc_acs.next, struct rpc, list);
			if (!rpc)
				break;
			if (rpc_acs_methods[rpc->type].extra_clean != NULL)
				rpc_acs_methods[rpc->type].extra_clean(rpc);
			cwmp_session_rpc_destructor(rpc);
		}
	}
	FREE(cwmp_ctx.session->rpc_cpe);
}

void remove_inform_getrpc()
{
	if (cwmp_ctx.session == NULL)
		return;

	if (!list_empty(&(cwmp_ctx.session->head_rpc_acs))) {
		struct list_head *ilist, *q;

		list_for_each_safe (ilist, q, &(cwmp_ctx.session->head_rpc_acs)) {
			struct rpc *rpc = list_entry(ilist, struct rpc, list);
			if (!rpc)
				break;

			if (rpc->type == RPC_ACS_GET_RPC_METHODS || rpc->type == RPC_ACS_INFORM) {
				if (rpc_acs_methods[rpc->type].extra_clean != NULL)
					rpc_acs_methods[rpc->type].extra_clean(rpc);
				cwmp_session_rpc_destructor(rpc);
			}
		}
	}
	FREE(cwmp_ctx.session->rpc_cpe);
}

static void schedule_session_retry(void)
{
	cwmp_ctx.retry_count_session++;
	int t = cwmp_get_retry_interval();
	CWMP_LOG(INFO, "Retry session, retry count = %d, retry in %ds", cwmp_ctx.retry_count_session, t);
	trigger_periodic_notify_check();

	if (!cwmp_ctx.session->session_status.is_heartbeat) {
		set_cwmp_session_status(SESSION_FAILURE, t);
		cwmp_uloop_timeout_set_sec(&retry_session_timer, t);
	} else {
		uloop_timeout_cancel(&heartbeat_session_timer);
		cwmp_uloop_timeout_set_sec(&heartbeat_session_timer, t);
	}
}

void start_cwmp_session(void)
{
	int error;

	uloop_timeout_cancel(&check_notify_timer);
	if (cwmp_session_init() != CWMP_OK) {
		CWMP_LOG(ERROR, "Not able to init a CWMP session");
		schedule_session_retry();
		return;
	}

	if (cwmp_ctx.session->session_status.last_status == SESSION_FAILURE ||
	    CWMP_STRLEN(cwmp_ctx.net.l3_device) == 0) {
		cwmp_config_load();
	}

	if (is_ipv6_status_changed()) {
		if (icwmp_check_http_connection() != CWMP_OK) {
			CWMP_LOG(INFO, "Failed to check http connection");
			/* clear inform and getrpc method from rpc list.
			 * These will be added in next session init */
			remove_inform_getrpc();
			schedule_session_retry();
			return;
		}
	}

	/*
	 * Value changes
	 */
	if (!cwmp_ctx.session->session_status.is_heartbeat) {
		if (file_exists(CWMP_NOTIFICATION_DB)) {
			int is_notify = 0;

			if (!event_exist_in_list(EVENT_IDX_4VALUE_CHANGE))
				is_notify = check_value_change();

			if (is_notify > 0)
				cwmp_ctx.custom_notify_active = false;
		}

		if (!file_exists(CWMP_NOTIFICATION_DB) || cwmp_ctx.custom_notify_active) {
			cwmp_ctx.custom_notify_active = false;
			cwmp_update_enabled_notify_file();
		}

		cwmp_prepare_value_change();
		clean_list_value_change();
	}
	/*
	 * Start session
	 */

	CWMP_LOG(INFO, "Start session");

	// Send session start event
	icwmp_ubus_send_event("icwmp.session", "{\"status\":\"start\"}");

	error = cwmp_schedule_rpc();
	if (error != CWMP_OK) {
		CWMP_LOG(ERROR, "CWMP session error: %d", error);
	}

	/*
	 * End session
	 */
	CWMP_LOG(INFO, "End session");

	if (cwmp_ctx.session->error == CWMP_RETRY_SESSION && (!list_empty(&(cwmp_ctx.session->events)) || (list_empty(&(cwmp_ctx.session->events)) && cwmp_ctx.cwmp_cr_event == 0))) { //CWMP Retry session
		// clear inform and getrpc method from rpc list. These will be added in next session init
		remove_inform_getrpc();
		schedule_session_retry();
	} else {
		save_acs_bkp_config();
		if (!cwmp_ctx.session->session_status.is_heartbeat) {
			cwmp_remove_all_session_events();
		} else {
			remove_single_event(EVENT_IDX_14HEARTBEAT);
		}

		// clear all rpc from lists if exist any
		rpc_exit();
		cwmp_ctx.retry_count_session = 0;
		set_cwmp_session_status(SESSION_SUCCESS, 0);

#ifdef PERSIST_BACKUP_SESSION_EVENTS
		// session ended successfully so store next session events in persistent
		// storage to avoid loss of events over power cycle
		if (file_exists(CWMP_BKP_FILE)) {
			CWMP_LOG(DEBUG, "Copied events backup file to persistent storage");
			copy_file(CWMP_BKP_FILE, CWMP_BKP_FILE_PERSISTENT);
		}
#endif
		if (file_exists(CWMP_BOOT_MARKER) == false) {
			CWMP_LOG(DEBUG, "Create boot marker file");
			// cppcheck-suppress cert-MSC24-C
			FILE *marker_fp = fopen(CWMP_BOOT_MARKER, "w");
			if (marker_fp) {
				fclose(marker_fp);
			}
		}

		if (cwmp_ctx.throttle_session_triggered == true) {
			cwmp_ctx.throttle_session_triggered = false;
			if (!cwmp_ctx.throttle_session) {
				uloop_timeout_cancel(&throttle_session_timer);
			} else {
				cwmp_ctx.throttle_session = false;
			}
		}
	}
	run_session_end_func();
	icwmp_cleanmem();

	if (cwmp_ctx.acs_changed) {
		CWMP_LOG(INFO, "%s: Schedule session with new ACS since URL changed", __func__);
		uloop_timeout_cancel(&heartbeat_session_timer);
		cwmp_ctx.session->session_status.next_heartbeat = true;
		cwmp_ctx.session->session_status.is_heartbeat = false;
		cwmp_ctx.retry_count_session = 0;
		trigger_cwmp_session_timer();
		cwmp_ctx.acs_changed = false;
		return;
	}

	CWMP_LOG(INFO, "Waiting the next session");
	if (cwmp_ctx.session->session_status.next_heartbeat && (cwmp_ctx.session->session_status.last_status == SESSION_SUCCESS)) {
		cwmp_ctx.session->session_status.next_heartbeat = false;
		uloop_timeout_cancel(&heartbeat_session_timer);
		uloop_timeout_set(&heartbeat_session_timer, 1000);

	} else {
		cwmp_ctx.session->session_status.is_heartbeat = false;
		trigger_periodic_notify_check();
	}
}

void trigger_cwmp_session_timer()
{
	uloop_timeout_cancel(&retry_session_timer);
	uloop_timeout_set(&session_timer, 500);
}

void trigger_cwmp_throttle_session_timer(unsigned int delay)
{
	uloop_timeout_cancel(&retry_session_timer);
	if (delay == 0)
		uloop_timeout_set(&throttle_session_timer, 10);
	else
		cwmp_uloop_timeout_set_sec(&throttle_session_timer, delay);
}

void cwmp_schedule_session(struct uloop_timeout *timeout  __attribute__((unused)))
{
	cwmp_ctx.throttle_session = false;
	start_cwmp_session();
}


void cwmp_schedule_throttle_session(struct uloop_timeout *timeout  __attribute__((unused)))
{
	cwmp_ctx.throttle_session = true;
	start_cwmp_session();
}

void trigger_cwmp_session_timer_with_event(struct uloop_timeout *timeout)
{
	uloop_timeout_cancel(&retry_session_timer);
	uloop_timeout_cancel(timeout);
	uloop_timeout_set(timeout, 10);
}

void cwmp_schedule_session_with_event(struct uloop_timeout *timeout)
{
	struct session_timer_event *session_event = container_of(timeout, struct session_timer_event, session_timer_evt);
	if (session_event == NULL) {
		CWMP_LOG(ERROR, "session %s: session_event is null", __FUNCTION__);
		return;
	}
	FREE(global_session_event);
	global_session_event = session_event;
	if (session_event->event == TransferClt_Evt) {
		struct transfer_complete *ptransfer_complete = (struct transfer_complete *)session_event->extra_data;
		cwmp_root_cause_transfer_complete(ptransfer_complete);
#ifdef ICWMP_ENABLE_SMM_SUPPORT
	} else if (session_event->event == CDU_Evt) {
		struct du_state_change_complete *pdu_state_change_complete = (struct du_state_change_complete *)session_event->extra_data;
		cwmp_root_cause_changedustate_complete(pdu_state_change_complete);
#endif
	} else if (session_event->event == Schedule_Inform_Evt) {
		int id = (int)(intptr_t)session_event->extra_data;
		struct schedule_inform *schedule_inform = get_schedule_inform_by_id(id);

		if (schedule_inform != NULL)
			cwmp_root_cause_schedule_inform(schedule_inform);
		else
			CWMP_LOG(INFO, "ScheduleInform %d was removed before its session", id);
	} else if (session_event->event == EVENT_IDX_14HEARTBEAT) {
		cwmp_ctx.session->session_status.next_heartbeat = false;
		cwmp_ctx.session->session_status.is_heartbeat = true;
		cwmp_add_event_container(EVENT_IDX_14HEARTBEAT, "");
		start_cwmp_session();
		return;
	} else if (session_event->event == EVENT_IDX_10AUTONOMOUS_TRANSFER_COMPLETE) {
		auto_transfer_complete *auto_trnsfr_complete = (auto_transfer_complete *)session_event->extra_data;
		cwmp_root_cause_autonomous_transfer_complete(auto_trnsfr_complete);
#ifdef ICWMP_ENABLE_SMM_SUPPORT
	} else if (session_event->event == EVENT_IDX_12AUTONOMOUS_DU_STATE_CHANGE_COMPLETE) {
		auto_du_state_change_compl *data = (auto_du_state_change_compl *)session_event->extra_data;
		cwmp_root_cause_autonomous_cdu_complete(data);
#endif
	} else if (session_event->event >= 0) {
		struct event_container *event_container = NULL;
		event_container = cwmp_add_event_container(session_event->event, "");
		if (event_container == NULL) {
			CWMP_LOG(ERROR, "Not able to add the event %s for the new session", EVENT_CONST[session_event->event].CODE);
		}
		session_event->event = -1;
		cwmp_save_event_container(event_container);
	}

	trigger_cwmp_session_timer();
}

static void cwmp_periodic_session_timer(struct uloop_timeout *timeout  __attribute__((unused)))
{
	if (cwmp_ctx.conf.periodic_enable && cwmp_ctx.conf.period > 0) {
		cwmp_ctx.session->session_status.next_periodic = time(NULL) + cwmp_ctx.conf.period;
		cwmp_uloop_timeout_set_sec(&periodic_session_timer, cwmp_ctx.conf.period);
	}
	if (cwmp_ctx.conf.periodic_enable) {
		struct session_timer_event *periodic_inform_event = calloc(1, sizeof(struct session_timer_event));

		periodic_inform_event->session_timer_evt.cb = cwmp_schedule_session_with_event;
		periodic_inform_event->event = EVENT_IDX_2PERIODIC;
		trigger_cwmp_session_timer_with_event(&periodic_inform_event->session_timer_evt);
	}
}

long int cwmp_periodic_session_time(void)
{
	long int delta_time;
	long int periodic_time;

	delta_time = time(NULL) - cwmp_ctx.conf.time;
	if(delta_time > 0)
		periodic_time = cwmp_ctx.conf.period - (delta_time % cwmp_ctx.conf.period);
	else
		periodic_time = (-delta_time) % cwmp_ctx.conf.period;

	cwmp_ctx.session->session_status.next_periodic = time(NULL) + periodic_time;
	return  periodic_time;
}

void initiate_cwmp_periodic_session_feature()
{
	uloop_timeout_cancel(&periodic_session_timer);
	if (cwmp_ctx.conf.periodic_enable && cwmp_ctx.conf.period > 0) {
		if (cwmp_ctx.conf.time > 0){
			CWMP_LOG(INFO, "Init periodic inform: periodic_inform time = %ld, interval = %d", cwmp_ctx.conf.time, cwmp_ctx.conf.period);
			cwmp_uloop_timeout_set_sec(&periodic_session_timer, cwmp_periodic_session_time());
		} else {
			CWMP_LOG(INFO, "Init periodic inform: interval = %d", cwmp_ctx.conf.period);
			cwmp_ctx.session->session_status.next_periodic = time(NULL) + cwmp_ctx.conf.period;
			cwmp_uloop_timeout_set_sec(&periodic_session_timer, cwmp_ctx.conf.period);
		}
	}
}

void reinit_cwmp_periodic_session_feature()
{
	if (cwmp_ctx.conf.periodic_enable) {
		if (!cwmp_ctx.prev_periodic_enable || (cwmp_ctx.prev_periodic_interval != cwmp_ctx.conf.period) || (cwmp_ctx.prev_periodic_time != cwmp_ctx.conf.time)) {
			uloop_timeout_cancel(&periodic_session_timer);
			if ((cwmp_ctx.prev_periodic_time != cwmp_ctx.conf.time) && cwmp_ctx.conf.time > 0)
				cwmp_uloop_timeout_set_sec(&periodic_session_timer, cwmp_periodic_session_time());
			else
				cwmp_uloop_timeout_set_sec(&periodic_session_timer, cwmp_ctx.conf.period);
		}
	} else
		uloop_timeout_cancel(&periodic_session_timer);

	cwmp_ctx.prev_periodic_enable = cwmp_ctx.conf.periodic_enable;
	cwmp_ctx.prev_periodic_interval = cwmp_ctx.conf.period;
	cwmp_ctx.prev_periodic_time = cwmp_ctx.conf.time;
}

struct rpc *build_sessin_rcp_cpe(int type)
{
	struct rpc *rpc_cpe;

	rpc_cpe = calloc(1, sizeof(struct rpc));
	if (rpc_cpe == NULL) {
		return NULL;
	}
	rpc_cpe->type = type;
	return rpc_cpe;
}

struct rpc *cwmp_add_session_rpc_acs(int type)
{
	struct rpc *rpc_acs;
	rpc_acs = calloc(1, sizeof(struct rpc));
	if (rpc_acs == NULL) {
		return NULL;
	}
	rpc_acs->type = type;
	list_add_tail(&(rpc_acs->list), &(cwmp_ctx.session->head_rpc_acs));
	return rpc_acs;
}

int cwmp_apply_acs_changes(void)
{
	int error;

	cwmp_config_reload();

	if ((error = cwmp_root_cause_events()))
		return error;

	return CWMP_OK;
}

struct rpc *cwmp_add_session_rpc_acs_head(int type)
{
	struct rpc *rpc_acs;

	rpc_acs = calloc(1, sizeof(struct rpc));
	if (rpc_acs == NULL) {
		return NULL;
	}
	rpc_acs->type = type;
	list_add(&(rpc_acs->list), &(cwmp_ctx.session->head_rpc_acs));
	return rpc_acs;
}

void cwmp_set_end_session(unsigned int flag)
{
	end_session_flag |= flag;
}

void cwmp_clear_end_session(unsigned int flag)
{
	end_session_flag &= ~(flag);
}

/* Runs whichever diagnostics are armed and clears them. Split out of
 * run_session_end_func so a request arriving over ubus can run them alone,
 * without the session teardown the rest of that function does. */
void run_end_session_diagnostics(void)
{
	if (end_session_flag & END_SESSION_NSLOOKUP_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing nslookupdiagnostic: end session request");
		cwmp_nslookup_diagnostics();
		cwmp_clear_end_session(END_SESSION_NSLOOKUP_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_TRACEROUTE_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing traceroutediagnostic: end session request");
		cwmp_traceroute_diagnostics();
		cwmp_clear_end_session(END_SESSION_TRACEROUTE_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_UDPECHO_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing udpechodiagnostic: end session request");
		cwmp_udp_echo_diagnostics();
		cwmp_clear_end_session(END_SESSION_UDPECHO_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_SERVERSELECTION_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing serverselectiondiagnostic: end session request");
		cwmp_serverselection_diagnostics();
		cwmp_clear_end_session(END_SESSION_SERVERSELECTION_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_IPPING_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing ippingdiagnostic: end session request");
		cwmp_ip_ping_diagnostics();
		cwmp_clear_end_session(END_SESSION_IPPING_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_DOWNLOAD_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing download diagnostic: end session request");
		cwmp_download_diagnostics();
		cwmp_clear_end_session(END_SESSION_DOWNLOAD_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_UPLOAD_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing upload diagnostic: end session request");
		cwmp_upload_diagnostics();
		cwmp_clear_end_session(END_SESSION_UPLOAD_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_NEIGBORING_WIFI_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing wifi neighboring diagnostic: end session request");
		cwmp_wifi_neighboring__diagnostics();
		cwmp_clear_end_session(END_SESSION_NEIGBORING_WIFI_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_IPLAYERCAPACITY_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing IP layer capacity diagnostic: end session request");
		cwmp_ip_layer_capacity_diagnostics();
		cwmp_clear_end_session(END_SESSION_IPLAYERCAPACITY_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_PACKETCAPTURE_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing packet capture diagnostic: end session request");
		cwmp_packet_capture_diagnostics();
		cwmp_clear_end_session(END_SESSION_PACKETCAPTURE_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_SELFTEST_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing self test diagnostic: end session request");
		cwmp_selftest_diagnostics();
		cwmp_clear_end_session(END_SESSION_SELFTEST_DIAGNOSTIC);
	}

	if (end_session_flag & END_SESSION_ATM_F5_LOOPBACK_DIAGNOSTIC) {
		CWMP_LOG(INFO, "Executing ATM F5 loopback diagnostic: end session request");
		cwmp_atm_f5_loopback_diagnostics();
		cwmp_clear_end_session(END_SESSION_ATM_F5_LOOPBACK_DIAGNOSTIC);
	}
}

int run_session_end_func(void)
{
	CWMP_LOG(INFO, "Handling end session with: (%u)", end_session_flag);

	// Send session end event
	icwmp_ubus_send_event("icwmp.session", "{\"status\":\"end\"}");

	if (end_session_flag & END_SESSION_RESTART_SERVICES) {
		CWMP_LOG(INFO, "Restart modified services");
		icwmp_restart_services(RELOAD_END_SESSION, true, true);
	}

	if (cwmp_apply_acs_changes() != CWMP_OK) {
		CWMP_LOG(ERROR, "config reload failed at session end");
	}

	if (cwmp_ctx.cr_ip_port_change == true) {
		CWMP_LOG(INFO, "Allowed CR IPs are changed");
		apply_allowed_cr_ip_port();
		cwmp_ctx.cr_ip_port_change = false;
	}

	reinit_cwmp_periodic_session_feature();
	reinit_heartbeat_procedures();
	// clear modified uci list
	cwmp_free_modified_uci_list();

	run_end_session_diagnostics();


	if (end_session_flag & END_SESSION_DOWNLOAD) {
		CWMP_LOG(INFO, "Apply Downaload Calls");
		apply_downloads();
	}

	if (end_session_flag & END_SESSION_SCHEDULE_DOWNLOAD) {
		CWMP_LOG(INFO, "Apply ScheduleDownaload Calls");
		apply_schedule_downloads();
	}

	if (end_session_flag & END_SESSION_UPLOAD) {
		CWMP_LOG(INFO, "Apply Upload Calls");
		apply_upload();
	}

	if (end_session_flag & END_SESSION_SCHEDULE_INFORM) {
		CWMP_LOG(INFO, "Apply ScheduleInform Calls");
		apply_schedule_inform();
	}

#ifdef ICWMP_ENABLE_SMM_SUPPORT
	if (end_session_flag & END_SESSION_CDU) {
		CWMP_LOG(INFO, "Apply CDU Calls");
		apply_change_du_state();
	}
#endif

	if (cwmp_ctx.heart_session) {
		uloop_timeout_cancel(&heartbeat_session_timer);
		cwmp_uloop_timeout_set_sec(&heartbeat_session_timer, cwmp_ctx.heart_session_interval);
		cwmp_ctx.heart_session = false;
	}

	if (end_session_flag & END_SESSION_REBOOT) {
		CWMP_LOG(INFO, "Executing Reboot: end session request");
		cwmp_reboot(commandKey);
		exit(EXIT_SUCCESS);
	}

	if (end_session_flag & END_SESSION_FACTORY_RESET) {
		CWMP_LOG(INFO, "Executing factory reset: end session request");
		cwmp_factory_reset();
		exit(EXIT_SUCCESS);
	}

	// check if any interface reset request exists then take action
	intf_reset_node *iter = NULL, *node = NULL;
	list_for_each_entry_safe(iter, node, &intf_reset_list, list) {
		CWMP_LOG(INFO, "Executing interface reset: end session request");
		cwmp_invoke_intf_reset(iter->path);
		list_del(&iter->list);
		free(iter);
	}

	INIT_LIST_HEAD(&intf_reset_list);

	memset(cwmp_ctx.session->fault_msg, 0, sizeof(cwmp_ctx.session->fault_msg));
	end_session_flag = 0;

	return CWMP_OK;
}
