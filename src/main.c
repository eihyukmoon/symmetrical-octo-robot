/*	$OpenBSD: main.c,v 1.313 2026/07/16 03:53:28 tb Exp $ */
/*
 * Copyright (c) 2021 Claudio Jeker <claudio@openbsd.org>
 * Copyright (c) 2019 Kristaps Dzonsons <kristaps@bsd.lv>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/queue.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/tree.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <assert.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <resolv.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <vis.h>

#include <imsg.h>

#include "extern.h"
#include "version.h"

/* RP measurement: git describe at build time, made by src/Makefile */
#if defined(__has_include)
#if __has_include("rp_commit.h")
#include "rp_commit.h"
#endif
#endif
#ifndef RPKI_BUILD_COMMIT
#define RPKI_BUILD_COMMIT	"unknown"
#endif

const char	*tals[TALSZ_MAX];
const char	*taldescs[TALSZ_MAX];
unsigned int	 talrepocnt[TALSZ_MAX];
struct repotalstats talstats[TALSZ_MAX];
int		 talsz;

size_t	entity_queue;
int	timeout = 60*60;
volatile sig_atomic_t killme;
volatile sig_atomic_t printinfo;
void	sighandler(int sig);

static struct filepath_tree	fpt = RB_INITIALIZER(&fpt);
static struct msgbuf		*procq, *rsyncq, *httpq, *rrdpq;
static int			cachefd, outdirfd;

int	verbose;
int	noop;
int	excludeas0 = 1;
int	excludeaspa;
int	filemode;
int	shortlistmode;
int	rrdpon = 1;
int	repo_timeout;
int	experimental;
int	retry_all_ncas = 0;
time_t	deadline;

/* 9999-12-31 23:59:59 UTC */
#define X509_TIME_MAX 253402300799LL
/* 0000-01-01 00:00:00 UTC */
#define X509_TIME_MIN -62167219200LL

int64_t  evaluation_time = X509_TIME_MIN;

struct stats	 stats;

static struct strlist shortlist = LIST_HEAD_INITIALIZER(shortlist);
static struct strlist skiplist = LIST_HEAD_INITIALIZER(skiplist);

/* XXX - pass in length of str? */
void
strlist_insert(struct strlist *strlist, const char *str)
{
	struct strlistentry *sle;

	if ((sle = calloc(1, sizeof(*sle))) == NULL)
		err(1, NULL);

	if ((sle->str = strdup(str)) == NULL)
		err(1, NULL);

	sle->str_len = strlen(sle->str);

	LIST_INSERT_HEAD(strlist, sle, entry);
}

int
strlist_find(const struct strlist *strlist, const char *str, size_t len)
{
	struct strlistentry *sle;

	LIST_FOREACH(sle, strlist, entry) {
		if (sle->str_len == len && strncasecmp(str, sle->str, len) == 0)
			return 1;
	}

	return 0;
}

/*
 * Log a message to stderr if and only if "verbose" is non-zero.
 * This uses the err(3) functionality.
 */
void
logx(const char *fmt, ...)
{
	va_list		 ap;

	if (verbose && fmt != NULL) {
		va_start(ap, fmt);
		vwarnx(fmt, ap);
		va_end(ap);
	}
}

time_t
getmonotime(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		err(1, "clock_gettime");
	return (ts.tv_sec);
}

/*
 * RP measurement: CLOCK_MONOTONIC in nanoseconds, for duration
 * calculations. getmonotime() above is left untouched.
 */
uint64_t
getmonotime_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		err(1, "clock_gettime");
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

/*
 * RP measurement log, always emitted regardless of verbose:
 *   RPLOG <UTC ISO8601 with usec>Z <proc>: <event> key=value ...
 * "fmt" carries the key=value part; callers must wrap values that may
 * contain whitespace in double quotes. The whole line is built in a
 * buffer and emitted with a single write(2) so that lines from the
 * different processes sharing stderr do not interleave. A line
 * (including the trailing newline) is always shorter than RPLOG_MAX.
 */
#define RPLOG_MAX	4096

void
rplog(const char *proc, const char *event, const char *fmt, ...)
{
	char		 buf[RPLOG_MAX];
	char		 tbuf[32];
	struct timespec	 ts;
	struct tm	 tm;
	va_list		 ap;
	size_t		 len, max;
	int		 n, saved_errno = errno;

	/* keep room for '\n', total length stays < RPLOG_MAX */
	max = sizeof(buf) - 1;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0 ||
	    gmtime_r(&ts.tv_sec, &tm) == NULL ||
	    strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%S", &tm) == 0) {
		ts.tv_nsec = 0;
		strlcpy(tbuf, "1970-01-01T00:00:00", sizeof(tbuf));
	}

	n = snprintf(buf, max, "RPLOG %s.%06ldZ %s: %s", tbuf,
	    (long)(ts.tv_nsec / 1000), proc, event);
	if (n < 0)
		goto out;
	len = (size_t)n >= max ? max - 1 : (size_t)n;

	if (fmt != NULL && len < max - 1) {
		buf[len++] = ' ';
		buf[len] = '\0';
		va_start(ap, fmt);
		n = vsnprintf(buf + len, max - len, fmt, ap);
		va_end(ap);
		if (n < 0)
			goto out;
		len = (size_t)n >= max - len ? max - 1 : len + (size_t)n;
	}

	buf[len++] = '\n';
	/*
	 * best effort, nothing to do on error; (void) would not silence
	 * glibc's warn_unused_result, an empty statement trips -Wempty-body
	 */
	if (write(STDERR_FILENO, buf, len) == -1) {
	}
 out:
	errno = saved_errno;
}

/*
 * RP measurement: escape an untrusted string for a quoted "..." rplog()
 * value, into the caller's buf (bufsz >= 4); NULL gives "". Each
 * character is first encoded like strnvis(VIS_SAFE) does (so '\\' becomes
 * "\\\\" and e.g. 0xa2 becomes "\M-\""), then any '"', '\n', '\r', '\t',
 * '\b' or '\a' left in that encoding, which VIS_SAFE passes through,
 * becomes \" \n \r \t \b \a. vis encodes 0x1c, 0x9c and 0xdc as "\^\",
 * "\M^\" and "\M-\", ending in a lone backslash that would pair up with
 * the next escape (e.g. "\M-\" + "\"" reads as "\M-\\" + '"'), so those
 * get vis' octal form "\034" / "\234" / "\334" instead. The result has no
 * quote or line break, and every backslash starts a complete sequence.
 * Only bufsz limits the length; if the value had to be cut, it ends in
 * "..." and no escape sequence is split.
 */
const char *
rplog_str(char *buf, size_t bufsz, const char *s)
{
	char		 v[8], piece[16];
	const char	*p;
	size_t		 n = 0, safe = 0, plen;

	if (bufsz < 4)
		errx(1, "rplog_str: buffer too small");
	buf[0] = '\0';
	if (s == NULL)
		return buf;

	for (; *s != '\0'; s++) {
		/* at most 4 characters, e.g. \M^A, \M-a or \334 */
		vis(v, (unsigned char)*s, VIS_SAFE, (unsigned char)s[1]);
		plen = strlen(v);
		if (plen > 2 && v[plen - 1] == '\\')
			vis(v, (unsigned char)*s, VIS_SAFE | VIS_OCTAL,
			    (unsigned char)s[1]);
		for (p = v, plen = 0; *p != '\0'; p++) {
			switch (*p) {
			case '"':  piece[plen++] = '\\'; piece[plen++] = '"'; break;
			case '\n': piece[plen++] = '\\'; piece[plen++] = 'n'; break;
			case '\r': piece[plen++] = '\\'; piece[plen++] = 'r'; break;
			case '\t': piece[plen++] = '\\'; piece[plen++] = 't'; break;
			case '\b': piece[plen++] = '\\'; piece[plen++] = 'b'; break;
			case '\a': piece[plen++] = '\\'; piece[plen++] = 'a'; break;
			default:   piece[plen++] = *p; break;
			}
		}
		piece[plen] = '\0';

		if (n + plen > bufsz - 1) {
			/* cut at the last piece boundary that leaves room */
			memcpy(buf + safe, "...", 4);
			return buf;
		}
		memcpy(buf + n, piece, plen + 1);
		n += plen;
		if (n <= bufsz - 4)
			safe = n;
	}

	return buf;
}

/*
 * RP measurement: first line of "<prog> --version" in out (empty if
 * there is none). Returns the exit status, -1 if it could not be run.
 * Nothing is written to stderr. Needs the "proc exec" promises.
 */
