#!/usr/bin/env python3
"""Turn the strace output of rp-run.sh --strace into RPLOG lines (proc
"trace") for the external rsync children of rpki-client.

usage: strace2rplog.py <output directory of rp-run.sh>

Reads <dir>/st.<pid> and <dir>/run.log, writes <dir>/trace.log and puts
the same lines into run.log: the lines of run.log keep their order, each
trace line goes before the first RPLOG line with a later time (after the
lines with the same time; the other lines, stamped by rp-stamp.py, are
not looked at), trace_summary at the end with the time of the line
before it. Trace lines already in run.log (an earlier conversion) are
replaced, so it can be run again as long as the st.* files are there.
For a directory of the old rp-trace.sh (rpki.log, no run.log) only
trace.log is written. Lines:

  rsync_connect rsync= id= uri= ip= port= family= result= dur_us=
                attempt= candidates= [untried=]
  rsync_dns     rsync= id= uri= resolver= qname= qtype= rcode= answers=
                dur_us=
  trace_summary ... (last line: counts, also printed to stdout)

See LOGFORMAT.md, section 10.
"""
import datetime
import errno
import glob
import os
import re
import sys
from collections import defaultdict, OrderedDict

RPLOG_URI_MAX = 512

# Time at the start of a run.log line (rplog() of src/main.c, rp-stamp.py)
TIME = re.compile(rb'(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)\.(\d{6})Z ')
# An RPLOG line: "<time> RPLOG <proc>: <event> ..."
RPLOG_LINE = re.compile(TIME.pattern + rb'RPLOG ([^ :]+): ')

# ---------------------------------------------------------------------
# rplog_str(): vis(3) VIS_SAFE as compat/vis.c, then the escapes of
# rplog_str() in src/main.c, cut with "..." like it.


def _isgraph(c):
    return 0x21 <= c <= 0x7e


def _vis(c, flag_octal=False):
    """vis(dst, c, VIS_SAFE [| VIS_OCTAL], nextc) for one byte."""
    # isvisible() with VIS_SAFE only
    if c == 0x5c or (c < 0x80 and _isgraph(c)) or c in (0x20, 0x09, 0x0a) \
            or c in (0x08, 0x07, 0x0d):
        return '\\\\' if c == 0x5c else chr(c)
    if (c & 0x7f) == 0x20 or flag_octal:
        return '\\%o%o%o' % (c >> 6 & 7, c >> 3 & 7, c & 7)
    s = '\\'
    if c & 0x80:
        c &= 0x7f
        s += 'M'
    if c < 0x20 or c == 0x7f:
        s += '^' + ('?' if c == 0x7f else chr(c + 0x40))
    else:
        s += '-' + chr(c)
    return s


_ESC = {'"': '\\"', '\n': '\\n', '\r': '\\r', '\t': '\\t', '\b': '\\b',
        '\a': '\\a'}


def rplog_str(b, bufsz=RPLOG_URI_MAX):
    """b: bytes or str. Same result as rplog_str(buf, bufsz, s)."""
    if isinstance(b, str):
        b = b.encode('utf-8', 'surrogateescape')
    out, n, safe = [], 0, 0
    for c in b:
        if c == 0:
            break
        v = _vis(c)
        if len(v) > 2 and v.endswith('\\'):
            v = _vis(c, flag_octal=True)
        piece = ''.join(_ESC.get(ch, ch) for ch in v)
        if n + len(piece) > bufsz - 1:
            return ''.join(out)[:safe] + '...'
        out.append(piece)
        n += len(piece)
        if n <= bufsz - 4:
            safe = n
    return ''.join(out)


# ---------------------------------------------------------------------
# strace output

LINE = re.compile(r'^(\d+\.\d+) (?:(\w+)\((.*)\) += (.*)|--- (SIG\w+) .*---|'
                  r'\+\+\+ (.*) \+\+\+)$')
CSTR = re.compile(r'"((?:[^"\\]|\\.)*)"(\.\.\.)?')
RET = re.compile(r'^(-?\d+|\?)(?: (E[A-Z0-9]+) \(.*\))?')


