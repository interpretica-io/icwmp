/*
 * http.c - API for HTTP exchanges
 *
 * Copyright (C) 2022, IOPSYS Software Solutions AB.
 *
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
  *	  Author Mohamed Kallel <mohamed.kallel@pivasoftware.com>
 *	  Author Ahmed Zribi <ahmed.zribi@pivasoftware.com>
 *
 * See LICENSE file for license related information.
 *
 */
#include <arpa/inet.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#include "http.h"
#include "datamodel_interface.h"
#include "log.h"
#include "event.h"
#include "ubus_utils.h"
#include "config.h"
#include "digauth.h"
#include "session.h"
#include "uci_utils.h"

// after common.h: x509v3.h may define string_to_hex as a macro
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

#define REALM "authenticate@cwmp"
#define OPAQUE "11733b200778ce33060f31c9af70a870ba96ddd4"
#define HTTP_GET_HDR_LEN 512
#define HTTP_FD_FEEDS_COUNT 10 /* Maximum number of lines to be read from HTTP header */

extern pthread_mutex_t mutex_config_load;
static struct curl_slist *header_list = NULL;

static CURL *curl = NULL;
static bool curl_glob_init = false;

void http_set_timeout(void)
{
	if (curl)
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 1L);
}

int icwmp_http_client_init()
{
	if (CWMP_STRLEN(cwmp_ctx.conf.acs_url) == 0)
		return -1;

	CWMP_LOG(INFO, "ACS url: %s", cwmp_ctx.conf.acs_url);

	curl_global_init(CURL_GLOBAL_SSL);
	curl_glob_init = true;
	curl = curl_easy_init();
	if (!curl)
		return -1;

	curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
	return 0;
}

void icwmp_http_client_exit(void)
{
	if (header_list) {
		curl_slist_free_all(header_list);
		header_list = NULL;
	}

	if (curl) {
		/* erasing all session cookies from memory */
		curl_easy_setopt(curl, CURLOPT_COOKIELIST, "SESS");
		curl_easy_cleanup(curl);
		curl = NULL;
	}

	if (curl_glob_init) {
		curl_global_cleanup();
		curl_glob_init = false;
	}
}

static size_t http_get_response(void *buffer, size_t size, size_t rxed, void *userp)
{
	char *c;
	char **msg_in;

	if (userp == NULL)
		return 0;

	msg_in = (char **) userp;

	if (buffer == NULL)
		return 0;
	if (asprintf(&c, "%s%.*s", *msg_in, (int)(size * rxed), (char *)buffer) == -1) {
		FREE(*msg_in);
		return -1;
	}

	FREE(*msg_in);
	*msg_in = c;

	return size * rxed;
}

/*
 * Authentication schemes offered in the WWW-Authenticate headers of the current response.
 * Reset at the end of the headers of each response, since one transfer can contain
 * several responses (100 Continue, 401, redirect)
 */
static struct {
	bool basic;
	bool digest;
} acs_auth_challenge;

static bool is_auth_separator(const char *value, size_t len, size_t pos)
{
	return pos >= len || value[pos] == ',' || isspace((unsigned char)value[pos]);
}

/*
 * Find the schemes in one WWW-Authenticate header value, e.g. "Basic realm=x, Digest realm=y".
 * Same detection as libcurl (Curl_http_input_auth), so that the result matches what libcurl
 * will use: a scheme is matched at the start of the value or after a comma and white spaces
 */
static void http_parse_auth_challenge(const char *value, size_t len)
{
	size_t i = 0;

	// value without leading and trailing white spaces (including the CRLF of the header line)
	while (i < len && isspace((unsigned char)value[i]))
		i++;

	// like libcurl (Curl_copy_header_value), the value ends at the first CR, LF or NUL
	for (size_t j = i; j < len; j++) {
		if (value[j] == '\r' || value[j] == '\n' || value[j] == '\0') {
			len = j;
			break;
		}
	}

	while (len > i && isspace((unsigned char)value[len - 1]))
		len--;

	while (i < len) {
		if (len - i >= 6 && strncasecmp(value + i, "Digest", 6) == 0 && is_auth_separator(value, len, i + 6))
			acs_auth_challenge.digest = true;
		else if (len - i >= 5 && strncasecmp(value + i, "Basic", 5) == 0 && is_auth_separator(value, len, i + 5))
			acs_auth_challenge.basic = true;

		// there may be multiple schemes in one value, go to the next comma
		while (i < len && value[i] != ',')
			i++;
		if (i < len)
			i++;
		while (i < len && isspace((unsigned char)value[i]))
			i++;
	}
}