static int
rp_prog_version(const char *prog, char *out, size_t outsz)
{
	char	 buf[512];
	size_t	 len = 0;
	ssize_t	 n;
	pid_t	 pid;
	int	 p[2], st, rv;

	if (outsz == 0)
		return -1;
	out[0] = '\0';
	if (pipe2(p, O_CLOEXEC) == -1)
		return -1;
	if ((pid = fork()) == -1) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (pid == 0) {
		if (dup2(p[1], STDOUT_FILENO) == -1)
			_exit(127);
		execlp(prog, prog, "--version", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	/* read all of it, keep what fits */
	for (;;) {
		n = read(p[0], buf, sizeof(buf));
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (len < outsz - 1) {
			if ((size_t)n > outsz - 1 - len)
				n = outsz - 1 - len;
			memcpy(out + len, buf, n);
			len += n;
		}
	}
	close(p[0]);
	out[len] = '\0';
	out[strcspn(out, "\n")] = '\0';
	while ((rv = waitpid(pid, &st, 0)) == -1 && errno == EINTR)
		;
	if (rv == -1 || !WIFEXITED(st))
		return -1;
	return WEXITSTATUS(st);
}

/*
 * RP measurement: run_start / run_end of the parent. The environment
 * is looked at right after option parsing, while exec, inet and rpath
 * are still pledged and nothing is unveiled; run_start is logged once
 * the NCA history is loaded, just before the main loop.
 */
static struct {
	uint64_t	 start;		/* getmonotime_ns() at run_start */
	char		 rsync_version[256];
	int		 ipv4_route, ipv6_route;
	char		 resolvers[512];
	char		 sudo_home[PATH_MAX];	/* home of SUDO_USER */
} rp_env;

/* 1 if the kernel has a route to addr (UDP connect(2), nothing sent). */
static int
rp_route(int af, const char *addr)
{
	struct sockaddr_storage	 ss;
	struct sockaddr_in	*sin = (struct sockaddr_in *)&ss;
	struct sockaddr_in6	*sin6 = (struct sockaddr_in6 *)&ss;
	socklen_t		 len;
	int			 s, ok;

	memset(&ss, 0, sizeof(ss));
	if (af == AF_INET) {
		sin->sin_family = AF_INET;
		sin->sin_port = htons(53);
		if (inet_pton(AF_INET, addr, &sin->sin_addr) != 1)
			return 0;
		len = sizeof(*sin);
	} else {
		sin6->sin6_family = AF_INET6;
		sin6->sin6_port = htons(53);
		if (inet_pton(AF_INET6, addr, &sin6->sin6_addr) != 1)
			return 0;
		len = sizeof(*sin6);
	}
	if ((s = socket(af, SOCK_DGRAM, 0)) == -1)
		return 0;
	ok = connect(s, (struct sockaddr *)&ss, len) == 0;
	close(s);
	return ok;
}

/* nameserver lines of resolv.conf, comma separated */
static void
rp_resolvers(char *out, size_t outsz)
{
	FILE	*f;
	char	*line = NULL, *p, *e;
	size_t	 linesize = 0;

	out[0] = '\0';
	if ((f = fopen(_PATH_RESCONF, "r")) == NULL)
		return;
	while (getline(&line, &linesize, f) != -1) {
		p = line + strspn(line, " \t");
		if (strncmp(p, "nameserver", 10) != 0 ||
		    (p[10] != ' ' && p[10] != '\t'))
			continue;
		p += 10;
		p += strspn(p, " \t");
		e = p + strcspn(p, " \t\r\n#;");
		if (e == p)
			continue;
		*e = '\0';
		if (out[0] != '\0')
			strlcat(out, ",", outsz);
		strlcat(out, p, outsz);
	}
	free(line);
	fclose(f);
}

/* Home directory of SUDO_USER (empty if not run with sudo). */
static void
rp_sudo_home(char *out, size_t outsz)
{
	const char	*user = getenv("SUDO_USER");
	struct passwd	*pw;

	out[0] = '\0';
	if (user == NULL || *user == '\0')
		return;
	if ((pw = getpwnam(user)) != NULL && pw->pw_dir != NULL)
		strlcpy(out, pw->pw_dir, outsz);
	endpwent();
}

static void
rp_run_env(const char *rsync_prog)
{
	if (rp_prog_version(rsync_prog, rp_env.rsync_version,
	    sizeof(rp_env.rsync_version)) == -1 ||
	    rp_env.rsync_version[0] == '\0')
		strlcpy(rp_env.rsync_version, "unknown",
		    sizeof(rp_env.rsync_version));
	rp_env.ipv4_route = rp_route(AF_INET, "8.8.8.8");
	rp_env.ipv6_route = rp_route(AF_INET6, "2001:4860:4860::8888");
	rp_resolvers(rp_env.resolvers, sizeof(rp_env.resolvers));
	rp_sudo_home(rp_env.sudo_home, sizeof(rp_env.sudo_home));
}

/*
 * Length of the home directory home (without trailing '/') if s starts
 * with it as a whole path element, else 0.
 */
static size_t
rp_home_match(const char *s, const char *home)
{
	size_t	 hl;

	if (home == NULL)
		return 0;
	hl = strlen(home);
	while (hl > 1 && home[hl - 1] == '/')
		hl--;
	if (hl <= 1)
		return 0;
	if (strncmp(s, home, hl) == 0 && (s[hl] == '/' || s[hl] == '\0'))
		return hl;
	return 0;
}

/*
 * Append s to out, the home directory part of paths replaced by ~:
 * where a path starts, at the start of s or after '=', ':' or ','.
 * Both $HOME and the home of SUDO_USER are replaced, so that a run
 * with sudo (HOME=/root) does not show the user's home either.
 */
static void
rp_tilde_cat(char *out, size_t outsz, const char *s)
{
	const char	*home = getenv("HOME"), *s0 = s;
	size_t		 hl, ol;

	while (*s != '\0') {
		if (s == s0 || strchr("=:,", s[-1]) != NULL) {
			if ((hl = rp_home_match(s, home)) == 0)
				hl = rp_home_match(s, rp_env.sudo_home);
			if (hl != 0) {
				strlcat(out, "~", outsz);
				s += hl;
				continue;
			}
		}
		ol = strlen(out);
		if (ol + 1 >= outsz)
			return;
		out[ol] = *s++;
		out[ol + 1] = '\0';
	}
}

static void
rp_run_start(int argc, char **argv, const char *rsync_prog,
    time_t start_mono)
{
	char	 args[1024], prog[RPLOG_URI_MAX];
	char	 abuf[2048], pbuf[2 * RPLOG_URI_MAX], vbuf[512];
	char	 rbuf[1024], cbuf[128];
	int	 i;

	args[0] = '\0';
	for (i = 0; i < argc; i++) {
		if (i > 0)
			strlcat(args, " ", sizeof(args));
		rp_tilde_cat(args, sizeof(args), argv[i]);
	}
	prog[0] = '\0';
	rp_tilde_cat(prog, sizeof(prog), rsync_prog);

	rp_env.start = getmonotime_ns();
	rplog("parent", "run_start", "version=%s commit=\"%s\" argv=\"%s\" "
	    "rsync_prog=\"%s\" rsync_version=\"%s\" ipv4_route=%d "
	    "ipv6_route=%d resolvers=\"%s\" nca_history=%d nca_entries=%u "
	    "timeout=%d repo_timeout=%d deadline_s=%lld", RPKI_VERSION,
	    rplog_str(cbuf, sizeof(cbuf), RPKI_BUILD_COMMIT),
	    rplog_str(abuf, sizeof(abuf), args),
	    rplog_str(pbuf, sizeof(pbuf), prog),
	    rplog_str(vbuf, sizeof(vbuf), rp_env.rsync_version),
	    rp_env.ipv4_route, rp_env.ipv6_route,
	    rplog_str(rbuf, sizeof(rbuf), rp_env.resolvers),
	    rp_nca_hist_present, rp_nca_hist_entries, timeout, repo_timeout,
	    deadline != 0 ? (long long)(deadline - start_mono) : 0LL);
}

/* run_end: the values of the stdout summary, printed right after it. */
static void
rp_run_end(const struct stats *st, const struct validation_data *vd,
    int rc)
{
	const struct repotalstats *t = &st->repo_tal_stats;
	const struct repostats *r = &st->repo_stats;
	char	 spl[160] = "";

	if (experimental)
		snprintf(spl, sizeof(spl), " spls=%u spls_fail=%u "
		    "spls_invalid=%u", t->spls, t->spls_fail,
		    t->spls_invalid);
	rplog("parent", "run_end", "processing_s=%lld user_s=%lld "
	    "system_s=%lld skiplist_entries=%u ccr_mfts_hash=%s "
	    "ccr_vrps_hash=%s ccr_vaps_hash=%s roas=%u roas_fail=%u "
	    "roas_invalid=%u aspas=%u aspas_fail=%u aspas_invalid=%u%s "
	    "brks=%u certs=%u certs_invalid=%u certs_nonfunc=%u "
	    "certs_deferred=%u tals=%u tals_invalid=%u mfts=%u mfts_fail=%u "
	    "mfts_gap=%u crls=%u taks=%u repos=%u new_files=%u del_files=%u "
	    "del_dirs=%u extra_files=%u del_extra_files=%u vrps=%u "
	    "vrps_uniqs=%u vaps=%u vaps_uniqs=%u vaps_overflowed=%u vsps=%u "
	    "vsps_uniqs=%u elapsed_us=%llu rc=%d nofetch_reason=%s",
	    (long long)st->elapsed_time.tv_sec,
	    (long long)st->user_time.tv_sec,
	    (long long)st->system_time.tv_sec, st->skiplistentries,
	    vd->ccr.mfts_hash, vd->ccr.vrps_hash, vd->ccr.vaps_hash,
	    t->roas, t->roas_fail, t->roas_invalid, t->aspas, t->aspas_fail,
	    t->aspas_invalid, spl, t->brks, t->certs, t->certs_fail,
	    t->certs_nonfunc, t->certs_nonfunc_deferred, st->tals,
	    talsz - st->tals, t->mfts, t->mfts_fail, t->mfts_gap, t->crls,
	    t->taks, st->repos, r->new_files, r->del_files, r->del_dirs,
	    r->extra_files, r->del_extra_files, t->vrps, t->vrps_uniqs,
	    t->vaps, t->vaps_uniqs, t->vaps_overflowed, t->vsps,
	    t->vsps_uniqs,
	    (unsigned long long)((getmonotime_ns() - rp_env.start) / 1000),
	    rc, repo_nofetch_reason());
}

/*
 * Time - Evaluation time is used as the current time if it is
 * larger than X509_TIME_MIN, otherwise the system time is used.
 */
time_t
get_current_time(void)
{
	if (evaluation_time > X509_TIME_MIN)
		return (time_t)evaluation_time;
	return time(NULL);
}

void
entity_free(struct entity *ent)
{
	if (ent == NULL)
		return;

	free(ent->path);
	free(ent->file);
	free(ent->mftaki);
	free(ent->data);
	free(ent);
}

/*
 * Read a queue entity from the descriptor.
 * Matched by entity_write_req() and entity_write_repo().
 * Both the parser and filemode modules use this function.
 * The pointer must be passed entity_free().
 */
void
entity_read_req(struct ibuf *b, struct entity *ent)
{
	io_read_buf(b, &ent->type, sizeof(ent->type));
	io_read_buf(b, &ent->location, sizeof(ent->location));
	io_read_buf(b, &ent->repoid, sizeof(ent->repoid));

	if (ent->type == RTYPE_REPO) {
		io_read_opt_str(b, &ent->path);
		io_read_str(b, &ent->file);
	} else {
		io_read_buf(b, &ent->talid, sizeof(ent->talid));
		io_read_buf(b, &ent->certid, sizeof(ent->certid));
		io_read_opt_str(b, &ent->path);
		io_read_str(b, &ent->file);
		io_read_opt_str(b, &ent->mftaki);
		io_read_buf_alloc(b, (void **)&ent->data, &ent->datasz);
	}
}

/*
 * Write the queue entity.
 * Matched by entity_read_req() above.
 */
static void
entity_write_req(const struct entity *ent)
{
	struct ibuf *b;

	b = io_new_buffer();
	io_simple_buffer(b, &ent->type, sizeof(ent->type));
	io_simple_buffer(b, &ent->location, sizeof(ent->location));
	io_simple_buffer(b, &ent->repoid, sizeof(ent->repoid));
	io_simple_buffer(b, &ent->talid, sizeof(ent->talid));
	io_simple_buffer(b, &ent->certid, sizeof(ent->certid));
	io_opt_str_buffer(b, ent->path);
	io_str_buffer(b, ent->file);
	io_opt_str_buffer(b, ent->mftaki);
	io_buf_buffer(b, ent->data, ent->datasz);
	io_close_buffer(procq, b);
}

/*
 * Write a repository entity to inform the parser of a new repository.
 * Matched by entity_read_req() above.
 */
static void
entity_write_repo(const struct repo *rp)
{
	struct ibuf *b;
	enum rtype type = RTYPE_REPO;
	enum location loc = DIR_UNKNOWN;
	unsigned int repoid;
	char *path, *altpath;

	repoid = repo_id(rp);
	path = repo_basedir(rp, 0);
	altpath = repo_basedir(rp, 1);

	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &loc, sizeof(loc));
	io_simple_buffer(b, &repoid, sizeof(repoid));
	io_opt_str_buffer(b, path);
	io_str_buffer(b, altpath);
	io_close_buffer(procq, b);
	free(path);
	free(altpath);
}

/*
 * Scan through all queued requests and see which ones are in the given
 * repo, then flush those into the parser process.
 */
void
entityq_flush(struct entityq *q, struct repo *rp)
{
	struct entity	*p, *np;

	entity_write_repo(rp);

	TAILQ_FOREACH_SAFE(p, q, entries, np) {
		entity_write_req(p);
		TAILQ_REMOVE(q, p, entries);
		entity_free(p);
	}
}

/*
 * Add the heap-allocated file to the queue for processing.
 */
static void
entityq_add(char *path, char *file, enum rtype type, enum location loc,
    struct repo *rp, unsigned char *data, size_t datasz, int talid, int certid,
    char *mftaki)
{
	struct entity	*p;

	if ((p = calloc(1, sizeof(struct entity))) == NULL)
		err(1, NULL);

	p->type = type;
	p->location = loc;
	p->talid = talid;
	p->certid = certid;
	p->mftaki = mftaki;
	p->path = path;
	if (rp != NULL)
		p->repoid = repo_id(rp);
	p->file = file;
	p->data = data;
	p->datasz = (data != NULL) ? datasz : 0;

	entity_queue++;

	/*
	 * Write to the queue if there's no repo or the repo has already
	 * been loaded else enqueue it for later.
	 */

	if (rp == NULL || !repo_queued(rp, p)) {
		entity_write_req(p);
		entity_free(p);
	}
}

static void
rrdp_file_resp(unsigned int id, int ok)
{
	enum rrdp_msg type = RRDP_FILE;
	struct ibuf *b;

	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &id, sizeof(id));
	io_simple_buffer(b, &ok, sizeof(ok));
	io_close_buffer(rrdpq, b);
}