def cdecode(s):
    """bytes of a C string as strace prints it."""
    out = bytearray()
    i = 0
    simple = {'n': 10, 't': 9, 'r': 13, 'v': 11, 'f': 12, 'b': 8, 'a': 7,
              '\\': 92, '"': 34, "'": 39, '?': 63}
    while i < len(s):
        ch = s[i]
        if ch != '\\':
            out += ch.encode('utf-8', 'surrogateescape')
            i += 1
            continue
        i += 1
        if i >= len(s):
            break
        ch = s[i]
        if ch in simple:
            out.append(simple[ch])
            i += 1
        elif ch == 'x':
            m = re.match(r'[0-9a-fA-F]{1,2}', s[i + 1:])
            out.append(int(m.group(0), 16))
            i += 1 + len(m.group(0))
        elif ch in '01234567':
            m = re.match(r'[0-7]{1,3}', s[i:])
            out.append(int(m.group(0), 8) & 0xff)
            i += len(m.group(0))
        else:
            out += ch.encode()
            i += 1
    return bytes(out)


def ts_iso(t):
    sec, us = t.split('.')
    us = (us + '000000')[:6]
    d = datetime.datetime.fromtimestamp(int(sec), datetime.timezone.utc)
    return d.strftime('%Y-%m-%dT%H:%M:%S.') + us + 'Z'


def ts_us(t):
    sec, us = t.split('.')
    return int(sec) * 1000000 + int((us + '000000')[:6])


def sockaddr(args):
    """(family, ip, port) of the sockaddr in connect()/recvfrom() args."""
    m = re.search(r'sa_family=AF_INET, sin_port=htons\((\d+)\), '
                  r'sin_addr=inet_addr\("([^"]+)"\)', args)
    if m:
        return 4, m.group(2), int(m.group(1))
    m = re.search(r'sa_family=AF_INET6, sin6_port=htons\((\d+)\),.*?'
                  r'inet_pton\(AF_INET6, "([^"]+)"', args)
    if m:
        return 6, m.group(2), int(m.group(1))
    m = re.search(r'sa_family=(AF_\w+)', args)
    return (m.group(1) if m else None), None, None


def errname(n):
    return errno.errorcode.get(n, 'E%d' % n)


def result_of(err):
    if err is None:
        return 'ok'
    return {'ECONNREFUSED': 'refused', 'ENETUNREACH': 'unreachable',
            'EHOSTUNREACH': 'unreachable', 'ETIMEDOUT': 'timeout'}.get(
                err, err)


QTYPE = {1: 'A', 2: 'NS', 5: 'CNAME', 6: 'SOA', 12: 'PTR', 15: 'MX',
         16: 'TXT', 28: 'AAAA', 33: 'SRV', 65: 'HTTPS'}
RCODE = {0: 'noerror', 1: 'formerr', 2: 'servfail', 3: 'nxdomain',
         4: 'notimp', 5: 'refused'}


def dns_query(b):
    """(id, qname, qtype) of a DNS query, None if it cannot be read."""
    if len(b) < 12:
        return None
    qid = b[0] << 8 | b[1]
    i, labels = 12, []
    while i < len(b) and b[i] != 0:
        n = b[i]
        if n & 0xc0 or i + 1 + n > len(b):
            return qid, None, None
        labels.append(b[i + 1:i + 1 + n].decode('ascii', 'replace'))
        i += 1 + n
    qt = None
    if i + 2 < len(b):
        qt = b[i + 1] << 8 | b[i + 2]
    return qid, '.'.join(labels) + '.', QTYPE.get(qt, qt)


# ---------------------------------------------------------------------


class Proc:
    def __init__(self, pid):
        self.pid = pid
        self.lines = []          # (ts, syscall, args, ret, sig, exit)
        self.children = []
        self.parent = None
        self.rsync_argv = None   # argv if this process execve()d rsync
        self.exec_ts = None


def read_traces(d):
    procs = {}
    for path in glob.glob(os.path.join(d, 'st.*')):
        pid = int(path.rsplit('.', 1)[1])
        p = procs.setdefault(pid, Proc(pid))
        for raw in open(path, errors='surrogateescape'):
            raw = raw.rstrip('\n')
            m = LINE.match(raw)
            if not m:
                p.lines.append((None, None, raw, None, None, None))
                continue
            ts, sc, args, ret, sig, ex = m.groups()
            p.lines.append((ts, sc, args, ret, sig, ex))
    # process tree from the return values of clone/fork
    for p in procs.values():
        for ts, sc, args, ret, sig, ex in p.lines:
            if sc in ('clone', 'clone3', 'fork', 'vfork') and ret and \
                    ret.split()[0].isdigit():
                c = int(ret.split()[0])
                if c in procs:
                    procs[c].parent = p.pid
                    p.children.append(c)
            if sc == 'execve' and ret and ret.startswith('0'):
                argv = CSTR.findall(args.split('], ')[0] if '], ' in args
                                    else args)
                strs = [cdecode(a) for a, _ in argv]
                if len(strs) >= 2 and os.path.basename(
                        strs[0].decode('utf-8', 'replace')).find('rsync') \
                        >= 0:
                    p.rsync_argv = strs[1:]
                    p.exec_ts = ts
    return procs


