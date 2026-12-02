/*
 * config.c - load/store icwmp application configuration
 *
 * Copyright (C) 2021-2022, IOPSYS Software Solutions AB.
 *
 *	  Author Mohamed Kallel <mohamed.kallel@pivasoftware.com>
 *	  Author Ahmed Zribi <ahmed.zribi@pivasoftware.com>
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 * See LICENSE file for license related information.
 *
 */

#include <string.h>
#include <stdlib.h>
#include <fcntl.h>

#include "common.h"
#include "config.h"
#include "log.h"
#include "reboot.h"
#include "uci_utils.h"
#include "ubus_utils.h"
#include "ssl_utils.h"
#include "datamodel_interface.h"
#include "heartbeat.h"

/* UCI interface section names: [A-Za-z0-9_], 1..15 characters */
static bool is_valid_iface_name(const char *name)
{
	size_t len = name ? strlen(name) : 0;

	return len > 0 && len < 16 &&
	       strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == len;
}
#include "cwmp_http.h"

static bool dhcp_discovered_acs()
{
	char dhcp_url[BUF_SIZE_2048] = {0};
	get_uci_path_value(NULL, "cwmp.acs.dhcp_url", dhcp_url, BUF_SIZE_2048);

	if (CWMP_STRLEN(cwmp_ctx.conf.acs_url) == 0)
		return false;

	if (CWMP_STRCMP(dhcp_url, cwmp_ctx.conf.acs_url) == 0) {
		// CWMP trying to reach with DHCP discovered ACS url
		return true;
	}

	return false;
}

int get_preinit_config()
{
	char value[BUF_SIZE_256] = {0};

	get_uci_path_value(NULL, UCI_LOG_SEVERITY_PATH, value, BUF_SIZE_256);
	log_set_severity_idx(value);

	get_uci_path_value(NULL, UCI_CPE_LOG_FILE_NAME, value, BUF_SIZE_256);
	log_set_log_file_name(value);

	get_uci_path_value(NULL, UCI_CPE_LOG_MAX_SIZE, value, BUF_SIZE_256);
	log_set_file_max_size(value);

	get_uci_path_value(NULL, UCI_CPE_ENABLE_STDOUT_LOG, value, BUF_SIZE_256);
	log_set_on_console(value);

	get_uci_path_value(NULL, UCI_CPE_ENABLE_FILE_LOG, value, BUF_SIZE_256);
	log_set_on_file(value);

	get_uci_path_value(NULL, UCI_CPE_ENABLE_SYSLOG, value, BUF_SIZE_256);
	log_set_on_syslog(value);

	get_uci_path_value(NULL, UCI_CPE_DEFAULT_WAN_IFACE, cwmp_ctx.conf.default_wan_iface, BUF_SIZE_32);
	if (CWMP_STRLEN(cwmp_ctx.conf.default_wan_iface) == 0) {
		snprintf(cwmp_ctx.conf.default_wan_iface, sizeof(cwmp_ctx.conf.default_wan_iface), "%s", "wan");
	}

	cwmp_ctx.conf.amd_version = DEFAULT_AMD_VERSION;
	get_uci_path_value(NULL, UCI_CPE_AMD_VERSION, value, BUF_SIZE_256);
	if (CWMP_STRLEN(value) != 0) {
		int a = (int)strtol(value, NULL, 10);
		cwmp_ctx.conf.amd_version = (a >= 1 && a <= 6) ? a : DEFAULT_AMD_VERSION;
	}

	cwmp_ctx.conf.supported_amd_version = cwmp_ctx.conf.amd_version;

	get_uci_path_value(NULL, UCI_CPE_CERT_PATH, cwmp_ctx.conf.cpe_client_cert, BUF_SIZE_256);
	get_uci_path_value(NULL, UCI_CPE_KEY_PATH, cwmp_ctx.conf.cpe_client_key, BUF_SIZE_256);

	CWMP_LOG(DEBUG, "CWMP CONFIG - default wan interface: %s", cwmp_ctx.conf.default_wan_iface);
	CWMP_LOG(DEBUG, "CWMP CONFIG - amendement version: %d", cwmp_ctx.conf.amd_version);
	CWMP_LOG(DEBUG, "CWMP CONFIG - cpe cert path: %s", cwmp_ctx.conf.cpe_client_cert);
	CWMP_LOG(DEBUG, "CWMP CONFIG - cpe key path: %s", cwmp_ctx.conf.cpe_client_key);

	return CWMP_OK;
}


