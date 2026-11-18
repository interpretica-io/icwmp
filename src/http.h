/*
 * http.h - API for HTTP exchanges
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
#ifndef _FREECWMP_HTTP_H__
#define _FREECWMP_HTTP_H__

#include <curl/curl.h>

#include "common.h"

#define HTTP_TIMEOUT 60L

// CURLOPT_PROTOCOLS_STR needs libcurl 7.85, the bitmask option is deprecated from 7.85
static inline void http_set_protocols(CURL *c)
{
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
#else
	curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
}

// CURLOPT_REDIR_PROTOCOLS_STR needs libcurl 7.85, the bitmask option is deprecated from 7.85
static inline void http_set_redir_protocols_https(CURL *c)
{
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
}

void http_set_timeout(void);
void icwmp_curl_set_tls(CURL *c);
void icwmp_curl_set_interface(CURL *c, const char *l3_device);

int icwmp_http_client_init();
void icwmp_http_client_exit(void);
int icwmp_http_send_message(char *msg_out, int msg_out_len, char **msg_in);

void icwmp_http_server_listen(void);
void icwmp_http_server_init(void);
#endif
