// Shared definitions used by every process: the supervisor, the counters and the viewer.
#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define MAX_DESKS 64   // max number of counters
#define MAX_KIDS 4     // max babies in one family
#define NAME_LEN 96    // space for one name (including '\0')
#define EVENT_CAP 256  // how many recent events we keep for the viewer
#define OUTPUT "newly_born.txt" // file where registered babies are written

typedef enum { WAITING, SERVING, ABSENT, SKIPPED, REGISTERED,
               REJECTED, CANCELLED } FamilyState;
typedef enum { AVAILABLE, BUSY, RESTING, STOPPED } DeskState;
typedef enum { RUNNING, TIME_LIMIT, BIRTH_LIMIT, WALK_LIMIT,
               DESK_LIMIT, INTERRUPTED, FAILED } StopReason;

// Values from config.txt. All times are stored in milliseconds.
typedef struct {
    int counters, min_kids, max_kids, birth_limit, walk_limit, desk_limit;
    int64_t min_arrival, max_arrival, min_rest, max_rest;
    int64_t setup, per_baby, patience, duration;
} Config;

typedef struct {
    char first[NAME_LEN], gender; // gender is 'M' or 'F'
    time_t born;
    int regno;  // registration number, set only after the baby is registered
} Baby;

typedef struct {
    int ticket, kids, dad, mom, desk; // dad/mom are national IDs, desk is -1 until a counter takes it
    char last[NAME_LEN], hospital[NAME_LEN];
    int64_t arrival, deadline, changed; // in ms; family leaves after deadline, changed = last state change
    FamilyState state;
    Baby baby[MAX_KIDS];
} Family;

typedef struct {
    pid_t pid;
    DeskState state;
    int ticket, births, skipped; // ticket being served (0 if none), babies registered, tickets skipped
    int64_t since, until;        // when the current state started and when it should end (0 if open-ended)
} Desk;

// One family state change, kept so the viewer can show it in the log.
typedef struct {
    int ticket, desk;
    FamilyState state;
    int64_t when;
} Event;

// Message queue entry: only the ticket number is sent, the family data is in shared memory.
typedef struct { long type; int ticket; } Message;
#define MSG_SIZE (sizeof(int))

// Everything in shared memory. Always lock() before reading or changing it.
typedef struct {
    Config cfg;
    int capacity, arrived, births, registered, walkouts, rejected, cancelled; // capacity = max families that fit

    int reserved_births; // babies accepted by a counter but not registered yet
    int next_reg; // next free registration number

    int done; // all counters have finished
    int viewer_ready; // the window is open, so the clock can start
    int stop_desk; // counter that caused the stop, or -1

    StopReason halt; // RUNNING, or the reason we stopped

    int64_t start, stop_time, finish_time; // start, stop request and finish times (ms)

    Desk desk[MAX_DESKS];

    uint64_t event_count; // total events so far, never reset
    Event events[EVENT_CAP]; // circular buffer of recent events

    Family fam[]; // all families, ticket n is stored at fam[n-1]
} Shared;

extern Shared *hub;  // our attached shared memory
extern int qid, semid; // message queue and semaphore IDs
int64_t now_ms(void);  // monotonic time in ms
void nap_ms(int64_t ms);  // sleep for ms milliseconds
void lock(void);   // take the semaphore before touching shared memory
void unlock(void); // give it back

// Functions ending in _locked must be called while holding the lock.
void stop_locked(StopReason reason);  // ask the simulation to stop
void check_stop_locked(void);    // stop if any end condition is reached

void family_state_locked(Family *f, FamilyState state, int desk);  // change a family's state and log an event
void desk_state_locked(int desk, DeskState state, int64_t duration);  // change a counter's state and timing

int family_init(void); // load names and hospitals
int family_tick(void); // create the next family when its arrival time comes
int counter_run(int desk); // main loop of one registration counter
int viewer_run(void); // open the window and draw until it is closed

#endif
