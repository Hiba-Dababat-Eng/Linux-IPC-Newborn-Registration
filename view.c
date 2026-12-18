// OpenGL viewer that draws the department while the simulation runs.
// Rule: copy the shared state quickly under the semaphore, then draw from
// our private copy without holding the lock.
#define _GNU_SOURCE
#include "common.h"
#include <GL/freeglut.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Size of our virtual drawing area; the window is scaled to fit it.
#define W 1200.0f
#define H 760.0f
#define FRAME_MS 33     // about 30 frames per second
#define SHOW_WAIT 30    // max waiting families drawn in the hall
#define LOG_LINES 9     // lines shown in the event log
#define MOVERS 64       // max families walking to the exit at once
#define MOVE_MS 1500    // walk time to the exit (ms)

// Our private copy of the shared state.
typedef struct { int ticket, kids; int64_t deadline, changed; } WaitView;
typedef struct { int kids; char last[NAME_LEN]; } ServeView;

typedef struct {
    Config cfg;
    int64_t start, stop_time, now;
    StopReason halt;
    int done, stop_desk;
    int arrived, births, reserved_births, registered, walkouts, rejected, cancelled;
    int waiting, shown; // all waiting families / how many we copied to wait[]
    Desk desk[MAX_DESKS];
    ServeView serve[MAX_DESKS];   // family at each busy counter
    WaitView wait[SHOW_WAIT];     // first waiting families, in ticket order
} View;

// A family walking to the exit after it leaves.
typedef enum { HAPPY, UNHAPPY, REFUSED, SENT_HOME } Mood;
typedef struct { int active, ticket, kids; Mood mood; float x0, y0; int64_t t0; } Mover;

static View v;
static uint64_t next_event;  // next event number we have not read yet
static int scan_from;        // families before this index are no longer WAITING
static Mover movers[MOVERS];
static int next_mover;
static char log_text[LOG_LINES][112];
static int log_count;
static int win_w = 1200, win_h = 760; // real window size in pixels

static const char *reason_text[] = {"running", "time limit reached",
    "daily registration limit", "unhappy parents limit",
    "counter babies limit", "interrupted / window closed", "failure"};

// Positions of the main areas in virtual units.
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

// Number of columns used to lay out n counters.
static int grid_cols(int n)
{
    if (n == 1) return 1;
    if (n <= 4) return 2;
    if (n <= 6) return 3;
    if (n <= 8) return 4;
    return (int)ceil(sqrt(n * 2.0));
}

// Position and size of counter i's card. 1-8 counters get wide cards, more
// counters get a compact grid. The family is drawn inside its own card.
static void desk_rect(int i, float *x, float *y, float *w, float *h)
{
    int n = v.cfg.counters, cols = grid_cols(n), rows = (n + cols - 1) / cols;
    float cw = DESK_W / cols, ch = (DESK_H - 30) / rows;
    int r = i / cols, c = i % cols;
    *w = fminf(cw - 12, 310);
    *h = fminf(ch - 10, 180);
    *x = DESK_X + c * cw + (cw - *w) / 2;
    *y = DESK_Y + (DESK_H - 30) - r * ch - 4 - *h;
}

// Small drawing helpers.
static void color(float r, float g, float b, float a) { glColor4f(r, g, b, a); }

// Filled rectangle.
static void rect(float x, float y, float w, float h)
{
    glBegin(GL_QUADS);
    glVertex2f(x, y); glVertex2f(x + w, y);
    glVertex2f(x + w, y + h); glVertex2f(x, y + h);
    glEnd();
}

// Rectangle outline with the given line width.
static void frame(float x, float y, float w, float h, float width)
{
    glLineWidth(width);
    glBegin(GL_LINE_LOOP);
    glVertex2f(x, y); glVertex2f(x + w, y);
    glVertex2f(x + w, y + h); glVertex2f(x, y + h);
    glEnd();
    glLineWidth(1);
}

// Filled circle.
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

// Text width in screen pixels.
static int text_width(void *font, const char *s)
{
    int w = 0;
    for (; *s; ++s) w += glutBitmapWidth(font, *s);
    return w;
}

