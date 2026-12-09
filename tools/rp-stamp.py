#!/usr/bin/env python3
"""Copy stdin to stdout line by line. An RPLOG line of rpki-client

  2026-12-09T01:38:10.927021Z RPLOG parent: ...

is written as it is, any other line gets the time it was read in front,
in the same format:

  2026-12-09T01:38:10.927129Z rpki-client: ...

Each line is written and flushed as soon as it is read. Used by
tools/rp-run.sh for the stderr and the stdout of rpki-client.

rp-stamp.py --run-info <source tree> <rpki-client arguments> prints the
run_info line rp-run.sh puts first in run.log:

  <time> RPLOG rp-run: run_info commit="" argv="" rsync_prog=""
      rsync_version=""

commit is the git describe of the source tree (unknown without git),
argv the rpki-client arguments and rsync_prog the program of -e (rsync
without -e), both with the home directory ($HOME and the home of
SUDO_USER) shown as ~; rsync_version is the first line of its
--version, unknown if there is none. Quoted values are escaped like
rplog_str() of src/main.c.
"""
import os
import pwd
import signal
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                'trace'))
from strace2rplog import RPLOG_LINE, rplog_str  # noqa: E402

# getopt(3) string of rpki-client (src/main.c)
OPTSTRING = '0Ab:Bcd:e:fH:jmNnop:P:Rs:S:t:vVx'


def stamp():
    ns = time.time_ns()
    s, us = divmod(ns // 1000, 1000000)
    return (time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(s)) +
            '.%06dZ ' % us).encode()


def homes():
    """$HOME and the home of SUDO_USER, without trailing '/'."""
    out = []
    h = [os.environ.get('HOME')]
    user = os.environ.get('SUDO_USER')
    if user:
        try:
            h.append(pwd.getpwnam(user).pw_dir)
        except KeyError:
            pass
    for d in h:
        d = (d or '').rstrip('/')
        if d and d not in out:
            out.append(d)
    return out


def tilde(s, hs):
    """Home directory at the start of a path (start of s, after = : ,)
    shown as ~."""
    out, i = [], 0
    while i < len(s):
        if i == 0 or s[i - 1] in '=:,':
            for d in hs:
                if s.startswith(d, i) and (len(s) == i + len(d) or
                                           s[i + len(d)] == '/'):
                    out.append('~')
                    i += len(d)
                    break
            else:
                out.append(s[i])
                i += 1
            continue
        out.append(s[i])
        i += 1
    return ''.join(out)


def rsync_prog(args):
    """Argument of the last -e as getopt(3) of rpki-client sees it."""
    prog = 'rsync'
    i = 0
    while i < len(args):
        a = args[i]
        i += 1
        if a == '--':
            break
        if not a.startswith('-') or a == '-':
            continue        # GNU getopt goes on after operands
        j = 1
        while j < len(a):
            c = a[j]
            k = OPTSTRING.find(c)
            if k >= 0 and OPTSTRING[k + 1:k + 2] == ':':
                val = a[j + 1:]
                if val == '' and i < len(args):
                    val = args[i]
                    i += 1
                if c == 'e':
                    prog = val
                break
            j += 1
    return prog


def first_line(cmd, cwd=None):
    try:
        r = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                           timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    if r.returncode != 0 and cmd[0] == 'git':
        return None
    line = r.stdout.split(b'\n', 1)[0].decode('utf-8', 'surrogateescape')
    return line or None


def run_info(src, args):
    commit = None
    if os.path.exists(os.path.join(src, '.git')):
        commit = first_line(['git', 'describe', '--always', '--dirty'],
                            cwd=src)
    prog = rsync_prog(args)
    version = first_line([prog, '--version'])
    hs = homes()
    line = ('%sRPLOG rp-run: run_info commit="%s" argv="%s" '
            'rsync_prog="%s" rsync_version="%s"\n'
            % (stamp().decode(), rplog_str(commit or 'unknown', 128),
               rplog_str(' '.join(tilde(a, hs) for a in args), 2048),
               rplog_str(tilde(prog, hs), 2 * 512),
               rplog_str(version or 'unknown', 512)))
    sys.stdout.write(line)


def main():
    # Ctrl-C goes to the whole process group: keep reading until
    # rpki-client has written its last line and closed the pipe.
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    inp, out = sys.stdin.buffer, sys.stdout.buffer
    for line in iter(inp.readline, b''):
        if RPLOG_LINE.match(line) is None:
            line = stamp() + line
        out.write(line)
        out.flush()


if __name__ == '__main__':
    if len(sys.argv) >= 3 and sys.argv[1] == '--run-info':
        run_info(sys.argv[2], sys.argv[3:])
    else:
        main()
