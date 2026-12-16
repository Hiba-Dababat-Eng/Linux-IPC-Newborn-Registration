/* ===== Member 4: OpenGL viewer =====
 * Draws the civil status department while the simulation runs.
 * Rule from common.h: copy the shared state quickly under the semaphore,
 * then draw from the private copy without holding the lock.
 */
#define _GNU_SOURCE
#include "common.h"
#include <GL/freeglut.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Virtual drawing area; the window is scaled to fit it. */
#define W 1200.0f
#define H 760.0f
#define FRAME_MS 33     /* about 30 frames per second */
#define SHOW_WAIT 30    /* waiting families drawn in the hall */
#define LOG_LINES 9     /* recent events shown in the log */
#define MOVERS 64       /* families walking to the exit at the same time */
#define MOVE_MS 1500    /* time to walk from a counter to the exit */

/* ---------- Private copy of the shared state ---------- */
typedef struct { int ticket, kids; int64_t deadline, changed; } WaitView;
typedef struct { int kids; char last[NAME_LEN]; } ServeView;

typedef struct {
    Config cfg;
    int64_t start, stop_time, now;
    StopReason halt;
    int done, stop_desk;
    int arrived, births, registered, walkouts, rejected, cancelled;
    int waiting, shown;
    Desk desk[MAX_DESKS];
    ServeView serve[MAX_DESKS];   /* family at each busy counter */
    WaitView wait[SHOW_WAIT];     /* first waiting families, in ticket order */
} View;

/* A family walking to the exit after leaving (happy or unhappy). */
typedef enum { HAPPY, UNHAPPY, REFUSED, SENT_HOME } Mood;
typedef struct { int active, ticket, kids; Mood mood; float x0, y0; int64_t t0; } Mover;

static View v;
static uint64_t next_event;  /* next event sequence number to read */
static int scan_from;        /* families before this index are no longer WAITING */
static Mover movers[MOVERS];
static int next_mover;
static char log_text[LOG_LINES][112];
static int log_count;
static int win_w = 1200, win_h = 760;

static const char *reason_text[] = {"running", "time limit reached",
    "registered babies limit", "unhappy parents limit",
    "counter babies limit", "interrupted / window closed", "failure"};

/* ---------- Layout ---------- */
#define HALL_X 20.0f
#define HALL_Y 200.0f
#define HALL_W 410.0f
#define HALL_H 500.0f
#define DESK_X 450.0f
#define DESK_Y 330.0f
#define DESK_W 640.0f
#define DESK_H 370.0f
#define EXIT_X 1110.0f
#define EXIT_Y 205.0f

static int grid_cols(int n)
{
    if (n <= 4) return n;
    if (n <= 8) return 4;
    return (int)ceil(sqrt(n * 2.0));
}

/* Rectangle of counter i inside the counters area. */
static void desk_rect(int i, float *x, float *y, float *w, float *h)
{
    int n = v.cfg.counters, cols = grid_cols(n), rows = (n + cols - 1) / cols;
    float cw = DESK_W / cols, ch = (DESK_H - 30) / rows;
    int r = i / cols, c = i % cols;
    *w = cw - 14;
    *h = fminf(ch * 0.68f, 165);   /* leave room below for the served family */
    *x = DESK_X + c * cw + 7;
    *y = DESK_Y + (DESK_H - 30) - r * ch - 6 - *h;
}

/* ---------- Drawing helpers ---------- */
static void color(float r, float g, float b, float a) { glColor4f(r, g, b, a); }

static void rect(float x, float y, float w, float h)
{
    glBegin(GL_QUADS);
    glVertex2f(x, y); glVertex2f(x + w, y);
    glVertex2f(x + w, y + h); glVertex2f(x, y + h);
    glEnd();
}

static void frame(float x, float y, float w, float h, float width)
{
    glLineWidth(width);
    glBegin(GL_LINE_LOOP);
    glVertex2f(x, y); glVertex2f(x + w, y);
    glVertex2f(x + w, y + h); glVertex2f(x, y + h);
    glEnd();
    glLineWidth(1);
}

static void circle(float cx, float cy, float r)
{
    glBegin(GL_TRIANGLE_FAN);
    glVertex2f(cx, cy);
    for (int i = 0; i <= 24; ++i) {
        float a = i * 2.0f * (float)M_PI / 24;
        glVertex2f(cx + r * cosf(a), cy + r * sinf(a));
    }
    glEnd();
}

