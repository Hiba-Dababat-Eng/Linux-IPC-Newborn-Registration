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

// Check all the information of the family.
// Returns NULL if everything is valid, otherwise a short reason for the rejection.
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
        // gmtime() splits the birth time into year, month, day... in UTC, like family.c.
        t = gmtime(&b->born);
        if (t->tm_year + 1900 < 2026 || t->tm_year + 1900 > 2030)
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

// Only after a partial write, count the bytes and remove this family's append.
// The semaphore keeps the file unchanged while we read it and restore its length.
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

// Prepare all sibling records before writing any of them.
static int save_family(const Family *f, int reg, int desk)
{
    char records[MAX_KIDS * (3 * NAME_LEN + 96)];
    size_t len = 0;
    for (int i = 0; i < f->kids; ++i) {
        struct tm *t = gmtime(&f->baby[i].born);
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

int counter_run(int desk)
{
    Desk *d = &hub->desk[desk]; // this counter's information in shared memory
    Family *f;                  // the family record in shared memory
    Family mine;                // our own copy of the family
    Message msg;
    const char *reason;
    int64_t service, end;
    int reg = 0, i;

    while (1) {
        // Lock before taking a ticket to keep the correct ticket order
        // and prevent a family from leaving while we accept it.
        lock();
        check_stop_locked();
        if (hub->halt != RUNNING)
            break; // simulation stopped: accept no more families (still locked)

        // IPC_NOWAIT: never block on an empty queue while we hold the lock.
        if (msgrcv(qid, &msg, MSG_SIZE, 1, IPC_NOWAIT) == -1) {
            unlock();
            nap_ms(POLL_MS); // queue is empty: wait a little and try again
            continue;
        }
        f = &hub->fam[msg.ticket - 1]; // ticket n is stored in fam[n-1]

        // The family waited too long, but Member 2 has not noticed yet: it left unhappy.
        if (f->state == WAITING && now_ms() > f->deadline) {
            family_state_locked(f, SKIPPED, desk);
            ++hub->walkouts;
            check_stop_locked(); // too many unhappy families may stop the simulation
        }
        // The family is gone (just now, or earlier by Member 2), so skip its ticket.
        // Member 2 already counted families it marked ABSENT, so only count the skip.
        if (f->state != WAITING) {
            ++d->skipped;
            unlock();
            continue;
        }

        // Accept the family and show this counter as busy for the service time.
        // Service time = setup time + time per baby * number of babies.
        f->desk = desk;
        family_state_locked(f, SERVING, desk);
        d->ticket = f->ticket;
        service = hub->cfg.setup + f->kids * hub->cfg.per_baby;
        desk_state_locked(desk, BUSY, service);
        // Copy the family so we can work without holding the semaphore.
        mine = *f;
        unlock();

        // Serve without the lock so the other counters keep working at the same time.
        // A stop does not interrupt this: an accepted family is always finished.
        nap_ms(service);
        reason = check_family(&mine);

        // Lock while assigning registration numbers, writing to the file and updating
        // the statistics, so other counters cannot interfere and the numbers in shared
        // memory always match the file.
        lock();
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
        // Clear the ticket and publish the next state together.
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

        // Sleep in short steps without the lock, so a stop ends the rest early.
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

    // We arrive here holding the lock, after the simulation has stopped.
    desk_state_locked(desk, STOPPED, 0);
    unlock();
    return 0;
}