static void global_conf_init()
{
	get_global_config();

	/* Launch reboot methods if needed */
	launch_reboot_methods();
}

static void get_interface_proto_cb(struct ubus_request *req, int type __attribute__((unused)), struct blob_attr *msg)
{
	char **proto = (char **)req->priv;
	if (proto == NULL)
		return;

	struct blob_attr *tb[1] = {0};
	struct blobmsg_policy p[1] = {
			{ "proto", BLOBMSG_TYPE_STRING }
	};

	if (msg == NULL)
		return;

	blobmsg_parse(p, 1, tb, blobmsg_data(msg), blobmsg_len(msg));

	if (!tb[0])
		return;

	char *protocol = blobmsg_get_string(tb[0]);
	if (!CWMP_STRLEN(protocol))
		return;

	*proto = CWMP_STRDUP(protocol);

	CWMP_LOG(DEBUG, "CWMP IFACE - interface: %s has proto: %s", cwmp_ctx.conf.default_wan_iface, *proto);
}

void cwmp_config_load()
{
	int error;
	struct timeval start_time, current_time;

	global_conf_init();

	error = icwmp_resolve_l3_device();
	if (error == CWMP_OK) {
		cwmp_ctx.net.ipv6_status = is_ipv6_enabled();
		error = icwmp_check_http_connection();
	}

	if (error != CWMP_OK && dhcp_discovered_acs() == true) {
		gettimeofday(&start_time, NULL);
	}

	while (error != CWMP_OK) {
		if (dhcp_discovered_acs() == true) {
			gettimeofday(&current_time, NULL);

			long long start_microseconds = (long long)start_time.tv_sec * 1000000 + start_time.tv_usec;
			long long current_microseconds = (long long)current_time.tv_sec * 1000000 + current_time.tv_usec;
			long long elapsed_microseconds = current_microseconds - start_microseconds;
			long long elapsed_seconds = elapsed_microseconds / 1000000;

			if (elapsed_seconds >= 300) {
				// CWMP not able to connect DHCP discovered ACS url for 300 seconds
				// let's renew the lease in search of new ACS URL from DHCP server
				if (cwmp_ctx.conf.dhcp_discovery == false) {
					set_uci_path_value(NULL, "cwmp.acs.dhcp_discovery", "1");
				}

				// Renew DHCP lease or send DHCP inform
				if (CWMP_STRLEN(cwmp_ctx.conf.default_wan_iface) != 0) {
					struct blob_buf b = {0};

					CWMP_MEMSET(&b, 0, sizeof(struct blob_buf));
					blob_buf_init(&b, 0);
					blobmsg_add_string(&b, "interface", cwmp_ctx.conf.default_wan_iface);

					// Identify proto
					char *proto = NULL;
					icwmp_ubus_invoke("network.interface", "status", b.head, get_interface_proto_cb, &proto);

					if (CWMP_STRCMP(proto, "pppoe") == 0) {
						if (file_exists(PPPOE_ACS_UPDATE_SCRIPT) &&
						    is_valid_iface_name(cwmp_ctx.conf.default_wan_iface)) {
							char cmd[BUF_SIZE_256] = {0};
							snprintf(cmd, sizeof(cmd), "%s %s", PPPOE_ACS_UPDATE_SCRIPT, cwmp_ctx.conf.default_wan_iface);
							run_cmd(cmd, NULL, 0);
							CWMP_LOG(DEBUG, "Discovering ACS over PPPoE interface : %s", cwmp_ctx.conf.default_wan_iface);
						}
					} else {
						// Renew DHCP lease
						icwmp_ubus_invoke("network.interface", "renew", b.head, NULL, NULL);
					}

					blob_buf_free(&b);
					FREE(proto);
				}

				// Reset start time
				gettimeofday(&start_time, NULL);
			}
		}

		CWMP_LOG(DEBUG, "Init: failed to resolve l3 device or check http connection");
		sleep(UCI_OPTION_READ_INTERVAL);
		global_conf_init();
		error = icwmp_resolve_l3_device();
		if (error == CWMP_OK) {
			cwmp_ctx.net.ipv6_status = is_ipv6_enabled();
			error = icwmp_check_http_connection();
		}
	}

	if (dhcp_discovered_acs() == true) {
		// CWMP connected to DHCP discovered ACS URL
		if (cwmp_ctx.conf.dhcp_discovery == true) {
			set_uci_path_value(NULL, "cwmp.acs.dhcp_discovery", "0");
		}

		char cur_url[BUF_SIZE_2048] = {0};
		char prov_code[BUF_SIZE_256] = {0};
		char dhcp_prov_code[BUF_SIZE_256] = {0};
		char retry_min[BUF_SIZE_256] = {0};
		char dhcp_retry_min[BUF_SIZE_256] = {0};
		char retry_mult[BUF_SIZE_256] = {0};
		char dhcp_retry_mult[BUF_SIZE_256] = {0};

		get_uci_path_value(NULL, "cwmp.acs.url", cur_url, BUF_SIZE_2048);
		get_uci_path_value(NULL, "cwmp.cpe.provisioning_code", prov_code, BUF_SIZE_256);
		get_uci_path_value(NULL, "cwmp.cpe.dhcp_provisioning_code", dhcp_prov_code, BUF_SIZE_256);
		get_uci_path_value(NULL, "cwmp.acs.retry_min_wait_interval", retry_min, BUF_SIZE_256);
		get_uci_path_value(NULL, "cwmp.acs.dhcp_retry_min_wait_interval", dhcp_retry_min, BUF_SIZE_256);
		get_uci_path_value(NULL, "cwmp.acs.retry_interval_multiplier", retry_mult, BUF_SIZE_256);
		get_uci_path_value(NULL, "cwmp.acs.dhcp_retry_interval_multiplier", dhcp_retry_mult, BUF_SIZE_256);

		if (CWMP_STRCMP(cwmp_ctx.conf.acs_url, cur_url) != 0) {
			set_uci_path_value(NULL, "cwmp.acs.url", cwmp_ctx.conf.acs_url);
		}

		if (CWMP_STRLEN(dhcp_prov_code) != 0 && CWMP_STRCMP(dhcp_prov_code, prov_code) != 0) {
			set_uci_path_value(NULL, "cwmp.cpe.provisioning_code", dhcp_prov_code);
		}

		if (CWMP_STRLEN(dhcp_retry_min) != 0 && CWMP_STRCMP(dhcp_retry_min, retry_min) != 0) {
			set_uci_path_value(NULL, "cwmp.acs.retry_min_wait_interval", dhcp_retry_min);
		}

		if (CWMP_STRLEN(dhcp_retry_mult) != 0 && CWMP_STRCMP(dhcp_retry_mult, retry_mult) != 0) {
			set_uci_path_value(NULL, "cwmp.acs.retry_interval_multiplier", dhcp_retry_mult);
		}
	}
}