static int text_width(void *font, const char *s)
{
    int w = 0;
    for (; *s; ++s) w += glutBitmapWidth(font, *s);
    return w;
}

/* Text width is in pixels; convert it to virtual units. */
static float text_units(void *font, const char *s)
{
    float scale = fminf(win_w / W, win_h / H);
    return text_width(font, s) / (scale > 0 ? scale : 1);
}

static void text(float x, float y, void *font, const char *s)
{
    glRasterPos2f(x, y);
    for (; *s; ++s) glutBitmapCharacter(font, *s);
}

static void text_center(float cx, float y, void *font, const char *s)
{
    text(cx - text_units(font, s) / 2, y, font, s);
}

/* Horizontal progress bar: frac in [0,1]. */
static void bar(float x, float y, float w, float h, float frac,
                float r, float g, float b)
{
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    color(0.90f, 0.91f, 0.93f, 1); rect(x, y, w, h);
    color(r, g, b, 1);             rect(x, y, w * frac, h);
    color(0.55f, 0.57f, 0.60f, 1); frame(x, y, w, h, 1);
}

/* A parent (big circle) with one small circle per baby. */
static void family(float x, float y, int kids, float s, float r, float g, float b, float a)
{
    color(r, g, b, a);
    circle(x, y + 14 * s, 7 * s);      /* head */
    rect(x - 7 * s, y - 4 * s, 14 * s, 12 * s); /* body */
    color(0.98f, 0.73f, 0.80f, a);
    for (int k = 0; k < kids; ++k)
        circle(x + (12 + 8 * k) * s, y + 2 * s, 3.5f * s);
}

/* ---------- Events and log ---------- */
static void add_log(const char *line)
{
    if (log_count == LOG_LINES) {
        memmove(log_text[0], log_text[1], sizeof log_text[0] * (LOG_LINES - 1));
        --log_count;
    }
    snprintf(log_text[log_count++], sizeof log_text[0], "%s", line);
}

static void add_mover(int ticket, int kids, Mood mood, float x, float y, int64_t when)
{
    movers[next_mover] = (Mover){1, ticket, kids, mood, x, y, when};
    next_mover = (next_mover + 1) % MOVERS;
}

/* Turn one shared event into a log line and, for departures, an animation. */
static void handle_event(Event e, int kids)
{
    char line[112];
    float t = (e.when - v.start) / 1000.0f;
    float hall_x = HALL_X + HALL_W - 30, hall_y = HALL_Y + 250 - (e.ticket % 8) * 20;
    float dx = 0, dy = 0, dw = 0, dh = 0;
    if (e.desk >= 0 && e.desk < v.cfg.counters) desk_rect(e.desk, &dx, &dy, &dw, &dh);

    switch (e.state) {
    case WAITING:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d arrived with %d baby(ies)", t, e.ticket, kids);
        break;
    case SERVING:
        snprintf(line, sizeof line, "%6.1fs  Counter %d calls ticket #%d", t, e.desk + 1, e.ticket);
        break;
    case REGISTERED:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d: %d baby(ies) registered at counter %d",
                 t, e.ticket, kids, e.desk + 1);
        add_mover(e.ticket, kids, HAPPY, dx + dw / 2, dy - 25, e.when);
        break;
    case REJECTED:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d rejected at counter %d (invalid data)",
                 t, e.ticket, e.desk + 1);
        add_mover(e.ticket, kids, REFUSED, dx + dw / 2, dy - 25, e.when);
        break;
    case ABSENT:
    case SKIPPED:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d waited too long and left unhappy", t, e.ticket);
        add_mover(e.ticket, kids, UNHAPPY, hall_x, hall_y, e.when);
        break;
    case CANCELLED:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d sent home (department closing)", t, e.ticket);
        add_mover(e.ticket, kids, SENT_HOME, hall_x, hall_y, e.when);
        break;
    default:
        return;
    }
    add_log(line);
}