void
rrdp_fetch(unsigned int id, const char *uri, const char *local,
    const char *ppuri, struct rrdp_session *s)
{
	enum rrdp_msg type = RRDP_START;
	struct ibuf *b;
	int c;

	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &id, sizeof(id));
	io_str_buffer(b, local);
	io_str_buffer(b, uri);
	/* RP measurement: PP rsync URI of the rrdprepo, read by rrdp.c */
	io_opt_str_buffer(b, ppuri);
	c = (s->session_id != NULL);
	io_simple_buffer(b, &c, sizeof(c));

	if (c != 0)
		rrdp_session_buffer(b, s);
	io_close_buffer(rrdpq, b);
}

void
rrdp_abort(unsigned int id)
{
	enum rrdp_msg type = RRDP_ABORT;
	struct ibuf *b;

	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &id, sizeof(id));
	io_close_buffer(rrdpq, b);
}

/*
 * Request a repository sync via rsync URI to directory local.
 */
void
rsync_fetch(unsigned int id, const char *uri, const char *local,
    const char *base)
{
	struct ibuf	*b;

	b = io_new_buffer();
	io_simple_buffer(b, &id, sizeof(id));
	io_str_buffer(b, local);
	io_opt_str_buffer(b, base);
	io_str_buffer(b, uri);
	io_close_buffer(rsyncq, b);
}

void
rsync_abort(unsigned int id)
{
	struct ibuf	*b;

	b = io_new_buffer();
	io_simple_buffer(b, &id, sizeof(id));
	io_opt_str_buffer(b, NULL);
	io_opt_str_buffer(b, NULL);
	io_opt_str_buffer(b, NULL);
	io_close_buffer(rsyncq, b);
}

/*
 * Request a file from a https uri, data is written to the file descriptor fd.
 */
void
http_fetch(unsigned int id, const char *uri, const char *last_mod,
    const char *ppuri, int fd)
{
	struct ibuf	*b;

	b = io_new_buffer();
	io_simple_buffer(b, &id, sizeof(id));
	io_str_buffer(b, uri);
	io_opt_str_buffer(b, last_mod);
	/* RP measurement: rsync base URI of the PP, may be NULL */
	io_opt_str_buffer(b, ppuri);
	/* pass file as fd */
	ibuf_fd_set(b, fd);
	io_close_buffer(httpq, b);
}

/*
 * Request some XML file on behalf of the rrdp parser.
 * Create a pipe and pass the pipe endpoints to the http and rrdp process.
 */
static void
rrdp_http_fetch(unsigned int id, const char *uri, const char *last_mod)
{
	enum rrdp_msg type = RRDP_HTTP_INI;
	struct ibuf *b;
	int pi[2];

	if (pipe2(pi, O_CLOEXEC | O_NONBLOCK) == -1)
		err(1, "pipe");

	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &id, sizeof(id));
	ibuf_fd_set(b, pi[0]);
	io_close_buffer(rrdpq, b);

	http_fetch(id, uri, last_mod, rrdp_ppuri(id), pi[1]);
}

