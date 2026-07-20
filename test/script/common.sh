#!/bin/bash

connection_request_path="http://acs:7557/devices/XXX-FirstClass-000000001/tasks?timeout=3000&connection_request"
icwmp_log_file="/var/log/icwmpd.log"
icwmp_master_log="icwmpd_debug.txt"
last_req=0

valid_request()
{
	message="$1"
	title="$2"
	# Under valgrind + a loaded CI runner, a CWMP session can take much
	# longer than on native/idle hardware, so give the log line a generous
	# window to show up instead of assuming near-native session timing.
	retry=60
	message_line=""
	while [ $retry -gt 0 ]; do
		message_line=`grep -n "$message" $icwmp_log_file 2>/dev/null | awk -F ":" 'BEGIN { ORS=" " }; {print $1}'`
		if [[ ! -z $message_line ]]; then
			break
		fi
		retry=`expr $retry - 1`
		sleep 1
	done
	if [[ -z $message_line ]]; then
		echo "Error: No $title Message found (waited 60s)" >> ./funl-test-debug.log
		exit 1
	fi
	second_instance=`echo $message_line | awk '{print $2}'`
	if [[ ! -z $second_instance ]]; then
		echo "Error: There are multiple $title Message" >> ./funl-test-debug.log
		exit 1
	fi
	if [ $last_req -ge $message_line ]; then
		echo "Error: Failed session wrong order of requests" >> ./funl-test-debug.log
		exit 1
	fi
	last_req=$message_line
}

function check_session()
{
	last_req=0
	rpc_method=$1
	echo "Check RPC Method: $rpc_method" >> ./funl-test-debug.log
	
	echo "Check Inform" >> ./funl-test-debug.log
	valid_request "<cwmp:Inform>" "Inform"
	valid_request "<cwmp:InformResponse>" "InformResponse"

	#echo "Check Empty message" >> ./funl-test-debug.log
	#valid_request "Send empty message to the ACS" "Empty"
	
	echo "Check RPC method" >> ./funl-test-debug.log
	valid_request "<cwmp:$rpc_method>" "$rpc_method"
	valid_request "<cwmp:${rpc_method}Response>" "${rpc_method}Response"
	
	echo "Check End Session" >> ./funl-test-debug.log
	valid_request "Receive HTTP 204 No Content" "End Session"
	
	echo "Tests pass" >> ./funl-test-debug.log
}

function remove_icwmp_log()
{
	if [ -f "$icwmp_log_file" ]; then
		cat "$icwmp_log_file" >> "$icwmp_master_log"
	fi

	rm -f $icwmp_log_file
	if [ -f "$icwmp_log_file" ]; then
		echo "$icwmp_log_file exists" >> ./funl-test-debug.log
		exit 1
	fi
}

function print_tag_value()
{
	rpc_method=$1
	tag=$2
	output=$(sed -n "/<"$rpc_method">/,/<\/"$rpc_method">/p" $icwmp_log_file)
	xml_data=$(echo $output | grep -o "<"$rpc_method">.*<\/"$rpc_method">")

	tag_value=`grep -oPm1 "(?<=<$tag>)[^<]+" <<< "$xml_data"`
	echo $tag_value
}

function wait_for_session_end()
{
	# A session triggered right after a fresh restart can be waiting behind
	# icwmpd's own (valgrind-slowed) startup and forced-parameter lookups,
	# so this needs a much longer budget than "a few seconds" on native
	# hardware. Keep the same short per-attempt ubus timeout (so a genuinely
	# busy session doesn't block us), but retry for a lot longer overall.
	count=60

	while [ $count -gt 0 ];
	do
		res="$(ubus -t 1 call tr069 status 2>/dev/null)"
		ret="$?"
		if [ "${ret}" = "7" ] || [ -z "${res}" ]; then
			# ubus timeout, may be busy in session (or icwmpd/ubus not up yet)
			count=`expr $count - 1`
			sleep 1
			continue
		fi

		break;
	done

	if [ $count -eq 0 ]; then
		echo "Warning: wait_for_session_end gave up waiting for tr069 status to respond" >> ./funl-test-debug.log
	fi
}
