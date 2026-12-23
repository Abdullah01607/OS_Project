/*
 * scraper.c - Parallel Web Scraper using fork() and exec()
 *
 * The master forks one child per URL. Each child replaces itself with
 * curl through exec(). The master collects exit codes with waitpid(),
 * shows live progress and prints a summary table at the end.
 *
 * Threads inside the master:
 *   main      launches children (fork + exec), limited by a semaphore
 *   reaper    waitpid(): collects exit codes, frees a slot
 *   progress  reads file sizes with stat() and draws the screen
 *   command   receives pause/resume/cancel from the monitor (message queue)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"

/* ---------- settings and global state ---------- */

static const char *opt_file     = "urls.txt";
static int         opt_parallel = 4;
static int         opt_nice     = 0;
static const char *opt_timeout  = "300";
static const char *opt_rate     = NULL;   /* e.g. "200K" */

static struct shared *table;
static int shm_id = -1, msg_id = -1, log_fd = -1;

static sem_t slots;                 /* free download slots                 */
static sem_t children;              /* children launched, not yet reaped   */
static atomic_int launched;         /* how many forks succeeded            */
static atomic_int run_over;         /* tells the progress thread to finish */

static volatile sig_atomic_t stop_requested;

/* ---------- small helpers ---------- */

static void die(const char *what)
{
    perror(what);
    exit(1);
}

/* Append one line to logs/events.log. */
static void log_event(const char *fmt, ...)
{
    char      line[URL_LEN + 128];
    time_t    t = time(NULL);
    struct tm tm;
    va_list   ap;

    localtime_r(&t, &tm);
    size_t n = strftime(line, sizeof line, "%F %T  ", &tm);
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    if (write(log_fd, line, strlen(line)) < 0)
        perror("events.log");
}

static void sem_wait_retry(sem_t *s)
{
    while (sem_wait(s) == -1 && errno == EINTR)
        ;
}

/* What the common curl exit codes mean. */
static const char *curl_reason(int code)
{
    switch (code) {
    case -1:  return "fork failed";
    case 0:   return "";
    case 1:   return "unsupported protocol";
    case 3:   return "malformed URL";
    case 6:   return "host not found";
    case 7:   return "connection refused";
    case 22:  return "HTTP error";
    case 23:  return "cannot write file";
    case 28:  return "timed out";
    case 35:
    case 60:  return "SSL error";
    case 126:
    case 127: return "cannot run curl";
    default:  return "curl error";
    }
}

/* ---------- signal handling ---------- */

/* Only sets a flag: very few functions are safe inside a handler. */
static void on_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void install_signal_handlers(void)
{
    struct sigaction sa = { .sa_handler = on_stop_signal };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);    /* Ctrl+C          */
    sigaction(SIGTERM, &sa, NULL);   /* kill <pid>      */
    sigaction(SIGHUP, &sa, NULL);    /* terminal closed */
}

/* ---------- reading the URL list ---------- */

/*
 * Turn a URL into a safe file name:
 * https://a.com/docs/x.pdf -> 03_a.com_docs_x.pdf
 */
static void make_paths(int number, struct job *j)
{
    char        name[100];
    size_t      n = 0;
    const char *p = strstr(j->url, "://");
    p = p ? p + 3 : j->url;

    const char *slash = strchr(p, '/');
    const char *last  = slash ? strrchr(slash, '/') : NULL;
    size_t      plain = strcspn(p, "?#");
    int has_ext = last && last < p + plain &&
                  memchr(last, '.', p + plain - last) != NULL;

    while (plain > 0 && p[plain - 1] == '/')
        plain--;
    /* Too long: keep the end, which holds the extension. */
    if (plain > sizeof name - 1) {
        p += plain - (sizeof name - 1);
        plain = sizeof name - 1;
    }
    for (; n < plain; n++)
        name[n] = isalnum((unsigned char)p[n]) || strchr(".-_", p[n])
                      ? p[n] : '_';
    name[n] = '\0';

    snprintf(j->file, PATH_LEN, "downloads/%02d_%s%s", number, name,
             has_ext ? "" : ".html");
    snprintf(j->header, PATH_LEN, "logs/%02d.headers", number);
    snprintf(j->log, PATH_LEN, "logs/%02d.log", number);
}