/*
 * TR-069 3.4.4: without TLS the ACS MUST use digest authentication. The CPE supports both
 * basic and digest, but refuses to send the credentials with basic over plain http, so a
 * 401 offering only basic for a non https URL aborts the transfer before libcurl answers it.
 * With insecure_enable, basic over plain http is allowed with a warning
 */
static size_t http_header_callback(char *buffer, size_t size, size_t nitems, void *userdata __attribute__((unused)))
{
	size_t len = size * nitems;

	if (len >= 17 && strncasecmp(buffer, "WWW-Authenticate:", 17) == 0) {
		http_parse_auth_challenge(buffer + 17, len - 17);
		return len;
	}

	// end of the headers of this response, libcurl ends them on any line starting with CR or LF
	if (len >= 1 && (buffer[0] == '\r' || buffer[0] == '\n')) {
		long status = 0;
		bool basic_only = acs_auth_challenge.basic && !acs_auth_challenge.digest;

		memset(&acs_auth_challenge, 0, sizeof(acs_auth_challenge));

		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
		if (status == 401 && basic_only) {
			char *url = NULL;

			curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &url);
			if (url == NULL || strncasecmp(url, "https://", 8) != 0) {
				if (cwmp_ctx.conf.insecure_enable) {
					CWMP_LOG(WARNING, "ACS requested basic authentication over plain http, credentials sent in clear text (insecure_enable)");
				} else {
					CWMP_LOG(ERROR, "ACS requested basic authentication over plain http, credentials not sent (TR-069 3.4.4)");
					return 0;
				}
			}
		}
	}

	return len;
}

static void http_set_security_options()
{
	curl_easy_setopt(curl, CURLOPT_USERNAME, cwmp_ctx.conf.acs_userid);
	curl_easy_setopt(curl, CURLOPT_PASSWORD, cwmp_ctx.conf.acs_passwd);
	curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC | CURLAUTH_DIGEST);
	memset(&acs_auth_challenge, 0, sizeof(acs_auth_challenge));
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, http_header_callback);

	icwmp_curl_set_tls(curl);
}

static bool is_time_synced(void)
{
	struct cwmp_dm_parameter param = {0};

	if (cwmp_ctx.time_synced)
		return true;

	// Status unreadable: keep full certificate validation
	if (!cwmp_get_parameter_value("Device.Time.Status", &param))
		return true;

	if (CWMP_STRCMP(param.value, "Synchronized") == 0 || CWMP_STRCMP(param.value, "Disabled") == 0) {
		CWMP_LOG(INFO, "Clock status [%s], ACS certificate validity dates checked again", param.value);
		cwmp_ctx.time_synced = true;
		return true;
	}

	return false;
}

static CURLcode ssl_ctx_no_time_check_cb(CURL *c __attribute__((unused)), void *ssl_ctx, void *arg __attribute__((unused)))
{
	X509_VERIFY_PARAM_set_flags(SSL_CTX_get0_param((SSL_CTX *)ssl_ctx), X509_V_FLAG_NO_CHECK_TIME);
	return CURLE_OK;
}

// TR-069 3.3: without accurate time, ignore the not-before/not-after dates of the ACS certificate
static void http_set_cert_time_check(CURL *c)
{
	if (cwmp_ctx.conf.insecure_enable || strncasecmp(cwmp_ctx.conf.acs_url, "https://", 8) != 0)
		return;

	if (is_time_synced()) {
		curl_easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, NULL);
		return;
	}

	if (curl_easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, ssl_ctx_no_time_check_cb) != CURLE_OK)
		CWMP_LOG(WARNING, "Clock not synchronized and TLS backend cannot skip certificate time checks");
}

