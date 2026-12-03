/*
 * upload.c - Upload method corresponding functions
 *
 * Copyright (C) 2021-2022, IOPSYS Software Solutions AB.
 *
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 * See LICENSE file for license related information.
 *
 */

#include <curl/curl.h>
#include <stdlib.h>
#include <limits.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>

#include "upload.h"
#include "download.h"
#include "datamodel_interface.h"
#include "log.h"
#include "backupSession.h"
#include "event.h"
#include "subprocess.h"
#include "session.h"
#include "uci_utils.h"
#include "ubus_utils.h"
#include "http.h"

#define CURL_TIMEOUT 30

static int cwmp_launch_upload(struct upload *pupload, struct transfer_complete **ptransfer_complete);

int count_upload_queue = 0;

LIST_HEAD(list_upload);

static int lookup_vcf_name(int instance, char **value)
{
	char vcf_name_parameter[256];
	LIST_HEAD(vcf_parameters);
	snprintf(vcf_name_parameter, sizeof(vcf_name_parameter), "Device.DeviceInfo.VendorConfigFile.%d.Name", instance);
	if (cwmp_get_parameter_values(vcf_name_parameter, &vcf_parameters) != NULL) {
		CWMP_LOG(ERROR, "Not able to get the value of the parameter %s", vcf_name_parameter);
		return -1;
	}
	struct cwmp_dm_parameter *param_value = NULL;
	list_for_each_entry (param_value, &vcf_parameters, list) {
		*value = param_value->value ? strdup(param_value->value) : NULL;
		break;
	}
	cwmp_free_all_dm_parameter_list(&vcf_parameters);
	return 0;
}

static int generate_log_archive(int instance, char *url)
{
	char vlf_upload_operate[256];
	struct blob_buf b = {0};

	CWMP_MEMSET(&b, 0, sizeof(struct blob_buf));
	blob_buf_init(&b, 0);

	snprintf(vlf_upload_operate, sizeof(vlf_upload_operate), "Device.DeviceInfo.VendorLogFile.%d.Upload()", instance);

	bb_add_string(&b, "path", vlf_upload_operate);
	bb_add_string(&b, "command_key", "vendor_log_upload");

	void *tbl = blobmsg_open_table(&b, "input");
	bb_add_string(&b, "URL", url);
	bb_add_string(&b, "Username", "");
	bb_add_string(&b, "Password", "");

	blobmsg_close_table(&b, tbl);

	int e = icwmp_ubus_invoke(BBFDM_OBJECT_NAME, "operate", b.head, NULL, NULL);

	blob_buf_free(&b);

	return e;
}

/*
 * Upload file
 */
static long upload_file(const char *file_path, const char *url, const char *username, const char *password, const char *interface)
{
	long res_code = 0;
	CURL *curl;
	CURLcode res;
	FILE *fd_upload;
	struct stat file_info;

	if (url == NULL) {
		CWMP_LOG(ERROR, "upload %s: url is null", __FUNCTION__);
		return FAULT_CPE_INTERNAL_ERROR;
	}

	if (file_path == NULL) {
		CWMP_LOG(ERROR, "upload file name unknown");
		return FAULT_CPE_INTERNAL_ERROR;
	}

	if (!file_exists(file_path)) {
		CWMP_LOG(ERROR, "upload_file %s does not exist", file_path);
		return FAULT_CPE_INTERNAL_ERROR;
	}

	// cppcheck-suppress cert-MSC24-C
	fd_upload = fopen(file_path, "rb");
	if (fd_upload == NULL) {
		CWMP_LOG(ERROR, "Failed to open file[%s] for upload", file_path);
		return FAULT_CPE_INTERNAL_ERROR;
	}

	if (fstat(fileno(fd_upload), &file_info) != 0) {
		CWMP_LOG(ERROR, "Failed to get file info for %s\n", file_path);
		fclose(fd_upload);
		return FAULT_CPE_INTERNAL_ERROR;
	}

	curl_global_init(CURL_GLOBAL_ALL);
	curl = curl_easy_init();

	if (curl) {
		if (CWMP_STRLEN(username) > 0) {
			char userpass[256];
			snprintf(userpass, sizeof(userpass), "%s:%s", username, password ? password : "");
			curl_easy_setopt(curl, CURLOPT_USERPWD, userpass);
		}

		if (CWMP_STRLEN(cwmp_ctx.conf.acs_ssl_capath) != 0) {
			curl_easy_setopt(curl, CURLOPT_CAPATH, cwmp_ctx.conf.acs_ssl_capath);
		} else if (CWMP_STRLEN(cwmp_ctx.conf.acs_ssl_cabundle) != 0) {
			curl_easy_setopt(curl, CURLOPT_CAINFO, cwmp_ctx.conf.acs_ssl_cabundle);
		}

		if (cwmp_ctx.conf.insecure_enable) {
			curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, (long)false);
			curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
		}

		curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)CURL_TIMEOUT);
		curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 50L);
		curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
		file_transfer_set_protocols(curl);
		curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)(CURLAUTH_BASIC | CURLAUTH_DIGEST));
		curl_easy_setopt(curl, CURLOPT_URL, url);
		curl_easy_setopt(curl, CURLOPT_READDATA, fd_upload);
		curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)file_info.st_size);

		// Use l3 interface name
		icwmp_curl_set_interface(curl, interface);

		res = curl_easy_perform(curl);
		if (res != CURLE_OK) {
			CWMP_LOG(ERROR, "## curl_easy_perform() failed: %s\n", curl_easy_strerror(res));
		}

		res_code = file_transfer_result_code(curl, url, res);

		curl_easy_cleanup(curl);
	}
	fclose(fd_upload);
	curl_global_cleanup();

	return res_code;
}

