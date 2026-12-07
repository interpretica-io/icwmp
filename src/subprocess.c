/*
 *	This program is free software: you can redistribute it and/or modify
 *	it under the terms of the GNU General Public License as published by
 *	the Free Software Foundation, either version 2 of the License, or
 *	(at your option) any later version.
 *
 *	Copyright (C) 2013-2021 iopsys Software Solutions AB
 *	  Author Omar Kallel <omar.kallel@pivasoftware.com>
 *
 */

#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "common.h"
#include "subprocess.h"
#include "log.h"

#define END_TASK "{\"task\":\"end\"}"
#define EXIT_TASK "{\"task\":\"exit\"}"

typedef char* (*task_function)(char *task_arg);

static int pipefd1[2], pipefd2[2];

// Read one NUL terminated message of any length; NULL on EOF or error
static char *read_message(int fd)
{
	size_t len = 0, size = 0;
	char *msg = NULL;

	while (1) {
		char c;
		ssize_t n = read(fd, &c, 1);

		if (n < 0 && errno == EINTR)
			continue;

		if (n <= 0) {
			FREE(msg);
			return NULL;
		}

		if (len + 1 >= size) {
			size_t new_size = size ? size * 2 : 512;
			char *tmp = realloc(msg, new_size);

			if (tmp == NULL) {
				FREE(msg);
				return NULL;
			}
			msg = tmp;
			size = new_size;
		}

		msg[len++] = c;
		if (c == '\0')
			return msg;
	}
}

// Write a message with its NUL terminator
static bool write_message(int fd, const char *msg)
{
	size_t len = strlen(msg) + 1, off = 0;

	while (off < len) {
		ssize_t n = write(fd, msg + off, len - off);

		if (n < 0 && errno == EINTR)
			continue;

		if (n <= 0)
			return false;

		off += (size_t)n;
	}

	return true;
}

static bool check_task_name(char *task, const char *name)
{
	struct blob_buf bbuf;

	if (task && strcmp(task, "{}") == 0)
		return false;

	CWMP_MEMSET(&bbuf, 0, sizeof(struct blob_buf));
	blob_buf_init(&bbuf, 0);

	if (blobmsg_add_json_from_string(&bbuf, task) == false) {
		blob_buf_free(&bbuf);
		return false;
	}

	const struct blobmsg_policy p[1] = { { "task", BLOBMSG_TYPE_STRING } };

	struct blob_attr *tb[1] = { NULL };
	blobmsg_parse(p, 1, tb, blobmsg_data(bbuf.head), blobmsg_len(bbuf.head));
	if (tb[0] == NULL) {
		blob_buf_free(&bbuf);
		return false;
	}

	char *task_name = blobmsg_get_string(tb[0]);

	if (CWMP_STRCMP(task_name, name) == 0) {
		blob_buf_free(&bbuf);
		return true;
	}
	blob_buf_free(&bbuf);
	return false;
}

bool check_task_is_end(char *task)
{
	return check_task_name(task, "end");
}

bool check_task_is_exit(char *task)
{
	return check_task_name(task, "exit");
}

int subprocess_start(task_function task_fun)
{
	if(task_fun == NULL)
		return CWMP_GEN_ERR;

	pid_t p;

	if (pipe2(pipefd1, O_CLOEXEC) == -1) {
		CWMP_LOG(ERROR, "pipefd1 failed\n");
		return CWMP_GEN_ERR;
	}

	if (pipe2(pipefd2, O_CLOEXEC) == -1) {
		CWMP_LOG(ERROR, "pipefd2 failed\n");
		close(pipefd1[0]);
		close(pipefd1[1]);
		return CWMP_GEN_ERR;
	}

	p = fork();
	if (p < 0) {
		CWMP_LOG(ERROR, "fork failed: %s", strerror(errno));
		close(pipefd1[0]);
		close(pipefd1[1]);
		close(pipefd2[0]);
		close(pipefd2[1]);
		return CWMP_GEN_ERR;
	}

	if (p == 0) {
		// Keep only our ends, so a dead parent shows up as EOF
		close(pipefd1[1]);
		close(pipefd2[0]);

		while(1) {
			bool ret = false;

			char *from_parent = read_message(pipefd1[0]); //The received string should has the form {"task":"TaskName", "arg1_name":"xxx", "arg2_name":"xxxx"}
			if (from_parent == NULL)
				exit(EXIT_FAILURE);

			if (strlen(from_parent) == 0) {
				free(from_parent);
				continue;
			}

			//get the task name if the task name is end
			if (check_task_is_end(from_parent)) {
				free(from_parent);
				exit(write_message(pipefd2[1], EXIT_TASK) ? EXIT_SUCCESS : EXIT_FAILURE);
			}

			char *to_child = task_fun(from_parent);
			free(from_parent);

			struct blob_buf bbuf;
			CWMP_MEMSET(&bbuf, 0, sizeof(struct blob_buf));
			blob_buf_init(&bbuf, 0);
			blobmsg_add_string(&bbuf, "ret", to_child ? to_child : "500");
			char *to_child_json = blobmsg_format_json(bbuf.head, true);

			ret = to_child_json && write_message(pipefd2[1], to_child_json);

			FREE(to_child);
			FREE(to_child_json);
			blob_buf_free(&bbuf);

			if (!ret) {
				exit(EXIT_FAILURE);
			}
		}
	}

	// Keep only our ends, so a dead child shows up as EOF
	close(pipefd1[0]);
	close(pipefd2[1]);

	CWMP_LOG(INFO, "Subprocess started with PID [%d]", p);
	return CWMP_OK;
}

char *execute_task_in_subprocess(const char *task)
{
	char *ret = NULL;

	if (CWMP_STRLEN(task) == 0)
		task = END_TASK;

	if (!write_message(pipefd1[1], task)) {
		CWMP_LOG(ERROR, "write to child failed\n");
		goto out;
	}

	while(1) {
		char *from_child = read_message(pipefd2[0]);
		if (from_child == NULL) {
			CWMP_LOG(ERROR, "read from child failed\n");
			break;
		}

		if(strlen(from_child) == 0) {
			free(from_child);
			continue;
		}
		//The received string from the child should has the format {"task":"exit"} or {"ret":"exit"}
		if (check_task_is_exit(from_child)){
			free(from_child);
			break;
		}

		struct blob_buf bbuf;
		CWMP_MEMSET(&bbuf, 0, sizeof(struct blob_buf));
		blob_buf_init(&bbuf, 0);
		bool parsed = blobmsg_add_json_from_string(&bbuf, from_child);
		free(from_child);
		if (parsed == false) {
			blob_buf_free(&bbuf);
			continue;
		}
		const struct blobmsg_policy p[1] = { { "ret", BLOBMSG_TYPE_STRING } };
		struct blob_attr *tb[1] = { NULL };
		blobmsg_parse(p, 1, tb, blobmsg_data(bbuf.head), blobmsg_len(bbuf.head));
		if (tb[0] == NULL) {
			blob_buf_free(&bbuf);
			continue;
		}
		FREE(ret);
		ret = strdup(blobmsg_get_string(tb[0]));
		blob_buf_free(&bbuf);
		if (!write_message(pipefd1[1], END_TASK)) {
			CWMP_LOG(ERROR, "write to child failed\n");
			goto out;
		}
	}

out:
	close(pipefd2[0]);
	close(pipefd1[1]);

	return ret;
}
