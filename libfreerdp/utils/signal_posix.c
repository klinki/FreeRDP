#include <pthread.h>
#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#include <winpr/atexit.h>
#include <winpr/wlog.h>
#include <winpr/debug.h>

#include <freerdp/log.h>
#include <freerdp/utils/signal.h>

#include "platform_signal.h"

#define TAG FREERDP_TAG("utils.signal.posix")

static pthread_mutex_t signal_handler_lock = PTHREAD_MUTEX_INITIALIZER;

void fsig_lock(void)
{
	const int rc = pthread_mutex_lock(&signal_handler_lock);
	if (rc != 0)
	{
		char ebuffer[256] = WINPR_C_ARRAY_INIT;
		WLog_ERR(TAG, "[pthread_mutex_lock] failed with %s [%d]",
		         winpr_strerror(rc, ebuffer, sizeof(ebuffer)), rc);
	}
}

void fsig_unlock(void)
{
	const int rc = pthread_mutex_unlock(&signal_handler_lock);
	if (rc != 0)
	{
		char ebuffer[256] = WINPR_C_ARRAY_INIT;
		WLog_ERR(TAG, "[pthread_mutex_lock] failed with %s [%d]",
		         winpr_strerror(rc, ebuffer, sizeof(ebuffer)), rc);
	}
}

/* The handlers for termination take locks, log and allocate, which a signal handler must not do:
 * the thread it interrupts may be the one that holds the lock. So the signal handler only passes
 * the signal on, and a thread of its own runs them. */
static int term_pipe[2] = { -1, -1 };
static pid_t term_pid = -1;

static void* term_thread(void* arg)
{
	(void)arg;
	while (TRUE)
	{
		unsigned char signum = 0;
		const ssize_t rc = read(term_pipe[0], &signum, sizeof(signum));
		if (rc == sizeof(signum))
			fsig_term_handler(signum);
		else if ((rc == 0) || (errno != EINTR))
			return nullptr;
	}
}

static void term_handler(int signum)
{
	const int saved = errno;
	const unsigned char value = (unsigned char)signum;

	/* a process forked off has the handler, but not the thread */
	if (getpid() != term_pid)
		fsig_term_handler(signum);
	else
	{
		/* only fails if thousands of signals wait already */
		const ssize_t rc = write(term_pipe[1], &value, sizeof(value));
		(void)rc;
	}
	errno = saved;
}

/* Without the thread the signal handler does it all, see term_handler */
static void start_term_thread(void)
{
	if (term_pipe[0] >= 0)
		return;
	if (pipe(term_pipe) != 0)
		goto fail;
	for (size_t x = 0; x < ARRAYSIZE(term_pipe); x++)
	{
		if (fcntl(term_pipe[x], F_SETFD, FD_CLOEXEC) != 0)
			goto fail;
	}
	if (fcntl(term_pipe[1], F_SETFL, O_NONBLOCK) != 0)
		goto fail;

	{
		/* signals are for the other threads */
		sigset_t all;
		sigset_t before;
		sigfillset(&all);
		pthread_sigmask(SIG_SETMASK, &all, &before);
		pthread_t thread;
		const int rc = pthread_create(&thread, nullptr, term_thread, nullptr);
		pthread_sigmask(SIG_SETMASK, &before, nullptr);
		if (rc != 0)
			goto fail;
		(void)pthread_detach(thread);
	}
	term_pid = getpid();
	return;

fail:
	WLog_WARN(TAG, "no thread for signals, handling them where they arrive");
	for (size_t x = 0; x < ARRAYSIZE(term_pipe); x++)
	{
		if (term_pipe[x] >= 0)
			close(term_pipe[x]);
		term_pipe[x] = -1;
	}
}

/* Logging and the backtrace may wait for a lock that the crashed thread holds. They are worth a
 * try, but the process has to end: after some seconds the alarm does that. */
static void fatal_watchdog(void)
{
	struct sigaction action = WINPR_C_ARRAY_INIT;
	action.sa_handler = SIG_DFL;
	sigemptyset(&action.sa_mask);
	sigaction(SIGALRM, &action, nullptr);

	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGALRM);
	pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
	(void)alarm(10);
}