/* ---------- Snapshot: the only place that touches shared memory ---------- */
static void snapshot(void)
{
    static Event fresh[EVENT_CAP];
    static int fresh_kids[EVENT_CAP];
    int nfresh = 0;

    lock();
    v.cfg = hub->cfg;
    v.start = hub->start;
    v.stop_time = hub->stop_time;
    v.halt = hub->halt;
    v.done = hub->done;
    v.stop_desk = hub->stop_desk;
    v.arrived = hub->arrived;
    v.births = hub->births;
    v.registered = hub->registered;
    v.walkouts = hub->walkouts;
    v.rejected = hub->rejected;
    v.cancelled = hub->cancelled;
    for (int i = 0; i < v.cfg.counters; ++i) {
        v.desk[i] = hub->desk[i];
        int t = hub->desk[i].ticket;
        if (t > 0) {
            v.serve[i].kids = hub->fam[t - 1].kids;
            memcpy(v.serve[i].last, hub->fam[t - 1].last, NAME_LEN);
        }
    }
    /* A family never returns to WAITING, so the scan start only moves forward. */
    while (scan_from < hub->arrived && hub->fam[scan_from].state != WAITING) ++scan_from;
    v.waiting = v.shown = 0;
    for (int i = scan_from; i < hub->arrived; ++i) {
        Family *f = &hub->fam[i];
        if (f->state != WAITING) continue;
        ++v.waiting;
        if (v.shown < SHOW_WAIT)
            v.wait[v.shown++] = (WaitView){f->ticket, f->kids, f->deadline, f->changed};
    }
    /* Copy new events by sequence number, skipping ones already overwritten. */
    uint64_t count = hub->event_count;
    uint64_t oldest = count > EVENT_CAP ? count - EVENT_CAP : 0;
    if (next_event < oldest) next_event = oldest;
    for (; next_event < count; ++next_event) {
        Event e = hub->events[next_event % EVENT_CAP];
        fresh[nfresh] = e;
        fresh_kids[nfresh++] = hub->fam[e.ticket - 1].kids;
    }
    unlock();

    v.now = now_ms();
    for (int i = 0; i < nfresh; ++i) handle_event(fresh[i], fresh_kids[i]);
}

/* ---------- Scene parts ---------- */
static void draw_title(void)
{
    char s[128];
    color(0.13f, 0.25f, 0.42f, 1); rect(0, 712, W, 48);
    color(1, 1, 1, 1);
    text(20, 730, GLUT_BITMAP_HELVETICA_18, "Civil Status Department - Newborn Registration");

    if (!v.start) snprintf(s, sizeof s, "Initializing...");
    else if (v.halt == RUNNING)
        snprintf(s, sizeof s, "RUNNING   %.1f s / %.0f s",
                 (v.now - v.start) / 1000.0, v.cfg.duration / 1000.0);
    else snprintf(s, sizeof s, "STOPPED at %.1f s", (v.stop_time - v.start) / 1000.0);
    text(W - 20 - text_units(GLUT_BITMAP_HELVETICA_18, s), 730, GLUT_BITMAP_HELVETICA_18, s);
}

static void draw_hall(void)
{
    char s[64];
    color(1, 1, 1, 1);             rect(HALL_X, HALL_Y, HALL_W, HALL_H);
    color(0.70f, 0.72f, 0.76f, 1); frame(HALL_X, HALL_Y, HALL_W, HALL_H, 1.5f);
    color(0.15f, 0.18f, 0.22f, 1);
    snprintf(s, sizeof s, "Waiting hall (%d waiting)", v.waiting);
    text(HALL_X + 12, HALL_Y + HALL_H - 24, GLUT_BITMAP_HELVETICA_18, s);

    /* Ticket machine at the entrance. */
    color(0.13f, 0.25f, 0.42f, 1); rect(HALL_X + 12, HALL_Y + HALL_H - 78, 120, 40);
    color(1, 1, 1, 1);
    text(HALL_X + 22, HALL_Y + HALL_H - 56, GLUT_BITMAP_HELVETICA_12, "TICKETS");
    snprintf(s, sizeof s, "next #%d", v.arrived + 1);
    text(HALL_X + 22, HALL_Y + HALL_H - 71, GLUT_BITMAP_HELVETICA_12, s);
    color(0.35f, 0.37f, 0.40f, 1);
    text(HALL_X + 145, HALL_Y + HALL_H - 64, GLUT_BITMAP_HELVETICA_12,
         "bar = patience left");

    /* Waiting families in ticket order: 5 per row. */
    for (int i = 0; i < v.shown; ++i) {
        WaitView *w = &v.wait[i];
        float x = HALL_X + 30 + (i % 5) * 78, y = HALL_Y + HALL_H - 130 - (i / 5) * 62;
        float left = (float)(w->deadline - v.now) / (v.cfg.patience > 0 ? v.cfg.patience : 1);
        int fresh = v.now - w->changed < 600;   /* just arrived: highlight */
        if (fresh) { color(1.0f, 0.95f, 0.6f, 1); rect(x - 14, y - 22, 72, 58); }
        family(x, y, w->kids, 1, 0.25f, 0.45f, 0.75f, 1);
        color(0.15f, 0.18f, 0.22f, 1);
        snprintf(s, sizeof s, "#%d", w->ticket);
        text(x - 10, y + 26, GLUT_BITMAP_HELVETICA_10, s);
        bar(x - 12, y - 16, 62, 5, left, left > 0.5f ? 0.30f : 0.92f,
            left > 0.5f ? 0.70f : (left > 0.25f ? 0.65f : 0.30f), 0.30f);
    }
    if (v.waiting > v.shown) {
        color(0.35f, 0.37f, 0.40f, 1);
        snprintf(s, sizeof s, "+ %d more waiting", v.waiting - v.shown);
        text(HALL_X + 12, HALL_Y + 10, GLUT_BITMAP_HELVETICA_12, s);
    }
}

