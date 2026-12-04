/*
 * sched_inform.c - ScheduleInform method corresponding functions
 *
 * Copyright (C) 2021-2022, IOPSYS Software Solutions AB.
 *
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 * See LICENSE file for license related information.
 *
 */

#include <stdint.h>

#include "sched_inform.h"
#include "backupSession.h"
#include "event.h"
#include "log.h"
#include "cwmp_event.h"
#include "session.h"

LIST_HEAD(list_schedule_inform);

int count_schedule_inform_queue = 0;

int remove_schedule_inform(struct schedule_inform *schedule_inform)
{
	if (schedule_inform != NULL) {
		// The timer armed by apply_schedule_inform() must not outlive the entry
		uloop_timeout_cancel(&schedule_inform->handler_timer);
		list_del(&(schedule_inform->list));
		bkp_session_delete_element("schedule_inform", schedule_inform->id);
		FREE(schedule_inform->commandKey);
		free(schedule_inform);
	}
	return CWMP_OK;
}

int cwmp_scheduleInform_remove_all()
{
	while (list_schedule_inform.next != &(list_schedule_inform)) {
		struct schedule_inform *schedule_inform;
		schedule_inform = list_entry(list_schedule_inform.next, struct schedule_inform, list);

		remove_schedule_inform(schedule_inform);
	}
	// The queue is empty now, also drop any count leaked by earlier paths
	count_schedule_inform_queue = 0;
	bkp_session_save();

	return CWMP_OK;
}

struct schedule_inform *get_schedule_inform_by_id(int id)
{
	struct schedule_inform *schedule_inform = NULL;

	list_for_each_entry (schedule_inform, &list_schedule_inform, list) {
		if (schedule_inform->id == id)
			return schedule_inform;
	}

	return NULL;
}

void cwmp_start_schedule_inform(struct uloop_timeout *timeout)
{
	struct schedule_inform *schedule_inform = container_of(timeout, struct schedule_inform, handler_timer);;

	struct session_timer_event *schedinform_inform_event = calloc(1, sizeof(struct session_timer_event));

	/*
	 * Pass the id, not the pointer: the entry stays in list_schedule_inform
	 * until the session event runs and can be freed meanwhile, e.g. by the
	 * bootstrap cleanup after an ACS URL change.
	 */
	schedinform_inform_event->extra_data = (void *)(intptr_t)schedule_inform->id;
	schedinform_inform_event->session_timer_evt.cb = cwmp_schedule_session_with_event;
	schedinform_inform_event->event = Schedule_Inform_Evt;
	trigger_cwmp_session_timer_with_event(&schedinform_inform_event->session_timer_evt);

}

void apply_schedule_inform()
{
	struct list_head *ilist;
	list_for_each (ilist, &(list_schedule_inform)) {
		struct schedule_inform *sched_inform = list_entry(ilist, struct schedule_inform, list);
		time_t sched_inform_delay = 0;
		if (sched_inform->scheduled_time > time(NULL)) {
			sched_inform_delay = sched_inform->scheduled_time - time(NULL);
		}
		cwmp_uloop_timeout_set_sec(&sched_inform->handler_timer, sched_inform_delay);
	}
}
