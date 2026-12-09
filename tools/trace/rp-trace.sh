#!/bin/sh
#
# Run rpki-client under strace and record the system calls the external
# rsync children need for strace2rplog.py: process creation, sockets,
# connect(2) and its result, DNS queries and answers.
#
# usage: rp-trace.sh [--no-convert] <output directory> -- <rpki-client arguments>
#
# The rpki-client binary is $RPKI_CLIENT, or src/rpki-client of this
# source tree. Its stdout and stderr go to <dir>/rpki.out and
# <dir>/rpki.log, the traces to <dir>/st.<pid>, the run time of the
# whole wrapper to <dir>/trace.time.
#
# When rpki-client has ended (whatever its exit code), strace2rplog.py
# of this directory is run with --merge and writes <dir>/trace.log and
# <dir>/merged.log; --no-convert skips that. Without python3 or if the
# conversion fails there is only a warning. The exit code is always the
# one of rpki-client.

set -u

usage() {
	echo "usage: $0 [--no-convert] <output directory> -- <rpki-client arguments>" >&2
	exit 2
}

convert=1
if [ $# -ge 1 ] && [ "$1" = "--no-convert" ]; then
	convert=0
	shift
fi
[ $# -ge 2 ] || usage
out=$1
shift
[ "$1" = "--" ] || usage
shift

here=$(cd "$(dirname "$0")" && pwd)
client=${RPKI_CLIENT:-$here/../../src/rpki-client}
[ -x "$client" ] || { echo "$0: $client: not executable" >&2; exit 2; }
command -v strace >/dev/null || { echo "$0: strace not found" >&2; exit 2; }

mkdir -p "$out" || exit 2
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

start=$(date +%s.%N)
strace -f -ff -ttt -qq -s 256 --seccomp-bpf -e trace="$calls" \
    -o "$out/st" -- "$client" "$@" >"$out/rpki.out" 2>"$out/rpki.log"
rc=$?
end=$(date +%s.%N)

elapsed=$(echo "$start $end" | awk '{ printf "%.3f", $2 - $1 }')
printf 'elapsed_s=%s rc=%d\n' "$elapsed" "$rc" >"$out/trace.time"
echo "rp-trace: rc=$rc elapsed_s=$elapsed, output in $out" >&2

if [ $convert -eq 1 ]; then
	if ! command -v python3 >/dev/null; then
		echo "$0: warning: python3 not found, trace.log not made" >&2
	elif ! python3 "$here/strace2rplog.py" --merge "$out"; then
		echo "$0: warning: strace2rplog.py failed" >&2
	fi
fi
exit $rc