static void draw_counter(int i)
{
    static const char *state_text[] = {"AVAILABLE", "SERVING", "RESTING", "STOPPED"};
    static const float fill[][3] = {{0.84f, 0.94f, 0.85f}, {0.80f, 0.87f, 0.98f},
                                    {0.99f, 0.92f, 0.75f}, {0.88f, 0.88f, 0.89f}};
    static const float edge[][3] = {{0.20f, 0.60f, 0.30f}, {0.20f, 0.40f, 0.80f},
                                    {0.85f, 0.60f, 0.10f}, {0.50f, 0.50f, 0.52f}};
    Desk *d = &v.desk[i];
    float x, y, w, h;
    char s[96];
    desk_rect(i, &x, &y, &w, &h);
    int big = w >= 140 && h >= 95;
    void *font = big ? GLUT_BITMAP_HELVETICA_12 : GLUT_BITMAP_HELVETICA_10;
    int st = d->state <= STOPPED ? d->state : STOPPED;

    color(fill[st][0], fill[st][1], fill[st][2], 1); rect(x, y, w, h);
    color(edge[st][0], edge[st][1], edge[st][2], 1); frame(x, y, w, h, 2);
    if (v.stop_desk == i) { color(0.85f, 0.15f, 0.15f, 1); frame(x - 3, y - 3, w + 6, h + 6, 3); }

    /* Clerk behind the counter. */
    color(0.30f, 0.32f, 0.36f, 1);
    circle(x + w - 18, y + h - 16, 7);
    rect(x + w - 26, y + h - 36, 16, 12);

    color(0.12f, 0.14f, 0.18f, 1);
    snprintf(s, sizeof s, "Counter %d", i + 1);
    text(x + 8, y + h - 18, big ? GLUT_BITMAP_HELVETICA_18 : GLUT_BITMAP_HELVETICA_12, s);
    color(edge[st][0], edge[st][1], edge[st][2], 1);
    text(x + 8, y + h - (big ? 36 : 32), font, state_text[st]);

    /* Progress of the current service or rest, from since/until. */
    if ((d->state == BUSY || d->state == RESTING) && d->until > d->since) {
        float frac = (float)(v.now - d->since) / (float)(d->until - d->since);
        float left = (d->until - v.now) / 1000.0f;
        if (big) {
            color(0.12f, 0.14f, 0.18f, 1);
            if (d->state == BUSY)
                snprintf(s, sizeof s, "Ticket #%d  %s (%d)", d->ticket, v.serve[i].last, v.serve[i].kids);
            else snprintf(s, sizeof s, "Back in %.1f s", left > 0 ? left : 0);
            text(x + 8, y + h - 54, font, s);
        }
        bar(x + 8, y + (big ? 30 : 18), w - 16, 7, frac,
            edge[st][0], edge[st][1], edge[st][2]);
    }

    /* Babies registered by this counter against the per-counter limit. */
    color(0.12f, 0.14f, 0.18f, 1);
    snprintf(s, sizeof s, big ? "Babies: %d / %d" : "%d/%d", d->births, v.cfg.desk_limit);
    text(x + 8, y + 8, font, s);

    /* The family being served stands in front of the counter. */
    if (d->state == BUSY && d->ticket > 0)
        family(x + w / 2 - 14, y - 32, v.serve[i].kids, big ? 1 : 0.7f, 0.20f, 0.40f, 0.80f, 1);
}

static void draw_counters(void)
{
    color(0.15f, 0.18f, 0.22f, 1);
    text(DESK_X, DESK_Y + DESK_H - 14, GLUT_BITMAP_HELVETICA_18, "Registration counters");
    for (int i = 0; i < v.cfg.counters; ++i) draw_counter(i);
}

