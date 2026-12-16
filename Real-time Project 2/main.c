#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

Shared *hub;
int qid = -1, semid = -1;
static int memid = -1, out = -1;
static pid_t children[MAX_DESKS + 1];
static volatile sig_atomic_t interrupted;
static int parent;
static union semun { int val; struct semid_ds *buf; unsigned short *array; } arg;

static void fail(const char *what) { perror(what); exit(EXIT_FAILURE); }
static void on_int(int sig) { (void)sig; if (interrupted < 2) ++interrupted; }

static int64_t ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) == -1) fail("clock_gettime");
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
int64_t now_ms(void) { return ns() / 1000000; }
void nap_ms(int64_t ms)
{
    if (ms <= 0) return;
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&t, &t) == -1 && errno == EINTR && !interrupted) {}
}

/* ===== Optional lock diagnostics: excluded from normal compilation ===== */
#ifdef DEBUG
static int64_t waited, held, acquired, peak_wait, peak_hold, started;
static unsigned long locks;
static void report_lock(void)
{
    if (!locks) return;
    fprintf(stderr, "[LOCK pid=%ld] calls=%lu wait=%.3f ms hold=%.3f ms max_wait=%.3f ms max_hold=%.3f ms wait_share=%.2f%%\n",
            (long)getpid(), locks, waited/1e6, held/1e6, peak_wait/1e6, peak_hold/1e6,
            100.0 * waited / (ns() - started));
}
#endif

static void sem_change(short delta)
{
    struct sembuf op = {0, delta, SEM_UNDO};
    for (;;) {
        /* A timed parent acquisition lets a second Ctrl+C force cleanup. */
        if (parent && delta < 0 && interrupted > 1) {
            fputs("Forced interruption\n", stderr);
            exit(EXIT_FAILURE);
        }
        struct timespec limit = {0, 100000000};
        int rc = parent && delta < 0 ? semtimedop(semid, &op, 1, &limit)
                                    : semop(semid, &op, 1);
        if (rc == 0) return;
        if (errno != EINTR && !(parent && delta < 0 && errno == EAGAIN))
            fail("semop");
    }
}
void lock(void)
{
#ifdef DEBUG
    int64_t before = ns();
#endif
    sem_change(-1);
#ifdef DEBUG
    acquired = ns();
    int64_t delay = acquired - before;
    waited += delay;
    if (delay > peak_wait) peak_wait = delay;
    ++locks;
#endif
}
void unlock(void)
{
#ifdef DEBUG
    int64_t elapsed = ns() - acquired;
    held += elapsed;
    if (elapsed > peak_hold) peak_hold = elapsed;
#endif
    sem_change(1);
}

/* All transitions are published under the existing semaphore. */
void family_state_locked(Family *f, FamilyState state, int desk)
{
    f->state = state;
    f->changed = now_ms();
    hub->events[hub->event_count++ % EVENT_CAP] =
        (Event){.ticket=f->ticket, .desk=desk, .state=state, .when=f->changed};
}
void desk_state_locked(int desk, DeskState state, int64_t duration)
{
    Desk *d = &hub->desk[desk];
    d->state = state;
    d->since = now_ms();
    d->until = state == BUSY || state == RESTING ? d->since + duration : 0;
}

void stop_locked(StopReason reason)
{
    if (hub->halt != RUNNING) return;
    hub->halt = reason;
    hub->stop_time = now_ms();
    for (int i = 0; i < hub->arrived; ++i) {
        Family *f = &hub->fam[i];
        if (f->state != WAITING) continue;
        /* A deadline already exceeded at shutdown is an unhappy departure. */
        if (hub->stop_time > f->deadline) {
            family_state_locked(f, ABSENT, -1);
            ++hub->walkouts;
        } else {
            family_state_locked(f, CANCELLED, -1);
            ++hub->cancelled;
        }
    }
}
void check_stop_locked(void)
{
    if (hub->halt != RUNNING) return;
    if (hub->start && now_ms() - hub->start > hub->cfg.duration) stop_locked(TIME_LIMIT);
    else if (hub->births > hub->cfg.birth_limit) stop_locked(BIRTH_LIMIT);
    else if (hub->walkouts > hub->cfg.walk_limit) stop_locked(WALK_LIMIT);
    else for (int i = 0; i < hub->cfg.counters; ++i)
        if (hub->desk[i].births > hub->cfg.desk_limit) {
            hub->stop_desk = i;
            stop_locked(DESK_LIMIT);
            break;
        }
}

