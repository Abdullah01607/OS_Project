/*
 * common.h - definitions shared by the scraper (master) and the monitor.
 * Both programs must agree on the shared memory layout and message format.
 */
#ifndef COMMON_H
#define COMMON_H

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#define MAX_JOBS     100          /* most URLs in one run            */
#define MAX_PARALLEL 16           /* most downloads at the same time */
#define URL_LEN      512
#define PATH_LEN     200
#define READY_MAGIC  0x05C4A9E4   /* written last, when the table is ready */

/* ftok(".", id) keys: run both programs from the project folder. */
#define SHM_KEY_ID 'S'
#define MSG_KEY_ID 'Q'

enum job_state { WAITING, RUNNING, PAUSED, DONE, FAILED, CANCELLED };

static const char *const STATE_NAME[] = {
    "WAITING", "RUNNING", "PAUSED", "OK", "FAILED", "CANCELLED"
};

/* One row of the status table. */
struct job {
    char           url[URL_LEN];
    char           file[PATH_LEN];     /* downloaded page          */
    char           header[PATH_LEN];   /* HTTP headers from curl   */
    char           log[PATH_LEN];      /* curl's own output        */
    enum job_state state;
    pid_t          pid;
    long long      size;               /* bytes downloaded so far  */
    long long      total;              /* expected bytes, -1 = unknown */
    int            http;               /* HTTP status, 0 = none    */
    int            exit_code;          /* curl exit code, -1 = none */
    int            term_signal;        /* signal that ended it     */
    double         start, end;
};

/* The whole shared memory segment. */
struct shared {
    int             magic;
    pthread_mutex_t lock;              /* protects everything below */
    pid_t           master;
    int             finished;          /* 1 when the run is over    */
    int             total;
    int             max_parallel;
    double          start;
    struct job      jobs[MAX_JOBS];
};

/* Message queue command: monitor -> scraper. */
enum action { ACT_PAUSE = 1, ACT_RESUME, ACT_CANCEL };

struct command {
    long mtype;                        /* must be > 0               */
    int  action;
    int  job;                          /* 1..total, or 0 for all    */
};
#define COMMAND_SIZE (sizeof(struct command) - sizeof(long))

/*
 * The mutex is "robust": if a process dies while holding it, the next
 * one to lock gets EOWNERDEAD and repairs it instead of hanging forever.
 */
static inline void lock_table(struct shared *s)
{
    if (pthread_mutex_lock(&s->lock) == EOWNERDEAD)
        pthread_mutex_consistent(&s->lock);
}

static inline void unlock_table(struct shared *s)
{
    pthread_mutex_unlock(&s->lock);
}

static inline double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static inline double job_time(const struct job *j)
{
    if (j->start == 0)
        return 0;
    return (j->end > 0 ? j->end : now()) - j->start;
}

static inline void format_size(long long bytes, char *out, size_t len)
{
    if (bytes >= 1024 * 1024)
        snprintf(out, len, "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024)
        snprintf(out, len, "%.1f KB", bytes / 1024.0);
    else
        snprintf(out, len, "%lld B", bytes);
}

/* One progress line, e.g. " 3 [#####.....]  50%  1.2 MB  2.1s RUNNING url" */
static inline void format_progress(int number, const struct job *j,
                                   char *out, size_t len)
{
    char bar[21], size[32], percent[8] = "  --";
    int  filled = 0;

    if (j->state == DONE) {
        filled = 20;
        snprintf(percent, sizeof percent, "100%%");
    } else if (j->total > 0) {
        long long p = j->size * 100 / j->total;
        if (p > 100)
            p = 100;
        filled = (int)p / 5;
        snprintf(percent, sizeof percent, "%3d%%", (int)p);
    }
    for (int i = 0; i < 20; i++)
        bar[i] = i < filled ? '#' : '.';
    bar[20] = '\0';

    format_size(j->size, size, sizeof size);
    snprintf(out, len, "%3d [%s] %s %9s %5.1fs %-9s %s", number, bar,
             percent, size, job_time(j), STATE_NAME[j->state], j->url);
}

#endif
