/*
 * miltersent
 *
 * A Postfix milter that transparently creates a copy of every successfully
 * submitted outgoing e-mail in the authenticated user's "Sent" mailbox.
 *
 * When an SMTP client authenticates (via Dovecot SASL) and submits a message,
 * miltersent reconstructs the complete RFC 5322 message exactly as it was
 * received and pipes it into dovecot-lda:
 *
 *     dovecot-lda -d <authenticated-user> -m Sent
 *
 * This delivery is completely independent of the normal Postfix relay path.
 * miltersent NEVER modifies the message, changes recipients, or rejects the
 * transaction: it always returns SMFIS_ACCEPT so Postfix continues queuing and
 * relaying the original message (e.g. to AWS SES) exactly as it would have
 * without the milter. It is a passive observer that produces a local "Sent"
 * copy as a side effect.
 *
 * Licensed under the 3-Clause BSD License.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <unistd.h>
#include <errno.h>
#include <pwd.h>
#include <grp.h>
#include <stdint.h>
#include <syslog.h>
#include <ctype.h>
#include <stddef.h>
#include <signal.h>

// Assume stdbool.h is there. c99 was 27 years ago...
#define SM_CONF_STDBOOL_H 1
#include "libmilter/mfapi.h"
#include "libmilter/mfdef.h"

#define VERSION "1.0.0"
#define MLFIPRIV ((struct mlfiPriv*)smfi_getpriv(ctx))

/* Default location of the dovecot-lda binary and target mailbox. */
static const char *lda_path = "/usr/lib/dovecot/dovecot-lda";
static const char *sent_mailbox = "Sent";

extern const char *__progname;

static unsigned long mta_caps = 0;

/*
 * A growable byte buffer used to accumulate the full RFC 5322 message
 * (headers + blank separator line + body) as it streams in.
 */
struct buf {
	char *data;
	size_t len;
	size_t cap;
	int oom; /* set if an allocation ever failed */
};

struct mlfiPriv {
	int is_auth;       /* did the client authenticate via SASL? */
	char *auth_user;   /* value of {auth_authen}, i.e. the login name */
	struct buf msg;    /* reconstructed message */
	int headers_done;  /* have we emitted the header/body separator yet? */
};

static void buf_init(struct buf *b)
{
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
	b->oom = 0;
}

static void buf_free(struct buf *b)
{
	free(b->data);
	buf_init(b);
}