void icwmp_curl_set_tls(CURL *c)
{
	if (c == NULL)
		return;

	http_set_cert_time_check(c);

	if (CWMP_STRLEN(cwmp_ctx.conf.acs_ssl_capath) !=0 ) {
		curl_easy_setopt(c, CURLOPT_CAPATH, cwmp_ctx.conf.acs_ssl_capath);
	} else if (CWMP_STRLEN(cwmp_ctx.conf.acs_ssl_cabundle) != 0) {
		curl_easy_setopt(c, CURLOPT_CAINFO, cwmp_ctx.conf.acs_ssl_cabundle);
	}

	if (cwmp_ctx.conf.insecure_enable) {
		curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, (long)false);
		curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
	}

	if (CWMP_STRLEN(cwmp_ctx.conf.cpe_client_cert) != 0 && file_exists(cwmp_ctx.conf.cpe_client_cert) &&
	    CWMP_STRLEN(cwmp_ctx.conf.cpe_client_key) != 0 && file_exists(cwmp_ctx.conf.cpe_client_key)) {
		curl_easy_setopt(c, CURLOPT_SSLCERT, cwmp_ctx.conf.cpe_client_cert);
		curl_easy_setopt(c, CURLOPT_SSLKEY, cwmp_ctx.conf.cpe_client_key);
	}
}

void icwmp_curl_set_interface(CURL *c, const char *l3_device)
{
	char ifname[IFNAMSIZ + 4] = {0};

	if (c == NULL || CWMP_STRLEN(l3_device) == 0)
		return;

	// "if!" forces curl to treat the value as an interface name only, never as an IP or hostname
	snprintf(ifname, sizeof(ifname), "if!%s", l3_device);
	curl_easy_setopt(c, CURLOPT_INTERFACE, ifname);
}

static void http_set_connection_options()
{
	curl_easy_setopt(curl, CURLOPT_URL, cwmp_ctx.conf.acs_url);
	http_set_protocols(curl);

	curl_easy_setopt(curl, CURLOPT_TIMEOUT, HTTP_TIMEOUT);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, HTTP_TIMEOUT);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);

	// Unless redirect_auth is set, send credentials to a redirected host only over verified https
	// and never downgrade to http
	if (cwmp_ctx.conf.redirect_auth) {
		curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 1L);
	} else if (strncasecmp(cwmp_ctx.conf.acs_url, "https://", 8) == 0) {
		http_set_redir_protocols_https(curl);
		if (!cwmp_ctx.conf.insecure_enable)
			curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 1L);
	}
	curl_easy_setopt(curl, CURLOPT_POSTREDIR, (long)CURL_REDIR_POST_ALL);
	curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
	curl_easy_setopt(curl, CURLOPT_IPRESOLVE, cwmp_ctx.net.ip_resolve);


	icwmp_curl_set_interface(curl, cwmp_ctx.net.l3_device);
}

static bool valid_cookie_path(const char *cookie)
{
	char *ptr = NULL;
	char *saveptr = NULL;
	int count;
	char value[5120] = {0};

	if (cookie == NULL)
		return false;

	snprintf(value, sizeof(value), "%s", cookie);
	/* path should be the third field */
	ptr = strtok_r(value, "\t", &saveptr);
	count = 1;
	while (ptr && count < 3) {
		ptr = strtok_r(NULL, "\t", &saveptr);
		count = count + 1;
	}

	if (ptr == NULL)
		return true;

	/* allowed path field to remain not filled in */
	if (strcmp(ptr, "TRUE") && strcmp(ptr, "FALSE")) {
		int i;
		int n = strlen(ptr);

		for (i = 0; i < n; i++) {
			switch (ptr[i]) {
			// ? " \ < > * | :
			// these characters can not be used in file or folder names
			//
			case '?':
			case '\\':
			case '<':
			case '>':
			case '*':
			case '|':
			case ':':
				return false;

			// some stupid site sends path value within ", so ignore if
			// first and last char of path
			//
			case '\"':
				if ((i != 0) && (i + 1 != n))
					return false;
				break;

			// Space and point can not be the last character of a file or folder names
			//
			case ' ':
			case '.':
				if ((i + 1 == n) || (ptr[i+1] == '/'))
					return false;
				break;

			// two slashes can not go straight
			//
			case '/':
				if (i > 0 && ptr[i - 1] == '/')
					return false;
				break;
			}
		}
	}

	return true;
}