def log_path(d):
    """run.log of rp-run.sh, else rpki.log of the old rp-trace.sh."""
    path = os.path.join(d, 'run.log')
    if os.path.exists(path):
        return path
    return os.path.join(d, 'rpki.log')


def rsync_starts(d):
    """rsync_start lines of the log: uri -> [(ts_us, rsync, id)]."""
    out = defaultdict(list)
    kv = re.compile(r'(\w+)=("(?:[^"\\]|\\.)*"|\S*)')
    path = log_path(d)
    if not os.path.exists(path):
        return out
    run_log = path.endswith('run.log')
    for l in open(path, errors='replace'):
        if ' rsync: rsync_start ' not in l:
            continue
        if run_log:
            # run.log: "<time> RPLOG <proc>: ..."
            if RPLOG_LINE.match(l.encode('utf-8', 'surrogateescape')) \
                    is None:
                continue
            tm, _, _, rest = l.split(' ', 3)
        else:
            # rpki.log of rp-trace.sh: "RPLOG <time> <proc>: ...", also
            # in the middle of a line
            i = l.find('RPLOG ')
            if i < 0:
                continue
            _, tm, _, rest = l[i:].split(' ', 3)
        f = {k: v[1:-1] if v.startswith('"') else v
             for k, v in kv.findall(rest)}
        t = datetime.datetime.strptime(tm, '%Y-%m-%dT%H:%M:%S.%fZ')
        t = t.replace(tzinfo=datetime.timezone.utc)
        us = int(t.timestamp()) * 1000000 + t.microsecond
        out[f.get('uri')].append([us, f.get('rsync'), f.get('id'), False])
    return out


def base_uri(uri):
    m = re.match(r'(rsync://[^/]+/[^/]+)', uri)
    return m.group(1) if m else uri