void
rrdp_http_done(unsigned int id, enum http_result res, const char *last_mod)
{
	enum rrdp_msg type = RRDP_HTTP_FIN;
	struct ibuf *b;

	/* RRDP request, relay response over to the rrdp process */
	b = io_new_buffer();
	io_simple_buffer(b, &type, sizeof(type));
	io_simple_buffer(b, &id, sizeof(id));
	io_simple_buffer(b, &res, sizeof(res));
	io_opt_str_buffer(b, last_mod);
	io_close_buffer(rrdpq, b);
}

/*
 * Add a file (CER, ROA, CRL, ...) from a manifest fileList, RFC 9286.
 * These are always relative to the directory in which "mft" sits.
 */
static void
queue_add_from_mft(const struct mft *mft)
{
	size_t			 i;
	struct repo		*rp;
	const struct mftfile	*f;
	char			*mftaki, *nfile, *npath = NULL;

	rp = repo_byid(mft->repoid);
	for (i = 0; i < mft->filesz; i++) {
		unsigned char *data = NULL;
		size_t datasz = 0;

		f = &mft->files[i];

		if (f->type == RTYPE_INVALID || f->type == RTYPE_CRL)
			continue;

		if (f->type == RTYPE_CER) {
			if ((data = calloc(1, sizeof(mft->mfthash))) == NULL)
				err(1, NULL);
			memcpy(data, mft->mfthash, sizeof(mft->mfthash));
			datasz = sizeof(mft->mfthash);
		}

		if (mft->path != NULL)
			if ((npath = strdup(mft->path)) == NULL)
				err(1, NULL);
		if ((nfile = strdup(f->file)) == NULL)
			err(1, NULL);
		if ((mftaki = strdup(mft->aki)) == NULL)
			err(1, NULL);

		entityq_add(npath, nfile, f->type, f->location, rp,
		    data, datasz, mft->talid, mft->certid, mftaki);
	}
}

/*
 * Add a local file to the queue of files to fetch.
 */
static void
queue_add_file(const char *file, enum rtype type, int talid)
{
	unsigned char	*buf = NULL;
	char		*nfile;
	size_t		 len = 0;

	if (!filemode || strncmp(file, RSYNC_PROTO, RSYNC_PROTO_LEN) != 0) {
		buf = load_file(file, &len);
		if (buf == NULL)
			err(1, "%s", file);
	}

	if ((nfile = strdup(file)) == NULL)
		err(1, NULL);
	/* Not in a repository, so directly add to queue. */
	entityq_add(NULL, nfile, type, DIR_UNKNOWN, NULL, buf, len, talid, 0,
	    NULL);
}

/*
 * Add URIs (CER) from a TAL file, RFC 8630.
 */
static void
queue_add_from_tal(struct tal *tal)
{
	struct repo	*repo;
	unsigned char	*data;
	char		*nfile;

	assert(tal->num_uris > 0);

	if ((taldescs[tal->id] = strdup(tal->descr)) == NULL)
		err(1, NULL);

	/* figure out the TA filename, must be done before repo lookup */
	nfile = strrchr(tal->uri[0], '/');
	assert(nfile != NULL);
	if ((nfile = strdup(nfile + 1)) == NULL)
		err(1, NULL);

	/* Look up the repository. */
	repo = ta_lookup(tal->id, tal);
	if (repo == NULL) {
		free(nfile);
		return;
	}

	/* steal the spki from the tal structure */
	data = tal->spki;
	tal->spki = NULL;
	entityq_add(NULL, nfile, RTYPE_CER, DIR_UNKNOWN, repo, data,
	    tal->spkisz, tal->id, tal->id, NULL);
}

/*
 * RP measurement: nca line for a CA cert whose repository is not
 * looked up (skiplist, not_shortlisted, defer) or that comes from the
 * non-functional CA history (retry), that has a valid mft again
 * (recovered), or that turned out non-functional without history
 * (first, logged at the end of the run). nca is NULL
 * for skiplist and not_shortlisted, there is no backoff state then.
 */
static void
rp_nca(const char *carepo, const char *notify, const char *path,
    const char *action, const struct nonfunc_ca *nca)
{
	char		 pbuf[RPLOG_URI_MAX], nbuf[RPLOG_URI_MAX];
	char		 cbuf[RPLOG_URI_MAX], extra[128];
	char		 sbuf[32], lbuf[32];
	char		*pp = NULL;
	struct tm	 tm;

	(void)rsync_base_uri(carepo, &pp);
	extra[0] = '\0';
	if (nca != NULL) {
		if (gmtime_r(&nca->since, &tm) == NULL ||
		    strftime(sbuf, sizeof(sbuf), "%Y-%m-%dT%H:%M:%SZ",
		    &tm) == 0)
			strlcpy(sbuf, "", sizeof(sbuf));
		if (gmtime_r(&nca->last_attempt, &tm) == NULL ||
		    strftime(lbuf, sizeof(lbuf), "%Y-%m-%dT%H:%M:%SZ",
		    &tm) == 0)
			strlcpy(lbuf, "", sizeof(lbuf));
		snprintf(extra, sizeof(extra),
		    " since=%s attempts=%u last_attempt=%s%s", sbuf,
		    nca->attempts, lbuf,
		    retry_all_ncas && nca->rp_hist ? " forced=1" : "");
	}
	rplog("parent", "nca",
	    "rsync=\"%s\" notify=\"%s\" ca=\"%s\" action=%s%s",
	    rplog_str(pbuf, sizeof(pbuf), pp),
	    rplog_str(nbuf, sizeof(nbuf), notify),
	    rplog_str(cbuf, sizeof(cbuf), path), action, extra);
	free(pp);
}

/*
 * Add a manifest (MFT) found in an X509 certificate, RFC 6487.
 */
static void
queue_add_from_cert(const struct cert *cert, struct nca_tree *ncas)
{
	struct repo		*repo;
	char			*nfile, *npath, *host;
	const char		*uri, *repouri, *file;
	size_t			 hostsz, repourisz;
	int			 skip;

	if (strncmp(cert->repo, RSYNC_PROTO, RSYNC_PROTO_LEN) != 0)
		errx(1, "unexpected protocol");
	host = cert->repo + RSYNC_PROTO_LEN;
	hostsz = strcspn(host, "/");

	if (strlist_find(&skiplist, host, hostsz)) {
		warnx("skipping %s (listed in skiplist)", cert->repo);
		rp_nca(cert->repo, cert->notify, cert->path, "skiplist",
		    NULL);
		return;
	}

	if (shortlistmode && !strlist_find(&shortlist, host, hostsz)) {
		if (verbose)
			warnx("skipping %s (not shortlisted)", cert->repo);
		rp_nca(cert->repo, cert->notify, cert->path,
		    "not_shortlisted", NULL);
		return;
	}

	skip = nca_skip_sync(ncas, cert);
	/*
	 * RP measurement: only CAs with history are logged here, a CA
	 * without history is every working CA too (first is logged at
	 * the end of the run if it turned out non-functional).
	 */
	if (cert->purpose != CERT_PURPOSE_TA) {
		struct nonfunc_ca *nca, needle = { .certid = cert->certid };

		nca = RB_FIND(nca_tree, ncas, &needle);
		if (nca != NULL && nca->rp_hist)
			rp_nca(cert->repo, cert->notify, cert->path,
			    skip ? "defer" : "retry", nca);
	}
	if (skip)
		return;

	repo = repo_lookup(cert->talid, cert->repo,
	    rrdpon ? cert->notify : NULL);
	if (repo == NULL)
		return;

	/*
	 * Figure out the cert filename and path by chopping up the
	 * MFT URI in the cert based on the repo base URI.
	 */
	uri = cert->mft;
	repouri = repo_uri(repo);
	repourisz = strlen(repouri);
	if (strncmp(repouri, cert->mft, repourisz) != 0) {
		warnx("%s: URI %s outside of repository", repouri, uri);
		return;
	}
	uri += repourisz + 1;	/* skip base and '/' */
	file = strrchr(uri, '/');
	if (file == NULL) {
		npath = NULL;
		if ((nfile = strdup(uri)) == NULL)
			err(1, NULL);
	} else {
		if ((npath = strndup(uri, file - uri)) == NULL)
			err(1, NULL);
		if ((nfile = strdup(file + 1)) == NULL)
			err(1, NULL);
	}

	entityq_add(npath, nfile, RTYPE_MFT, DIR_UNKNOWN, repo, NULL, 0,
	    cert->talid, cert->certid, NULL);
}

/*
 * Process parsed content.
 * For non-ROAs, we grok for more data.
 * For ROAs, we want to extract the valid info.
 * In all cases, we gather statistics.
 */