char *upload_file_task_function(char *task)
{
	struct blob_buf bbuf;

	if (task == NULL) {
		CWMP_LOG(ERROR, "upload %s: task is null", __FUNCTION__);
		return NULL;
	}

	CWMP_MEMSET(&bbuf, 0, sizeof(struct blob_buf));
	blob_buf_init(&bbuf, 0);

	if (blobmsg_add_json_from_string(&bbuf, task) == false) {
		blob_buf_free(&bbuf);
		return NULL;
	}
	const struct blobmsg_policy p[6] = { { "task", BLOBMSG_TYPE_STRING }, { "file_path", BLOBMSG_TYPE_STRING }, { "url", BLOBMSG_TYPE_STRING }, { "username", BLOBMSG_TYPE_STRING }, { "password", BLOBMSG_TYPE_STRING }, {"interface", BLOBMSG_TYPE_STRING}};

	struct blob_attr *tb[6] = { NULL, NULL, NULL, NULL, NULL};
	blobmsg_parse(p, 6, tb, blobmsg_data(bbuf.head), blobmsg_len(bbuf.head));
	char *task_name = blobmsg_get_string(tb[0]);
	if (CWMP_STRCMP(task_name, "upload") != 0) {
		blob_buf_free(&bbuf);
		return NULL;
	}
	char *file_path = blobmsg_get_string(tb[1]);
	char *url = blobmsg_get_string(tb[2]);
	char *username = blobmsg_get_string(tb[3]);
	char *password = blobmsg_get_string(tb[4]);
	char *interface = blobmsg_get_string(tb[5]);

	long http_code = upload_file(file_path, url, username, password, interface);
	blob_buf_free(&bbuf);
	char *http_ret = (char *)malloc(16 * sizeof(char));
	if (http_ret == NULL)
		return NULL;

	snprintf(http_ret, 16, "%ld", http_code);

	return http_ret;
}

int upload_file_in_subprocess(const char *file_path, const char *url, const char *username, const char *password)
{
	if (url == NULL) {
		CWMP_LOG(ERROR, "upload %s: url is null", __FUNCTION__);
		return 500;
	}

	struct blob_buf bbuf;
	CWMP_MEMSET(&bbuf, 0, sizeof(struct blob_buf));
	blob_buf_init(&bbuf, 0);
	blobmsg_add_string(&bbuf, "task", "upload");
	blobmsg_add_string(&bbuf, "file_path", file_path);
	blobmsg_add_string(&bbuf, "url", url);
	blobmsg_add_string(&bbuf, "username", username ? username : "");
	blobmsg_add_string(&bbuf, "password", password ? password : "");

	if (CWMP_STRLEN(cwmp_ctx.net.l3_device))
		blobmsg_add_string(&bbuf, "interface", cwmp_ctx.net.l3_device);

	char *upload_task = blobmsg_format_json(bbuf.head, true);
	blob_buf_free(&bbuf);

	if (upload_task == NULL)
		return 500;

	if (CWMP_OK != subprocess_start(upload_file_task_function)) {
		CWMP_LOG(ERROR, "Failed to spawn subprocess to start upload");
		FREE(upload_task);
		return 500;
	}

	char *ret = execute_task_in_subprocess(upload_task);
	FREE(upload_task);
	int http_code = ret ? (int)strtol(ret, NULL, 10) : 500;
	FREE(ret);
	return http_code;
}

