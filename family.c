// Family generator. Runs inside the supervisor and publishes new
// families to shared memory and their tickets to the message queue.
#define _GNU_SOURCE
#include "common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/msg.h>

// Name tables and timing used only by the supervisor, so no lock is needed for them.
static char first[200][NAME_LEN], last[512][NAME_LEN], hospital[128][NAME_LEN];
static int nlast, nhospital, expiry_cursor; // expiry_cursor = first family whose deadline we have not checked yet
static int64_t next_arrival; // when the next family arrives (ms), 0 = not planned yet
static time_t birth_start, birth_end; // allowed birth dates: 2026 to the end of 2030

// Read one name per line into names[]. Fails if the file has fewer than
// minimum entries, too many entries, or a line that is too long.
static int load(const char *path, char names[][NAME_LEN], int cap, int minimum)
{
    FILE *fp = fopen(path, "r");
    if (!fp) { perror(path); return -1; }
    char *line = NULL;
    size_t size = 0;
    int n = 0, bad = 0;
    ssize_t len;
    while ((len = getline(&line, &size, fp)) >= 0) {
        // Remove \n or \r\n but keep spaces inside names.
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

// Random number in [lo, hi]. On Linux rand() has a big enough range for our times and IDs.
static int64_t random_between(int64_t lo, int64_t hi)
{
    return lo + rand() % (hi - lo + 1);
}

// Load the name and hospital files and set the birth date range.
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
    // No srand() here: main.c already seeds rand() in the supervisor.
    return birth_start == (time_t)-1 || birth_end == (time_t)-1;
}

// Pick a random 9-digit national ID that no earlier parent uses.
// Reading without the lock is safe: only this code adds families and published IDs never change.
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

// Returns 1 if one of the first `before` babies already has this name.
static int duplicate(const Family *f, int before, const char *name)
{
    for (int i = 0; i < before; ++i)
        if (!strcmp(f->baby[i].first, name)) return 1;
    return 0;
}

// Fill a new family with random data (outside the lock, it is a local copy).
static void generate(Family *f, int total, Config c)
{
    *f = (Family){.ticket=total+1, .desk=-1, .state=WAITING};
    f->kids = c.min_kids;
    while (f->kids < c.max_kids && rand() % 4 == 0)
        f->kids++;
    strcpy(f->last, last[rand() % nlast]);
    strcpy(f->hospital, hospital[rand() % nhospital]);
    f->dad = new_id(total, 0);
    f->mom = new_id(total, f->dad);
    // Leave room so the last sibling is still born before birth_end.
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
        if (i) born += random_between(60, 600); // siblings are born 1 to 10 minutes apart
        b->born = born;
    }
}

// Called by the supervisor every loop: mark late families as unhappy and
// publish a new family when its arrival time has come. Returns 1 on error.
int family_tick(void)
{
    lock();
    check_stop_locked();
    if (!hub->start || hub->halt != RUNNING) { unlock(); return 0; }
    int64_t now = now_ms();
    Config c = hub->cfg;
    // Patience is the same for everyone and arrivals are in order, so deadlines
    // are in order too. Each family is checked only once, after its deadline.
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

    // Generate the family without the lock so the counters are not blocked.
    Family local;
    generate(&local, total, c);

    // Lock again and make sure nothing changed while we were unlocked.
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
    // Write the family to shared memory first, then send its ticket, all under the
    // lock, so a counter never receives a ticket before the family data is there.
    Family *f = &hub->fam[total];
    *f = local;
    Message msg = {.type=1, .ticket=f->ticket};
    int rc;
    // IPC_NOWAIT so we never block while holding the lock.
    do { rc = msgsnd(qid, &msg, MSG_SIZE, IPC_NOWAIT); }
    while (rc == -1 && errno == EINTR);
    if (rc == -1) {
        // Sending failed: undo the family and stop the simulation.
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
    // Plan the next arrival from now, not from the old planned time.
    next_arrival = now_ms() + random_between(c.min_arrival, c.max_arrival);
    unlock();
    return 0;
}
