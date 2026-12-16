#define _GNU_SOURCE
#include "common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/msg.h>

/* Private producer data: only the supervisor uses these tables. */
static char first[200][NAME_LEN], last[512][NAME_LEN], hospital[128][NAME_LEN];
static int nlast, nhospital, expiry_cursor;
static int64_t next_arrival;
static time_t birth_start, birth_end;

static int load(const char *path, char names[][NAME_LEN], int cap, int minimum)
{
    FILE *fp = fopen(path, "r");
    if (!fp) { perror(path); return -1; }
    char *line = NULL;
    size_t size = 0;
    int n = 0, bad = 0;
    ssize_t len;
    while ((len = getline(&line, &size, fp)) >= 0) {
        /* Strip line endings, preserving spaces within names. */
        while (len && (line[len-1] == '\n' || line[len-1] == '\r'))
            line[--len] = '\0';
        if (!len) continue;
        if (n == cap || len >= NAME_LEN || strlen(line) != (size_t)len) {
            bad = 1;
            break;
        }
        strcpy(names[n++], line);
    }
    if (ferror(fp) || !feof(fp)) bad = 1;
    free(line);
    fclose(fp);
    if (bad || n < minimum) {
        fprintf(stderr, "Invalid or insufficient entries in %s\n", path);
        return -1;
    }
    return n;
}

/* Linux rand() has enough range for the configured intervals and timestamps. */
static int64_t random_between(int64_t lo, int64_t hi)
{
    return lo + rand() % (hi - lo + 1);
}

int family_init(void)
{
    if (load("first_name.txt", first, 200, 200) < 0 ||
        (nlast = load("last_name.txt", last, 512, 100)) < 0 ||
        (nhospital = load("hospital.txt", hospital, 128, 20)) < 0)
        return 1;
    birth_start = timegm(&(struct tm){.tm_year=126, .tm_mday=1});
    birth_end = timegm(&(struct tm){.tm_year=131, .tm_mday=1});
    next_arrival = 0;
    expiry_cursor = 0;
    /* main.c already seeds rand() in the supervisor. */
    return birth_start == (time_t)-1 || birth_end == (time_t)-1;
}

/* Published parental IDs never change; records are never reused.
 * total is a snapshot taken under lock. Only this producer appends records. */
static int new_id(int total, int exclude)
{
    for (;;) {
        int id = (int)random_between(100000000, 999999999);
        if (id == exclude) continue;
        int i;
        for (i = 0; i < total; ++i)
            if (hub->fam[i].dad == id || hub->fam[i].mom == id) break;
        if (i == total) return id;
    }
}

static int duplicate(const Family *f, int before, const char *name)
{
    for (int i = 0; i < before; ++i)
        if (!strcmp(f->baby[i].first, name)) return 1;
    return 0;
}

static void generate(Family *f, int total, Config c)
{
    *f = (Family){.ticket=total+1, .desk=-1, .state=WAITING};
    f->kids = (int)random_between(c.min_kids, c.max_kids);
    strcpy(f->last, last[rand() % nlast]);
    strcpy(f->hospital, hospital[rand() % nhospital]);
    f->dad = new_id(total, 0);
    f->mom = new_id(total, f->dad);
    /* Reserve room for the longest possible remaining sibling intervals. */
    time_t born = (time_t)random_between(birth_start,
                         birth_end - 1 - (f->kids-1)*600);
    for (int i = 0; i < f->kids; ++i) {
        Baby *b = &f->baby[i];
        int female = rand() % 2;
        b->gender = female ? 'F' : 'M';
        const char *name;
        do { name = first[female*100 + rand()%100]; }
        while (duplicate(f, i, name));
        strcpy(b->first, name);
        if (i) born += random_between(60, 600);
        b->born = born;
    }
}

int family_tick(void)
{
    lock();
    check_stop_locked();
    if (!hub->start || hub->halt != RUNNING) { unlock(); return 0; }
    int64_t now = now_ms();
    Config c = hub->cfg;
    /* Deadlines are ordered because patience is constant and arrivals are ordered.
     * Examine each record only once after its deadline has passed. */
    while (expiry_cursor < hub->arrived) {
        Family *f = &hub->fam[expiry_cursor];
        if (now <= f->deadline) break;
        ++expiry_cursor;
        if (f->state == WAITING) {
            family_state_locked(f, ABSENT, -1);
            ++hub->walkouts;
            check_stop_locked();
            if (hub->halt != RUNNING) { unlock(); return 0; }
        }
    }
    if (!next_arrival)
        next_arrival = hub->start + random_between(c.min_arrival, c.max_arrival);
    if (now < next_arrival) { unlock(); return 0; }
    int total = hub->arrived;
    if (total >= hub->capacity) {
        stop_locked(FAILED);
        unlock();
        fprintf(stderr, "Family capacity exhausted\n");
        return 1;
    }
    unlock();

    Family local;
    generate(&local, total, c);

    lock();
    check_stop_locked();
    if (hub->halt != RUNNING) { unlock(); return 0; }
    if (hub->arrived != total || total >= hub->capacity) {
        stop_locked(FAILED);
        unlock();
        fprintf(stderr, "Invalid family publication index\n");
        return 1;
    }
    local.arrival = now_ms();
    local.deadline = local.arrival + c.patience;
    Family *f = &hub->fam[total];
    *f = local;
    Message msg = {.type=1, .ticket=f->ticket};
    int rc;
    do { rc = msgsnd(qid, &msg, MSG_SIZE, IPC_NOWAIT); }
    while (rc == -1 && errno == EINTR);
    if (rc == -1) {
        int saved = errno;
        memset(f, 0, sizeof *f);
        stop_locked(FAILED);
        unlock();
        errno = saved;
        perror("msgsnd family ticket");
        return 1;
    }
    ++hub->arrived;
    family_state_locked(f, WAITING, -1);
    /* Schedule from actual publication, not an outdated planned time. */
    next_arrival = now_ms() + random_between(c.min_arrival, c.max_arrival);
    unlock();
    return 0;
}