/*
 * Map the Upload FileType to its enum, for types 3 and 4 also return the instance number:
 * "1 Vendor Configuration File", "2 Vendor Log File",
 * "3 Vendor Configuration File <i>", "4 Vendor Log File <i>"
 */
enum upload_filetypes get_upload_filetype(const char *file_type, int *instance)
{
	const char *ftypes[] = {
		[UPLOAD_FILETYPE_VENDOR_CONFIG] = "1 Vendor Configuration File",
		[UPLOAD_FILETYPE_VENDOR_LOG] = "2 Vendor Log File",
		[UPLOAD_FILETYPE_VENDOR_CONFIG_INSTANCE] = "3 Vendor Configuration File ",
		[UPLOAD_FILETYPE_VENDOR_LOG_INSTANCE] = "4 Vendor Log File ",
	};
	int i;

	if (instance != NULL)
		*instance = 0;

	if (CWMP_STRLEN(file_type) == 0) {
		CWMP_LOG(WARNING, "empty file_type, can't process");
		return __MAX_UPLOAD_FILETYPE;
	}

	for (i = UPLOAD_FILETYPE_VENDOR_CONFIG; i < __MAX_UPLOAD_FILETYPE; i++) {
		if (i == UPLOAD_FILETYPE_VENDOR_CONFIG || i == UPLOAD_FILETYPE_VENDOR_LOG) {
			if (CWMP_STRCMP(ftypes[i], file_type) == 0)
				return i;
			continue;
		}

		size_t len = strlen(ftypes[i]);
		if (strncmp(ftypes[i], file_type, len) != 0)
			continue;

		// Instance number must be a positive integer
		const char *inst = file_type + len;
		char *end = NULL;

		if (*inst < '1' || *inst > '9')
			return __MAX_UPLOAD_FILETYPE;

		errno = 0;
		long val = strtol(inst, &end, 10);
		if (*end != '\0' || errno == ERANGE || val > INT_MAX)
			return __MAX_UPLOAD_FILETYPE;

		if (instance != NULL)
			*instance = (int)val;

		return i;
	}

	return __MAX_UPLOAD_FILETYPE;
}

#define ICWMP_TMP_STALE_TEMPLATE ICWMP_TMP_PATH ".stale.XXXXXX"

