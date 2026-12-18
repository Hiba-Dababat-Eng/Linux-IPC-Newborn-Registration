// Registration counter. Each counter is its own process that takes
// tickets from the queue, serves the family and writes the babies to the file.
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/msg.h>
#include <unistd.h>

#define POLL_MS 10 // how long to wait before checking an empty queue again

// Check the family's data. Returns NULL if it is valid, otherwise the reason for rejecting it.
static const char *check_family(const Family *f)
{
    const Baby *b;
    struct tm *t;
    int i, j;

    if (f->kids < hub->cfg.min_kids || f->kids > hub->cfg.max_kids)
        return "number of babies";
    // National IDs must have 9 digits, and the two parents must be different people.
    if (f->dad < 100000000 || f->dad > 999999999 ||
        f->mom < 100000000 || f->mom > 999999999 || f->dad == f->mom)
        return "parent national ID";
    if (f->last[0] == '\0')
        return "last name";
    if (f->hospital[0] == '\0')
        return "hospital";

    for (i = 0; i < f->kids; ++i) {
        b = &f->baby[i];
        if (b->first[0] == '\0')
            return "first name";
        if (b->gender != 'M' && b->gender != 'F')
            return "gender";
        // Use gmtime() (UTC) like family.c so the year is the same.
        t = gmtime(&b->born);
        if (!t || t->tm_year < 2026 - 1900 || t->tm_year > 2030 - 1900)
            return "birth date";
        // Siblings are born one after another and must have different names.
        if (i > 0 && b->born < f->baby[i - 1].born)
            return "sibling birth order";
        for (j = 0; j < i; ++j)
            if (strcmp(b->first, f->baby[j].first) == 0)
                return "duplicate sibling name";
    }
    return NULL;
}

// Used only after a partial write: cut the file back to its size before this family.
// We hold the semaphore, so no other counter changes the file meanwhile.
static void rollback_family(int fd, size_t written)
{
    int in = open(OUTPUT, O_RDONLY);
    if (in == -1) {
        perror("counter: cannot restore " OUTPUT);
        return;
    }

    char buf[4096];
    off_t size = 0;
    ssize_t n;
    do {
        n = read(in, buf, sizeof buf);
        if (n > 0)
            size += n;
    } while (n > 0 || (n == -1 && errno == EINTR));

    if (n == -1 || ftruncate(fd, size - (off_t)written) == -1)
        perror("counter: cannot restore " OUTPUT);
    close(in);
}

// Write one line per baby to the output file. All lines are built first; if the
// write fails halfway, the partial lines are rolled back.
static int save_family(const Family *f, int reg, int desk)
{
    char records[MAX_KIDS * (3 * NAME_LEN + 96)];
    size_t len = 0;
    for (int i = 0; i < f->kids; ++i) {
        struct tm *t = gmtime(&f->baby[i].born);
        if (!t) {
            errno = EINVAL;
            return -1;
        }
        int n = snprintf(records + len, sizeof records - len,
                         "%06d|%s|%s|%c|%04d-%02d-%02d|%02d:%02d:%02d|%d|%d|%s|ticket %d|desk_%d\n",
                         reg + i, f->baby[i].first, f->last, f->baby[i].gender,
                         t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                         t->tm_hour, t->tm_min, t->tm_sec,
                         f->dad, f->mom, f->hospital, f->ticket, desk + 1);
        if (n < 0 || (size_t)n >= sizeof records - len) {
            errno = EOVERFLOW;
            return -1;
        }
        len += n;
    }

    int fd = open(OUTPUT, O_WRONLY | O_APPEND);
    if (fd == -1)
        return -1;

    // The caller holds the semaphore until the whole family is written or removed.
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, records + written, len - written);
        if (n == -1 && errno == EINTR)
            continue;
        if (n <= 0) {
            int error = n == 0 ? EIO : errno;
            if (written)
                rollback_family(fd, written);
            close(fd);
            errno = error;
            return -1;
        }
        written += n;
    }
    close(fd);
    return 0;
}