static void add_url(char *line)
{
    while (isspace((unsigned char)*line))
        line++;
    size_t n = strlen(line);
    while (n > 0 && isspace((unsigned char)line[n - 1]))
        line[--n] = '\0';
    if (n == 0 || line[0] == '#')          /* blank line or comment */
        return;
    if (n >= URL_LEN) {
        fprintf(stderr, "Skipping a URL that is too long\n");
        return;
    }
    if (table->total == MAX_JOBS) {
        fprintf(stderr, "Only %d URLs allowed, skipping %s\n", MAX_JOBS, line);
        return;
    }
    struct job *j = &table->jobs[table->total++];
    strcpy(j->url, line);
    j->state     = WAITING;
    j->total     = -1;
    j->exit_code = -1;
    make_paths(table->total, j);
}

/* Read the list with the open/read/close system calls. */
static void read_urls(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1)
        die(path);

    struct stat st;
    if (fstat(fd, &st) == -1)
        die(path);
    if (!S_ISREG(st.st_mode) || st.st_size > 1024 * 1024) {
        fprintf(stderr, "%s: not a normal text file under 1 MB\n", path);
        exit(1);
    }
    char *text = malloc(st.st_size + 1);
    if (!text)
        die("malloc");

    ssize_t used = 0, n;
    while (used < st.st_size &&
           (n = read(fd, text + used, st.st_size - used)) > 0)
        used += n;
    text[used] = '\0';
    close(fd);

    char *save, *line = strtok_r(text, "\n", &save);
    for (; line; line = strtok_r(NULL, "\n", &save))
        add_url(line);
    free(text);
}

/* ---------- shared memory and message queue ---------- */

static void cleanup_ipc(void)
{
    if (msg_id != -1)
        msgctl(msg_id, IPC_RMID, NULL);
    if (shm_id != -1)
        shmctl(shm_id, IPC_RMID, NULL);
    msg_id = shm_id = -1;
}

/* A run that was killed with SIGKILL leaves its IPC objects behind. */
static void remove_stale_ipc(key_t shm_key, key_t msg_key)
{
    int id = shmget(shm_key, 0, 0);
    if (id != -1) {
        struct shared *old = shmat(id, NULL, SHM_RDONLY);
        if (old != (void *)-1) {
            pid_t master = old->master;
            shmdt(old);
            if (master > 0 && kill(master, 0) == 0) {
                fprintf(stderr, "Scraper is already running (PID %d)\n",
                        (int)master);
                exit(1);
            }
        }
        shmctl(id, IPC_RMID, NULL);
    }
    id = msgget(msg_key, 0);
    if (id != -1)
        msgctl(id, IPC_RMID, NULL);
}

static void create_ipc(void)
{
    key_t shm_key = ftok(".", SHM_KEY_ID);
    key_t msg_key = ftok(".", MSG_KEY_ID);
    if (shm_key == -1 || msg_key == -1)
        die("ftok");
    remove_stale_ipc(shm_key, msg_key);

    shm_id = shmget(shm_key, sizeof(struct shared),
                    IPC_CREAT | IPC_EXCL | 0600);
    if (shm_id == -1)
        die("shmget");
    atexit(cleanup_ipc);
    table = shmat(shm_id, NULL, 0);
    if (table == (void *)-1)
        die("shmat");
    table->master = getpid();       /* new segments start zero-filled */

    msg_id = msgget(msg_key, IPC_CREAT | IPC_EXCL | 0600);
    if (msg_id == -1)
        die("msgget");

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&table->lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

/* ---------- fork + exec ---------- */

/* Runs in the child. Never returns. */
static void run_curl(const struct job *j)
{
    /* If the master dies, the kernel stops this child: no orphans. */
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    /* Redirect stdout and stderr to this job's log file. */
    int fd = open(j->log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd != -1) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
    }
    if (opt_nice > 0 && nice(opt_nice) == -1)
        perror("nice");

    const char *argv[32];
    int n = 0;
    argv[n++] = "curl";
    argv[n++] = "-fsSLg";                 /* fail on 404, quiet, redirects */
    argv[n++] = "-A";
    argv[n++] = "ParallelScraper/1.0";
    argv[n++] = "--proto";
    argv[n++] = "=http,https";
    argv[n++] = "--connect-timeout";
    argv[n++] = "60";
    argv[n++] = "--max-time";
    argv[n++] = opt_timeout;
    if (opt_rate) {
        argv[n++] = "--limit-rate";
        argv[n++] = opt_rate;
    }
    argv[n++] = "-D";
    argv[n++] = j->header;
    argv[n++] = "-o";
    argv[n++] = j->file;
    argv[n++] = "--url";
    argv[n++] = j->url;
    argv[n]   = NULL;

    execvp("curl", (char *const *)argv);
    perror("exec curl");                  /* only reached if exec failed */
    _exit(127);
}