static int duration_ms(double sec, int64_t *ms)
{
    if (!isfinite(sec) || sec < 0 || sec > 86400) return -1;
    *ms = (int64_t)(sec * 1000 + 0.5);
    return 0;
}
static Config read_config(const char *path)
{
    Config c = {0};
    double t[8];
    FILE *f = fopen(path, "r");
    if (!f) fail(path);
    int n = fscanf(f, " counters=%d arrival=%lf %lf babies=%d %d rest=%lf %lf"
                      " setup=%lf per_baby=%lf patience=%lf duration=%lf"
                      " birth_limit=%d walk_limit=%d desk_limit=%d",
                   &c.counters, &t[0], &t[1], &c.min_kids, &c.max_kids,
                   &t[2], &t[3], &t[4], &t[5], &t[6], &t[7],
                   &c.birth_limit, &c.walk_limit, &c.desk_limit);
    fclose(f);
    int64_t *dest[] = {&c.min_arrival, &c.max_arrival, &c.min_rest, &c.max_rest,
                       &c.setup, &c.per_baby, &c.patience, &c.duration};
    if (n != 14) goto invalid;
    for (int i = 0; i < 8; ++i) if (duration_ms(t[i], dest[i])) goto invalid;
    if (c.counters < 1 || c.counters > MAX_DESKS || c.min_kids < 1 ||
        c.max_kids > MAX_KIDS || c.min_kids > c.max_kids ||
        c.min_arrival < 1 || c.min_arrival > c.max_arrival ||
        c.min_rest > c.max_rest || c.duration < 1 || c.birth_limit < 0 ||
        c.walk_limit < 0 || c.desk_limit < 0) goto invalid;
    return c;
invalid:
    fprintf(stderr, "Invalid configuration: use config.txt order and valid ranges\n");
    exit(EXIT_FAILURE);
}

/* Only the supervisor owns/removes IPC resources. */
static void cleanup(void)
{
    for (int i = 0; i <= MAX_DESKS; ++i)
        if (children[i] > 0) kill(children[i], SIGKILL);
    for (int i = 0; i <= MAX_DESKS; ++i)
        if (children[i] > 0) {
            while (waitpid(children[i], NULL, 0) == -1 && errno == EINTR) {}
            children[i] = 0;
        }
    if (hub && shmdt(hub) == -1) perror("shmdt");
    if (qid != -1 && msgctl(qid, IPC_RMID, NULL) == -1) perror("msgctl remove");
    if (memid != -1 && shmctl(memid, IPC_RMID, NULL) == -1) perror("shmctl remove");
    if (semid != -1 && semctl(semid, 0, IPC_RMID) == -1) perror("semctl remove");
    if (out != -1) close(out);
    if (qid != -1 || memid != -1 || semid != -1)
        puts("Supervisor: cleanup complete (check above for errors).");
}