// Main loop of one counter. Returns 0 after a normal stop, 1 if writing the file failed.
int counter_run(int desk)
{
    Desk *d = &hub->desk[desk]; // this counter's information in shared memory
    Family *f;                  // the family record in shared memory
    Family mine;                // our own copy of the family
    Message msg;
    const char *reason;         // NULL if the family is valid
    int64_t service, end;
    int reg = 0, i;

    while (1) {
        // Take the ticket while locked so tickets are served in order and the
        // family cannot leave while we are accepting it.
        lock();
        check_stop_locked();
        if (hub->halt != RUNNING)
            break; // simulation stopped: accept no more families (still locked)

        // IPC_NOWAIT: never wait on an empty queue while holding the lock.
        if (msgrcv(qid, &msg, MSG_SIZE, 1, IPC_NOWAIT) == -1) {
            unlock();
            nap_ms(POLL_MS); // queue is empty: wait a little and try again
            continue;
        }
        f = &hub->fam[msg.ticket - 1]; // ticket n is stored in fam[n-1]

        // Deadline passed but the family generator has not marked it yet: the family left unhappy.
        if (f->state == WAITING && now_ms() > f->deadline) {
            family_state_locked(f, SKIPPED, desk);
            ++hub->walkouts;
            check_stop_locked(); // too many unhappy families may stop the simulation
        }
        // Family already left (now or earlier), so skip the ticket. If the generator
        // marked it ABSENT it was already counted, so we only count the skip here.
        if (f->state != WAITING) {
            ++d->skipped;
            unlock();
            continue;
        }

        // Reserve places for all the babies before accepting the family. We hold
        // the semaphore, so only one counter checks and reserves at a time.
        // If the next family does not fit, close the department; families that
        // were already accepted still finish using their reserved places.
        int remaining = hub->cfg.birth_limit - hub->births - hub->reserved_births;
        if (f->kids > remaining) {
            stop_locked(BIRTH_LIMIT); // the waiting family is sent home, not rejected
            break; // return through the common locked shutdown path
        }
        hub->reserved_births += f->kids;

        // Accept the family. Service time = setup + per_baby * number of babies.
        f->desk = desk;
        family_state_locked(f, SERVING, desk);
        d->ticket = f->ticket;
        service = hub->cfg.setup + f->kids * hub->cfg.per_baby;
        desk_state_locked(desk, BUSY, service);
        // Keep a local copy so we can work without the lock.
        mine = *f;
        unlock();

        // Serve without the lock so other counters can work in parallel.
        // A stop does not interrupt this: an accepted family is always finished.
        nap_ms(service);
        reason = check_family(&mine);

        // Lock while giving registration numbers, writing the file and updating
        // the stats, so the numbers in shared memory always match the file.
        lock();
        // Release the reservation. The babies count as births only if the write
        // succeeds; a rejected family just frees its places.
        hub->reserved_births -= mine.kids;
        if (reason == NULL) {
            reg = hub->next_reg;
            if (save_family(&mine, reg, desk) != 0) {
                // Writing failed: count nothing for this family and stop the simulation.
                perror("counter: " OUTPUT);
                stop_locked(FAILED);
                d->ticket = 0;
                desk_state_locked(desk, STOPPED, 0);
                unlock();
                return 1;
            }
            for (i = 0; i < mine.kids; ++i)
                f->baby[i].regno = reg + i;
            hub->next_reg += mine.kids;
            hub->births += mine.kids;
            ++hub->registered;
            d->births += mine.kids;
            family_state_locked(f, REGISTERED, desk);
        } else {
            ++hub->rejected;
            family_state_locked(f, REJECTED, desk);
        }
        // Clear the ticket and set the next state (stopped or resting) together.
        d->ticket = 0;
        check_stop_locked();
        int stopping = hub->halt != RUNNING;
        if (stopping) {
            desk_state_locked(desk, STOPPED, 0);
        } else {
            int64_t rest = hub->cfg.min_rest + rand() % (hub->cfg.max_rest - hub->cfg.min_rest + 1);
            desk_state_locked(desk, RESTING, rest);
        }
        end = d->until;
        unlock();

        if (reason == NULL)
            printf("desk_%d: ticket %d registered %d baby(ies), numbers %06d-%06d\n",
                   desk + 1, mine.ticket, mine.kids, reg, reg + mine.kids - 1);
        else
            printf("desk_%d: ticket %d rejected (%s)\n", desk + 1, mine.ticket, reason);

        if (stopping)
            return 0;

        // Rest in short naps without the lock, so a stop can end the rest early.
        lock();
        while (hub->halt == RUNNING && now_ms() < end) {
            unlock();
            nap_ms(POLL_MS);
            lock();
        }
        if (hub->halt != RUNNING)
            break; // simulation stopped during the rest (still locked)
        desk_state_locked(desk, AVAILABLE, 0);
        unlock();
    }

    // We get here still holding the lock, after the simulation stopped.
    desk_state_locked(desk, STOPPED, 0);
    unlock();
    return 0;
}
