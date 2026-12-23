/*
 * monitor.c - watch and control a running scraper from another terminal.
 *
 * Status comes from shared memory. Commands go through a message queue.
 *
 *   monitor                  live view until the scraper finishes
 *   monitor status           show the table once
 *   monitor pause  <no|all>  SIGSTOP a download
 *   monitor resume <no|all>  SIGCONT it again
 *   monitor cancel <no|all>  SIGTERM it
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/shm.h>
#include <unistd.h>

#include "common.h"

static struct shared *attach(void)
{
    int id = shmget(ftok(".", SHM_KEY_ID), 0, 0);
    struct shared *s = id == -1 ? (void *)-1 : shmat(id, NULL, 0);

    if (s == (void *)-1 || s->magic != READY_MAGIC ||
        kill(s->master, 0) == -1) {
        fprintf(stderr, "Scraper is not running. Start it first, and run "
                        "the monitor from the same folder.\n");
        exit(1);
    }
    return s;
}

static void show(struct shared *s)
{
    char line[URL_LEN + 128];

    lock_table(s);
    printf("Master PID %d | %d URLs | %d at a time | %.1fs\n\n",
           (int)s->master, s->total, s->max_parallel, now() - s->start);
    for (int i = 0; i < s->total; i++) {
        format_progress(i + 1, &s->jobs[i], line, sizeof line);
        printf("%.110s\n", line);
    }
    unlock_table(s);
    fflush(stdout);
}

static void watch(struct shared *s)
{
    while (!s->finished && kill(s->master, 0) == 0) {
        printf("\033[H\033[J");           /* clear the screen */
        show(s);
        printf("\nCtrl+C closes the monitor, the downloads continue.\n");
        fflush(stdout);
        usleep(500 * 1000);
    }
    printf("\nThe scraper has finished.\n");
}

static void send_command(struct shared *s, const char *word, const char *target)
{
    struct command c = { .mtype = 1 };

    if (strcmp(word, "pause") == 0)
        c.action = ACT_PAUSE;
    else if (strcmp(word, "resume") == 0)
        c.action = ACT_RESUME;
    else if (strcmp(word, "cancel") == 0)
        c.action = ACT_CANCEL;
    else {
        fprintf(stderr, "Unknown command: %s\n", word);
        exit(2);
    }
    if (strcmp(target, "all") != 0) {
        c.job = atoi(target);
        if (c.job < 1 || c.job > s->total) {
            fprintf(stderr, "Job number must be 1-%d or all\n", s->total);
            exit(2);
        }
    }
    int id = msgget(ftok(".", MSG_KEY_ID), 0);
    if (id == -1 || msgsnd(id, &c, COMMAND_SIZE, 0) == -1) {
        perror("message queue");
        exit(1);
    }
    printf("Sent: %s %s\n", word, target);
}

int main(int argc, char **argv)
{
    if (argc > 3 || (argc == 2 && strcmp(argv[1], "status") != 0)) {
        fprintf(stderr,
                "Usage: monitor [status | pause N | resume N | cancel N]\n"
                "       N is a job number, or all\n");
        return 2;
    }
    struct shared *s = attach();
    if (argc == 1)
        watch(s);
    else if (argc == 2)
        show(s);
    else
        send_command(s, argv[1], argv[2]);
    shmdt(s);
    return 0;
}