/*
 * Start one job. The table stays locked during fork() so the reaper
 * cannot see this child exit before its PID is stored.
 */
static void launch(int i)
{
    struct job *j = &table->jobs[i];

    sem_wait_retry(&slots);               /* wait for a free slot */
    lock_table(table);

    if (stop_requested || j->state != WAITING) {
        if (j->state == WAITING)
            j->state = CANCELLED;
        unlock_table(table);
        sem_post(&slots);
        return;
    }
    unlink(j->file);                      /* results of an earlier run */
    unlink(j->header);

    j->start = now();
    pid_t pid = fork();
    if (pid == 0)
        run_curl(j);

    if (pid == -1) {
        j->state = FAILED;
        j->end   = now();
        log_event("job %d: fork failed: %s", i + 1, strerror(errno));
        unlock_table(table);
        sem_post(&slots);
        return;
    }
    j->pid   = pid;
    j->state = RUNNING;
    launched++;
    log_event("job %d: started PID %d  %s", i + 1, (int)pid, j->url);
    unlock_table(table);
    sem_post(&children);                  /* tell the reaper */
}

/* ---------- progress information ---------- */

/* Size on disk so far, plus status and Content-Length from the headers. */
static void update_job(struct job *j)
{
    struct stat st;
    if (stat(j->file, &st) == 0)
        j->size = st.st_size;

    FILE *f = fopen(j->header, "r");
    if (!f)
        return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "HTTP/", 5) == 0) {
            /* A redirect gives several header blocks: the last one counts. */
            j->total = -1;
            sscanf(line, "%*s %d", &j->http);
        } else if (strncasecmp(line, "content-length:", 15) == 0) {
            j->total = atoll(line + 15);
        }
    }
    fclose(f);
}

/* ---------- reaper thread: wait() ---------- */

static void *reaper_thread(void *arg)
{
    (void)arg;
    int reaped = 0;

    for (;;) {
        /* One post per child, plus a last one from main at the end. */
        sem_wait_retry(&children);
        if (reaped == launched)
            return NULL;

        int   status;
        pid_t pid;
        while ((pid = waitpid(-1, &status, 0)) == -1 && errno == EINTR)
            ;
        if (pid == -1) {
            perror("waitpid");
            return NULL;
        }
        reaped++;

        lock_table(table);
        for (int i = 0; i < table->total; i++) {
            struct job *j = &table->jobs[i];
            if (j->pid != pid || j->end > 0)
                continue;
            update_job(j);
            j->end = now();
            if (WIFEXITED(status)) {
                j->exit_code = WEXITSTATUS(status);
                j->state     = j->exit_code == 0 ? DONE : FAILED;
            } else {
                j->term_signal = WTERMSIG(status);
                j->state       = CANCELLED;
            }
            if (j->state != DONE)
                unlink(j->file);          /* no half-finished files */
            log_event("job %d: PID %d ended, %s, exit code %d, signal %d",
                      i + 1, (int)pid, STATE_NAME[j->state], j->exit_code,
                      j->term_signal);
            break;
        }
        unlock_table(table);
        sem_post(&slots);                 /* the slot is free again */
    }
}

/* ---------- pause / resume / cancel ---------- */

/* Caller holds the lock. */
static void apply_action(int action, struct job *j)
{
    if (action == ACT_PAUSE && j->state == RUNNING) {
        kill(j->pid, SIGSTOP);
        j->state = PAUSED;
    } else if (action == ACT_RESUME && j->state == PAUSED) {
        kill(j->pid, SIGCONT);
        j->state = RUNNING;
    } else if (action == ACT_CANCEL && j->state == WAITING) {
        j->state = CANCELLED;
    } else if (action == ACT_CANCEL &&
               (j->state == RUNNING || j->state == PAUSED)) {
        kill(j->pid, SIGTERM);
        kill(j->pid, SIGCONT);  /* a stopped process must wake up to die */
    }
}