/* Append raw bytes to the buffer, growing it as needed. */
static void buf_append(struct buf *b, const char *data, size_t n)
{
	if (b->oom) return;
	if (b->len + n + 1 > b->cap) {
		size_t newcap = b->cap ? b->cap * 2 : 8192;
		while (newcap < b->len + n + 1) newcap *= 2;
		char *p = realloc(b->data, newcap);
		if (p == NULL) {
			b->oom = 1;
			return;
		}
		b->data = p;
		b->cap = newcap;
	}
	memcpy(b->data + b->len, data, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void buf_append_str(struct buf *b, const char *s)
{
	buf_append(b, s, strlen(s));
}

void log_event(SMFICTX *ctx, const char *msg)
{
	struct mlfiPriv *priv = MLFIPRIV;
	const char *author = priv && priv->auth_user ? priv->auth_user : smfi_getsymval(ctx, "{auth_authen}");
	syslog(LOG_INFO, "%s (user: %s)", msg, author ? author : "(null)");
}

void mlfi_cleanup(SMFICTX *ctx)
{
	struct mlfiPriv *priv = MLFIPRIV;

	if (priv == NULL) return;

	free(priv->auth_user);
	buf_free(&priv->msg);
	free(priv);
	smfi_setpriv(ctx, NULL);
}

/*
 * MAIL FROM stage: allocate per-message state and record whether the client
 * is authenticated. We only ever act on authenticated submissions.
 */
sfsistat mlfi_envfrom(SMFICTX *ctx, char **envfrom)
{
	struct mlfiPriv *priv;
	const char *auth_type;
	const char *auth_authen;

	priv = calloc(1, sizeof(*priv));
	if (priv == NULL) {
		return SMFIS_TEMPFAIL;
	}
	buf_init(&priv->msg);

	auth_type = smfi_getsymval(ctx, "{auth_type}");
	auth_authen = smfi_getsymval(ctx, "{auth_authen}");
	priv->is_auth = auth_type ? 1 : 0;
	priv->auth_user = (auth_authen && *auth_authen) ? strdup(auth_authen) : NULL;

	smfi_setpriv(ctx, priv);

	return SMFIS_CONTINUE;
}

/* Reconstruct each header line as "Name: value\r\n". */
sfsistat mlfi_header(SMFICTX *ctx, char *headerf, char *headerv)
{
	struct mlfiPriv *priv = MLFIPRIV;

	if (priv == NULL || !priv->is_auth) {
		return ((mta_caps & SMFIP_NR_HDR) != 0) ? SMFIS_NOREPLY : SMFIS_CONTINUE;
	}

	buf_append_str(&priv->msg, headerf);
	buf_append_str(&priv->msg, ": ");
	if (headerv) buf_append_str(&priv->msg, headerv);
	buf_append_str(&priv->msg, "\r\n");

	return ((mta_caps & SMFIP_NR_HDR) != 0) ? SMFIS_NOREPLY : SMFIS_CONTINUE;
}

/* End of headers: emit the blank line that separates headers from the body. */
sfsistat mlfi_eoh(SMFICTX *ctx)
{
	struct mlfiPriv *priv = MLFIPRIV;

	if (priv == NULL || !priv->is_auth) return SMFIS_CONTINUE;

	buf_append_str(&priv->msg, "\r\n");
	priv->headers_done = 1;

	return SMFIS_CONTINUE;
}

/* Body blocks: append verbatim. */
sfsistat mlfi_body(SMFICTX *ctx, unsigned char *body, size_t len)
{
	struct mlfiPriv *priv = MLFIPRIV;

	if (priv == NULL || !priv->is_auth) return SMFIS_CONTINUE;

	buf_append(&priv->msg, (const char *)body, len);

	return SMFIS_CONTINUE;
}

/*
 * Pipe the reconstructed message into dovecot-lda for the given user.
 * Returns 0 on success, -1 on failure. Never affects the SMTP result.
 */
static int deliver_to_sent(SMFICTX *ctx, const char *user, const char *data, size_t len)
{
	int pipefd[2];
	pid_t pid;

	if (pipe(pipefd) == -1) {
		log_event(ctx, "miltersent: pipe() failed");
		return -1;
	}

	pid = fork();
	if (pid == -1) {
		log_event(ctx, "miltersent: fork() failed");
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}

	if (pid == 0) {
		/* Child: stdin = pipe read end, then exec dovecot-lda. */
		close(pipefd[1]);
		if (dup2(pipefd[0], STDIN_FILENO) == -1) _exit(EX_OSERR);
		close(pipefd[0]);

		/* dovecot-lda -d <user> -m <mailbox> */
		execl(lda_path, lda_path, "-d", user, "-m", sent_mailbox, (char *)NULL);
		/* If exec fails, there is nothing useful we can do in the child. */
		_exit(EX_UNAVAILABLE);
	}

	/* Parent: write the message to the child, ignoring SIGPIPE. */
	close(pipefd[0]);

	{
		size_t off = 0;
		int write_err = 0;
		while (off < len) {
			ssize_t w = write(pipefd[1], data + off, len - off);
			if (w == -1) {
				if (errno == EINTR) continue;
				write_err = 1;
				break;
			}
			off += (size_t)w;
		}
		close(pipefd[1]);
		if (write_err) log_event(ctx, "miltersent: write to dovecot-lda failed");
	}

	{
		int status = 0;
		while (waitpid(pid, &status, 0) == -1) {
			if (errno != EINTR) break;
		}
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
			log_event(ctx, "miltersent: delivered copy to Sent mailbox");
			return 0;
		}
		log_event(ctx, "miltersent: dovecot-lda reported failure");
		return -1;
	}
}

/*
 * End of message: for authenticated submissions, hand a copy to dovecot-lda.
 * Regardless of the delivery outcome we always ACCEPT so Postfix relays the
 * original message untouched.
 */
sfsistat mlfi_eom(SMFICTX *ctx)
{
	struct mlfiPriv *priv = MLFIPRIV;

	if (priv == NULL) return SMFIS_ACCEPT;

	if (priv->is_auth && priv->auth_user && !priv->msg.oom && priv->msg.len > 0) {
		deliver_to_sent(ctx, priv->auth_user, priv->msg.data, priv->msg.len);
	} else if (priv->is_auth && priv->auth_user == NULL) {
		log_event(ctx, "miltersent: authenticated but no {auth_authen}; skipping Sent copy");
	} else if (priv->msg.oom) {
		log_event(ctx, "miltersent: out of memory buffering message; skipping Sent copy");
	}

	mlfi_cleanup(ctx);
	return SMFIS_ACCEPT;
}

sfsistat mlfi_abort(SMFICTX *ctx)
{
	mlfi_cleanup(ctx);
	return SMFIS_CONTINUE;
}

sfsistat mlfi_negotiate(SMFICTX *ctx, unsigned long f0, unsigned long f1, unsigned long f2, unsigned long f3, unsigned long *pf0, unsigned long *pf1, unsigned long *pf2, unsigned long *pf3)
{
	*pf0 = 0;
	/* We need headers and body; skip connect, HELO and RCPT callbacks. */
	*pf1 = SMFIP_NOCONNECT | SMFIP_NOHELO | SMFIP_NORCPT;
	mta_caps = f1;
	if ((mta_caps & SMFIP_NR_HDR) != 0) *pf1 |= SMFIP_NR_HDR;
	*pf2 = 0;
	*pf3 = 0;
	return SMFIS_CONTINUE;
}

struct smfiDesc smfilter =
{
	"Sent copy",         /* filter name */
	SMFI_VERSION,        /* version code -- do not change */
	0,                   /* flags: we do not modify the message */
	NULL,                /* connection info filter */
	NULL,                /* SMTP HELO command filter */
	mlfi_envfrom,        /* envelope sender filter */
	NULL,                /* envelope recipient filter */
	mlfi_header,         /* header filter */
	mlfi_eoh,            /* end of header */
	mlfi_body,           /* body block filter */
	mlfi_eom,            /* end of message */
	mlfi_abort,          /* message aborted */
	NULL,                /* connection cleanup */
	NULL,                /* unknown/unimplemented SMTP commands */
	NULL,                /* DATA command filter */
	mlfi_negotiate       /* option negotiation at connection startup */
};

uid_t get_uid(const char *name)
{
	struct passwd *pwd = getpwnam(name);
	return pwd == NULL ? (uid_t)-1 : pwd->pw_uid;
}
gid_t get_gid(const char *name)
{
	struct group *grp = getgrnam(name);
	return grp == NULL ? (gid_t)-1 : grp->gr_gid;
}

static void usage(FILE *stream)
{
	fprintf(stream, "%s: A Milter program (version %s) that delivers a copy of every "
		"successfully submitted, authenticated outgoing message into the sender's "
		"Sent mailbox via dovecot-lda. It never modifies or rejects the message.\n",
		__progname, VERSION);
	fprintf(stream, "%s: usage: %s -s socketfile [options]\n"
		"\t-p pidfile  \twrite process ID to pidfile name\n"
		"\t-d          \tdaemonize to background and exit\n"
		"\t-m mask     \tuse specified umask for the socketfile\n"
		"\t-u userid   \tchange to specified userid\n"
		"\t-g groupid  \tchange to specified groupid\n"
		"\t-L path     \tpath to dovecot-lda (default: %s)\n"
		"\t-M mailbox  \ttarget mailbox name (default: %s)\n"
		"\t-v          \tprint version number and terminate\n",
		__progname, __progname, lda_path, sent_mailbox);
}

int main(int argc, char **argv)
{
	int c, daemonize = 0;
	uid_t uid = (uid_t)-1; gid_t gid = (gid_t)-1;
	mode_t um = (mode_t)-1;
	char *pidfilename = NULL, *sockname = NULL;
	FILE *pidfile = NULL;
	u_int mvmajor, mvminor, mvrelease;

	/* dovecot-lda dies with SIGPIPE if we stop writing; ignore it here. */
	signal(SIGPIPE, SIG_IGN);

	while ((c = getopt(argc, argv, "dhvs:p:u:g:m:L:M:")) != -1) {
		switch (c) {
		case 's':
			sockname = strdup(optarg);
			break;
		case 'p':
			pidfilename = strdup(optarg);
			break;
		case 'd':
			daemonize = 1;
			break;
		case 'u':
			uid = get_uid(optarg);
			break;
		case 'g':
			gid = get_gid(optarg);
			break;
		case 'm':
			um = strtol(optarg, 0, 8);
			break;
		case 'L':
			lda_path = strdup(optarg);
			break;
		case 'M':
			sent_mailbox = strdup(optarg);
			break;
		case 'h':
			usage(stdout);
			return EXIT_SUCCESS;
		case 'v':
			printf("%s: v%s\n", __progname, VERSION);
			printf("\tSMFI_VERSION 0x%x\n", SMFI_VERSION);
			(void)smfi_version(&mvmajor, &mvminor, &mvrelease);
			printf("\tlibmilter version %d.%d.%d\n", mvmajor, mvminor, mvrelease);
			return EXIT_SUCCESS;
		default:
			usage(stderr);
			return EX_USAGE;
		}
	}

	if (!sockname) {
		fprintf(stderr, "%s: Missing required -s argument\n", argv[0]);
		usage(stderr);
		return EX_USAGE;
	}

	if (pidfilename) {
		unlink(pidfilename);
		pidfile = fopen(pidfilename, "w");
		if (!pidfile) {
			fprintf(stderr, "Could not open pidfile: %s\n", strerror(errno));
			exit(1);
		}
		free(pidfilename);
	}

	if (um != (mode_t)-1) umask(um);
	if (gid != (gid_t)-1) setgid(gid);
	if (uid != (uid_t)-1) setuid(uid);

	if (daemonize) {
		if (daemon(0, 0) == -1) {
			fprintf(stderr, "daemon() failed: %s\n", strerror(errno));
			exit(EXIT_FAILURE);
		}
	}
	if (pidfile) {
		fprintf(pidfile, "%ld\n", (long)getpid());
		fclose(pidfile);
	}

	struct stat junk;
	if (stat(sockname, &junk) == 0) unlink(sockname);
	smfi_setconn(sockname);
	free(sockname);

	if (smfi_register(smfilter) == MI_FAILURE) {
		fprintf(stderr, "smfi_register failed\n");
		exit(EX_UNAVAILABLE);
	}
	openlog("miltersent", LOG_CONS | LOG_PID | LOG_NDELAY, LOG_MAIL);
	return smfi_main();
}