static void init_ipc(Config c)
{
    qid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    if (qid == -1) fail("msgget");
    struct msqid_ds info;
    if (msgctl(qid, IPC_STAT, &info) == -1) fail("msgctl");
    int64_t cap = c.duration / c.min_arrival + 1;
    if (cap > INT_MAX / MAX_KIDS || (uint64_t)cap > info.msg_qbytes / MSG_SIZE) {
        fprintf(stderr, "Configuration exceeds queue capacity (%lu tickets); shorten duration or increase arrival interval.\n",
                (unsigned long)(info.msg_qbytes / MSG_SIZE));
        exit(EXIT_FAILURE);
    }
    if ((uint64_t)cap > (SIZE_MAX - sizeof(Shared)) / sizeof(Family)) {
        fputs("Shared memory size overflow\n", stderr);
        exit(EXIT_FAILURE);
    }
    size_t size = sizeof(Shared) + (size_t)cap * sizeof(Family);
    memid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
    if (memid == -1) fail("shmget");
    void *p = shmat(memid, NULL, 0);
    if (p == (void *)-1) fail("shmat");
    hub = p;
    memset(hub, 0, size);
    hub->cfg = c;
    hub->capacity = (int)cap;
    hub->next_reg = 1;
    hub->stop_desk = -1;
    semid = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
    if (semid == -1) fail("semget");
    arg.val = 1;
    if (semctl(semid, 0, SETVAL, arg) == -1) fail("semctl SETVAL");
    printf("Supervisor pid=%ld | queue=%d memory=%d semaphore=%d | capacity=%d\n",
           (long)getpid(), qid, memid, semid, hub->capacity);
}

static void spawn(const char *role, int slot, int desk)
{
    char a[24], b[24], c[24], d[24], name[16];
    snprintf(a, sizeof a, "%d", qid);
    snprintf(b, sizeof b, "%d", memid);
    snprintf(c, sizeof c, "%d", semid);
    snprintf(d, sizeof d, "%d", desk);
    if (!strcmp(role, "desk")) snprintf(name, sizeof name, "desk_%d", desk + 1);
    else snprintf(name, sizeof name, "%s", role);
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, &old) == -1) fail("sigprocmask");
    pid_t pid = fork();
    if (pid == -1) fail("fork");
    if (pid == 0) {
        /* Ignore terminal Ctrl+C before exec, not just after it. */
        if (signal(SIGINT, SIG_IGN) == SIG_ERR ||
            sigprocmask(SIG_SETMASK, &old, NULL) == -1) _exit(127);
        execl("/proc/self/exe", name, role, a, b, c, d, (char *)NULL);
        perror("exec");
        _exit(127); /* never run inherited supervisor cleanup */
    }
    children[slot] = pid;
    if (sigprocmask(SIG_SETMASK, &old, NULL) == -1) fail("sigprocmask");
    printf("Started %s pid=%ld\n", name, (long)pid);
}