static void *command_thread(void *arg)
{
    (void)arg;
    struct command c;
    int id = msg_id;

    for (;;) {
        if (msgrcv(id, &c, COMMAND_SIZE, 0, 0) == -1) {
            if (errno == EINTR)
                continue;
            return NULL;                  /* queue removed: run is over */
        }
        lock_table(table);
        log_event("command: action %d on job %d", c.action, c.job);
        for (int i = 0; i < table->total; i++)
            if (c.job == 0 || c.job == i + 1)
                apply_action(c.action, &table->jobs[i]);
        unlock_table(table);
    }
}

/* ---------- progress thread: live screen ---------- */

static int screen_width(void)
{
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0)
        return w.ws_col;
    return 80;
}

/*
 * Finished jobs are printed once and scroll up. Below them a small live
 * area (running jobs + totals) is erased and redrawn on every call.
 */
static void draw(int tty)
{
    static int printed[MAX_JOBS];
    static int live_lines;
    int  count[6] = { 0 };
    int  width = tty ? screen_width() - 1 : 1000;
    char line[URL_LEN + 128];

    if (tty && live_lines > 0)
        printf("\033[%dA\033[J", live_lines);   /* up, clear to the end */
    live_lines = 0;

    for (int i = 0; i < table->total; i++) {
        struct job *j = &table->jobs[i];
        count[j->state]++;
        if (j->state >= DONE && !printed[i]) {
            printed[i] = 1;
            format_progress(i + 1, j, line, sizeof line);
            const char *color = j->state == DONE ? "\033[32m" : "\033[31m";
            printf("%s%.*s%s\n", tty ? color : "", width, line,
                   tty ? "\033[0m" : "");
        }
    }
    if (tty) {
        for (int i = 0; i < table->total; i++) {
            struct job *j = &table->jobs[i];
            if (j->state != RUNNING && j->state != PAUSED)
                continue;
            format_progress(i + 1, j, line, sizeof line);
            printf("%.*s\n", width, line);
            live_lines++;
        }
        snprintf(line, sizeof line,
                 "Running %d | Paused %d | Waiting %d | OK %d | Failed %d"
                 " | Cancelled %d | %.1fs",
                 count[RUNNING], count[PAUSED], count[WAITING], count[DONE],
                 count[FAILED], count[CANCELLED], now() - table->start);
        printf("%.*s\n", width, line);
        live_lines++;
    }
    fflush(stdout);
}

static void *progress_thread(void *arg)
{
    (void)arg;
    int tty = isatty(STDOUT_FILENO), cancelled = 0;

    for (;;) {
        int last = run_over;

        lock_table(table);
        if (stop_requested && !cancelled) {
            cancelled = 1;
            log_event("stop signal received, cancelling all jobs");
            for (int i = 0; i < table->total; i++)
                apply_action(ACT_CANCEL, &table->jobs[i]);
        }
        for (int i = 0; i < table->total; i++)
            if (table->jobs[i].state == RUNNING)
                update_job(&table->jobs[i]);
        draw(tty);
        unlock_table(table);

        if (last)
            return NULL;
        usleep(200 * 1000);
    }
}

/* ---------- final summary ---------- */

/* Written with dprintf() so it can go to the screen and to a file. */
static void print_summary(int fd)
{
    int       ok = 0;
    long long bytes = 0;
    double    work = 0, elapsed = now() - table->start;
    char      size[32];

    dprintf(fd, "\n%-3s %-7s %-36s %4s %9s %7s %4s  %s\n", "No", "PID",
            "URL", "HTTP", "Size", "Time", "Exit", "Status");
    for (int i = 0; i < 92; i++)
        dprintf(fd, "-");
    dprintf(fd, "\n");

    for (int i = 0; i < table->total; i++) {
        struct job *j = &table->jobs[i];
        char pid[16] = "-", code[16] = "-", http[16] = "-";

        if (j->pid > 0)
            snprintf(pid, sizeof pid, "%d", (int)j->pid);
        if (j->exit_code >= 0)
            snprintf(code, sizeof code, "%d", j->exit_code);
        if (j->http > 0)
            snprintf(http, sizeof http, "%d", j->http);
        format_size(j->state == DONE ? j->size : 0, size, sizeof size);

        dprintf(fd, "%-3d %-7s %-36.36s %4s %9s %6.1fs %4s  %s", i + 1, pid,
                j->url, http, size, job_time(j), code, STATE_NAME[j->state]);
        if (j->state == FAILED)
            dprintf(fd, " (%s)", curl_reason(j->exit_code));
        if (j->term_signal)
            dprintf(fd, " (%s)", strsignal(j->term_signal));
        dprintf(fd, "\n");

        if (j->state == DONE) {
            ok++;
            bytes += j->size;
        }
        work += job_time(j);
    }
    format_size(bytes, size, sizeof size);
    dprintf(fd, "\n%d of %d downloaded, %s in %.1fs.\n", ok, table->total,
            size, elapsed);
    dprintf(fd, "Sum of the individual times: %.1fs (up to %d in parallel)\n",
            work, table->max_parallel);
}

