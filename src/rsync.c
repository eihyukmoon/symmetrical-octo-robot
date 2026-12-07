/*	$OpenBSD: rsync.c,v 1.65 2026/07/28 11:25:50 claudio Exp $ */
/*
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

#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <assert.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <resolv.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <imsg.h>

#include "extern.h"

#define	__STRINGIFY(x)	#x
#define	STRINGIFY(x)	__STRINGIFY(x)

/*
 * A running rsync process.
 * We can have multiple of these simultaneously and need to keep track
 * of which process maps to which request.
 */
struct rsync {
	TAILQ_ENTRY(rsync)	 entry;
	char			*uri; /* uri of this rsync proc */
	char			*dst; /* destination directory */
	char			*compdst; /* compare against directory */
	unsigned int		 id; /* identity of request */
	pid_t			 pid; /* pid of process or 0 if unassociated */
	int			 term_sent;
	/* RP measurement */
	char			*rp_pp; /* rsync base URI of uri */
	uint64_t		 rp_queued; /* rsync_new() */
	uint64_t		 rp_started; /* exec_rsync() */
	int			 rp_errfd; /* read end of the child's stderr */
	size_t			 rp_len; /* bytes in rp_line */
	char			 rp_line[4096]; /* partial stderr line */
};

static TAILQ_HEAD(, rsync)	states = TAILQ_HEAD_INITIALIZER(states);

/*
 * Check whether the provided URI contains a valid rsync base URI.
 * (rsync://hostname/module/). Optionally copy it into out_base_uri, which must
 * be freed by the caller. This is useful because the caRepository provided by
 * the CAs point deeper than they should which would result in many rsync
 * executions for almost every subdirectory. This is too inefficient, so crop
 * the URI to a common base. Returns 1 on success, 0 on failure.
 */
int
rsync_base_uri(const char *uri, char **out_base_uri)
{
	const char *host, *module, *rest;

	assert(out_base_uri == NULL || *out_base_uri == NULL);

	/* Case-insensitive rsync URI. */
	if (strncasecmp(uri, RSYNC_PROTO, RSYNC_PROTO_LEN) != 0) {
		warnx("%s: not using rsync schema", uri);
		return 0;
	}

	/* Parse the non-zero-length hostname. */
	host = uri + RSYNC_PROTO_LEN;

	if ((module = strchr(host, '/')) == NULL) {
		warnx("%s: missing rsync module", uri);
		return 0;
	} else if (module == host) {
		warnx("%s: zero-length rsync host", uri);
		return 0;
	}

	/* The non-zero-length module follows the hostname. */
	module++;
	if (*module == '\0' || *module == '/') {
		warnx("%s: zero-length rsync module", uri);
		return 0;
	}

	/* The path component is optional. */
	if ((rest = strchr(module, '/')) == NULL) {
		if (out_base_uri != NULL) {
			if ((*out_base_uri = strdup(uri)) == NULL)
				err(1, NULL);
		}
		return 1;
	} else if (rest == module) {
		warnx("%s: zero-length module", uri);
		return 0;
	}

	if (out_base_uri != NULL) {
		if ((*out_base_uri = strndup(uri, rest - uri)) == NULL)
			err(1, NULL);
	}

	return 1;
}

/*
 * The directory passed as --compare-dest needs to be relative to
 * the destination directory. This function takes care of that.
 */
static char *
rsync_fixup_dest(char *destdir, char *compdir)
{
	const char *dotdot = "../../../../../../";	/* should be enough */
	int dirs = 1;
	char *fn;
	char c;

	while ((c = *destdir++) != '\0')
		if (c == '/')
			dirs++;

	if (dirs > 6)
		/* too deep for us */
		return NULL;

	if ((asprintf(&fn, "%.*s%s", dirs * 3, dotdot, compdir)) == -1)
		err(1, NULL);
	return fn;
}

/*
 * RP measurement: rsync_* lines, all start with
 * rsync="<rsync base URI of uri>" id=<rsyncrepo or tarepo id> uri="<uri>".
 * The pid of the child is never logged.
 */
