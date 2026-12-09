#!/usr/bin/env python3
"""Copy stdin to stdout line by line. A line that starts with "RPLOG " is
written as it is, any other line gets the time it was read in front, in
the format of the RPLOG lines:

  2026-12-09T01:38:10.927129Z rpki-client: ...

Each line is written and flushed as soon as it is read. Used by
tools/rp-run.sh for the stderr of rpki-client.
"""
import signal
import sys
import time


def stamp():
    ns = time.time_ns()
    s, us = divmod(ns // 1000, 1000000)
    return (time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(s)) +
            '.%06dZ ' % us).encode()


def main():
    # Ctrl-C goes to the whole process group: keep reading until
    # rpki-client has written its last line and closed the pipe.
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    inp, out = sys.stdin.buffer, sys.stdout.buffer
    for line in iter(inp.readline, b''):
        if not line.startswith(b'RPLOG '):
            line = stamp() + line
        out.write(line)
        out.flush()


if __name__ == '__main__':
    main()