static void fatal_handler(int signum)
{
	struct sigaction default_sigaction;
	sigset_t this_mask;
	static BOOL recursive = FALSE;

	if (!recursive)
	{
		recursive = TRUE;
		fatal_watchdog();
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		WLog_ERR(TAG, "Caught signal '%s' [%d]", strsignal(signum), signum);

		winpr_log_backtrace(TAG, WLOG_ERROR, 20);
	}

	default_sigaction.sa_handler = SIG_DFL;
	sigfillset(&(default_sigaction.sa_mask));
	default_sigaction.sa_flags = 0;
	sigaction(signum, &default_sigaction, nullptr);
	sigemptyset(&this_mask);
	sigaddset(&this_mask, signum);
	pthread_sigmask(SIG_UNBLOCK, &this_mask, nullptr);
	(void)raise(signum);
}

static const int term_signals[] = { SIGINT, SIGKILL, SIGQUIT, SIGSTOP, SIGTERM };

static const int fatal_signals[] = { SIGABRT,   SIGALRM, SIGBUS,  SIGFPE,  SIGHUP,
	                                 SIGILL,    SIGSEGV, SIGTTIN, SIGTTOU,
#ifdef SIGPOLL
	                                 SIGPOLL,
#endif
#ifdef SIGPROF
	                                 SIGPROF,
#endif
#ifdef SIGSYS
	                                 SIGSYS,
#endif
	                                 SIGTRAP,
#ifdef SIGVTALRM
	                                 SIGVTALRM,
#endif
	                                 SIGXCPU,   SIGXFSZ };

static BOOL register_handlers(const int* signals, size_t count, void (*handler)(int))
{
	WINPR_ASSERT(signals || (count == 0));
	WINPR_ASSERT(handler);

	sigset_t orig_set = WINPR_C_ARRAY_INIT;
	struct sigaction saction = WINPR_C_ARRAY_INIT;

	pthread_sigmask(SIG_BLOCK, &(saction.sa_mask), &orig_set);

	sigfillset(&(saction.sa_mask));
	sigdelset(&(saction.sa_mask), SIGCONT);

	saction.sa_handler = handler;
	saction.sa_flags = 0;

	for (size_t x = 0; x < count; x++)
	{
		struct sigaction orig_sigaction = WINPR_C_ARRAY_INIT;
		if (sigaction(signals[x], nullptr, &orig_sigaction) == 0)
		{
			if (orig_sigaction.sa_handler != SIG_IGN)
			{
				sigaction(signals[x], &saction, nullptr);
			}
		}
	}

	pthread_sigmask(SIG_SETMASK, &orig_set, nullptr);

	return TRUE;
}

static void unregister_handlers(const int* signals, size_t count)
{
	WINPR_ASSERT(signals || (count == 0));

	sigset_t orig_set = WINPR_C_ARRAY_INIT;
	struct sigaction saction = WINPR_C_ARRAY_INIT;

	pthread_sigmask(SIG_BLOCK, &(saction.sa_mask), &orig_set);

	sigfillset(&(saction.sa_mask));
	sigdelset(&(saction.sa_mask), SIGCONT);

	saction.sa_handler = SIG_IGN;
	saction.sa_flags = 0;

	for (size_t x = 0; x < count; x++)
	{
		sigaction(signals[x], &saction, nullptr);
	}

	pthread_sigmask(SIG_SETMASK, &orig_set, nullptr);
}

static void unregister_all_handlers(void)
{
	unregister_handlers(fatal_signals, ARRAYSIZE(fatal_signals));
	unregister_handlers(term_signals, ARRAYSIZE(term_signals));
}

int freerdp_handle_signals(void)
{
	int rc = -1;

	fsig_lock();

	WLog_DBG(TAG, "Registering signal hook...");

	(void)winpr_atexit(unregister_all_handlers);
	if (!register_handlers(fatal_signals, ARRAYSIZE(fatal_signals), fatal_handler))
		goto fail;
	start_term_thread();
	if (!register_handlers(term_signals, ARRAYSIZE(term_signals), term_handler))
		goto fail;

	/* Ignore SIGPIPE signal. */
	(void)signal(SIGPIPE, SIG_IGN);
	fsig_handlers_registered = TRUE;
	rc = 0;
fail:
	fsig_unlock();
	return rc;
}
