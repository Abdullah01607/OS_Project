# Parallel Web Scraper using Fork and Exec

CSC322 Operating Systems, lab final project. Written in C, for Linux.

The master process forks one child per URL. Each child runs `curl` through
`exec()`. The parent collects the exit codes with `waitpid()`, shows live
progress and prints a summary table.

## Run it

```bash
git clone https://github.com/Abdullah01607/OS_Project
cd OS_Project
chmod +x run.sh
./run.sh setup      # once: installs gcc, make and curl
./run.sh            # menu
```

| Command | What it does |
|---|---|
| `./run.sh start` | Download every URL in `urls.txt` |
| `./run.sh start -n 6 -r 50K` | 6 at a time, 50 KB/s each |
| `./run.sh demo` | Offline demonstration with a local web server |
| `./run.sh analyze` | Titles and links of the downloaded pages |
| `./run.sh summary` | Summary of the last run |
| `./run.sh clean` | Delete everything that was generated |

While a download is running, use a second terminal in the same folder:

| Command | What it does |
|---|---|
| `./run.sh monitor` | Live status table |
| `./run.sh pause 3` | Pause download 3 (`resume 3`, `cancel 3`, or `all`) |
| `./run.sh ps` | The master and its child processes |

Ctrl+C in the first terminal stops all downloads and still prints the summary.

Two URLs in `urls.txt` and two in the demo fail on purpose, to show error
handling.

## Files

| File | Content |
|---|---|
| `src/scraper.c` | Master: fork, exec, wait, signals, threads |
| `src/monitor.c` | Second program: shared memory and message queue |
| `src/common.h` | Structures used by both |
| `run.sh` | Menu and helper functions |
| `urls.txt` | URLs to download |
| `downloads/`, `logs/`, `reports/` | Created when you run it |

## How it works

```
urls.txt -> master --fork--> child 1 --exec--> curl --> downloads/01_...
              |  \---fork--> child 2 --exec--> curl --> downloads/02_...
              |
              +-- main thread      forks children, semaphore limits how many
              +-- reaper thread    waitpid(), stores exit codes
              +-- progress thread  stat() on the files, draws the screen
              +-- command thread   msgrcv(), pause / resume / cancel
              |
        shared memory (status table) <--- monitor (second terminal)
```

## Lab coverage

| Lab | Topic | Where |
|---|---|---|
| 1 | Linux in VirtualBox | The project runs there |
| 2 | Files, redirection, pipes | `run.sh`; `dup2()` in `run_curl()` |
| 3 | Permissions, packages | `umask()`, file modes, `setup()` in `run.sh` |
| 4 | Text processing, ping | `analyze()` and `check_network()` in `run.sh` |
| 5 | Processes, priority, signals | `nice()`, SIGSTOP/SIGCONT, `./run.sh ps` |
| 6 | fork, exec, wait | `launch()`, `run_curl()`, `reaper_thread()` |
| 7 | Shared memory, message queue | `create_ipc()`, `command_thread()`, `monitor.c` |
| 8 | Threads | `main()` and the three thread functions |
| 9 | Mutex, semaphores | `lock_table()`, `slots`, `children` |
| 10 | File system calls | `read_urls()`, `update_job()`, `save_summary()` |
| 11-14 | Shell scripts, conditions, functions, arrays | `run.sh` |

Not used: printer commands (Lab 4) and Peterson's solution (Lab 8), because a
mutex does that job.

## Viva questions

**What happens at `fork()` and `exec()`?**
`fork()` makes a copy of the master. It returns 0 in the child and the child's
PID in the parent. `exec()` then replaces the child's program with `curl`; the
PID stays the same.

**Why `_exit(127)` after `execvp()`?**
`execvp()` returns only if it failed. The child must end there, otherwise a
second copy of the master would keep running. 127 is the usual code for
"command not found".

**How are zombies avoided?**
Every finished child is collected by `waitpid()` in the reaper thread.

**How are orphans avoided?**
On Ctrl+C the master sends SIGTERM to every child and waits for them. If the
master itself is killed, `prctl(PR_SET_PDEATHSIG)` makes the kernel send
SIGTERM to the children.

**Why does the signal handler only set a flag?**
Functions like `printf()` are not safe inside a handler. The progress thread
sees the flag and does the real work.

**What is the difference between the mutex and the semaphore here?**
The mutex lets one thread or process at a time use the status table. The
semaphore `slots` is a counter: with `-n 4`, four downloads can hold a slot.

**Why is the mutex in shared memory?**
The monitor is a separate process and must take the same lock. That is why it
is created with `PTHREAD_PROCESS_SHARED`.

**Why shared memory and a message queue?**
Shared memory suits the status table, which is read often. The queue suits
commands, which must arrive one by one and in order.

**Why is the table locked during `fork()`?**
A child could finish before its PID is stored. The lock makes the reaper wait
until the row is complete.

**How is the percentage calculated?**
File size from `stat()` divided by `Content-Length` from the HTTP headers. If
the server does not send a length, only the size is shown.

## Troubleshooting

| Problem | Solution |
|---|---|
| `Permission denied` for `./run.sh` | `chmod +x run.sh`, or `bash run.sh` |
| `Missing: gcc make` | `./run.sh setup` |
| `no internet` | Check the VM's network, or use `./run.sh demo` |
| Downloads finish too fast to see | Add a limit: `./run.sh start -r 50K` |
| `Scraper is not running` from the monitor | Start the scraper first, same folder |
