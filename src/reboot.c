/*
 *	This program is free software: you can redistribute it and/or modify
 *	it under the terms of the GNU General Public License as published by
 *	the Free Software Foundation, either version 2 of the License, or
 *	(at your option) any later version.
 *
 *	Copyright (C) 2021 iopsys Software Solutions AB
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 */

#include <unistd.h>
#include "session.h"
#include "log.h"
#include "reboot.h"
#include "uci_utils.h"

void cwmp_schedule_reboot(struct uloop_timeout *timeout  __attribute__((unused)));
void cwmp_delay_reboot(struct uloop_timeout *timeout  __attribute__((unused)));

struct uloop_timeout schedule_reboot_timer = { .cb = cwmp_schedule_reboot };
struct uloop_timeout delay_reboot_timer = { .cb = cwmp_delay_reboot };

void cwmp_schedule_reboot(struct uloop_timeout *timeout  __attribute__((unused)))
{
	set_uci_path_value(NULL, "cwmp.cpe.schedule_reboot", "0001-01-01T00:00:00Z");
	if (time(NULL) > cwmp_ctx.conf.schedule_reboot)
		return;
	cwmp_reboot("schedule_reboot");
}

void cwmp_delay_reboot(struct uloop_timeout *timeout  __attribute__((unused)))
{
	set_uci_path_value(NULL, "cwmp.cpe.delay_reboot", "-1");
	if (cwmp_ctx.session->session_status.last_status == SESSION_RUNNING) {
		cwmp_set_end_session(END_SESSION_REBOOT);
	} else {
		cwmp_reboot("delay_reboot");
		exit(EXIT_SUCCESS);
	}
}

void launch_reboot_methods()
{
	if (cwmp_ctx.conf.delay_reboot != cwmp_ctx.curr_delay_reboot && cwmp_ctx.conf.delay_reboot > 0) {
		CWMP_LOG(INFO, "The device will reboot after %ld seconds", cwmp_ctx.conf.delay_reboot);
		cwmp_ctx.curr_delay_reboot = cwmp_ctx.conf.delay_reboot;
		uloop_timeout_cancel(&delay_reboot_timer);
		cwmp_uloop_timeout_set_sec(&delay_reboot_timer, cwmp_ctx.conf.delay_reboot);
	}

	if (cwmp_ctx.conf.schedule_reboot != cwmp_ctx.curr_schedule_reboot && (cwmp_ctx.conf.schedule_reboot - time(NULL)) > 0) {
		cwmp_ctx.curr_schedule_reboot = cwmp_ctx.conf.schedule_reboot;
		time_t remaining_time = cwmp_ctx.conf.schedule_reboot - time(NULL);
		CWMP_LOG(INFO, "The device will reboot after %ld seconds", remaining_time);
		uloop_timeout_cancel(&schedule_reboot_timer);
		cwmp_uloop_timeout_set_sec(&schedule_reboot_timer, remaining_time);
	}
}