static void
entity_process(struct ibuf *b, struct validation_data *vd, struct stats *st)
{
	enum rtype	 type;
	struct tal	*tal;
	struct cert	*cert;
	struct mft	*mft;
	struct roa	*roa;
	struct aspa	*aspa;
	struct spl	*spl;
	struct repo	*rp = NULL;
	struct nonfunc_ca *nca, ncaneedle;
	char		*file;
	time_t		 mtime;
	unsigned int	 id;
	int		 talid;
	int		 ok = 1;

	/*
	 * For most of these, we first read whether there's any content
	 * at all---this means that the syntactic parse failed (X509
	 * certificate, for example).
	 * We follow that up with whether the resources didn't parse.
	 */
	io_read_buf(b, &type, sizeof(type));
	io_read_buf(b, &id, sizeof(id));
	io_read_buf(b, &talid, sizeof(talid));
	io_read_str(b, &file);
	io_read_buf(b, &mtime, sizeof(mtime));

	/* in filemode messages can be ignored, only the accounting matters */
	if (filemode)
		goto done;

	if (file == NULL)
		errx(1, "no filename present in entity response");
	if (filepath_valid(&fpt, file, talid)) {
		warnx("%s: File already visited", file);
		goto done;
	}

	if (type != RTYPE_TAL) {
		rp = repo_byid(id);
		repo_stat_inc(rp, talid, type, STYPE_OK);
		repostats_new_files_inc(rp, file);
	}

	switch (type) {
	case RTYPE_TAL:
		st->tals++;
		tal = tal_read(b);
		queue_add_from_tal(tal);
		tal_free(tal);
		break;
	case RTYPE_CER:
		io_read_buf(b, &ok, sizeof(ok));
		if (ok == 0) {
			repo_stat_inc(rp, talid, type, STYPE_FAIL);
			rp_obj_invalid(rp, talid, type, "fail", file);
			break;
		}
		cert = cert_read(b);
		rp_cert_expiring(rp, talid, cert->notafter, file);
		switch (cert->purpose) {
		case CERT_PURPOSE_TA:
			queue_add_from_cert(cert, &vd->ncas);
			ccr_insert_tas(&vd->ccr.tas, cert);
			break;
		case CERT_PURPOSE_CA:
			queue_add_from_cert(cert, &vd->ncas);
			ccr_insert_mft_sub(&vd->ccr.mfts, cert);
			break;
		case CERT_PURPOSE_BGPSEC_ROUTER:
			cert_insert_brks(&vd->brks, cert);
			repo_stat_inc(rp, talid, type, STYPE_BGPSEC);
			break;
		default:
			errx(1, "unexpected %s", purpose2str(cert->purpose));
			break;
		}
		cert_free(cert);
		break;
	case RTYPE_MFT:
		io_read_buf(b, &ok, sizeof(ok));
		if (ok == 0) {
			repo_stat_inc(rp, talid, type, STYPE_FAIL);
			rp_obj_invalid(rp, talid, type, "fail", file);
			break;
		}
		mft = mft_read(b);
		rp_mft_expiring(rp, talid, mft->thisupdate, mft->nextupdate,
		    file);
		if (mft->seqnum_gap) {
			repo_stat_inc(rp, talid, type, STYPE_SEQNUM_GAP);
			rp_obj_invalid(rp, talid, type, "gap", file);
		}
		queue_add_from_mft(mft);
		/* RP measurement: a CA from the history has a valid mft */
		ncaneedle.certid = mft->certid;
		nca = RB_FIND(nca_tree, &vd->ncas, &ncaneedle);
		if (nca != NULL && nca->rp_hist)
			rp_nca(nca->carepo, nca->notify, nca->location,
			    "recovered", nca);
		nca_tree_remove_cert(&vd->ncas, mft->certid);
		ccr_insert_mft(&vd->ccr.mfts, mft);
		mft_free(mft);
		break;
	case RTYPE_CRL:
		break;
	case RTYPE_ROA:
		io_read_buf(b, &ok, sizeof(ok));
		if (ok == 0) {
			repo_stat_inc(rp, talid, type, STYPE_FAIL);
			rp_obj_invalid(rp, talid, type, "fail", file);
			break;
		}
		roa = roa_read(b);
		if (roa->valid) {
			roa_insert_vrps(&vd->vrps, roa, rp);
			ccr_insert_roa(&vd->ccr.vrps, roa);
		} else {
			repo_stat_inc(rp, talid, type, STYPE_INVALID);
			rp_obj_invalid(rp, talid, type, "invalid", file);
		}
		roa_free(roa);
		break;
	case RTYPE_ASPA:
		io_read_buf(b, &ok, sizeof(ok));
		if (ok == 0) {
			repo_stat_inc(rp, talid, type, STYPE_FAIL);
			rp_obj_invalid(rp, talid, type, "fail", file);
			break;
		}
		aspa = aspa_read(b);
		if (aspa->valid)
			aspa_insert_vaps(file, &vd->vaps, aspa, rp);
		else {
			repo_stat_inc(rp, talid, type, STYPE_INVALID);
			rp_obj_invalid(rp, talid, type, "invalid", file);
		}
		aspa_free(aspa);
		break;
	case RTYPE_SPL:
		io_read_buf(b, &ok, sizeof(ok));
		if (ok == 0) {
			if (experimental) {
				repo_stat_inc(rp, talid, type, STYPE_FAIL);
				rp_obj_invalid(rp, talid, type, "fail", file);
			}
			break;
		}
		spl = spl_read(b);
		if (spl->valid)
			spl_insert_vsps(&vd->vsps, spl, rp);
		else {
			repo_stat_inc(rp, talid, type, STYPE_INVALID);
			rp_obj_invalid(rp, talid, type, "invalid", file);
		}
		spl_free(spl);
		break;
	case RTYPE_TAK:
		break;
	case RTYPE_FILE:
		break;
	default:
		warnx("%s: unknown entity type %d", file, type);
		break;
	}

	if (filepath_add(&fpt, file, talid, mtime, ok) == 0)
		errx(1, "%s: File already in tree", file);

done:
	free(file);
	/* CRLs are sent together with the MFT and not accounted for */
	if (type == RTYPE_CRL)
		return;
	entity_queue--;
}

static void
rrdp_process(struct ibuf *b)
{
	enum rrdp_msg type;
	enum publish_type pt;
	struct rrdp_session *s;
	char *uri, *last_mod, *data;
	char hash[SHA256_DIGEST_LENGTH];
	size_t dsz;
	unsigned int id;
	int ok;

	io_read_buf(b, &type, sizeof(type));
	io_read_buf(b, &id, sizeof(id));

	switch (type) {
	case RRDP_END:
		io_read_buf(b, &ok, sizeof(ok));
		rrdp_finish(id, ok);
		break;
	case RRDP_HTTP_REQ:
		io_read_str(b, &uri);
		io_read_opt_str(b, &last_mod);
		rrdp_http_fetch(id, uri, last_mod);
		free(uri);
		free(last_mod);
		break;
	case RRDP_SESSION:
		s = rrdp_session_read(b);
		rrdp_session_save(id, s);
		rrdp_session_free(s);
		break;
	case RRDP_FILE:
		io_read_buf(b, &pt, sizeof(pt));
		if (pt != PUB_ADD)
			io_read_buf(b, &hash, sizeof(hash));
		io_read_str(b, &uri);
		io_read_buf_alloc(b, (void **)&data, &dsz);

		if (uri == NULL || (pt != PUB_DEL && dsz == 0))
			errx(1, "bad rrdp file request");

		ok = rrdp_handle_file(id, pt, uri, hash, sizeof(hash),
		    data, dsz);
		rrdp_file_resp(id, ok);

		free(uri);
		free(data);
		break;
	case RRDP_CLEAR:
		rrdp_clear(id);
		break;
	default:
		errx(1, "unexpected rrdp response");
	}
}

static void
sum_stats(const struct repo *rp, const struct repotalstats *in, void *arg)
{
	struct repotalstats *out = arg;

	out->mfts += in->mfts;
	out->mfts_fail += in->mfts_fail;
	out->mfts_gap += in->mfts_gap;
	out->certs += in->certs;
	out->certs_fail += in->certs_fail;
	out->certs_nonfunc += in->certs_nonfunc;
	out->certs_nonfunc_deferred += in->certs_nonfunc_deferred;
	out->roas += in->roas;
	out->roas_fail += in->roas_fail;
	out->roas_invalid += in->roas_invalid;
	out->aspas += in->aspas;
	out->aspas_fail += in->aspas_fail;
	out->aspas_invalid += in->aspas_invalid;
	out->brks += in->brks;
	out->crls += in->crls;
	out->taks += in->taks;
	out->vrps += in->vrps;
	out->vrps_uniqs += in->vrps_uniqs;
	out->vaps += in->vaps;
	out->vaps_uniqs += in->vaps_uniqs;
	out->vaps_pas += in->vaps_pas;
	out->vaps_overflowed += in->vaps_overflowed;
	out->spls += in->spls;
	out->spls_fail += in->spls_fail;
	out->spls_invalid += in->spls_invalid;
	out->vsps += in->vsps;
	out->vsps_uniqs += in->vsps_uniqs;
}

