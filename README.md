# Parallel Web Scraper using Fork and Exec

A Linux program, written in C, that downloads many web pages at the same time.
It creates one child process per URL with `fork()`, turns each child into `curl`
with `exec()`, and collects every result with `wait()`.

Lab final project for **CSC322 Operating Systems**, COMSATS University Islamabad.

## Contents

- [What it does](#what-it-does)
- [Quick start](#quick-start)
- [Example output](#example-output)
- [Commands](#commands)
- [How it works](#how-it-works)
- [Signals](#signals)
- [Exit codes](#exit-codes)
- [Project files](#project-files)
- [Lab topics covered](#lab-topics-covered)
- [Questions and answers](#questions-and-answers)
- [Limits](#limits)
- [Troubleshooting](#troubleshooting)

## What it does

Downloading pages one by one is slow, because most of the time is spent waiting
for the network. This program runs several downloads together, so the total time
is much shorter.

- Downloads every URL listed in `urls.txt`, 4 at a time by default
- Shows live progress for each download
- Prints a summary table with the size, time, exit code and status of each URL
- Pauses, resumes or cancels a download from a second terminal
- Stops safely on Ctrl+C, without leaving any process behind
- Extracts the title and links from the downloaded pages
- Includes a demo that works without internet

## Quick start

You need Linux, for example Ubuntu or Kali, also inside VirtualBox.

```bash
git clone https://github.com/Abdullah01607/OS_Project
cd OS_Project
./run.sh setup      # only once: installs gcc, make and curl
./run.sh demo       # try it without internet
./run.sh start      # download the URLs in urls.txt
```

The code is compiled automatically. To choose from a menu instead, run
`./run.sh` alone.

To download your own pages, edit `urls.txt` (one URL per line, lines starting
with `#` are ignored) or run `./run.sh add https://example.org`.

## Example output

Summary of `./run.sh demo -r 100K`:

```
No  PID     URL                                  HTTP      Size    Time Exit  Status
--------------------------------------------------------------------------------------------
1   10196   http://127.0.0.1:8099/page.html       200      72 B    0.0s    0  OK
2   10197   http://127.0.0.1:8099/file1.bin       200    1.0 MB   10.1s    0  OK
3   10198   http://127.0.0.1:8099/file2.bin       200    2.0 MB   30.1s    0  OK
4   10202   http://127.0.0.1:8099/file3.bin       200    3.0 MB   30.5s    0  OK
5   10296   http://127.0.0.1:8099/file4.bin       200    4.0 MB   40.6s    0  OK
6   10470   http://127.0.0.1:8099/file5.bin       200    5.0 MB   51.1s    0  OK
7   10480   http://127.0.0.1:8099/missing.html    404       0 B    0.0s   22  FAILED (HTTP error)
8   10482   http://127.0.0.1:1/refused              -       0 B    0.0s    7  FAILED (connection refused)

6 of 8 downloaded, 15.0 MB in 81.3s.
Sum of the individual times: 162.4s (up to 3 in parallel)
```

The downloads took 162.4 seconds when added together, but the whole run took
only 81.3 seconds because they ran in parallel.

> **Two failures are expected.** The demo and `urls.txt` each contain two bad
> URLs on purpose, to show how errors are handled. The best result is 6 of 8 for
> the demo and 7 of 9 for `urls.txt`.

## Commands

| Command | What it does |
|---|---|
| `./run.sh` | Opens the menu |
| `./run.sh setup` | Installs gcc, make and curl |
| `./run.sh start` | Downloads all URLs in `urls.txt` |
| `./run.sh demo` | Runs the offline demo with a local web server (needs Python 3) |
| `./run.sh urls` | Lists the URLs |
| `./run.sh add URL` | Adds a URL |
| `./run.sh analyze` | Shows the title and number of links of each page |
| `./run.sh summary` | Shows the last summary again |
| `./run.sh clean` | Deletes all generated files |

Options for `start` and `demo`:

| Option | Meaning | Example |
|---|---|---|
| `-n` | Downloads at the same time, 1 to 16 | `-n 2` |
| `-r` | Speed limit for each download | `-r 50K` |
| `-t` | Time limit for each download, in seconds | `-t 60` |
| `-p` | Nice value, 0 to 19 (higher means lower CPU priority) | `-p 10` |

While downloads are running, open a **second terminal** in the same folder:

| Command | What it does |
|---|---|
| `./run.sh ps` | Shows the master process and its children |
| `./run.sh pause 3` | Pauses download number 3 |
| `./run.sh resume 3` | Continues it |
| `./run.sh cancel 3` | Cancels it |
| `./run.sh monitor` | Shows a live table of all downloads |

Use `all` instead of a number to control every download. If downloads finish too
fast to try these, slow them down with `./run.sh demo -r 100K`.

## How it works

```mermaid
flowchart LR
    U["urls.txt"] -->|read| M["Master<br/>(scraper)"]
    M -->|fork| C1["Child 1<br/>becomes curl"]
    M -->|fork| C2["Child 2<br/>becomes curl"]
    M -->|fork| C3["Child 3<br/>becomes curl"]
    C1 --> D["downloads/"]
    C2 --> D
    C3 --> D
    M -->|status| S["Shared memory"]
    S -->|read| W["Monitor<br/>(second terminal)"]
    W -->|commands| Q["Message queue"]
    Q -->|pause, resume, cancel| M
```

1. The master reads the URLs and creates a status table with one row per URL.
2. It waits for a free slot, so that only the allowed number run together.
3. It calls `fork()` to create a child process.
4. The child sends its output to a log file and calls `exec()` to become `curl`.
5. `curl` downloads the page and ends with an exit code.
6. The master collects the exit code with `waitpid()` and frees the slot for the
   next URL.
7. When all URLs are finished, the master prints the summary table.

The central part of the code, in short form:

```c
sem_wait(&slots);                 // wait for a free slot
pid = fork();                     // create a child
if (pid == 0) {                   // only the child runs this
    execvp("curl", argv);         // the child becomes curl
    _exit(127);                   // reached only if exec failed
}

pid = waitpid(-1, &status, 0);    // later: collect any finished child
sem_post(&slots);                 // its slot is free again
```

### Threads

The master uses four threads, so it can do these jobs at the same time:

| Thread | Job |
|---|---|
| Main | Starts the children with `fork()` |
| Reaper | Waits for children with `waitpid()` and saves their exit codes |
| Progress | Checks file sizes with `stat()` and draws the screen |
| Command | Receives pause, resume and cancel from the message queue |

### Synchronization

- **Semaphore:** a counter of free slots. It limits how many downloads run at
  the same time.
- **Mutex:** a lock on the status table. Only one thread or process can use the
  table at a time, so the data stays correct.

### Communication between processes

The monitor is a separate program, so it needs a way to talk to the master:

- **Shared memory** holds the status table, which the monitor reads.
- **Message queue** carries commands from the monitor to the master.

## Signals

| Signal | Sent when | Result |
|---|---|---|
| `SIGINT` | Ctrl+C is pressed | All downloads stop, the summary is still shown |
| `SIGTERM` | `cancel` is used | The download ends |
| `SIGSTOP` | `pause` is used | The download freezes |
| `SIGCONT` | `resume` is used | The download continues |

## Exit codes

`curl` reports its result with an exit code, shown in the **Exit** column:

| Code | Meaning |
|---|---|
| 0 | Success |
| 6 | Website not found |
| 7 | Could not connect |
| 22 | The website returned an error, such as 404 |
| 28 | Timed out |
| 127 | `curl` is not installed |

A cancelled download shows `-`, because a signal ended it before it could return
a code.

## Project files

| Path | Content |
|---|---|
| [`src/scraper.c`](src/scraper.c) | The master: fork, exec, wait, signals and threads |
| [`src/monitor.c`](src/monitor.c) | The monitor: live table and commands |
| [`src/common.h`](src/common.h) | Structures and functions used by both programs |
| [`run.sh`](run.sh) | Menu and all commands |
| [`Makefile`](Makefile) | Compiles both programs |
| [`urls.txt`](urls.txt) | The URLs to download |

These folders are created when you run the project:

| Folder | Content |
|---|---|
| `bin/` | Compiled programs |
| `downloads/` | Downloaded pages |
| `logs/` | Summary, event log and the output of each `curl` |
| `reports/` | Titles and links found by `analyze` |
| `demo_site/` | Files used by the offline demo |

## Lab topics covered

| Lab | Topic | Where it is used |
|---|---|---|
| 1 | Linux in VirtualBox | The project runs there |
| 2 | Files, redirection, pipes | `run.sh`, and `dup2()` in `run_curl()` |
| 3 | Permissions, packages | `umask()`, file modes, `setup()` in `run.sh` |
| 4 | Text processing, ping | `analyze()` and `check_network()` in `run.sh` |
| 5 | Process management | `nice()`, pause and resume, `./run.sh ps` |
| 6 | fork, exec, wait | `launch()`, `run_curl()`, `reaper_thread()` |
| 7 | Shared memory, message queue | `create_ipc()`, `command_thread()`, `monitor.c` |
| 8 | Threads | `main()` and the three thread functions |
| 9 | Mutex, semaphores | `lock_table()`, `slots`, `children` |
| 10 | File handling | `read_urls()`, `update_job()`, `save_summary()` |
| 11-14 | Shell scripting | Variables, conditions, loops, functions and arrays in `run.sh` |

Printer commands (Lab 4) and Peterson's solution (Lab 8) are not used. The
project prints nothing on paper, and the mutex does the job of Peterson's
solution.

## Questions and answers

**What is the difference between `fork()` and `exec()`?**
`fork()` creates a new process, which is a copy of the parent. `exec()` creates
no process: it replaces the program inside the current one, and the PID stays
the same.

**How does the program know which process is the child?**
`fork()` returns 0 in the child and the child's PID in the parent.

**Why is there an `_exit(127)` after `execvp()`?**
`execvp()` returns only if it failed. Without `_exit()`, the child would
continue as a second copy of the master.

**How are zombies avoided?**
A zombie is a finished child whose parent has not called `wait()`. The reaper
thread collects every child with `waitpid()`.

**How are orphans avoided?**
An orphan is a child that is still running after its parent has ended. On Ctrl+C
the master stops all children and waits for them. If the master itself is
killed, `prctl(PR_SET_PDEATHSIG)` makes Linux stop the children.

**Why does the signal handler only set a flag?**
Many functions, such as `printf()`, are not safe inside a signal handler. The
progress thread sees the flag and does the real work.

**What is the difference between the mutex and the semaphore here?**
The mutex lets one at a time use the status table. The semaphore lets several
downloads run, up to the limit set with `-n`.

**Why is the mutex stored in shared memory?**
The monitor is a separate process and must use the same lock.

**Why is the table locked during `fork()`?**
A child could finish before its PID is saved. The lock makes the reaper wait
until the row is complete.

**How is the percentage calculated?**
The size of the saved file is divided by the full size sent by the website
(`Content-Length`). If the website does not send it, only the downloaded size is
shown.

## Limits

- It runs only on Linux.
- One run can have up to 100 URLs, with up to 16 downloads at the same time.
- It downloads only the listed URLs. It does not follow the links it finds.
- A failed download is not tried again automatically.

## Troubleshooting

| Problem | Solution |
|---|---|
| `Permission denied` when running `./run.sh` | Run `chmod +x run.sh` |
| `Missing: gcc make curl` | Run `./run.sh setup` |
| `Network: no internet` | Check the connection, or use `./run.sh demo` |
| Many downloads show `timed out` | The internet is slow: try `./run.sh start -n 2` |
| `Scraper is not running` | Start the downloads first, and use the same folder in both terminals |
| `Scraper is already running` | Wait for the other run to finish, or stop it with Ctrl+C |