static void http_filter_valid_cookie()
{
	struct curl_slist *cookies, *nc;
	/* get the known list of cookies */
	if (CURLE_OK != curl_easy_getinfo(curl, CURLINFO_COOKIELIST, &cookies))
		return;

	/* erasing curl's knowledge of cookies */
	curl_easy_setopt(curl, CURLOPT_COOKIELIST, "ALL");

	/* add the cookies having valid path */
	nc = cookies;
	while (nc) {
		if (valid_cookie_path(nc->data))
			curl_easy_setopt(curl, CURLOPT_COOKIELIST, nc->data);
		else
			CWMP_LOG(DEBUG, "Reject cookie (%s)", nc->data);

		nc = nc->next;
	}

	curl_slist_free_all(cookies);
}

static void http_set_header_list_options()
{
	switch (cwmp_ctx.conf.compression) {
	case COMP_NONE:
		break;
	case COMP_GZIP:
		curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip");
		header_list = curl_slist_append(header_list, "Content-Encoding: gzip");
		break;
	case COMP_DEFLATE:
		curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "deflate");
		header_list = curl_slist_append(header_list, "Content-Encoding: deflate");
		break;
	}
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
}

static void http_set_inout_options(char *msg_out, int msg_out_len, char **msg_in)
{
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, msg_out);
	if (msg_out)
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)msg_out_len);
	else
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, 0L);

	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_get_response);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, msg_in);
}

int icwmp_http_send_message(char *msg_out, int msg_out_len, char **msg_in)
{
	unsigned char buf[sizeof(struct in6_addr)];
	int tmp = 0;
	CURLcode res;
	long http_code = 0;
	char *ip = NULL;
	char errbuf[CURL_ERROR_SIZE];

	header_list = NULL;
	header_list = curl_slist_append(header_list, "User-Agent: iopsys-cwmp");
	if (!header_list)
		return -1;

	header_list = curl_slist_append(header_list, "Content-Type: text/xml");
	if (!header_list)
		return -1;

	if (cwmp_ctx.conf.http_disable_100continue) {
		header_list = curl_slist_append(header_list, "Expect:");
		if (!header_list)
			return -1;
	}

	http_set_connection_options();
	http_filter_valid_cookie();
	http_set_security_options();
	http_set_header_list_options();
	http_set_inout_options(msg_out, msg_out_len, msg_in);

	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

	*msg_in = (char *)calloc(1, sizeof(char));

	res = curl_easy_perform(curl);

	if (res != CURLE_OK) {
		size_t len = strlen(errbuf);
		if (len) {
			if (errbuf[len - 1] == '\n')
				errbuf[len - 1] = '\0';
			CWMP_LOG(ERROR, "libcurl: (%d) %s", res, errbuf);
		} else {
			CWMP_LOG(ERROR, "libcurl: [%d] %s", res, curl_easy_strerror(res));
		}
	}

	if (*msg_in && !strlen(*msg_in))
		FREE(*msg_in);

	curl_easy_getinfo(curl, CURLINFO_PRIMARY_IP, &ip);
	if (CWMP_STRLEN(ip)) {
		if (cwmp_ctx.ip_acs[0] == '\0' || strcmp(cwmp_ctx.ip_acs, ip) != 0) {
			CWMP_STRNCPY(cwmp_ctx.ip_acs, ip, sizeof(cwmp_ctx.ip_acs));
			tmp = inet_pton(AF_INET, ip, buf);
			if (tmp == 1) {
				tmp = 0;
			} else {
				tmp = inet_pton(AF_INET6, ip, buf);
			}

			if (tmp) {
				set_uci_path_value(VARSTATE_CONFIG, "icwmp.acs.ip6", cwmp_ctx.ip_acs);
			} else {
				set_uci_path_value(VARSTATE_CONFIG, "icwmp.acs.ip", cwmp_ctx.ip_acs);
			}
		}
	}

	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	if (http_code == 204) {
		CWMP_LOG(INFO, "Receive HTTP 204 No Content");
	}

	// A transport error is logged above; here the ACS answered but not with 200/204
	if (res == CURLE_OK && http_code != 200 && http_code != 204)
		CWMP_LOG(ERROR, "ACS replied HTTP %ld", http_code);

	if (http_code == 415) {
		cwmp_ctx.conf.compression = COMP_NONE;
		goto error;
	}
	if (http_code != 200 && http_code != 204)
		goto error;

	if (header_list) {
		curl_slist_free_all(header_list);
		header_list = NULL;
	}

	if (res)
		goto error;

	return 0;

error:
	FREE(*msg_in);
	if (header_list) {
		curl_slist_free_all(header_list);
		header_list = NULL;
	}
	return -1;
}

