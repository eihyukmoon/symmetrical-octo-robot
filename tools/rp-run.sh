#!/bin/sh
#
# Run rpki-client and collect its log in one file.
#
# usage: rp-run.sh [--strace] <output directory> -- <rpki-client arguments>
#
# The rpki-client binary is $RPKI_CLIENT, or src/rpki-client of this
# source tree. Its stderr goes through rp-stamp.py to <dir>/run.log:
# RPLOG lines ("<time> RPLOG <proc>: ...") as they are, every other line
# with the time it was written in front, in the same format, so that
# every line starts with its time. Its stdout (the summary) goes through
# rp-stamp.py too, into a temporary file in <dir> that is put at the end
# of run.log when rpki-client has exited, so it never mixes with the
# stderr lines. The first line of run.log is run_info (rp-stamp.py
# --run-info): the git describe of this source tree, the rpki-client
# arguments, the rsync program (-e) and its version. Without python3
# there is no run_info and stderr and stdout go to run.log as they are,
# with a warning.
#
# --strace: rpki-client runs under strace, which records the system calls
# the external rsync children need for trace/strace2rplog.py (process
# creation, sockets, connect(2) and its result, DNS queries and answers)
# in <dir>/st.<pid>. After the run (and after the stdout is in run.log)
# strace2rplog.py puts its lines (rsync_dns, rsync_connect, trace_summary
# as the last line) into run.log and
# the st.* and trace.log files are removed. If the conversion cannot be
# done they are kept, with a warning; strace2rplog.py <dir> can then be
# run again by hand.
#
# The exit code is always the one of rpki-client.

set -u

usage() {
	echo "usage: $0 [--strace] <output directory> -- <rpki-client arguments>" >&2
	exit 2
}

trace=0
if [ $# -ge 1 ] && [ "$1" = "--strace" ]; then
	trace=1
	shift
fi
[ $# -ge 2 ] || usage
out=$1
shift
[ "$1" = "--" ] || usage
shift

here=$(cd "$(dirname "$0")" && pwd)
client=${RPKI_CLIENT:-$here/../src/rpki-client}
[ -x "$client" ] || { echo "$0: $client: not executable" >&2; exit 2; }
if [ $trace -eq 1 ]; then
	command -v strace >/dev/null ||
	    { echo "$0: strace not found" >&2; exit 2; }
fi

mkdir -p "$out" || exit 2
if [ -e "$out/run.log" ]; then
	echo "$0: $out/run.log already exists" >&2
	exit 2
fi
if ls "$out"/st.* >/dev/null 2>&1; then
	echo "$0: $out already has st.* files" >&2
	exit 2
fi

# The system calls looked at by strace2rplog.py (see LOGFORMAT.md, 10):
# - execve, clone*, fork, vfork: which processes are rsync and their
#   children ('?': no error where the call does not exist, e.g. vfork)
# - socket: type and family of each descriptor
# - connect, getsockopt (SO_ERROR): TCP attempt and its result
# - sendto, sendmmsg, recvfrom: DNS queries and answers of getaddrinfo
# poll(2) is not traced: rsync calls it for every transfer. A connect
# timeout is seen as the SIGALRM that strace always prints.
calls='execve,clone,?clone3,?fork,?vfork,socket,connect,getsockopt,sendto,sendmmsg,recvfrom'

py=1
command -v python3 >/dev/null || py=0

# run_info, before the arguments get the strace command in front
if [ $py -eq 1 ]; then
	python3 "$here/rp-stamp.py" --run-info "$here/.." "$@" >"$out/run.log" ||
	    echo "$0: warning: run_info failed" >&2
else
	: >"$out/run.log"
fi

if [ $trace -eq 1 ]; then
	set -- strace -f -ff -ttt -qq -s 256 --seccomp-bpf -e trace="$calls" \
	    -o "$out/st" -- "$client" "$@"
else
	set -- "$client" "$@"
fi

# stdout of rpki-client until it has exited
tmp=$(mktemp "$out/.stdout.XXXXXX") || exit 2
trap 'rm -f "$tmp"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

start=$(date +%s.%N)
if [ $py -eq 1 ]; then
	# stderr through one rp-stamp.py to run.log, stdout (fd 4) through
	# another to the temporary file; the exit code of rpki-client comes
	# back on fd 3, not the one of a filter
	rc=$( { { { "$@" 2>&1 >&4 3>&- 4>&-; echo $? >&3; } |
	    python3 "$here/rp-stamp.py" >>"$out/run.log" 3>&- 4>&-; } 4>&1 |
	    python3 "$here/rp-stamp.py" >"$tmp" 3>&-; } 3>&1 )
else
	echo "$0: warning: python3 not found, run.log has no times" \
	    "and no run_info" >&2
	"$@" >"$tmp" 2>>"$out/run.log"
	rc=$?
fi
end=$(date +%s.%N)
cat "$tmp" >>"$out/run.log"
rm -f "$tmp"

elapsed=$(echo "$start $end" | awk '{ printf "%.3f", $2 - $1 }')
echo "rp-run: rc=$rc elapsed_s=$elapsed, output in $out" >&2

if [ $trace -eq 1 ]; then
	if [ $py -eq 0 ]; then
		echo "$0: warning: python3 not found, st.* files kept" >&2
	elif python3 "$here/trace/strace2rplog.py" "$out"; then
		rm -f "$out"/st.* "$out/trace.log"
	else
		echo "$0: warning: strace2rplog.py failed, st.* files kept" >&2
	fi
fi
exit $rc