// Text width converted from pixels to virtual units.
static float text_units(void *font, const char *s)
{
    float scale = fminf(win_w / W, win_h / H);
    return text_width(font, s) / (scale > 0 ? scale : 1);
}

// Draw text starting at (x, y).
static void text(float x, float y, void *font, const char *s)
{
    glRasterPos2f(x, y);
    for (; *s; ++s) glutBitmapCharacter(font, *s);
}

// Draw text centered around cx.
static void text_center(float cx, float y, void *font, const char *s)
{
    text(cx - text_units(font, s) / 2, y, font, s);
}

// Bitmap text does not scale with the window, so cut long labels with "..."
// to fit width w instead of drawing over the next counter.
static void text_fit(float x, float y, float w, void *font, const char *s)
{
    char buf[128];
    snprintf(buf, sizeof buf, "%s", s);
    if (text_units(font, buf) <= w) { text(x, y, font, buf); return; }
    size_t n = strlen(buf);
    while (n > 0) {
        --n;
        if (n + 4 > sizeof buf) continue;
        memcpy(buf + n, "...", 4);
        if (text_units(font, buf) <= w) { text(x, y, font, buf); return; }
    }
}

// Horizontal progress bar, frac is clamped to [0, 1].
static void bar(float x, float y, float w, float h, float frac,
                float r, float g, float b)
{
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    color(0.90f, 0.91f, 0.93f, 1); rect(x, y, w, h);
    color(r, g, b, 1);             rect(x, y, w * frac, h);
    color(0.55f, 0.57f, 0.60f, 1); frame(x, y, w, h, 1);
}

// A parent (head + body) with one small circle per baby.
static void family(float x, float y, int kids, float s, float r, float g, float b, float a)
{
    color(r, g, b, a);
    circle(x, y + 14 * s, 7 * s);      // head
    rect(x - 7 * s, y - 4 * s, 14 * s, 12 * s); // body
    color(0.98f, 0.73f, 0.80f, a);
    for (int k = 0; k < kids; ++k)
        circle(x + (12 + 8 * k) * s, y + 2 * s, 3.5f * s);
}

// Add a line to the event log, dropping the oldest when it is full.
static void add_log(const char *line)
{
    if (log_count == LOG_LINES) {
        memmove(log_text[0], log_text[1], sizeof log_text[0] * (LOG_LINES - 1));
        --log_count;
    }
    snprintf(log_text[log_count++], sizeof log_text[0], "%s", line);
}

// Start an exit animation, reusing the oldest slot when all are taken.
static void add_mover(int ticket, int kids, Mood mood, float x, float y, int64_t when)
{
    movers[next_mover] = (Mover){1, ticket, kids, mood, x, y, when};
    next_mover = (next_mover + 1) % MOVERS;
}

// Turn one event into a log line, and start an exit animation if the family left.
static void handle_event(Event e, int kids)
{
    char line[112];
    double t = (e.when - v.start) / 1000.0;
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
        add_mover(e.ticket, kids, HAPPY, dx + dw / 2, dy + 14, e.when);
        break;
    case REJECTED:
        snprintf(line, sizeof line, "%6.1fs  Ticket #%d rejected at counter %d (invalid data)",
                 t, e.ticket, e.desk + 1);
        add_mover(e.ticket, kids, REFUSED, dx + dw / 2, dy + 14, e.when);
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

// Copy what we need from shared memory. This is the only function in the viewer
// that reads shared memory, and it holds the lock only while copying.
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
    v.reserved_births = hub->reserved_births;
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
    // A family never goes back to WAITING, so scan_from only moves forward.
    while (scan_from < hub->arrived && hub->fam[scan_from].state != WAITING) ++scan_from;
    v.waiting = v.shown = 0;
    for (int i = scan_from; i < hub->arrived; ++i) {
        Family *f = &hub->fam[i];
        if (f->state != WAITING) continue;
        ++v.waiting;
        if (v.shown < SHOW_WAIT)
            v.wait[v.shown++] = (WaitView){f->ticket, f->kids, f->deadline, f->changed};
    }
    // Copy new events. If we fell behind, skip the ones already overwritten.
    uint64_t count = hub->event_count;
    uint64_t oldest = count > EVENT_CAP ? count - EVENT_CAP : 0;
    if (next_event < oldest) next_event = oldest;
    for (; next_event < count; ++next_event) {
        Event e = hub->events[next_event % EVENT_CAP];
        fresh[nfresh] = e;
        fresh_kids[nfresh++] = hub->fam[e.ticket - 1].kids;
    }
    unlock();

    // Handle the events after unlocking so the counters are not kept waiting.
    v.now = now_ms();
    for (int i = 0; i < nfresh; ++i) handle_event(fresh[i], fresh_kids[i]);
}