/* ===== Normal supervisor ===== */
static void reap(int *bad, int *closed)
{
    int status;
    pid_t p;
    while ((p = waitpid(-1, &status, WNOHANG)) > 0) {
        int i;
        for (i = 0; i <= MAX_DESKS && children[i] != p; ++i) {}
        if (i > MAX_DESKS) continue;
        children[i] = 0;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) { *bad = 1; continue; }
        if (i == MAX_DESKS) *closed = 1;
        else {
            lock();
            if (hub->halt == RUNNING || hub->desk[i].state != STOPPED) *bad = 1;
            unlock();
        }
    }
    if (p == -1 && errno != ECHILD && errno != EINTR) *bad = 1;
}
static int desks_alive(void)
{
    for (int i = 0; i < hub->cfg.counters; ++i) if (children[i]) return 1;
    return 0;
}
static int supervisor(Config cfg)
{
    out = open(OUTPUT, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (out == -1 || flock(out, LOCK_EX | LOCK_NB) == -1) fail(OUTPUT);
    init_ipc(cfg);
    if (family_init()) { fputs("Family initialization failed\n", stderr); return EXIT_FAILURE; }
    if (ftruncate(out, 0) == -1) fail("truncate output");
    for (int i = 0; i < cfg.counters; ++i) {
        spawn("desk", i, i);
        lock(); hub->desk[i].pid = children[i]; unlock();
    }
    spawn("viewer", MAX_DESKS, -1);
    int bad = 0, closed = 0;
    for (;;) {
        reap(&bad, &closed);
        /* On child failure do not trust potentially half-written shared state. */
        if (bad || interrupted > 1) {
            fputs("Aborting: child failure or forced interrupt\n", stderr);
            return EXIT_FAILURE;
        }
        lock();
        /* Start only after the viewer has initialized its window. */
        if (!hub->start && (hub->viewer_ready || interrupted || closed)) {
            hub->start = now_ms();
            for (int i = 0; i < cfg.counters; ++i)
                desk_state_locked(i, AVAILABLE, 0);
        }
        if (interrupted || closed) stop_locked(INTERRUPTED);
        if (hub->start) check_stop_locked();
        int running = hub->start && hub->halt == RUNNING;
        if (!running && !desks_alive() && !hub->done) {
            hub->finish_time = now_ms();
            hub->done = 1;
        }
        int done = hub->done;
        unlock();
        if (done && !children[MAX_DESKS]) break;
        if (running && family_tick()) { fputs("Family update failed\n", stderr); return EXIT_FAILURE; }
        nap_ms(10);
    }
    static const char *reason[] = {"running", "duration", "total births", "unhappy families",
                                   "desk births", "interrupted/window closed", "failure"};
    printf("Stop: %s | arrived=%d registered=%d births=%d unhappy=%d rejected=%d cancelled=%d\n",
           reason[hub->halt], hub->arrived, hub->registered, hub->births,
           hub->walkouts, hub->rejected, hub->cancelled);
    if (hub->stop_desk >= 0) printf("Triggering counter: desk_%d\n", hub->stop_desk + 1);
    printf("Stop requested at %.3f s | counters finished at %.3f s\n",
           (hub->stop_time - hub->start)/1000.0,
           (hub->finish_time - hub->start)/1000.0);
    int sum = 0;
    for (int i = 0; i < cfg.counters; ++i) {
        printf("desk_%d: %d babies\n", i + 1, hub->desk[i].births);
        sum += hub->desk[i].births;
    }
    FILE *records = fopen(OUTPUT, "r");
    if (!records) fail("read output");
    int ch, last = '\n';
    int64_t lines = 0;
    while ((ch = fgetc(records)) != EOF) {
        if (ch == '\n') ++lines;
        last = ch;
    }
    int ok = !ferror(records) && last == '\n' && lines == hub->births &&
             sum == hub->births && hub->arrived == hub->registered + hub->walkouts +
             hub->rejected + hub->cancelled;
    fclose(records);
    printf("Consistency: %s | records=%lld desk_sum=%d\n", ok ? "PASS" : "FAIL",
           (long long)lines, sum);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef DEBUG
    started = ns();
    atexit(report_lock);
#endif
    if (argc == 6) { /* internal child invocation after exec */
        const char *role = argv[1];
        qid = atoi(argv[2]); memid = atoi(argv[3]); semid = atoi(argv[4]);
        int desk = atoi(argv[5]);
        signal(SIGINT, SIG_IGN); /* supervisor coordinates terminal Ctrl+C */
        if (prctl(PR_SET_NAME, argv[0], 0, 0, 0) == -1) fail("prctl");
        void *p = shmat(memid, NULL, 0);
        if (p == (void *)-1) fail("child shmat");
        hub = p;
        srand((unsigned)(ns() ^ getpid()));
        int rc = 1;
        if (!strcmp(role, "desk") && desk >= 0 && desk < hub->cfg.counters) {
            for (;;) {
                lock(); int ready = hub->start != 0; unlock();
                if (ready) break;
                nap_ms(10);
            }
            rc = counter_run(desk);
        } else if (!strcmp(role, "viewer")) rc = viewer_run();
        if (shmdt(hub) == -1) fail("child shmdt");
        return rc;
    }
    parent = 1;
    if (argc > 2) { fprintf(stderr, "Usage: %s [config.txt]\n", argv[0]); return 1; }
    if (prctl(PR_SET_NAME, "civil", 0, 0, 0) == -1) fail("prctl");
    struct sigaction sa = {.sa_handler=on_int};
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGINT);
    sigaddset(&sa.sa_mask, SIGTERM);
    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1) fail("sigaction");
    srand((unsigned)(ns() ^ getpid()));
    if (atexit(cleanup)) return 1;
    return supervisor(read_config(argc == 2 ? argv[1] : "config.txt"));
}