class Converter:
    def __init__(self, d):
        self.d = d
        self.procs = read_traces(d)
        self.starts = rsync_starts(d)
        self.out = []            # (ts_us, line)
        self.unparsed = []       # (pid, raw)
        self.count = defaultdict(int)

    def emit(self, ts, event, fields):
        self.out.append((ts_us(ts), '%s RPLOG trace: %s %s'
                         % (ts_iso(ts), event, fields)))

    def match_start(self, uri, ts):
        cand = self.starts.get(uri.decode('utf-8', 'surrogateescape'), [])
        best = None
        for s in cand:
            if s[3]:
                continue
            if best is None or abs(s[0] - ts_us(ts)) < \
                    abs(best[0] - ts_us(ts)):
                best = s
        if best is None:
            return None, ''
        best[3] = True
        return best[1], best[2]

    def tree(self, pid):
        out, todo = [], [pid]
        while todo:
            p = todo.pop(0)
            out.append(p)
            todo += self.procs[p].children
        return out

    def run(self):
        roots = sorted((p for p in self.procs.values() if p.rsync_argv),
                       key=lambda p: ts_us(p.exec_ts))
        in_tree = set()
        for root in roots:
            uris = [a for a in root.rsync_argv if a.startswith(b'rsync://')]
            if not uris:
                # not a fetch, e.g. "rsync --version" for run_start
                self.count['rsync_no_uri'] += 1
                for pid in self.tree(root.pid):
                    in_tree.add(pid)
                continue
            uri = uris[0]
            rs, rid = self.match_start(uri, root.exec_ts)
            if rs is None:
                rs = base_uri(uri.decode('utf-8', 'surrogateescape'))
                self.count['no_rsync_start'] += 1
            prefix = 'rsync="%s" id=%s uri="%s"' % (rplog_str(rs), rid,
                                                    rplog_str(uri))
            self.count['rsync_procs'] += 1
            for pid in self.tree(root.pid):
                in_tree.add(pid)
                self.process(self.procs[pid], prefix,
                             pid == root.pid)
        for p in self.procs.values():
            if p.pid not in in_tree:
                self.count['other_lines'] += len(p.lines)
        self.write()

    def process(self, p, prefix, is_root):
        fds = {}                # fd -> {'type','family','dns'...}
        probes = OrderedDict()  # sort probe addresses (UDP connect)
        attempts = []           # dicts, in order
        pending = None
        dns_q = {}              # (fd, id) -> query dict
        dns_list = []
        term = False
        started = not is_root   # lines before the rsync execve: the fork
        for ts, sc, args, ret, sig, ex in p.lines:
            if ts is None:
                self.unparsed.append((p.pid, args))
                continue
            if sc == 'execve':
                if ret and ret.startswith('0'):
                    started = True
                continue
            if not started:
                continue
            if sig is not None:
                if sig == 'SIGALRM' and pending is not None:
                    pending.update(end=ts, result='timeout')
                    pending = None
                elif sig == 'SIGTERM':
                    term = True
                continue
            if ex is not None or sc in ('clone', 'clone3', 'fork', 'vfork'):
                continue
            r = RET.match(ret or '')
            rv = r.group(1) if r else None
            err = r.group(2) if r else None
            fdm = re.match(r'(\d+)', args)
            fd = int(fdm.group(1)) if fdm else None
            if sc == 'socket':
                if rv and rv.isdigit():
                    fds[int(rv)] = {
                        'family': args.split(',')[0],
                        'stream': 'SOCK_STREAM' in args,
                        'dgram': 'SOCK_DGRAM' in args}
                    if pending is not None and pending['fd'] == int(rv):
                        pending.update(end=ts, result='unknown')
                        pending = None
                continue
            if sc == 'connect':
                fam, ip, port = sockaddr(args)
                info = fds.get(fd, {})
                if fam not in (4, 6):
                    continue    # AF_UNIX (nscd), AF_UNSPEC (disconnect)
                if info.get('dgram'):
                    if port == 53:
                        info['dns'] = ip
                    else:
                        probes[(fam, ip, port)] = True
                    continue
                if port == 53:
                    self.count['dns_tcp'] += 1
                    continue
                a = {'ts': ts, 'fd': fd, 'family': fam, 'ip': ip,
                     'port': port, 'end': None, 'result': None}
                attempts.append(a)
                if err == 'EINPROGRESS':
                    pending = a
                elif err is None:
                    a.update(end=ts, result='ok')
                else:
                    a.update(end=ts, result=result_of(err))
                continue
            if sc == 'getsockopt':
                if 'SO_ERROR' in args and pending is not None and \
                        pending['fd'] == fd:
                    m = re.search(r'SO_ERROR, \[(\d+)\]', args)
                    v = int(m.group(1)) if m else -1
                    pending.update(end=ts, result=result_of(
                        None if v == 0 else errname(v)))
                    pending = None
                continue
            if sc in ('sendto', 'sendmmsg'):
                info = fds.get(fd, {})
                if 'dns' not in info:
                    continue    # netlink and others
                for s, cut in CSTR.findall(args):
                    q = dns_query(cdecode(s))
                    if q is None:
                        self.count['dns_unreadable'] += 1
                        continue
                    d = {'ts': ts, 'resolver': info['dns'], 'id': q[0],
                         'qname': q[1], 'qtype': q[2], 'end': None,
                         'rcode': None, 'answers': None}
                    dns_q[(fd, q[0])] = d
                    dns_list.append(d)
                continue
            if sc == 'recvfrom':
                info = fds.get(fd, {})
                if 'dns' not in info:
                    continue
                if err is not None:
                    continue    # EAGAIN
                m = CSTR.search(args)
                b = cdecode(m.group(1)) if m else b''
                if len(b) < 8:
                    self.count['dns_unreadable'] += 1
                    continue
                d = dns_q.get((fd, b[0] << 8 | b[1]))
                if d is None or d['end'] is not None:
                    continue
                d.update(end=ts, rcode=RCODE.get(b[3] & 0xf, b[3] & 0xf),
                         answers=b[6] << 8 | b[7])
                continue
            self.unparsed.append((p.pid, '%s %s(%s) = %s' % (ts, sc, args,
                                                             ret)))
        if pending is not None:
            pending.update(result='aborted' if term else 'unknown')
        n = max(len(probes), 1) if attempts else len(probes)
        for k, a in enumerate(attempts, 1):
            dur = '' if a['end'] is None else \
                str(ts_us(a['end']) - ts_us(a['ts']))
            extra = ''
            # the last attempt failed and addresses were left: rsync gave
            # up (e.g. a connect timeout ends rsync with exit 35)
            if k == len(attempts) and n > k and a['result'] != 'ok':
                extra = ' untried=%d' % (n - k)
            self.emit(a['ts'], 'rsync_connect',
                      '%s ip=%s port=%d family=%d result=%s dur_us=%s '
                      'attempt=%d candidates=%d%s'
                      % (prefix, a['ip'], a['port'], a['family'],
                         a['result'], dur, k, max(n, k), extra))
            self.count['rsync_connect'] += 1
        for d in dns_list:
            dur = '' if d['end'] is None else \
                str(ts_us(d['end']) - ts_us(d['ts']))
            self.emit(d['ts'], 'rsync_dns',
                      '%s resolver=%s qname="%s" qtype=%s rcode=%s '
                      'answers=%s dur_us=%s'
                      % (prefix, d['resolver'], rplog_str(d['qname'] or ''),
                         d['qtype'] if d['qtype'] is not None else '',
                         d['rcode'] if d['rcode'] is not None else 'noreply',
                         d['answers'] if d['answers'] is not None else '',
                         dur))
            self.count['rsync_dns'] += 1

    def write(self):
        self.out.sort(key=lambda x: x[0])
        c = self.count
        last = self.out[-1][0] if self.out else 0
        summ = ('trace_summary rsync_procs=%d rsync_connect=%d rsync_dns=%d '
                'unparsed=%d no_rsync_start=%d rsync_no_uri=%d dns_tcp=%d '
                'dns_unreadable=%d other_lines=%d'
                % (c['rsync_procs'], c['rsync_connect'], c['rsync_dns'],
                   len(self.unparsed), c['no_rsync_start'],
                   c['rsync_no_uri'], c['dns_tcp'], c['dns_unreadable'],
                   c['other_lines']))
        if last:
            t = '%d.%06d' % (last // 1000000, last % 1000000)
            self.out.append((last, '%s RPLOG trace: %s' % (ts_iso(t), summ)))
        with open(os.path.join(self.d, 'trace.log'), 'w') as f:
            for _, l in self.out:
                f.write(l + '\n')
        print(summ)
        for pid, raw in self.unparsed[:10]:
            print('  unparsed st.%d: %s' % (pid, raw[:200]))

    def insert(self):
        """Put the trace lines into run.log (see the top)."""
        path = os.path.join(self.d, 'run.log')
        if not os.path.exists(path):
            return
        trace = [(us, l) for us, l in self.out
                 if ' trace: trace_summary ' not in l]
        summ = [(us, l) for us, l in self.out
                if ' trace: trace_summary ' in l]
        tmp = path + '.tmp'
        k, last = 0, None
        with open(path, 'rb') as f, open(tmp, 'wb') as o:
            for l in f:
                m = RPLOG_LINE.match(l)
                if m is not None and m.group(3) == b'trace':
                    continue        # from an earlier conversion
                us = line_us(l)
                if us is not None:
                    last = us
                # only the time of an RPLOG line places the trace lines:
                # a stamped line has the time rp-stamp.py read it, later
                # than when it was written; it stays where it is
                while m is not None and k < len(trace) and \
                        trace[k][0] < us:
                    o.write(trace[k][1].encode('utf-8', 'surrogateescape')
                            + b'\n')
                    k += 1
                o.write(l if l.endswith(b'\n') else l + b'\n')
            for _, t in trace[k:]:
                o.write(t.encode('utf-8', 'surrogateescape') + b'\n')
            for us, t in summ:
                # time of the last line of run.log, or of the last
                # trace line if that is later: the times stay in order
                if last is not None and last > us:
                    t = ts_iso('%d.%06d' % divmod(last, 1000000)) + \
                        t[t.index(' RPLOG '):]
                o.write(t.encode('utf-8', 'surrogateescape') + b'\n')
        os.replace(tmp, path)


def line_us(l):
    """Time of a run.log line in microseconds, None if it has none."""
    m = TIME.match(l)
    if m is None:
        return None
    d = datetime.datetime.strptime(m.group(1).decode(), '%Y-%m-%dT%H:%M:%S')
    d = d.replace(tzinfo=datetime.timezone.utc)
    return int(d.timestamp()) * 1000000 + int(m.group(2))


def main(argv):
    if len(argv) != 1 or not os.path.isdir(argv[0]):
        sys.exit('usage: strace2rplog.py <output directory>')
    c = Converter(argv[0])
    c.run()
    c.insert()


if __name__ == '__main__':
    main(sys.argv[1:])