static void draw_exit_and_movers(void)
{
    static const float mood_color[][3] = {{0.18f, 0.62f, 0.30f}, {0.85f, 0.20f, 0.20f},
                                          {0.90f, 0.55f, 0.10f}, {0.55f, 0.55f, 0.58f}};
    static const char *mood_text[] = {":)", ":(", "x", "-"};
    color(0.36f, 0.25f, 0.18f, 1); rect(EXIT_X, EXIT_Y, 70, 110);
    color(0.95f, 0.80f, 0.30f, 1); circle(EXIT_X + 56, EXIT_Y + 52, 4);
    color(0.13f, 0.14f, 0.16f, 1);
    text(EXIT_X + 14, EXIT_Y + 118, GLUT_BITMAP_HELVETICA_12, "EXIT");

    float tx = EXIT_X + 35, ty = EXIT_Y + 40;
    for (int i = 0; i < MOVERS; ++i) {
        Mover *m = &movers[i];
        if (!m->active) continue;
        float t = (float)(v.now - m->t0) / MOVE_MS;
        if (t >= 1) { m->active = 0; continue; }
        if (t < 0) t = 0;
        float x = m->x0 + (tx - m->x0) * t, y = m->y0 + (ty - m->y0) * t, a = 1 - 0.7f * t;
        const float *c = mood_color[m->mood];
        family(x, y, m->kids, 0.9f, c[0], c[1], c[2], a);
        color(c[0], c[1], c[2], a);
        text(x - 4, y + 30, GLUT_BITMAP_HELVETICA_12, mood_text[m->mood]);
    }
}

static void draw_stats(void)
{
    char s[96];
    int busiest = 0;
    for (int i = 0; i < v.cfg.counters; ++i)
        if (v.desk[i].births > busiest) busiest = v.desk[i].births;
    double elapsed = !v.start ? 0 : (v.halt == RUNNING ? v.now : v.stop_time) - v.start;

    color(1, 1, 1, 1);             rect(20, 15, 620, 170);
    color(0.70f, 0.72f, 0.76f, 1); frame(20, 15, 620, 170, 1.5f);
    color(0.15f, 0.18f, 0.22f, 1);
    text(32, 162, GLUT_BITMAP_HELVETICA_18, "Stop conditions");

    struct { const char *name; double value, limit; } rows[] = {
        {"Running time (s)", elapsed / 1000.0, v.cfg.duration / 1000.0},
        {"Registered babies", v.births, v.cfg.birth_limit},
        {"Unhappy parents", v.walkouts, v.cfg.walk_limit},
        {"Busiest counter", busiest, v.cfg.desk_limit},
    };
    StopReason why[] = {TIME_LIMIT, BIRTH_LIMIT, WALK_LIMIT, DESK_LIMIT};
    for (int r = 0; r < 4; ++r) {
        float y = 132 - r * 26;
        int hit = v.halt == why[r];
        color(hit ? 0.80f : 0.15f, hit ? 0.15f : 0.18f, hit ? 0.15f : 0.22f, 1);
        text(32, y, GLUT_BITMAP_HELVETICA_12, rows[r].name);
        float frac = rows[r].limit > 0 ? (float)(rows[r].value / rows[r].limit) : 1;
        bar(170, y - 2, 330, 12, frac, hit ? 0.85f : 0.30f, hit ? 0.25f : 0.55f, hit ? 0.25f : 0.85f);
        snprintf(s, sizeof s, r ? "%.0f / %.0f" : "%.1f / %.0f", rows[r].value, rows[r].limit);
        text(510, y, GLUT_BITMAP_HELVETICA_12, s);
    }
    color(0.15f, 0.18f, 0.22f, 1);
    snprintf(s, sizeof s, "Arrived %d   Registered %d   Rejected %d   Unhappy %d   Sent home %d",
             v.arrived, v.registered, v.rejected, v.walkouts, v.cancelled);
    text(32, 26, GLUT_BITMAP_HELVETICA_12, s);
}

static void draw_log(void)
{
    color(1, 1, 1, 1);             rect(660, 15, 430, 170);
    color(0.70f, 0.72f, 0.76f, 1); frame(660, 15, 430, 170, 1.5f);
    color(0.15f, 0.18f, 0.22f, 1);
    text(672, 162, GLUT_BITMAP_HELVETICA_18, "Recent events");
    for (int i = 0; i < log_count; ++i) {
        color(0.25f, 0.27f, 0.30f, 1);
        text(672, 140 - i * 14, GLUT_BITMAP_HELVETICA_10, log_text[i]);
    }
}

