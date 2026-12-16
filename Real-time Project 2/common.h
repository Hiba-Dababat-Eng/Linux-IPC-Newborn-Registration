#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define MAX_DESKS 64
#define MAX_KIDS 4
#define NAME_LEN 96
#define EVENT_CAP 256
#define OUTPUT "newly born.txt"

typedef enum { WAITING, SERVING, ABSENT, SKIPPED, REGISTERED,
               REJECTED, CANCELLED } FamilyState;
typedef enum { AVAILABLE, BUSY, RESTING, STOPPED } DeskState;
typedef enum { RUNNING, TIME_LIMIT, BIRTH_LIMIT, WALK_LIMIT,
               DESK_LIMIT, INTERRUPTED, FAILED } StopReason;

typedef struct {
    int counters, min_kids, max_kids, birth_limit, walk_limit, desk_limit;
    int64_t min_arrival, max_arrival, min_rest, max_rest;
    int64_t setup, per_baby, patience, duration; /* milliseconds */
} Config;

typedef struct {
    char first[NAME_LEN], gender;
    time_t born;
    int regno;
} Baby;

typedef struct {
    int ticket, kids, dad, mom, desk; /* desk is 0-based; -1 before claim */
    char last[NAME_LEN], hospital[NAME_LEN];
    int64_t arrival, deadline, changed; /* monotonic ms; last state change */
    FamilyState state;
    Baby baby[MAX_KIDS];
} Family;

typedef struct {
    pid_t pid;
    DeskState state;
    int ticket, births, skipped; /* ticket 0 means no active ticket */
    int64_t since, until; /* actual phase start, expected end; 0 if untimed */
} Desk;

typedef struct {
    int ticket, desk; /* desk -1 for events without a counter */
    FamilyState state;
    int64_t when; /* monotonic milliseconds */
} Event;

typedef struct { long type; int ticket; } Message; /* type must be positive */
#define MSG_SIZE (sizeof(int))

typedef struct {
    Config cfg;
    int capacity, arrived, births, registered, walkouts, rejected, cancelled;
    int next_reg; /* starts at 1; advance only on successful commit */
    int done, viewer_ready, stop_desk; /* stop_desk is 0-based or -1 */
    StopReason halt;
    int64_t start, stop_time, finish_time; /* finish: all counters collected */
    Desk desk[MAX_DESKS];
    uint64_t event_count; /* total events; newest is events[(event_count-1)%EVENT_CAP] */
    Event events[EVENT_CAP];
    Family fam[]; /* ticket n is fam[n-1]; records never reused */
} Shared;

extern Shared *hub;
extern int qid, semid;
int64_t now_ms(void);
void nap_ms(int64_t ms);
void lock(void);
void unlock(void);
/* Call these only while holding the single semaphore. */
void stop_locked(StopReason reason);
void check_stop_locked(void);
/* State helpers also provide real-time visualization data; caller holds lock. */
void family_state_locked(Family *f, FamilyState state, int desk);
void desk_state_locked(int desk, DeskState state, int64_t duration);
/* Team interfaces: return 0 on success, nonzero on failure.
 * Member 2: generate private data first. With lock held, check_stop_locked(),
 * publish fam[arrived] and send its ticket with IPC_NOWAIT; increment arrived
 * only on success. Set desk = -1 explicitly for each new family. After a successful
 * send, call family_state_locked(f, WAITING, -1) before unlocking. Expire WAITING
 * families once using family_state_locked(f, ABSENT, -1), update walkouts and
 * check_stop_locked().
 * Never publish after halt, exceed capacity, or retry a lost/failed send silently.
 * family_init() runs before hub->start is set; schedule arrivals in family_tick().
 * First arrival no earlier than start; subsequent arrivals >= min_arrival apart.
 * Set every published deadline = arrival + patience (monotonic milliseconds).
 * Stop cancels WAITING records, except already-overdue ones become ABSENT.
 * Member 3: under lock, check_stop_locked() before each nonblocking claim;
 * use now_ms() > deadline, mark SERVING or ABSENT/SKIPPED, count once.
 * Count ABSENT/SKIPPED once; recheck halt before claiming any further ticket.
 * Use family_state_locked() for every state transition (desk index for claim,
 * skip and completion events; -1 for unassigned departures). Set f->desk on
 * successful claim only. Use desk_state_locked() for every desk phase change;
 * pass actual planned service/rest duration in ms, 0 for AVAILABLE/STOPPED.
 * Keep ticket/state/stats changes together under the existing semaphore.
 * Commit file + next_reg + family/desk/global stats under the same lock;
 * Write one newline-terminated record per baby, no header or blank lines.
 * Check complete write (handle partial writes/EINTR), advance counts only on
 * success. Return nonzero on unrecoverable write failure; no fsync required.
 * Do not truncate output. Interrupt long rest by periodically checking halt.
 * call check_stop_locked() after each threshold-changing update. On halt,
 * finish active requests, skip resting, use desk_state_locked(desk, STOPPED, 0) and return.
 * File writers open OUTPUT with O_APPEND, no O_TRUNC or flock; supervisor owns
 * the instance lock. Never write registration records outside the semaphore.
 * Member 4: after OpenGL/window/render setup, set hub->viewer_ready = 1 under
 * lock. Until hub->start != 0 display an initializing screen. Supervisor starts
 * the clock only after readiness; counters wait for start automatically.
 * Copy mutable state with lock, render unlocked. Use now_ms(), changed, since
 * and until for visual interpolation/countdowns; do not invent transitions.
 * Copy recent events by sequence: for a cursor next (initially 0), valid indices
 * are [max(0,event_count-EVENT_CAP), event_count); slot = next % EVENT_CAP.
 * If cursor falls behind, advance to oldest retained event; never block workers.
 * Return on window close. Once done, keep final screen until window close;
 * IPC remains available until viewer exits. Do not modify final statistics.
 * All: avoid nested locks, blocking queue operations and sleeps while locked.
 * Never read mutable fields unlocked. Copy only relevant viewer data under lock.
 * A nonzero role return is fatal; no role should remove IPC or reap siblings.
 */
int family_init(void); /* Member 2: load inputs, private producer setup */
int family_tick(void); /* Member 2: due arrivals/expiry, own locking */
int counter_run(int desk); /* Member 3: claim, serve, commit, rest; own locking */
int viewer_run(void); /* Member 4: snapshot/render; return 0 on window close */

#endif