// Top bar with the title and the simulation clock.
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
    else if (!v.done) snprintf(s, sizeof s, "CLOSING - finishing active families");
    else snprintf(s, sizeof s, "STOPPED at %.1f s", (v.stop_time - v.start) / 1000.0);
    text(W - 20 - text_units(GLUT_BITMAP_HELVETICA_18, s), 730, GLUT_BITMAP_HELVETICA_18, s);
}

// Waiting hall: ticket machine and the waiting families with their patience bars.
static void draw_hall(void)
{
    char s[64];
    color(1, 1, 1, 1);             rect(HALL_X, HALL_Y, HALL_W, HALL_H);
    color(0.70f, 0.72f, 0.76f, 1); frame(HALL_X, HALL_Y, HALL_W, HALL_H, 1.5f);
    color(0.15f, 0.18f, 0.22f, 1);
    snprintf(s, sizeof s, "Waiting hall (%d waiting)", v.waiting);
    text(HALL_X + 12, HALL_Y + HALL_H - 24, GLUT_BITMAP_HELVETICA_18, s);

    // Ticket machine at the entrance.
    color(0.13f, 0.25f, 0.42f, 1); rect(HALL_X + 12, HALL_Y + HALL_H - 78, 120, 40);
    color(1, 1, 1, 1);
    text(HALL_X + 22, HALL_Y + HALL_H - 56, GLUT_BITMAP_HELVETICA_12, "TICKETS");
    snprintf(s, sizeof s, "next #%d", v.arrived + 1);
    text(HALL_X + 22, HALL_Y + HALL_H - 71, GLUT_BITMAP_HELVETICA_12, s);
    color(0.35f, 0.37f, 0.40f, 1);
    text(HALL_X + 145, HALL_Y + HALL_H - 64, GLUT_BITMAP_HELVETICA_12,
         "bar = patience left");

    // Waiting families in ticket order, 5 per row.
    for (int i = 0; i < v.shown; ++i) {
        WaitView *w = &v.wait[i];
        float x = HALL_X + 30 + (i % 5) * 78, y = HALL_Y + HALL_H - 130 - (i / 5) * 62;
        float left = (float)(w->deadline - v.now) / (v.cfg.patience > 0 ? v.cfg.patience : 1);
        int fresh = v.now - w->changed < 600;   // highlight families that just arrived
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

// Front view of a desk: chair, clerk, monitor and countertop. While busy, the
// family stands in front of it.
static void draw_desk_scene(float x, float y, float w, float h,
                            DeskState state, int kids)
{
    float unit = fminf(w, h), cx = x + w * 0.49f;
    float top = y + h * 0.53f;
    color(0.90f, 0.92f, 0.94f, 1); rect(x, y, w, h);
    color(0.83f, 0.86f, 0.89f, 1); rect(x + w * 0.05f, y + h * 0.06f, w * 0.90f, h * 0.31f);

    // The chair is always drawn; the clerk only when not resting or stopped.
    color(0.47f, 0.53f, 0.59f, 1);
    rect(cx - unit * 0.13f, top + unit * 0.02f, unit * 0.26f, unit * 0.27f);
    if (state == AVAILABLE || state == BUSY) {
        color(0.26f, 0.42f, 0.60f, 1);
        rect(cx - unit * 0.115f, top, unit * 0.23f, unit * 0.21f);
        color(0.91f, 0.72f, 0.56f, 1);
        circle(cx, top + unit * 0.27f, unit * 0.085f);
    }

    // Monitor and its stand.
    float mx = x + w * 0.73f, mw = w * 0.19f, mh = unit * 0.17f;
    color(0.24f, 0.29f, 0.35f, 1);
    rect(mx - mw / 2, top + unit * 0.06f, mw, mh);
    color(0.71f, 0.82f, 0.89f, 1);
    rect(mx - mw / 2 + 2, top + unit * 0.06f + 2, fmaxf(mw - 4, 1), fmaxf(mh - 4, 1));
    color(0.24f, 0.29f, 0.35f, 1); rect(mx - 2, top, 4, unit * 0.06f);

    // Front panel and top of the counter in different colors.
    color(0.52f, 0.35f, 0.23f, 1);
    rect(x + w * 0.09f, top - unit * 0.16f, w * 0.82f, unit * 0.16f);
    color(0.73f, 0.55f, 0.37f, 1);
    rect(x + w * 0.05f, top - unit * 0.015f, w * 0.90f, unit * 0.065f);
    color(0.93f, 0.85f, 0.70f, 1);
    rect(cx - unit * 0.08f, top - unit * 0.11f, unit * 0.16f, unit * 0.045f);

    if (state == BUSY && kids > 0) {
        float scale = fminf(1.0f, unit / 112.0f);
        family(cx - (8 + 4 * kids) * scale, y + h * 0.12f, kids,
               scale, 0.22f, 0.43f, 0.71f, 1);
    }
}

// Draw one counter card. The amount of detail depends on how much space it has.
static void draw_counter(int i)
{
    static const char *state_text[] = {"AVAILABLE", "SERVING", "RESTING", "STOPPED"};
    static const char *short_state[] = {"READY", "BUSY", "REST", "CLOSED"};
    static const char *tiny_state[] = {"RDY", "BUSY", "REST", "OFF"};
    static const float edge[][3] = {{0.19f, 0.55f, 0.30f}, {0.19f, 0.43f, 0.77f},
                                    {0.77f, 0.48f, 0.12f}, {0.50f, 0.50f, 0.53f}};
    static const float tint[][3] = {{0.88f, 0.95f, 0.89f}, {0.87f, 0.92f, 0.99f},
                                    {0.99f, 0.94f, 0.81f}, {0.91f, 0.92f, 0.94f}};
    Desk *d = &v.desk[i];
    float x, y, w, h;
    char s[128];
    desk_rect(i, &x, &y, &w, &h);
    int st = d->state <= STOPPED ? d->state : STOPPED;
    int wide = w >= 195 && h >= 120;
    int regular = w >= 125 && h >= 115;
    int kids = st == BUSY ? v.serve[i].kids : 0;
    double left = d->until > v.now ? (d->until - v.now) / 1000.0 : 0.0;
    int timed = (st == BUSY || st == RESTING) && d->until > d->since;
    float frac = timed ? (float)(v.now - d->since) / (float)(d->until - d->since) : 0;
    void *font = GLUT_BITMAP_HELVETICA_12;
    void *small = GLUT_BITMAP_HELVETICA_10;

    color(1, 1, 1, 1); rect(x, y, w, h);
    color(0.70f, 0.74f, 0.78f, 1); frame(x, y, w, h, 1.2f);
    if (v.stop_desk == i) { color(0.85f, 0.15f, 0.15f, 1); frame(x - 2, y - 2, w + 4, h + 4, 2); }
    color(tint[st][0], tint[st][1], tint[st][2], 1);
    rect(x + 1, y + h - 24, w - 2, 23);
    color(edge[st][0], edge[st][1], edge[st][2], 1);
    rect(x + 1, y + h - 24, 3, 23);

    if (wide || regular) {
        const char *status = wide ? state_text[st] : short_state[st];
        float sw = text_units(small, status);
        color(0.12f, 0.17f, 0.23f, 1);
        snprintf(s, sizeof s, "Counter %d", i + 1);
        text_fit(x + 8, y + h - 16, fmaxf(w - sw - 27, 0), font, s);
        color(edge[st][0], edge[st][1], edge[st][2], 1);
        if (sw + 20 <= w) {
            circle(x + w - sw - 14, y + h - 12, 3.4f);
            text(x + w - sw - 8, y + h - 16, small, status);
        }
    } else {
        color(0.12f, 0.17f, 0.23f, 1);
        snprintf(s, sizeof s, "#%d", i + 1);
        text_fit(x + 5, y + h - 9, w - 10, small, s);
        color(edge[st][0], edge[st][1], edge[st][2], 1);
        text_fit(x + 5, y + h - 20, w - 10, small, tiny_state[st]);
    }

    if (wide) {
        float scene_w = fminf(132, w * 0.44f);
        float tx = x + 15 + scene_w, tw = x + w - 8 - tx;
        draw_desk_scene(x + 8, y + 28, scene_w, h - 59, (DeskState)st, kids);
        color(0.12f, 0.17f, 0.23f, 1);
        if (st == BUSY) {
            snprintf(s, sizeof s, "Ticket #%d", d->ticket);
            text_fit(tx, y + h - 43, tw, font, s);
            snprintf(s, sizeof s, "Family: %s", v.serve[i].last);
            text_fit(tx, y + h - 60, tw, font, s);
            snprintf(s, sizeof s, "Babies now: %d", kids);
            text_fit(tx, y + h - 77, tw, font, s);
        } else {
            const char *msg = st == RESTING ? "Employee on break" :
                              st == STOPPED ? "Registration closed" : "Ready for next family";
            text_fit(tx, y + h - 46, tw, font, msg);
            text_fit(tx, y + h - 63, tw, font, "Babies now: 0");
        }
        if (timed) {
            snprintf(s, sizeof s, st == RESTING ? "Back in %.1f s" : "Time left: %.1f s", left);
            text_fit(tx, y + 40, tw, small, s);
            bar(tx, y + 28, tw, 6, frac, edge[st][0], edge[st][1], edge[st][2]);
        }
    } else if (regular) {
        draw_desk_scene(x + 8, y + 65, w - 16, h - 94, (DeskState)st, kids);
        color(0.12f, 0.17f, 0.23f, 1);
        if (st == BUSY) {
            snprintf(s, sizeof s, "#%d | Babies now: %d", d->ticket, kids);
            text_fit(x + 8, y + 51, w - 16, small, s);
            text_fit(x + 8, y + 39, w - 16, small, v.serve[i].last);
        } else {
            text_fit(x + 8, y + 51, w - 16, small, st == RESTING ? "Employee on break" :
                     st == STOPPED ? "Registration closed" : "Ready for next family");
        }
        if (timed) {
            snprintf(s, sizeof s, "%.1f s left", left);
            text_fit(x + 8, y + 29, w - 16, small, s);
            bar(x + 8, y + 22, w - 16, 4, frac, edge[st][0], edge[st][1], edge[st][2]);
        }
    } else {
        // Tiny card when there are many counters: only short labels and a bar.
        color(0.12f, 0.17f, 0.23f, 1);
        snprintf(s, sizeof s, "Now:%d", kids);
        if (h >= 45) text_fit(x + 5, y + h - 31, w - 10, small, s);
        if (timed && h >= 65)
            bar(x + 5, y + 17, w - 10, 5, frac, edge[st][0], edge[st][1], edge[st][2]);
    }

    color(0.12f, 0.17f, 0.23f, 1);
    if (wide || regular) {
        color(0.86f, 0.88f, 0.90f, 1); rect(x + 7, y + 20, w - 14, 1);
        color(0.12f, 0.17f, 0.23f, 1);
        snprintf(s, sizeof s, "Registered: %d / %d", d->births, v.cfg.desk_limit);
        text_fit(x + 8, y + 7, w - 16, wide ? font : small, s);
    } else if (h >= 41) {
        snprintf(s, sizeof s, "R:%d", d->births);
        text_fit(x + 5, y + 4, w - 10, small, s);
    }
}

// Title of the counters area and all counter cards.
static void draw_counters(void)
{
    color(0.15f, 0.18f, 0.22f, 1);
    text(DESK_X, DESK_Y + DESK_H - 14, GLUT_BITMAP_HELVETICA_18, "Registration counters");
    for (int i = 0; i < v.cfg.counters; ++i) draw_counter(i);
}

// Exit door and the families walking to it. Each one fades out on the way.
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

// Stop conditions with progress bars, plus the overall counts.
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
    snprintf(s, sizeof s, "Babies currently registering: %d    Remaining unreserved capacity: %d",
             v.reserved_births, v.cfg.birth_limit - v.births - v.reserved_births);
    text_fit(32, 39, 595, GLUT_BITMAP_HELVETICA_12, s);
    snprintf(s, sizeof s, "Arrived %d   Registered %d   Rejected %d   Unhappy %d   Sent home %d",
             v.arrived, v.registered, v.rejected, v.walkouts, v.cancelled);
    text_fit(32, 23, 595, GLUT_BITMAP_HELVETICA_12, s);
}

// Recent events box.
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

// Final summary shown when the simulation is done.
static void draw_final(void)
{
    char s[128];
    // Drawn below the counter cards so they stay visible.
    float x = DESK_X, y = 196, w = DESK_W, h = 130;
    color(1, 1, 1, 1); rect(x, y, w, h);
    color(0.13f, 0.25f, 0.42f, 1); frame(x, y, w, h, 2);
    color(0.13f, 0.25f, 0.42f, 1);
    text_center(x + w / 2, y + h - 23, GLUT_BITMAP_HELVETICA_18, "Simulation finished");
    color(0.15f, 0.18f, 0.22f, 1);
    if (v.stop_desk >= 0)
        snprintf(s, sizeof s, "Reason: %s (counter %d)", reason_text[v.halt], v.stop_desk + 1);
    else snprintf(s, sizeof s, "Reason: %s", reason_text[v.halt]);
    text_center(x + w / 2, y + h - 43, GLUT_BITMAP_HELVETICA_12, s);
    snprintf(s, sizeof s, "%d babies registered for %d families", v.births, v.registered);
    text_center(x + w / 2, y + h - 64, GLUT_BITMAP_HELVETICA_18, s);
    snprintf(s, sizeof s, "Unhappy: %d   Rejected: %d   Sent home: %d",
             v.walkouts, v.rejected, v.cancelled);
    text_center(x + w / 2, y + h - 82, GLUT_BITMAP_HELVETICA_12, s);
    color(0.40f, 0.42f, 0.45f, 1);
    if (v.halt == BIRTH_LIMIT && v.births < v.cfg.birth_limit)
        text_center(x + w / 2, y + h - 98, GLUT_BITMAP_HELVETICA_10,
                    "Next whole family would exceed the daily limit.");
    text_center(x + w / 2, y + 10, GLUT_BITMAP_HELVETICA_12,
                "Close the window (or press Q / Esc) to exit");
}

// GLUT display callback: draw the whole scene from our copy.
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

// Window resized: scale the virtual area to fit and keep its proportions.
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

static int viewer_closing;

static void close_window(void)
{
    viewer_closing = 1;
}

// Q or Esc closes the viewer.
static void keyboard(unsigned char key, int x, int y)
{
    (void)x; (void)y;
    if (key == 27 || key == 'q' || key == 'Q') {
        viewer_closing = 1;
        glutLeaveMainLoop();
    }
}

// Every frame: take a new snapshot and redraw.
static void timer(int value)
{
    (void)value;
    if (viewer_closing || glutGetWindow() == 0)
        return;

    snapshot();
    glutPostRedisplay();
    glutTimerFunc(FRAME_MS, timer, 0);
}

// Viewer process entry: open the window, tell the supervisor it is ready, and
// run the GLUT loop until the window is closed.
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
    // Return from glutMainLoop when the window closes instead of calling exit(),
    // so we can detach shared memory and exit normally.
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
    glutCloseFunc(close_window);
    snapshot();

    // Window is ready, so the supervisor can start the simulation clock.
    lock();
    hub->viewer_ready = 1;
    unlock();

    glutTimerFunc(FRAME_MS, timer, 0);
    glutMainLoop();
    return 0;
}