static void http_success_cr(void)
{
	CWMP_LOG(INFO, "Connection Request triggering ...");
	int retry = 0, rc = -1;
	while (rc != 0 && retry < 5) {
		// Flawfinder: ignore
		FILE *pp = popen("ubus call tr069 inform", "r"); // NOLINT(cert-env33-c): constant command
		if (pp) {
			int status = pclose(pp);
			rc = WEXITSTATUS(status);
		}
		retry = retry + 1;
	}

	if (rc != 0)
		CWMP_LOG(ERROR, "Failed to send Inform message after 5 retry");
}

static void http_cr_new_client(int client, bool service_available)
{
	FILE *fp = NULL;
	char data[BUFSIZ] = {0};
	char buffer[BUFSIZ] = {0};
	char auth_digest_buffer[BUFSIZ] = {0};
	int8_t auth_status = 0;
	bool auth_digest_checked = false;
	bool method_is_get = false;
	bool internal_error = false;
	char request_host[2049] = {0};
	char cr_http_get_head[HTTP_GET_HDR_LEN] = {0};
	fd_set rfds;
	struct timeval tv;
	int fd_feed = 0;
	int status = 0;

	pthread_mutex_lock(&mutex_config_load);
	char *username = (strlen(cwmp_ctx.conf.cpe_userid) != 0) ? strdup(cwmp_ctx.conf.cpe_userid) : NULL;
	char *password = (strlen(cwmp_ctx.conf.cpe_passwd) != 0) ? strdup(cwmp_ctx.conf.cpe_passwd) : NULL;
	char *cr_path = (strlen(cwmp_ctx.conf.connection_request_path) != 0) ? strdup(cwmp_ctx.conf.connection_request_path) : NULL;
	int cr_timeout = cwmp_ctx.conf.cr_timeout;
	pthread_mutex_unlock(&mutex_config_load);

	if (!username || !password) {
		// if we dont have username or password configured proceed with connecting to ACS
		CWMP_LOG(WARNING, "CPE username/password not defined - 503");
		service_available = false;
		goto http_end;
	}

	snprintf(cr_http_get_head, sizeof(cr_http_get_head), "GET %s HTTP/1.1", cr_path);
	CWMP_MEMSET(auth_digest_buffer, 0, BUFSIZ);

	/* Initialize timeout of select, so that it will wait for specific time
	 * period before timed out to receive data from client. Otherwise if client
	 * will not send any data after a successful connection then server will
	 * wait forever and not entertain any other connection requests
	 */
	tv.tv_sec = cr_timeout;
	tv.tv_usec = 0;
	FD_ZERO(&rfds);
	FD_SET(client, &rfds);

	/* Make FD non blocking, so that no operation on FD will block and make the
	 * server halt forever.
	 */
	if (fcntl(client, F_SETFL, O_NONBLOCK) < 0) {
		CWMP_LOG(ERROR, "Failed to set NONBLOCK");
		goto http_end;
	}

	fp = fdopen(client, "r+");
	if (fp == NULL) {
		CWMP_LOG(ERROR, "Failed to open client socket");
		goto http_end;
	}

	CWMP_LOG(DEBUG, "Processing CR service_available %d, client %d", service_available, client);
	bool read_done = false;
	/* Perform read from FD until all required data are collected or
	 * HTTP_FD_FEEDS_COUNT number of read operation has been performed.
	 * So that flooding of data not blocks the server.
	 */
	while (!read_done && fd_feed < HTTP_FD_FEEDS_COUNT) {
		status = select(client+1, &rfds, NULL, NULL, &tv);
		if (status <= 0) {
			CWMP_LOG(INFO, "TIMEOUT occurred or select failed");
			break;
		}

		/* Check how many bytes available in the FD */
		int read_bytes = 0;
		if (ioctl(client, FIONREAD, &read_bytes) == -1) {
			CWMP_LOG(INFO, "ioctl failed");
			break;
		}

		if (read_bytes < 1) {
			/* It means the client has been disconnected */
			CWMP_LOG(INFO, "client disconnected");
			break;
		}

		/* Read upto the number of bytes or HTTP_FD_FEEDS_COUNT number of
		 * read operation whichever is earlier, to avoid halt on data flooding
		 */
		while (read_bytes > 0 && fd_feed < HTTP_FD_FEEDS_COUNT) {
			if (fgets(buffer, sizeof(buffer), fp) == NULL) {
				CWMP_LOG(INFO, "No more data from FD");
				break;
			}

			size_t buf_len = strlen(buffer);
			if (buf_len == 0) {
				/* line starts with a NUL byte, not a valid HTTP request */
				CWMP_LOG(INFO, "Invalid data in request");
				read_done = true;
				break;
			}

			read_bytes = read_bytes - buf_len;
			fd_feed = fd_feed + 1;

			/* Check if a whole line has been read, since a non blocking FD so
			 * possible to have fewer bytes than its in whole line based on the
			 * availability of data in the FD
			 */
			if (buffer[buf_len - 1] != '\n') {
				/* there should be more data in current line, store the current
				 * data and wait for next read if max data length not exceeded
				 */
				size_t avail_space = (size_t)(sizeof(data) - strlen(data));
				if (buf_len < avail_space) {
					CWMP_LOG(DEBUG, "Continue buffer overrun %d=>%d", buf_len, avail_space);
					strncat(data, buffer, buf_len);
					continue;
				}
			} else {
				/* A whole line has been read, so store it if max data length is
				 * not exceeded and process the data
				 */
				size_t avail_space = (size_t)(sizeof(data) - strlen(data));
				if (buf_len < avail_space) {
					//strncat(data, buffer, buf_len);
					snprintf(data+strlen(data), avail_space, "%s", buffer);
				}
			}

			strip_lead_trail_char(data, '\n');
			strip_lead_trail_char(data, '\r');

			if (strlen(data) == 0) {
				/* empty line reached */
				CWMP_LOG(DEBUG, "Empty line found in packet");
				read_done = true;
				break;
			}

			if (fd_feed == 1 && (strstr(data, "GET ") == NULL || strstr(data, "HTTP/1.1") == NULL)) {
				CWMP_LOG(INFO, "GET not found at initial:: %s", data);
				read_done = true;
				break;
			}

			CWMP_LOG(DEBUG, "Data:: (%s)", data);

			if (strstr(data, "GET ") != NULL && strstr(data, "HTTP/1.1") != NULL) {
				// check if extra url parameter then ignore extra params
				int j = 0;
				bool ignore = false;
				char rec_http_get_head[HTTP_GET_HDR_LEN] = {0};

				CWMP_MEMSET(rec_http_get_head, 0, HTTP_GET_HDR_LEN);
				for (size_t i = 0; i < strlen(data) && j < (HTTP_GET_HDR_LEN - 1); i++) {
					if (data[i] == '?')
						ignore = true;
					if (data[i] == ' ')
						ignore = false;
					if (ignore == false) {
						rec_http_get_head[j] = data[i];
						j++;
					}
				}

				if (!strncasecmp(rec_http_get_head, cr_http_get_head, strlen(cr_http_get_head))) {
					method_is_get = true;
				} else {
					CWMP_LOG(WARNING, "Get header [%s] mismatch[%s]", rec_http_get_head, cr_http_get_head);
				}
			}

			if (!strncasecmp(data, "Authorization: Digest ", strlen("Authorization: Digest "))) {
				auth_digest_checked = true;
				CWMP_STRNCPY(auth_digest_buffer, data, BUFSIZ);
			}

			if (strncasecmp(data, "Host: ", strlen("Host: ")) == 0 && strlen(data) > strlen("Host: ")) {
				snprintf(request_host, sizeof(request_host), "http://%s", data + strlen("Host: "));
			}

			CWMP_MEMSET(data, 0, sizeof(data));
		}
	}

	if (!service_available || !method_is_get) {
		goto http_end;
	}

	CWMP_LOG(DEBUG, "Received host: (%s)", request_host);
	int auth_check = validate_http_digest_auth("GET", cr_path, auth_digest_buffer + strlen("Authorization: Digest "), REALM, username, password, cwmp_ctx.conf.session_timeout, request_host);

	if (auth_check == -1) { /* invalid nonce */
		CWMP_LOG(INFO, "Auth check failed for incoming CR");
		internal_error = true;
		goto http_end;
	}
	if (auth_digest_checked && auth_check == 1)
		auth_status = 1;
	else
		auth_status = 0;
http_end:
	if (fp) {
		fflush(fp);
	}

	if (!service_available || !method_is_get) {
		CWMP_LOG(INFO, "Receive Connection Request: Return 503 Service Unavailable");
		if (fp) {
			fputs("HTTP/1.1 503 Service Unavailable\r\n", fp);
			fputs("Connection: close\r\n", fp);
			fputs("Content-Length: 0\r\n", fp);
			fputs("\r\n", fp);
			fclose(fp); // also closes client
		} else {
			close(client);
		}
	} else if (auth_status) {
		CWMP_LOG(INFO, "Receive Connection Request: success authentication");
		if (fp) {
			fputs("HTTP/1.1 200 OK\r\n", fp);
			fputs("Connection: close\r\n", fp);
			fputs("Content-Length: 0\r\n", fp);
			fputs("\r\n", fp);
			fclose(fp); // also closes client
		} else {
			close(client);
		}
		http_success_cr();
	} else if (internal_error) {
		CWMP_LOG(INFO, "Receive Connection Request: Return 500 Internal Error");
		if (fp) {
			fputs("HTTP/1.1 500 Internal Server Error\r\n", fp);
			fputs("Connection: close\r\n", fp);
			fputs("Content-Length: 0\r\n", fp);
			fputs("\r\n", fp);
			fclose(fp); // also closes client
		} else {
			close(client);
		}
	} else {
		CWMP_LOG(INFO, "Receive Connection Request: Return 401 Unauthorized");
		if (fp) {
			fputs("HTTP/1.1 401 Unauthorized\r\n", fp);
			fputs("Connection: close\r\n", fp);
			http_authentication_failure_resp(fp, "GET", cr_path, REALM, OPAQUE);
			fputs("\r\n", fp);
			fputs("\r\n", fp);
			fclose(fp); // also closes client
		} else {
			close(client);
		}
	}

	FREE(username);
	FREE(password);
	FREE(cr_path);
}