static void __attribute__((format(printf, 3, 4)))
rp_log(const struct rsync *s, const char *event, const char *fmt, ...)
{
	char	 pbuf[RPLOG_URI_MAX], ubuf[RPLOG_URI_MAX], extra[2560];
	va_list	 ap;

	va_start(ap, fmt);
	vsnprintf(extra, sizeof(extra), fmt, ap);
	va_end(ap);

	rplog("rsync", event, "rsync=\"%s\" id=%u uri=\"%s\"%s",
	    rplog_str(pbuf, sizeof(pbuf), s->rp_pp), s->id,
	    rplog_str(ubuf, sizeof(ubuf), s->uri), extra);
}

static uint64_t
rp_since_us(uint64_t start)
{
	return (getmonotime_ns() - start) / 1000;
}

/* Copy child output to our stderr, best effort like the child did. */
static void
rp_write_all(const char *p, size_t len)
{
	ssize_t	 w;

	while (len > 0) {
		w = write(STDERR_FILENO, p, len);
		if (w == -1) {
			if (errno == EINTR)
				continue;
			return;
		}
		p += w;
		len -= w;
	}
}

/*
 * One line of the child's stderr from the line buffer: the raw line is
 * copied to our stderr in one write and then logged, so the RPLOG line
 * always starts a line. nl: the line ended with '\n'. Without it (a
 * line longer than the buffer, or the end of the output) the RPLOG
 * line is written first and the raw bytes follow without a '\n', the
 * rest of the raw line comes with the next piece.
 */
static void
rp_err_line(struct rsync *s, int nl)
{
	char	 lbuf[2048];
	size_t	 len = s->rp_len;

	if (nl)
		s->rp_line[s->rp_len++] = '\n';
	else {
		s->rp_line[len] = '\0';
		rp_log(s, "rsync_stderr", " line=\"%s\"",
		    rplog_str(lbuf, sizeof(lbuf), s->rp_line));
	}
	rp_write_all(s->rp_line, s->rp_len);
	if (nl) {
		s->rp_line[len] = '\0';
		rp_log(s, "rsync_stderr", " line=\"%s\"",
		    rplog_str(lbuf, sizeof(lbuf), s->rp_line));
	}
	s->rp_len = 0;
}

/* Close the stderr pipe, a last line without '\n' is logged too. */
static void
rp_err_close(struct rsync *s)
{
	if (s->rp_len > 0)
		rp_err_line(s, 0);
	close(s->rp_errfd);
	s->rp_errfd = -1;
}

/*
 * Read what the child wrote to stderr: copy it unchanged to our stderr,
 * so the output is the same as before, and log it, both line by line.
 * Without final read until the pipe is empty. With final (the child
 * was reaped) read up to EOF, but wait at most 1s for data still held
 * by a process the child left behind.
 */
static void
rp_err_read(struct rsync *s, int final)
{
	struct pollfd	 pfd;
	char		 buf[4096];
	ssize_t		 n;
	size_t		 i;

	while (s->rp_errfd != -1) {
		n = read(s->rp_errfd, buf, sizeof(buf));
		if (n == -1) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN && !final)
				return;
			if (errno == EAGAIN) {
				pfd.fd = s->rp_errfd;
				pfd.events = POLLIN;
				if (poll(&pfd, 1, 1000) > 0)
					continue;
			}
			rp_err_close(s);
			return;
		}
		if (n == 0) {
			rp_err_close(s);
			return;
		}
		for (i = 0; i < (size_t)n; i++) {
			if (buf[i] == '\n') {
				rp_err_line(s, 1);
				continue;
			}
			s->rp_line[s->rp_len++] = buf[i];
			/* keep room for '\n' or '\0' */
			if (s->rp_len == sizeof(s->rp_line) - 1)
				rp_err_line(s, 0);
		}
	}
}

/*
 * RP measurement: rsync_version line at startup, the first line of
 * "<prog> --version". It is not about a repository, so it has no
 * rsync=/id=/uri= prefix. Nothing is written to stderr, also not when
 * the version cannot be found out.
 */