static void draw_final(void)
{
    char s[128];
    float x = DESK_X + 70, y = DESK_Y + 60, w = DESK_W - 140, h = 220;
    color(1, 1, 1, 1);             rect(x, y, w, h);
    color(0.13f, 0.25f, 0.42f, 1); frame(x, y, w, h, 3);
    color(0.13f, 0.25f, 0.42f, 1);
    text_center(x + w / 2, y + h - 36, GLUT_BITMAP_TIMES_ROMAN_24, "Simulation finished");
    color(0.15f, 0.18f, 0.22f, 1);
    snprintf(s, sizeof s, "Reason: %s", reason_text[v.halt]);
    text_center(x + w / 2, y + h - 70, GLUT_BITMAP_HELVETICA_18, s);
    if (v.stop_desk >= 0) {
        snprintf(s, sizeof s, "Triggered by counter %d", v.stop_desk + 1);
        text_center(x + w / 2, y + h - 94, GLUT_BITMAP_HELVETICA_12, s);
    }
    snprintf(s, sizeof s, "%d babies registered for %d families", v.births, v.registered);
    text_center(x + w / 2, y + 100, GLUT_BITMAP_HELVETICA_18, s);
    snprintf(s, sizeof s, "Unhappy: %d   Rejected: %d   Sent home: %d",
             v.walkouts, v.rejected, v.cancelled);
    text_center(x + w / 2, y + 72, GLUT_BITMAP_HELVETICA_12, s);
    color(0.40f, 0.42f, 0.46f, 1);
    text_center(x + w / 2, y + 24, GLUT_BITMAP_HELVETICA_12,
                "Close the window (or press Q / Esc) to exit");
}

/* ---------- GLUT callbacks ---------- */
static void display(void)
{
    glClear(GL_COLOR_BUFFER_BIT);
    draw_title();
    if (!v.start) {
        color(0.15f, 0.18f, 0.22f, 1);
        text_center(W / 2, H / 2, GLUT_BITMAP_HELVETICA_18,
                    "Initializing... waiting for the supervisor to start the clock");
    } else {
        draw_hall();
        draw_counters();
        draw_exit_and_movers();
        draw_stats();
        draw_log();
        if (v.done) draw_final();
    }
    glutSwapBuffers();
}

/* Keep the drawing proportions: scale the virtual area into the window. */
static void reshape(int w, int h)
{
    win_w = w > 0 ? w : 1;
    win_h = h > 0 ? h : 1;
    float scale = fminf(win_w / W, win_h / H);
    int vw = (int)(W * scale), vh = (int)(H * scale);
    glViewport((win_w - vw) / 2, (win_h - vh) / 2, vw, vh);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, W, 0, H, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

static void keyboard(unsigned char key, int x, int y)
{
    (void)x; (void)y;
    if (key == 27 || key == 'q' || key == 'Q') glutLeaveMainLoop();
}

static void timer(int value)
{
    (void)value;
    snapshot();
    glutPostRedisplay();
    glutTimerFunc(FRAME_MS, timer, 0);
}

int viewer_run(void)
{
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
        fputs("viewer: no display found (set DISPLAY or run inside a desktop session)\n", stderr);
        return 1;
    }
    static char name[] = "viewer";
    char *argv[] = {name, NULL};
    int argc = 1;
    glutInit(&argc, argv);
    /* Return from glutMainLoop when the window is closed, instead of exit(). */
    glutSetOption(GLUT_ACTION_ON_WINDOW_CLOSE, GLUT_ACTION_GLUTMAINLOOP_RETURNS);
    glutInitDisplayMode(GLUT_DOUBLE | GLUT_RGBA);
    glutInitWindowSize(win_w, win_h);
    glutCreateWindow("Civil Status Department - Newborn Registration");
    glClearColor(0.95f, 0.96f, 0.97f, 1);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_LINE_SMOOTH);
    glutDisplayFunc(display);
    glutReshapeFunc(reshape);
    glutKeyboardFunc(keyboard);
    snapshot();

    /* Window is ready: the supervisor may now start the simulation clock. */
    lock();
    hub->viewer_ready = 1;
    unlock();

    glutTimerFunc(FRAME_MS, timer, 0);
    glutMainLoop();
    return 0;
}