static unsigned short get_prev_connection_request_port(void)
{
	char value[BUF_SIZE_16] = {0};
	unsigned short prev_cr_port = 0;

	prev_cr_port = (unsigned short)(cwmp_ctx.conf.connection_request_port);

	get_uci_path_value(VARSTATE_CONFIG, "icwmp.cpe.port", value, BUF_SIZE_16);
	if (strlen(value) != 0) {
		unsigned short temp = (unsigned short)strtoul(value, NULL, 10);
		if (temp > 0) {
			prev_cr_port = temp;
		}
	}

	return prev_cr_port;
}

void icwmp_http_server_init(void)
{
	int y = 0;
	struct sockaddr_in6 server = { 0 };
	unsigned short cr_port = 0;
	unsigned short prev_cr_port = get_prev_connection_request_port();
	int max_retry = cwmp_ctx.conf.cpe_bind_retries;

	for (;;) {
		cr_port = (unsigned short)(cwmp_ctx.conf.connection_request_port);
		//Create socket
		if (cwmp_stop)
			return;

		cwmp_ctx.cr_socket_desc = socket(AF_INET6, SOCK_STREAM, 0);
		if (cwmp_ctx.cr_socket_desc == -1) {
			CWMP_LOG(ERROR, "Could not open server socket for Connection Requests, Error no is : %d, Error description is : %s", errno, strerror(errno));
			sleep(1);
			continue;
		}

		fcntl(cwmp_ctx.cr_socket_desc, F_SETFD, fcntl(cwmp_ctx.cr_socket_desc, F_GETFD) | FD_CLOEXEC);

		int reusaddr = 1;
		if (setsockopt(cwmp_ctx.cr_socket_desc, SOL_SOCKET, SO_REUSEADDR, &reusaddr, sizeof(int)) < 0) {
			CWMP_LOG(WARNING, "setsockopt(SO_REUSEADDR) failed");
		}

		//Prepare the sockaddr_in structure
		server.sin6_family = AF_INET6;
		server.sin6_addr = in6addr_any;

		for (;;) {
			if (cwmp_stop)
				return;

			CWMP_LOG(INFO, "Trying to use connection request port: %d", cr_port);
			server.sin6_port = htons(cr_port);
			//Bind
			if (bind(cwmp_ctx.cr_socket_desc, (struct sockaddr *)&server, sizeof(server)) < 0) {
				//print the error message
				CWMP_LOG(ERROR, "Could not bind server socket on port %d, Err no: %d, Err string: %s", cr_port, errno, strerror(errno));

				if (max_retry == 0) {
					// Need to infinitely try with configured port
					sleep(2);
					continue;
				}

				if (y < max_retry) {
					// retry with same port for max_retry times
					y = y + 1;
					sleep(2);
					continue;
				}

				// Max retries expired, switch to next random port
				y = 0;
				cr_port = cr_port + 1;
				sleep(2);
				continue;
			}

			break;
		}
		break;
	}

	if (cr_port != prev_cr_port) {
		set_cpe_port_conf(cr_port);
		cwmp_ctx.cr_ip_port_change = true;
	}

	CWMP_LOG(INFO, "Connection Request server initiated with the port: %d", cr_port);
}