static void save_summary(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1) {
        perror(path);
        return;
    }
    print_summary(fd);
    close(fd);
    printf("Pages: downloads/   Logs: logs/   Summary: %s\n", path);
}

/* ---------- main ---------- */

static void usage(void)
{
    fprintf(stderr,
            "Usage: scraper [-f file] [-n parallel] [-t seconds] "
            "[-r rate] [-p nice]\n"
            "  -f  URL list, one per line       (default urls.txt)\n"
            "  -n  downloads at the same time   (1-%d, default 4)\n"
            "  -t  time limit per download      (default 300)\n"
            "  -r  speed limit, e.g. 200K or 1M (default none)\n"
            "  -p  nice value for the children  (0-19, default 0)\n",
            MAX_PARALLEL);
    exit(2);
}

static int number_arg(const char *s, int min, int max)
{
    char *end;
    long  v = strtol(s, &end, 10);
    if (end == s || *end || v < min || v > max)
        usage();
    return (int)v;
}

static void parse_options(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "f:n:t:r:p:h")) != -1) {
        switch (c) {
        case 'f': opt_file = optarg; break;
        case 'n': opt_parallel = number_arg(optarg, 1, MAX_PARALLEL); break;
        case 't': number_arg(optarg, 1, 86400); opt_timeout = optarg; break;
        case 'r': opt_rate = optarg; break;
        case 'p': opt_nice = number_arg(optarg, 0, 19); break;
        default:  usage();
        }
    }
    if (optind != argc)
        usage();
}

static void make_dir(const char *path)
{
    if (mkdir(path, 0755) == -1 && errno != EEXIST)
        die(path);
}

static void start_thread(pthread_t *t, void *(*fn)(void *))
{
    int err = pthread_create(t, NULL, fn, NULL);
    if (err) {
        fprintf(stderr, "pthread_create: %s\n", strerror(err));
        exit(1);
    }
}

int main(int argc, char **argv)
{
    pthread_t reaper, progress, command;

    parse_options(argc, argv);
    umask(022);
    make_dir("downloads");
    make_dir("logs");
    log_fd = open("logs/events.log",
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log_fd == -1)
        die("logs/events.log");

    create_ipc();
    read_urls(opt_file);
    if (table->total == 0) {
        fprintf(stderr, "%s has no URLs\n", opt_file);
        return 1;
    }
    install_signal_handlers();
    sem_init(&slots, 0, opt_parallel);
    sem_init(&children, 0, 0);
    table->max_parallel = opt_parallel;
    table->start        = now();
    table->magic        = READY_MAGIC;    /* the monitor may read it now */

    printf("Master PID %d: %d URLs, %d at a time. Ctrl+C stops everything.\n",
           (int)getpid(), table->total, opt_parallel);
    fflush(stdout);                       /* before the first fork */

    start_thread(&reaper, reaper_thread);
    start_thread(&progress, progress_thread);
    start_thread(&command, command_thread);

    for (int i = 0; i < table->total; i++)
        launch(i);
    sem_post(&children);                  /* no more children are coming */

    pthread_join(reaper, NULL);
    run_over = 1;
    pthread_join(progress, NULL);

    lock_table(table);
    table->finished = 1;
    unlock_table(table);
    cleanup_ipc();                        /* wakes the command thread */
    pthread_join(command, NULL);

    print_summary(STDOUT_FILENO);
    save_summary("logs/summary.txt");

    int all_ok = 1;
    for (int i = 0; i < table->total; i++)
        if (table->jobs[i].state != DONE)
            all_ok = 0;
    sem_destroy(&slots);
    sem_destroy(&children);
    close(log_fd);
    shmdt(table);
    return all_ok ? 0 : 1;
}