static void
sum_repostats(const struct repo *rp, const struct repostats *in, void *arg)
{
	struct repostats *out = arg;

	out->del_files += in->del_files;
	out->extra_files += in->extra_files;
	out->del_extra_files += in->del_extra_files;
	out->del_dirs += in->del_dirs;
	out->new_files += in->new_files;
	timespecadd(&in->sync_time, &out->sync_time, &out->sync_time);
}

/*
 * Assign filenames ending in ".tal" in RPKI_PATH_TAL_DIR into "tals",
 * returning the number of files found and filled-in.
 * This may be zero.
 * Don't exceed "max" filenames.
 */
static int
tal_load_default(void)
{
	static const char *confdir = RPKI_PATH_TAL_DIR;
	int s = 0;
	char *path;
	DIR *dirp;
	struct dirent *dp;

	dirp = opendir(confdir);
	if (dirp == NULL)
		err(1, "open %s", confdir);
	while ((dp = readdir(dirp)) != NULL) {
		if (fnmatch("*.tal", dp->d_name, FNM_PERIOD) == FNM_NOMATCH)
			continue;
		if (s >= TALSZ_MAX)
			err(1, "too many tal files found in %s",
			    confdir);
		if (asprintf(&path, "%s/%s", confdir, dp->d_name) == -1)
			err(1, NULL);
		tals[s++] = path;
	}
	closedir(dirp);
	return s;
}

/*
 * Load the list of FQDNs from the skiplist which are to be distrusted.
 * Return 0 on success.
 */
static void
load_skiplist(const char *slf)
{
	FILE			*fp;
	char			*line = NULL;
	size_t			 linesize = 0, linelen;

	if ((fp = fopen(slf, "r")) == NULL) {
		if (errno == ENOENT && strcmp(slf, DEFAULT_SKIPLIST_FILE) == 0)
			return;
		err(1, "failed to open %s", slf);
	}

	while (getline(&line, &linesize, fp) != -1) {
		/* just eat comment lines or empty lines*/
		if (line[0] == '#' || line[0] == '\n')
			continue;

		if (line[0] == ' ' || line[0] == '\t')
			errx(1, "invalid entry in skiplist: %s", line);

		/*
		 * Ignore anything after comment sign, whitespaces,
		 * also chop off LF or CR.
		 */
		linelen = strcspn(line, " #\r\n\t");
		line[linelen] = '\0';

		if (!valid_uri(line, linelen, NULL))
			errx(1, "invalid entry in skiplist: %s", line);

		strlist_insert(&skiplist, line);
		stats.skiplistentries++;
	}
	if (ferror(fp))
		err(1, "error reading %s", slf);

	fclose(fp);
	free(line);
}

/*
 * Load shortlist entries.
 */
static void
load_shortlist(const char *fqdn)
{
	if (!valid_uri(fqdn, strlen(fqdn), NULL))
		errx(1, "invalid fqdn passed to -q: %s", fqdn);

	strlist_insert(&shortlist, fqdn);
}

static void
check_fs_size(int fd, const char *cachedir)
{
	struct statvfs		fs;
	unsigned long long	minsize = 500 * 1024 * 1024;
	unsigned long long	minnode = 300 * 1000;

	if (fstatvfs(fd, &fs) == -1)
		err(1, "statfs %s", cachedir);

	if (fs.f_bavail < minsize / fs.f_frsize ||
	    (fs.f_ffree > 0 && fs.f_favail < minnode)) {
		fprintf(stderr, "WARNING: rpki-client may need more than "
		    "the available disk space\n"
		    "on the file-system holding %s.\n", cachedir);
		fprintf(stderr, "available space: %llukB, "
		    "suggested minimum %llukB\n",
		    (unsigned long long)fs.f_bavail * fs.f_frsize / 1024,
		    minsize / 1024);
		fprintf(stderr, "available inodes: %llu, "
		    "suggested minimum: %llu\n\n",
		    (unsigned long long)fs.f_favail, minnode);
		fflush(stderr);
	}
}

static pid_t
process_start(const char *title, int *fd)
{
	int		 fl = SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK;
	pid_t		 pid;
	int		 pair[2];

	if (socketpair(AF_UNIX, fl, 0, pair) == -1)
		err(1, "socketpair");
	if ((pid = fork()) == -1)
		err(1, "fork");

	if (pid == 0) {
		setproctitle("%s", title);
		/* change working directory to the cache directory */
		if (fchdir(cachefd) == -1)
			err(1, "fchdir");
		if (!filemode && timeout > 0)
			alarm(timeout);
		close(pair[1]);
		*fd = pair[0];
	} else {
		close(pair[0]);
		*fd = pair[1];
	}
	return pid;
}

void
sighandler(int sig)
{
	if (sig == SIGINFO)
		printinfo = 1;
	else
		killme = 1;
}

#define NPFD	4