void icwmp_http_server_listen(void)
{
	int c;
	int cr_request = 0;
	time_t restrict_start_time = 0;
	bool restrict_started = false;
	struct sockaddr_in6 client;

	//Listen
	listen(cwmp_ctx.cr_socket_desc, 5);

	//Accept and incoming connection
	c = sizeof(struct sockaddr_in);
	do {
		if (cwmp_stop)
			return;

		int client_sock = accept(cwmp_ctx.cr_socket_desc, (struct sockaddr *)&client, (socklen_t *)&c);
		if (client_sock < 0) {
			if (errno == EINTR)
				continue;

			CWMP_LOG(ERROR, "# Accept failure sock[%d], err [%s]", client_sock, strerror(errno));
			shutdown(cwmp_ctx.cr_socket_desc, SHUT_RDWR);
			icwmp_http_server_init();
			if (cwmp_stop)
				return;

			listen(cwmp_ctx.cr_socket_desc, 5);
			cr_request = 0;
			restrict_started = false;
			continue;
		}

		bool service_available;
		time_t current_time;

		/* A step of the wall clock must not move the end of the period */
		struct timespec now = {0};

		clock_gettime(CLOCK_MONOTONIC, &now);
		current_time = now.tv_sec;
		service_available = true;
		if (!restrict_started || ((current_time - restrict_start_time) > CONNECTION_REQUEST_RESTRICT_PERIOD)) {
			restrict_started = true;
			restrict_start_time = current_time;
			cr_request = 1;
		} else {
			cr_request++;
			if (cr_request > CONNECTION_REQUEST_RESTRICT_REQUEST) {
				if (cr_request == CONNECTION_REQUEST_RESTRICT_REQUEST + 1) {
					CWMP_LOG(WARNING, "Too many connection requests %d, block CR for the rest of the %d Sec period", cr_request, CONNECTION_REQUEST_RESTRICT_PERIOD);
				}
				service_available = false;
			}
		}
		http_cr_new_client(client_sock, service_available);
	} while (1);
}