static void cwmp_get_device_info(const char *param, char *value, size_t size) {
	struct cwmp_dm_parameter dm_param = {0};

	if (param == NULL || value == NULL)
		return;

	if (strlen(value) != 0)
		return;

	cwmp_get_parameter_value(param, &dm_param);

	while (CWMP_STRLEN(dm_param.value) == 0) {
		CWMP_LOG(ERROR, "Init: failed to get value of %s", param);
		cwmp_get_parameter_value(param, &dm_param);
	}

	snprintf(value, size, "%s", dm_param.value);
}

int cwmp_get_deviceid()
{
	cwmp_get_device_info("Device.DeviceInfo.Manufacturer", cwmp_ctx.deviceid.manufacturer, sizeof(cwmp_ctx.deviceid.manufacturer));
	cwmp_get_device_info("Device.DeviceInfo.SerialNumber", cwmp_ctx.deviceid.serialnumber, sizeof(cwmp_ctx.deviceid.serialnumber));
	cwmp_get_device_info("Device.DeviceInfo.ProductClass", cwmp_ctx.deviceid.productclass, sizeof(cwmp_ctx.deviceid.productclass));
	cwmp_get_device_info("Device.DeviceInfo.ManufacturerOUI", cwmp_ctx.deviceid.oui, sizeof(cwmp_ctx.deviceid.oui));
	cwmp_get_device_info("Device.DeviceInfo.SoftwareVersion", cwmp_ctx.deviceid.softwareversion, sizeof(cwmp_ctx.deviceid.softwareversion));

	return CWMP_OK;
}

int cwmp_config_reload()
{
	CWMP_MEMSET(&cwmp_ctx.env, 0, sizeof(struct env));

	global_conf_init();

	return CWMP_OK;
}