int
main(int argc, char *argv[])
{
	int		 rc, c, i, st, hangup = 0;
	int		 procfd, rsyncfd, httpfd, rrdpfd;
	int		 nthreads = 2;
	pid_t		 pid, procpid, rsyncpid, httppid, rrdppid;
	struct pollfd	 pfd[NPFD];
	struct msgbuf	*queues[NPFD];
	struct ibuf	*b;
	char		*rsync_prog = RPKI_RSYNC_CMD;
	char		*bind_addr = NULL;
	const char	*cachedir = NULL, *outputdir = NULL;
	const char	*errs, *name;
	const char	*skiplistfile = NULL;
	struct rusage	 ru;
	struct timespec	 start_time, now_time;
	struct validation_data vd = { 0 };
	struct nonfunc_ca *nca;
	char		**rp_argv;
	int		 rp_argc;

	/*
	 * RP measurement: line buffered stderr, so that a warning goes out
	 * in one write and an RPLOG line of another process cannot land in
	 * the middle of it. The output itself is the same.
	 */
	setvbuf(stderr, NULL, _IOLBF, BUFSIZ);

	clock_gettime(CLOCK_MONOTONIC, &start_time);

	RB_INIT(&vd.vrps);
	RB_INIT(&vd.brks);
	RB_INIT(&vd.vaps);
	RB_INIT(&vd.vsps);
	RB_INIT(&vd.ncas);
	RB_INIT(&vd.ccr.mfts);
	RB_INIT(&vd.ccr.vrps);
	RB_INIT(&vd.ccr.tas);

	/* If started as root, priv-drop to _rpki-client */
	if (getuid() == 0) {
		struct passwd *pw;

		pw = getpwnam(RPKI_CLIENT_USER);
		if (!pw)
			errx(1, "no %s user to revoke to", RPKI_CLIENT_USER);
		if (setgroups(1, &pw->pw_gid) == -1 ||
		    setresgid(pw->pw_gid, pw->pw_gid, pw->pw_gid) == -1 ||
		    setresuid(pw->pw_uid, pw->pw_uid, pw->pw_uid) == -1)
			err(1, "unable to revoke privs");
	}
	cachedir = RPKI_PATH_BASE_DIR;
	outputdir = RPKI_PATH_OUT_DIR;
	repo_timeout = timeout / 4;
	skiplistfile = DEFAULT_SKIPLIST_FILE;

	if (pledge("stdio rpath wpath cpath inet fattr dns sendfd recvfd "
	    "proc exec unveil", NULL) == -1)
		err(1, "pledge");

	while ((c =
	    getopt(argc, argv, "0Ab:Bcd:e:fH:jmNnop:P:Rs:S:t:vVx")) != -1)
		switch (c) {
		case '0':
			excludeas0 = 0;
			break;
		case 'A':
			excludeaspa = 1;
			break;
		case 'b':
			bind_addr = optarg;
			break;
		case 'B':
			outformats |= FORMAT_BIRD;
			break;
		case 'c':
			outformats |= FORMAT_CSV;
			break;
		case 'd':
			cachedir = optarg;
			break;
		case 'e':
			rsync_prog = optarg;
			break;
		case 'f':
			filemode = 1;
			noop = 1;
			break;
		case 'H':
			shortlistmode = 1;
			load_shortlist(optarg);
			break;
		case 'j':
			outformats |= FORMAT_JSON;
			break;
		case 'm':
			outformats |= FORMAT_OMETRIC;
			break;
		case 'N':
			retry_all_ncas = 1;
			break;
		case 'n':
			noop = 1;
			break;
		case 'o':
			outformats |= FORMAT_OPENBGPD;
			break;
		case 'p':
			nthreads = strtonum(optarg, 1, 128, &errs);
			if (errs)
				errx(1, "-p: %s", errs);
			break;
		case 'P':
			evaluation_time = strtonum(optarg, X509_TIME_MIN + 1,
			    X509_TIME_MAX, &errs);
			if (errs)
				errx(1, "-P: time in seconds %s", errs);
			break;
		case 'R':
			rrdpon = 0;
			break;
		case 's':
			timeout = strtonum(optarg, 0, 24*60*60, &errs);
			if (errs)
				errx(1, "-s: %s", errs);
			if (timeout == 0)
				repo_timeout = 24*60*60;
			else
				repo_timeout = timeout / 4;
			break;
		case 'S':
			skiplistfile = optarg;
			break;
		case 't':
			if (talsz >= TALSZ_MAX)
				err(1, "too many tal files specified");
			tals[talsz++] = optarg;
			break;
		case 'v':
			verbose++;
			break;
		case 'V':
			fprintf(stderr, "rpki-client-portable %s\n",
			    RPKI_VERSION);
			return 0;
		case 'x':
			experimental = 1;
			break;
		default:
			goto usage;
		}

	/* RP measurement: look at the environment while exec is allowed */
	if (!filemode)
		rp_run_env(rsync_prog);
	rp_argc = argc;
	rp_argv = argv;

	argv += optind;
	argc -= optind;

	if (!filemode) {
		if (argc == 1)
			outputdir = argv[0];
		else if (argc > 1)
			goto usage;

		if (outputdir == NULL) {
			warnx("output directory required");
			goto usage;
		}
	} else {
		if (argc == 0)
			goto usage;
		outputdir = NULL;
	}

	if (cachedir == NULL) {
		warnx("cache directory required");
		goto usage;
	}

	signal(SIGPIPE, SIG_IGN);

	if ((cachefd = open(cachedir, O_RDONLY | O_DIRECTORY)) == -1)
		err(1, "cache directory %s", cachedir);
	if (outputdir != NULL) {
		if ((outdirfd = open(outputdir, O_RDONLY | O_DIRECTORY)) == -1)
			err(1, "output directory %s", outputdir);
		if (outformats == 0)
			outformats = FORMAT_OPENBGPD | FORMAT_JSON |
			    FORMAT_CSV | FORMAT_BIRD | FORMAT_OMETRIC;
		outformats |= FORMAT_CCR;
	}

	check_fs_size(cachefd, cachedir);

	x509_init_oid();

	if (talsz == 0)
		talsz = tal_load_default();
	if (talsz == 0)
		err(1, "no TAL files found in %s", RPKI_PATH_TAL_DIR);

	/* Load optional constraint files sitting next to the TALs. */
	constraints_load();

	/*
	 * Create the file reader as a jailed child process.
	 * It will be responsible for reading all of the files (ROAs,
	 * manifests, certificates, etc.) and returning contents.
	 */

	procpid = process_start("parser", &procfd);
	if (procpid == 0) {
		if (!filemode)
			proc_parser(procfd, nthreads);
		else
			proc_filemode(procfd);
	}

	/* Constraints are only needed in the filemode and parser processes. */
	constraints_unload();

	/*
	 * Create a process that will do the rsync'ing.
	 * This process is responsible for making sure that all the
	 * repositories referenced by a certificate manifest (or the
	 * TAL) exists and has been downloaded.
	 */

	if (!noop) {
		rsyncpid = process_start("rsync", &rsyncfd);
		if (rsyncpid == 0) {
			close(procfd);
			proc_rsync(rsync_prog, bind_addr, rsyncfd);
		}
	} else {
		rsyncfd = -1;
		rsyncpid = -1;
	}

	/*
	 * Create a process that will fetch data via https.
	 * With every request the http process receives a file descriptor
	 * where the data should be written to.
	 */

	if (!noop && rrdpon) {
		httppid = process_start("http", &httpfd);

		if (httppid == 0) {
			close(procfd);
			close(rsyncfd);
			proc_http(bind_addr, httpfd);
		}
	} else {
		httpfd = -1;
		httppid = -1;
	}

	/*
	 * Create a process that will process RRDP.
	 * The rrdp process requires the http process to fetch the various
	 * XML files and does this via the main process.
	 */

	if (!noop && rrdpon) {
		rrdppid = process_start("rrdp", &rrdpfd);
		if (rrdppid == 0) {
			close(procfd);
			close(rsyncfd);
			close(httpfd);
			proc_rrdp(rrdpfd);
		}
	} else {
		rrdpfd = -1;
		rrdppid = -1;
	}

	if (!filemode)
		signal(SIGINFO, sighandler);
	if (!filemode && timeout > 0) {
		/*
		 * Commit suicide eventually
		 * cron will normally start a new one
		 */
		alarm(timeout);
		signal(SIGALRM, sighandler);

		/* give up a bit before the hard timeout and try to finish up */
		if (!noop)
			deadline = getmonotime() + timeout - repo_timeout / 2;
	}

	if (pledge("stdio rpath wpath cpath fattr sendfd unveil", NULL) == -1)
		err(1, "pledge");

	if ((procq = msgbuf_new_reader(sizeof(size_t), io_parse_hdr, NULL)) ==
	    NULL)
		err(1, NULL);
	if ((rsyncq = msgbuf_new_reader(sizeof(size_t), io_parse_hdr, NULL)) ==
	    NULL)
		err(1, NULL);
	if ((httpq = msgbuf_new_reader(sizeof(size_t), io_parse_hdr, NULL)) ==
	    NULL)
		err(1, NULL);
	if ((rrdpq = msgbuf_new_reader(sizeof(size_t), io_parse_hdr, NULL)) ==
	    NULL)
		err(1, NULL);

	/*
	 * The main process drives the top-down scan to leaf ROAs using
	 * data downloaded by the rsync process and parsed by the
	 * parsing process.
	 */

	pfd[0].fd = procfd;
	queues[0] = procq;
	pfd[1].fd = rsyncfd;
	queues[1] = rsyncq;
	pfd[2].fd = httpfd;
	queues[2] = httpq;
	pfd[3].fd = rrdpfd;
	queues[3] = rrdpq;

	load_skiplist(skiplistfile);

	/*
	 * Prime the process with our TAL files.
	 * These will (hopefully) contain links to manifests and we
	 * can get the ball rolling.
	 */

	for (i = 0; i < talsz; i++)
		queue_add_file(tals[i], RTYPE_TAL, i);

	if (filemode) {
		while (*argv != NULL)
			queue_add_file(*argv++, RTYPE_FILE, 0);

		if (unveil(cachedir, "r") == -1)
			err(1, "unveil cachedir");
	} else {
		if (unveil(outputdir, "rwc") == -1)
			err(1, "unveil outputdir");
		if (unveil(cachedir, "rwc") == -1)
			err(1, "unveil cachedir");
	}
	if (pledge("stdio rpath wpath cpath fattr sendfd", NULL) == -1)
		err(1, "unveil");

	/* change working directory to the cache directory */
	if (fchdir(cachefd) == -1)
		err(1, "fchdir");

	nca_history_load();

	if (!filemode)
		rp_run_start(rp_argc, rp_argv, rsync_prog, start_time.tv_sec);

	while (entity_queue > 0 && !killme) {
		int polltim;

		if (printinfo) {
			printinfo = 0;
			repo_printinfo(entity_queue);
		}

		polltim = repo_check_timeout(INFTIM);

		for (i = 0; i < NPFD; i++) {
			pfd[i].events = POLLIN;
			if (msgbuf_queuelen(queues[i]) > 0)
				pfd[i].events |= POLLOUT;
		}

		if (poll(pfd, NPFD, polltim) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}

		for (i = 0; i < NPFD; i++) {
			if (pfd[i].revents & (POLLERR|POLLNVAL)) {
				warnx("poll[%d]: bad fd", i);
				hangup = 1;
			}
			if (pfd[i].revents & POLLHUP)
				hangup = 1;
			if (pfd[i].revents & POLLOUT) {
				if (msgbuf_write(pfd[i].fd, queues[i]) == -1) {
					if (errno == EPIPE)
						warnx("write[%d]: "
						    "connection closed", i);
					else
						warn("write[%d]", i);
					hangup = 1;
				}
			}
		}
		if (hangup)
			break;

		/*
		 * Check the rsync and http process.
		 * This means that one of our modules has completed
		 * downloading and we can flush the module requests into
		 * the parser process.
		 */

		if ((pfd[1].revents & POLLIN)) {
			switch (ibuf_read(pfd[1].fd, queues[1])) {
			case -1:
				err(1, "ibuf_read");
			case 0:
				errx(1, "ibuf_read: connection closed");
			}
			while ((b = io_buf_get(queues[1])) != NULL) {
				unsigned int id;
				int ok;

				io_read_buf(b, &id, sizeof(id));
				io_read_buf(b, &ok, sizeof(ok));
				rsync_finish(id, ok);
				ibuf_free(b);
			}
		}

		if ((pfd[2].revents & POLLIN)) {
			switch (ibuf_read(pfd[2].fd, queues[2])) {
			case -1:
				err(1, "ibuf_read");
			case 0:
				errx(1, "ibuf_read: connection closed");
			}
			while ((b = io_buf_get(queues[2])) != NULL) {
				unsigned int id;
				enum http_result res;
				char *last_mod;

				io_read_buf(b, &id, sizeof(id));
				io_read_buf(b, &res, sizeof(res));
				io_read_opt_str(b, &last_mod);
				http_finish(id, res, last_mod);
				free(last_mod);
				ibuf_free(b);
			}
		}

		/*
		 * Handle RRDP requests here.
		 */
		if ((pfd[3].revents & POLLIN)) {
			switch (ibuf_read(pfd[3].fd, queues[3])) {
			case -1:
				abort();
				err(1, "ibuf_read");
			case 0:
				errx(1, "ibuf_read: connection closed");
			}
			while ((b = io_buf_get(queues[3])) != NULL) {
				rrdp_process(b);
				ibuf_free(b);
			}
		}

		/*
		 * The parser has finished something for us.
		 * Dequeue these one by one.
		 */

		if ((pfd[0].revents & POLLIN)) {
			switch (ibuf_read(pfd[0].fd, queues[0])) {
			case -1:
				err(1, "ibuf_read");
			case 0:
				errx(1, "ibuf_read: connection closed");
			}
			while ((b = io_buf_get(queues[0])) != NULL) {
				entity_process(b, &vd, &stats);
				ibuf_free(b);
			}
		}
	}

	signal(SIGALRM, SIG_DFL);
	if (killme) {
		repo_printinfo(entity_queue);
		syslog(LOG_CRIT|LOG_DAEMON,
		    "excessive runtime (%d seconds), giving up", timeout);
		errx(1, "excessive runtime (%d seconds), giving up", timeout);
	}

	/*
	 * For clean-up, close the input for the parser and rsync
	 * process.
	 * This will cause them to exit, then we reap them.
	 */

	close(procfd);
	msgbuf_free(procq);
	close(rsyncfd);
	msgbuf_free(rsyncq);
	close(httpfd);
	msgbuf_free(httpq);
	close(rrdpfd);
	msgbuf_free(rrdpq);
	procq = rsyncq = httpq = rrdpq = NULL;
	memset(queues, 0, sizeof(queues));

	rc = 0;
	for (;;) {
		pid = waitpid(WAIT_ANY, &st, 0);
		if (pid == -1) {
			if (errno == EINTR)
				continue;
			if (errno == ECHILD)
				break;
			err(1, "wait");
		}

		if (pid == procpid)
			name = "parser";
		else if (pid == rsyncpid)
			name = "rsync";
		else if (pid == httppid)
			name = "http";
		else if (pid == rrdppid)
			name = "rrdp";
		else
			name = "unknown";

		if (WIFSIGNALED(st)) {
			warnx("%s terminated signal %d", name, WTERMSIG(st));
			rc = 1;
		} else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			warnx("%s process exited abnormally", name);
			rc = 1;
		}
	}

	/* processing did not finish because of error */
	if (entity_queue != 0) {
		repo_printinfo(entity_queue);
		errx(1, "not all files processed, giving up");
	}

	/* if processing in filemode the process is done, no cleanup */
	if (filemode)
		return rc;

	RB_FOREACH(nca, nca_tree, &vd.ncas) {
		repo_stat_add_nca(nca);
		/* RP measurement: non-functional for the first time */
		if (!nca->rp_hist)
			rp_nca(nca->carepo, nca->notify, nca->location,
			    "first", nca);
	}

	logx("all files parsed: generating output");

	if (!noop)
		repo_cleanup(&fpt, cachefd);

	clock_gettime(CLOCK_MONOTONIC, &now_time);
	timespecsub(&now_time, &start_time, &stats.elapsed_time);
	if (getrusage(RUSAGE_SELF, &ru) == 0) {
		TIMEVAL_TO_TIMESPEC(&ru.ru_utime, &stats.user_time);
		TIMEVAL_TO_TIMESPEC(&ru.ru_stime, &stats.system_time);
	}
	if (getrusage(RUSAGE_CHILDREN, &ru) == 0) {
		struct timespec ts;

		TIMEVAL_TO_TIMESPEC(&ru.ru_utime, &ts);
		timespecadd(&stats.user_time, &ts, &stats.user_time);
		TIMEVAL_TO_TIMESPEC(&ru.ru_stime, &ts);
		timespecadd(&stats.system_time, &ts, &stats.system_time);
	}

	vd.buildtime = get_current_time();

	if (!noop && rc == 0)
		nca_history_save(&vd.ncas, vd.buildtime);

	/* change working directory to the output directory */
	if (fchdir(outdirfd) == -1)
		err(1, "fchdir output dir");

	for (i = 0; i < talsz; i++) {
		repo_tal_stats_collect(sum_stats, i, &talstats[i]);
		repo_tal_stats_collect(sum_stats, i, &stats.repo_tal_stats);
	}
	repo_stats_collect(sum_repostats, &stats.repo_stats);

	serialize_ccr_content(&vd);

	if (outputfiles(&vd, &stats, rc))
		rc = 1;

	rp_repo_stats(talsz);
	rp_run_end(&stats, &vd, rc);

	printf("Processing time %lld seconds "
	    "(%lld seconds user, %lld seconds system)\n",
	    (long long)stats.elapsed_time.tv_sec,
	    (long long)stats.user_time.tv_sec,
	    (long long)stats.system_time.tv_sec);
	printf("Skiplist entries: %u\n", stats.skiplistentries);
	printf("CCR manifest state hash: %s\n", vd.ccr.mfts_hash);
	printf("CCR ROA payloads hash: %s\n", vd.ccr.vrps_hash);
	printf("CCR ASPA payloads hash: %s\n", vd.ccr.vaps_hash);
	printf("Route Origin Authorizations: %u (%u failed parse, %u "
	    "invalid)\n", stats.repo_tal_stats.roas,
	    stats.repo_tal_stats.roas_fail,
	    stats.repo_tal_stats.roas_invalid);
	printf("AS Provider Attestations: %u (%u failed parse, %u "
	    "invalid)\n", stats.repo_tal_stats.aspas,
	    stats.repo_tal_stats.aspas_fail,
	    stats.repo_tal_stats.aspas_invalid);
	if (experimental) {
		printf("Signed Prefix Lists: %u "
		    "(%u failed parse, %u invalid)\n",
		    stats.repo_tal_stats.spls, stats.repo_tal_stats.spls_fail,
		    stats.repo_tal_stats.spls_invalid);
	}
	printf("BGPsec Router Certificates: %u\n", stats.repo_tal_stats.brks);
	printf("Certificates: %u (%u invalid, %u non-functional, %u sync "
	    "deferred)\n", stats.repo_tal_stats.certs,
	    stats.repo_tal_stats.certs_fail,
	    stats.repo_tal_stats.certs_nonfunc,
	    stats.repo_tal_stats.certs_nonfunc_deferred);
	printf("Trust Anchor Locators: %u (%u invalid)\n",
	    stats.tals, talsz - stats.tals);
	printf("Manifests: %u (%u failed parse, %u seqnum gaps)\n",
	    stats.repo_tal_stats.mfts, stats.repo_tal_stats.mfts_fail,
	    stats.repo_tal_stats.mfts_gap);
	printf("Certificate revocation lists: %u\n", stats.repo_tal_stats.crls);
	printf("Trust Anchor Keys: %u\n", stats.repo_tal_stats.taks);
	printf("Repositories: %u\n", stats.repos);
	printf("New files moved into validated cache: %u\n",
	    stats.repo_stats.new_files);
	printf("Cleanup: removed %u files, %u directories\n"
	    "Repository cleanup: kept %u and removed %u superfluous files\n",
	    stats.repo_stats.del_files, stats.repo_stats.del_dirs,
	    stats.repo_stats.extra_files, stats.repo_stats.del_extra_files);
	printf("VRP Entries: %u (%u unique)\n", stats.repo_tal_stats.vrps,
	    stats.repo_tal_stats.vrps_uniqs);
	printf("VAP Entries: %u (%u unique, %u overflowed)\n",
	    stats.repo_tal_stats.vaps, stats.repo_tal_stats.vaps_uniqs,
	    stats.repo_tal_stats.vaps_overflowed);
	printf("VSP Entries: %u (%u unique)\n", stats.repo_tal_stats.vsps,
	    stats.repo_tal_stats.vsps_uniqs);

	/* Memory cleanup. */
	repo_free();

	return rc;

usage:
	fprintf(stderr,
	    "usage: rpki-client [-0ABcjmNnoRVvx] [-b sourceaddr] [-d cachedir]"
	    " [-e rsync_prog]\n"
	    "                   [-H fqdn] [-P posix-seconds] [-p threads]"
	    " [-S skiplist]\n"
	    "                   [-s timeout] [-t tal] [outputdir]\n"
	    "       rpki-client [-Vv] [-d cachedir] [-j] [-t tal] -f file ..."
	    "\n");
	return 1;
}