// Make ICWMP_TMP_PATH a folder only this daemon's user can use; anything else under that name is moved aside
static int prepare_tmp_folder(void)
{
	char stale[sizeof(ICWMP_TMP_STALE_TEMPLATE)] = {0};
	char dest[sizeof(stale) + 8] = {0};
	int fd = open(ICWMP_TMP_PATH, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

	if (fd >= 0) {
		struct stat st;
		// Our own folder that no one else can write to: just close it to others
		bool own = fstat(fd, &st) == 0 && st.st_uid == geteuid() && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
		int ret = own ? fchmod(fd, S_IRWXU) : -1;

		close(fd);
		if (own)
			return ret;
	} else if (errno == ENOENT) {
		return mkdir(ICWMP_TMP_PATH, S_IRWXU);
	} else if (errno != ENOTDIR && errno != ELOOP) {
		return -1;
	}

	// Moved into a new private folder, never deleted: its content is not ours
	snprintf(stale, sizeof(stale), "%s", ICWMP_TMP_STALE_TEMPLATE);
	if (mkdtemp(stale) == NULL)
		return -1;
	snprintf(dest, sizeof(dest), "%s/icwmp", stale);
	if (rename(ICWMP_TMP_PATH, dest) != 0) {
		rmdir(stale);
		return -1;
	}
	CWMP_LOG(WARNING, "Moved an unsafe %s to %s", ICWMP_TMP_PATH, dest);

	// Fails with EEXIST if something was created in between; that is never used
	return mkdir(ICWMP_TMP_PATH, S_IRWXU);
}

int cwmp_launch_upload(struct upload *pupload, struct transfer_complete **ptransfer_complete)
{
	int error = FAULT_CPE_NO_FAULT;
	char upload_startTime[26] = {0};
	struct transfer_complete *p;
	char *name = NULL;
	char file_path[128] = {'\0'};
	bkp_session_delete_element("upload", pupload->id);
	bkp_session_save();
	char err_msg[256] = {0};

	get_time(time(NULL), upload_startTime, sizeof(upload_startTime));

	// TransferComplete only allows transfer fault codes, so report an invalid file type as upload failure
	pupload->filetype = get_upload_filetype(pupload->file_type, &pupload->f_instance);
	if (pupload->filetype == __MAX_UPLOAD_FILETYPE) {
		error = FAULT_CPE_UPLOAD_FAILURE;
		snprintf(err_msg, sizeof(err_msg), "File type [%s] is not a valid value", pupload->file_type ? pupload->file_type : "");
		goto end_upload;
	}

	if (prepare_tmp_folder() != 0) {
		error = FAULT_CPE_UPLOAD_FAILURE;
		snprintf(err_msg, sizeof(err_msg), "Failed to prepare the (%s) folder: %s", ICWMP_TMP_PATH, strerror(errno));
		goto end_upload;
	}

	// The exports append, so a file left by an interrupted upload is removed first
	if (pupload->filetype == UPLOAD_FILETYPE_VENDOR_CONFIG) {
		snprintf(file_path, sizeof(file_path), "%s/all_configs", ICWMP_TMP_PATH);
		remove_file(file_path);
		export_std_uci(file_path);
	} else if (pupload->filetype == UPLOAD_FILETYPE_VENDOR_LOG) {
		if (file_exists(VENDOR_LOG_SCRIPT)) {
			char cmd[256] = {0};

			snprintf(cmd, sizeof(cmd), "sh %s", VENDOR_LOG_SCRIPT);
			memset(file_path, 0, sizeof(file_path));

			FILE *pp = popen(cmd, "r"); // flawfinder: ignore // NOLINT(cert-env33-c): fixed script path
			if (pp != NULL) {
				fgets(file_path, sizeof(file_path), pp);
				pclose(pp);
			}

			int path_len = strlen(file_path);
			if (path_len == 0) {
				error = FAULT_CPE_UPLOAD_FAILURE;
				snprintf(err_msg, sizeof(err_msg), "No log file to upload");
			} else {
				if (file_path[path_len - 1] == '\n')
					file_path[path_len - 1] = '\0';
			}
		} else {
			error = FAULT_CPE_UPLOAD_FAILURE;
			snprintf(err_msg, sizeof(err_msg), "Error in generating log file");
		}
	} else if (pupload->filetype == UPLOAD_FILETYPE_VENDOR_CONFIG_INSTANCE) {
		lookup_vcf_name(pupload->f_instance, &name);
		if (name && strlen(name) > 0) {
			snprintf(file_path, sizeof(file_path), "%s/%s", ICWMP_TMP_PATH, name);
			remove_file(file_path);
			export_uci_package(name, file_path);
			FREE(name);
		} else {
			error = FAULT_CPE_UPLOAD_FAILURE;
			snprintf(err_msg, sizeof(err_msg), "No filename found");
			goto end_upload;
		}
	} else { // UPLOAD_FILETYPE_VENDOR_LOG_INSTANCE
		char arch_path[135] = {0};

		snprintf(file_path, sizeof(file_path), "%s/.cwmp_upload.tar", ICWMP_TMP_PATH);
		snprintf(arch_path, sizeof(arch_path), "file://%s", file_path);
		// Remove a leftover archive so that file_exists() below only finds the one made now
		remove_file(file_path);

		if (0 != generate_log_archive(pupload->f_instance, arch_path)) {
			error = FAULT_CPE_UPLOAD_FAILURE;
			snprintf(err_msg, sizeof(err_msg), "Internal error to archive the log files");
		}

		if (!file_exists(file_path)) {
			error = FAULT_CPE_UPLOAD_FAILURE;
			snprintf(err_msg, sizeof(err_msg), "Failed to archive the logs");
		}
	}

	if (error != FAULT_CPE_NO_FAULT || CWMP_STRLEN(file_path) == 0) {
		error = FAULT_CPE_UPLOAD_FAILURE;
		if (strlen(err_msg) == 0)
			snprintf(err_msg, sizeof(err_msg), "Failed to write the file path in buffer, string operation failure");
		goto end_upload;
	}

	int ret = upload_file_in_subprocess(file_path, pupload->url, pupload->username, pupload->password);
	if (ret == 200 || ret == 201 || ret == 204)
		error = FAULT_CPE_NO_FAULT;
	else if (ret == 401) {
		error = FAULT_CPE_FILE_TRANSFER_AUTHENTICATION_FAILURE;
		snprintf(err_msg, sizeof(err_msg), "File server authentication failed (err_code: %d)", ret);
	} else {
		error = FAULT_CPE_UPLOAD_FAILURE;
		snprintf(err_msg, sizeof(err_msg), "File upload failed (err_code: %d)", ret);
	}
	remove_file(file_path);

end_upload:
	p = calloc(1, sizeof(struct transfer_complete));
	if (p == NULL || ptransfer_complete == NULL) {
		error = FAULT_CPE_INTERNAL_ERROR;
		return error;
	}

	char upload_endTime[26] = {0};
	get_time(time(NULL), upload_endTime, sizeof(upload_endTime));

	p->command_key = pupload->command_key ? strdup(pupload->command_key) : strdup("");
	p->start_time = CWMP_STRDUP(upload_startTime);
	p->complete_time = CWMP_STRDUP(upload_endTime);
	p->type = TYPE_UPLOAD;
	if (error != FAULT_CPE_NO_FAULT) {
		p->fault_code = error;
	}
	p->fault_string = strdup(err_msg);
	*ptransfer_complete = p;
	return error;
}

int cwmp_free_upload_request(struct upload *upload)
{
	if (upload != NULL) {
		// The timer armed by apply_upload() must not outlive the request
		uloop_timeout_cancel(&upload->handler_timer);

		if (upload->command_key != NULL)
			FREE(upload->command_key);

		if (upload->file_type != NULL)
			FREE(upload->file_type);

		if (upload->url != NULL)
			FREE(upload->url);

		if (upload->username != NULL)
			FREE(upload->username);

		if (upload->password != NULL)
			FREE(upload->password);

		FREE(upload);
	}
	return CWMP_OK;
}

int cwmp_scheduledUpload_remove_all()
{
	while (list_upload.next != &(list_upload)) {
		struct upload *upload;
		upload = list_entry(list_upload.next, struct upload, list);
		list_del(&(upload->list));
		bkp_session_delete_element("upload", upload->id);
		if (upload->scheduled_time != 0)
			count_upload_queue--;
		cwmp_free_upload_request(upload);
	}
	return CWMP_OK;
}

void cwmp_start_upload(struct uloop_timeout *timeout)
{
	struct upload *pupload;
	int error = FAULT_CPE_NO_FAULT;
	struct transfer_complete *ptransfer_complete = NULL;

	pupload = container_of(timeout, struct upload, handler_timer);

	CWMP_LOG(INFO, "Launch upload file %s", pupload->url);
	error = cwmp_launch_upload(pupload, &ptransfer_complete);
	sleep(3);
	if (error != FAULT_CPE_NO_FAULT) {
		CWMP_LOG(ERROR, "Error while uploading the file: %s", pupload->url);
	}
	if (ptransfer_complete->id <= 0) {
		if ((cwmp_ctx.tc_id < 0) || (cwmp_ctx.tc_id >= MAX_INT_ID)) {
			cwmp_ctx.tc_id = 0;
		}
		cwmp_ctx.tc_id++;
		ptransfer_complete->id = cwmp_ctx.tc_id;
	}
	bkp_session_insert_transfer_complete(ptransfer_complete);
	bkp_session_save();
	list_del(&(pupload->list));
	if (pupload->scheduled_time != 0)
		count_upload_queue--;
	cwmp_free_upload_request(pupload);

	struct session_timer_event *upload_inform_event = calloc(1, sizeof(struct session_timer_event));

	upload_inform_event->extra_data = ptransfer_complete;
	upload_inform_event->session_timer_evt.cb = cwmp_schedule_session_with_event;
	upload_inform_event->event = TransferClt_Evt;
	trigger_cwmp_session_timer_with_event(&upload_inform_event->session_timer_evt);
}

void apply_upload()
{
	struct list_head *ilist;
	list_for_each (ilist, &(list_upload)) {
		struct upload *upload = list_entry(ilist, struct upload, list);
		time_t upload_delay = 0;
		if (upload->scheduled_time > time(NULL)) {
			upload_delay = upload->scheduled_time - time(NULL);
		}
		cwmp_uloop_timeout_set_sec(&upload->handler_timer, upload_delay);
	}
}