static void
rp_version(const char *prog)
{
	char	 out[512], pbuf[RPLOG_URI_MAX], vbuf[1024];
	size_t	 len = 0;
	ssize_t	 n;
	pid_t	 pid;
	int	 p[2], st, rv;

	if (pipe2(p, O_CLOEXEC) == -1)
		return;
	if ((pid = fork()) == -1) {
		close(p[0]);
		close(p[1]);
		return;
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
		char	 buf[512];

		n = read(p[0], buf, sizeof(buf));
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (len < sizeof(out) - 1) {
			if ((size_t)n > sizeof(out) - 1 - len)
				n = sizeof(out) - 1 - len;
			memcpy(out + len, buf, n);
			len += n;
		}
	}
	close(p[0]);
	out[len] = '\0';
	out[strcspn(out, "\n")] = '\0';
	while ((rv = waitpid(pid, &st, 0)) == -1 && errno == EINTR)
		;
	rplog("rsync", "rsync_version", "prog=\"%s\" version=\"%s\" exit=%d",
	    rplog_str(pbuf, sizeof(pbuf), prog),
	    rplog_str(vbuf, sizeof(vbuf), out),
	    rv != -1 && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* rsync_end, right after rsync_status() judged the wait status. */
static void
rp_end(const struct rsync *s, int st, int ok)
{
	char	 how[32] = "";

	if (WIFEXITED(st))
		snprintf(how, sizeof(how), " exit=%d", WEXITSTATUS(st));
	else if (WIFSIGNALED(st))
		snprintf(how, sizeof(how), " signal=%d", WTERMSIG(st));
	rp_log(s, "rsync_end", " result=%s%s%s dur_us=%llu",
	    ok ? "ok" : "fail", how, s->term_sent ? " aborted=1" : "",
	    (unsigned long long)rp_since_us(s->rp_started));
}

/*
 * errfd: set to the read end of a pipe that is the stderr of the
 * child (RP measurement), -1 if the pipe could not be made and the
 * child writes to our stderr as before.
 */
static pid_t
exec_rsync(const char *prog, const char *bind_addr, char *uri, char *dst,
    char *compdst, int *errfd)
{
	pid_t pid;
	char *args[32];
	char *reldst;
	int i, ep[2];

	if (pipe2(ep, O_CLOEXEC) == -1)
		ep[0] = ep[1] = -1;

	if ((pid = fork()) == -1)
		err(1, "fork");

	if (pid == 0) {
		/* the pipe ends are O_CLOEXEC, the dup2 copy is not */
		if (ep[1] != -1)
			(void)dup2(ep[1], STDERR_FILENO);
		if (pledge("stdio exec", NULL) == -1)
			err(1, "pledge");
		i = 0;
		args[i++] = (char *)prog;
		args[i++] = "-rtO";
		args[i++] = "--no-motd";
		args[i++] = "--min-size=" STRINGIFY(MIN_FILE_SIZE);
		args[i++] = "--max-size=" STRINGIFY(MAX_FILE_SIZE);
		args[i++] = "--contimeout=" STRINGIFY(MAX_CONN_TIMEOUT);
		args[i++] = "--timeout=" STRINGIFY(MAX_IO_TIMEOUT);
		args[i++] = "--exclude=.*";
		args[i++] = "--include=*/";
		args[i++] = "--include=*.asa";
		args[i++] = "--include=*.cer";
		args[i++] = "--include=*.crl";
		args[i++] = "--include=*.gbr";
		args[i++] = "--include=*.mft";
		args[i++] = "--include=*.roa";
		args[i++] = "--include=*.spl";
		args[i++] = "--include=*.tak";
		args[i++] = "--exclude=*";
		if (bind_addr != NULL) {
			args[i++] = "--address";
			args[i++] = (char *)bind_addr;
		}
		if (compdst != NULL &&
		    (reldst = rsync_fixup_dest(dst, compdst)) != NULL) {
			args[i++] = "--compare-dest";
			args[i++] = reldst;
		}
		args[i++] = "--";
		args[i++] = uri;
		args[i++] = dst;
		args[i] = NULL;
		/* XXX args overflow not prevented */
		execvp(args[0], args);
		err(1, "%s: execvp", prog);
	}

	*errfd = -1;
	if (ep[1] != -1) {
		close(ep[1]);
		if (fcntl(ep[0], F_SETFL, O_NONBLOCK) == -1)
			/* cannot read without blocking, drop it at once */
			close(ep[0]);
		else
			*errfd = ep[0];
	}

	return pid;
}

static void
rsync_new(unsigned int id, char *uri, char *dst, char *compdst)
{
	struct rsync *s;

	if ((s = calloc(1, sizeof(*s))) == NULL)
		err(1, NULL);

	s->id = id;
	s->uri = uri;
	s->dst = dst;
	s->compdst = compdst;
	s->rp_errfd = -1;

	TAILQ_INSERT_TAIL(&states, s, entry);

	/* RP measurement: the PP is the rsync base URI of the uri */
	(void)rsync_base_uri(uri, &s->rp_pp);
	s->rp_queued = getmonotime_ns();
	rp_log(s, "rsync_queue", " compare=%d", compdst != NULL);
}

static void
rsync_free(struct rsync *s)
{
	TAILQ_REMOVE(&states, s, entry);
	if (s->rp_errfd != -1)
		close(s->rp_errfd);
	free(s->rp_pp);
	free(s->uri);
	free(s->dst);
	free(s->compdst);
	free(s);
}

static int
rsync_status(struct rsync *s, int st, int *rc)
{
	if (WIFEXITED(st)) {
		if (WEXITSTATUS(st) == 0)
			return 1;
		warnx("rsync %s failed", s->uri);
	} else if (WIFSIGNALED(st)) {
		warnx("rsync %s terminated; signal %d", s->uri, WTERMSIG(st));
		if (!s->term_sent || WTERMSIG(st) != SIGTERM)
			*rc = 1;
	} else {	/* should not be possible */
		warnx("rsync %s terminated abnormally", s->uri);
		*rc = 1;
	}
	return 0;
}

static void
proc_child(int signal)
{
	/* Nothing: just discard. */
}

/*
 * Process used for synchronising repositories.
 * This simply waits to be told which repository to synchronise, then
 * does so.
 * It then responds with the identifier of the repo that it updated.
 * It only exits cleanly when fd is closed.
 */
void
proc_rsync(char *prog, char *bind_addr, int fd)
{
	int			 nprocs = 0, npending = 0, rc = 0;
	struct pollfd		 pfds[1 + MAX_RSYNC_REQUESTS];
	struct rsync		*pfs[1 + MAX_RSYNC_REQUESTS];
	nfds_t			 npfd, i;
	struct msgbuf		*msgq;
	struct ibuf		*b;
	sigset_t		 mask, oldmask;
	struct rsync		*s, *ns;

	if (pledge("stdio rpath proc exec unveil", NULL) == -1)
		err(1, "pledge");

	if ((msgq = msgbuf_new_reader(sizeof(size_t), io_parse_hdr, NULL)) ==
	    NULL)
		err(1, NULL);
	pfds[0].fd = fd;

	/*
	 * Unveil the command we want to run.
	 * If this has a pathname component in it, interpret as a file
	 * and unveil the file directly.
	 * Otherwise, look up the command in our PATH.
	 */

	if (strchr(prog, '/') == NULL) {
		const char *pp;
		char *save, *cmd, *path;
		struct stat stt;

		if (getenv("PATH") == NULL)
			errx(1, "PATH is unset");
		if ((path = strdup(getenv("PATH"))) == NULL)
			err(1, NULL);
		save = path;
		while ((pp = strsep(&path, ":")) != NULL) {
			if (*pp == '\0')
				continue;
			if (asprintf(&cmd, "%s/%s", pp, prog) == -1)
				err(1, NULL);
			if (lstat(cmd, &stt) == -1) {
				free(cmd);
				continue;
			} else if (unveil(cmd, "x") == -1)
				err(1, "%s: unveil", cmd);
			free(cmd);
			break;
		}
		free(save);
	} else if (unveil(prog, "x") == -1)
		err(1, "%s: unveil", prog);

	if (pledge("stdio proc exec", NULL) == -1)
		err(1, "pledge");

	/* RP measurement: version of the rsync program used */
	rp_version(prog);

	/* Initialise retriever for children exiting. */

	if (sigemptyset(&mask) == -1)
		err(1, NULL);
	if (signal(SIGCHLD, proc_child) == SIG_ERR)
		err(1, NULL);
	if (sigaddset(&mask, SIGCHLD) == -1)
		err(1, NULL);
	if (sigprocmask(SIG_BLOCK, &mask, &oldmask) == -1)
		err(1, NULL);

	for (;;) {
		char *uri, *dst, *compdst;
		unsigned int id;
		pid_t pid;
		int st;

		pfds[0].events = 0;
		pfds[0].events |= POLLIN;
		if (msgbuf_queuelen(msgq) > 0)
			pfds[0].events |= POLLOUT;

		if (npending > 0 && nprocs < MAX_RSYNC_REQUESTS) {
			TAILQ_FOREACH(s, &states, entry) {
				if (s->pid == 0) {
					s->pid = exec_rsync(prog, bind_addr,
					    s->uri, s->dst, s->compdst,
					    &s->rp_errfd);
					s->rp_started = getmonotime_ns();
					rp_log(s, "rsync_start",
					    " wait_us=%llu",
					    (unsigned long long)
					    (s->rp_started -
					    s->rp_queued) / 1000);
					if (++nprocs >= MAX_RSYNC_REQUESTS)
						break;
					if (--npending == 0)
						break;
				}
			}
		}

		/* RP measurement: stderr pipes of the running children */
		npfd = 1;
		TAILQ_FOREACH(s, &states, entry) {
			if (s->rp_errfd == -1 ||
			    npfd >= sizeof(pfds) / sizeof(pfds[0]))
				continue;
			pfds[npfd].fd = s->rp_errfd;
			pfds[npfd].events = POLLIN;
			pfds[npfd].revents = 0;
			pfs[npfd++] = s;
		}

		if (ppoll(pfds, npfd, NULL, &oldmask) == -1) {
			if (errno != EINTR)
				err(1, "ppoll");

			/*
			 * If we've received an EINTR, it means that one
			 * of our children has exited and we can reap it
			 * and look up its identifier.
			 * Then we respond to the parent.
			 */

			while ((pid = waitpid(WAIT_ANY, &st, WNOHANG)) > 0) {
				int ok;

				TAILQ_FOREACH(s, &states, entry)
					if (s->pid == pid)
						break;
				if (s == NULL)
					errx(1, "waitpid: %d unexpected", pid);

				/* RP measurement: rest of stderr first */
				rp_err_read(s, 1);

				ok = rsync_status(s, st, &rc);

				rp_end(s, st, ok);

				b = io_new_buffer();
				io_simple_buffer(b, &s->id, sizeof(s->id));
				io_simple_buffer(b, &ok, sizeof(ok));
				io_close_buffer(msgq, b);

				rsync_free(s);
				nprocs--;
			}
			if (pid == -1 && errno != ECHILD)
				err(1, "waitpid");

			continue;
		}

		/* RP measurement: copy and log the children's stderr */
		for (i = 1; i < npfd; i++)
			if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))
				rp_err_read(pfs[i], 0);

		if (pfds[0].revents & POLLOUT) {
			if (msgbuf_write(fd, msgq) == -1) {
				if (errno == EPIPE)
					errx(1, "write: connection closed");
				else
					err(1, "write");
			}
		}

		/* connection closed */
		if (pfds[0].revents & POLLHUP)
			break;

		if (!(pfds[0].revents & POLLIN))
			continue;

		switch (ibuf_read(fd, msgq)) {
		case -1:
			err(1, "ibuf_read");
		case 0:
			errx(1, "ibuf_read: connection closed");
		}

		while ((b = io_buf_get(msgq)) != NULL) {
			/* Read host and module. */
			io_read_buf(b, &id, sizeof(id));
			io_read_opt_str(b, &dst);
			io_read_opt_str(b, &compdst);
			io_read_opt_str(b, &uri);

			ibuf_free(b);

			if (dst != NULL) {
				rsync_new(id, uri, dst, compdst);
				npending++;
			} else {
				assert(compdst == NULL);
				assert(uri == NULL);
				TAILQ_FOREACH(s, &states, entry)
					if (s->id == id)
						break;
				if (s != NULL) {
					if (s->pid != 0) {
						kill(s->pid, SIGTERM);
						s->term_sent = 1;
					} else {
						rp_log(s, "rsync_cancel",
						    " wait_us=%llu",
						    (unsigned long long)
						    rp_since_us(s->rp_queued));
						rsync_free(s);
					}
				}
			}
		}
	}

	/* No need for these to be hanging around. */
	TAILQ_FOREACH_SAFE(s, &states, entry, ns) {
		if (s->pid != 0)
			kill(s->pid, SIGTERM);
		rsync_free(s);
	}

	msgbuf_free(msgq);
	exit(rc);
}
