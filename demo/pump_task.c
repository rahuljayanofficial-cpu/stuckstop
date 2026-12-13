/*
 * pump_task: one safety process of a simulated infusion pump, supervised by
 * stuckstop. Installed as pump_dosing, pump_alarm and pump_display; the role
 * comes from the program name.
 *
 *   dosing   every 250 ms: 1 line pressure read, 2 dose computed, 3 motor commanded
 *   alarm    every 100 ms: 1 alarm line read, 2 buzzer driven
 *   display  every 500 ms: 1 state gathered, 2 status page served on port 8080
 *
 * Faults on demand, for the tests and the demo:
 *   touch /dev/shmem/pd_stall_<role>  the loop hangs; a heartbeat thread keeps saying "alive"
 *   touch /dev/shmem/pd_crash_<role>  the process crashes
 *   touch /dev/shmem/pd_fault_<role>  every start fails: a restart that cannot succeed
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "stuckstop.h"

struct role { const char *name; unsigned period_ms, deadline_ms, checkpoints; };
static const struct role roles[] = {
    { "dosing",  250, 1000, 3 },
    { "alarm",   100,  500, 2 },
    { "display", 500, 2000, 2 },
};

static int fd, listener = -1;
static struct timespec period;
static struct pd_pump_io *pump;
static char json[8192];

static int fault(const char *kind, const char *role)
{
    char f[64];

    snprintf(f, sizeof f, "/dev/shmem/pd_%s_%s", kind, role);
    if (access(f, F_OK) != 0)
        return 0;
    if (strcmp(kind, "fault") != 0)
        unlink(f);   /* stall and crash are one-shot */
    return 1;
}

/* The classic trap: a timer thread that reports "alive" whatever the loop is doing. */
static void *heartbeat(void *arg)
{
    unsigned cycle = *(unsigned *)arg;

    for (;;) {
        pd_checkpoint(fd, ++cycle, 1);
        nanosleep(&period, NULL);
    }
    return NULL;
}

static void stall(const char *role, unsigned cycle)
{
    pthread_t t;
    sem_t never;
    static unsigned at;

    at = cycle;
    printf("%s: cycle %u: waiting for a sensor that never answers; heartbeat thread keeps running\n", role, cycle);
    fflush(stdout);
    sem_init(&never, 0, 0);
    pthread_create(&t, NULL, heartbeat, &at);
    sem_wait(&never);
}

/* ---- display: the status page ---- */
static const char page[] =
"<!doctype html><html><head><meta charset=\"utf-8\"><title>StuckStop</title><style>"
"body{background:#0e141b;color:#e6edf3;font:16px/1.4 system-ui,sans-serif;margin:28px}"
"h1{font-size:22px;margin:0 0 18px}.row{display:flex;gap:14px;flex-wrap:wrap;margin-bottom:12px}"
".card{background:#18222d;border-radius:12px;padding:14px 18px;min-width:190px}"
".lbl{color:#8b98a5;font-size:13px;text-transform:uppercase;letter-spacing:.05em}"
".big{font-size:30px;font-weight:700;margin-top:4px}.ok{color:#3fb950}.bad{color:#ff5c57}.warn{color:#e3b341}"
"#reason{font-size:18px;margin:6px 0 14px;min-height:26px;color:#ffb4b0}"
"pre{background:#0a1016;border:1px solid #233140;border-radius:10px;padding:14px;"
"font:13px/1.45 ui-monospace,Consolas,monospace;white-space:pre-wrap}</style></head><body>"
"<h1>Simulated infusion pump on QNX 8.0 &middot; StuckStop</h1><div class=\"row\">"
"<div class=\"card\"><div class=\"lbl\">Motor</div><div class=\"big\" id=\"motor\">&ndash;</div></div>"
"<div class=\"card\"><div class=\"lbl\">Alarm</div><div class=\"big\" id=\"alarm\">&ndash;</div></div>"
"<div class=\"card\"><div class=\"lbl\">Delivered</div><div class=\"big\" id=\"ml\">&ndash;</div></div>"
"<div class=\"card\"><div class=\"lbl\">Hardware watchdog</div><div class=\"big\" id=\"wd\">&ndash;</div></div>"
"</div><div id=\"reason\"></div><pre id=\"text\">waiting for the pump's display process...</pre><script>"
"function set(i,t,c){var e=document.getElementById(i);e.textContent=t;e.className='big '+c}"
"async function tick(){try{var r=await fetch('/s',{cache:'no-store'});var s=await r.json();"
"set('motor',s.motor?'RUNNING':'STOPPED',s.motor?'ok':'bad');"
"set('alarm',s.alarm?'SOUNDING':'off',s.alarm?'bad':'ok');"
"set('ml',s.delivered_ml.toFixed(2)+' ml','');set('wd',s.feeding?'FED':'NOT FED',s.feeding?'ok':'bad');"
"document.getElementById('reason').textContent=s.reason?('Safe state: '+s.reason+"
"(s.alarm?' \\u2014 waiting for the operator to acknowledge':'')):'';"
"document.getElementById('text').textContent=s.text}"
"catch(e){set('motor','\\u2014','warn');set('alarm','\\u2014','warn');set('ml','\\u2014','warn');set('wd','NO ANSWER','warn');document.getElementById('reason').textContent="
"'The display process is not answering: it is restarting, or the machine is resetting'}}"
"setInterval(tick,500);tick()</script></body></html>";

static size_t esc(char *out, size_t n, const char *in)
{
    size_t k = 0;

    for (; *in && k + 7 < n; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') { out[k++] = '\\'; out[k++] = (char)ch; }
        else if (ch == '\n') { out[k++] = '\\'; out[k++] = 'n'; }
        else if (ch < 0x20) k += (size_t)snprintf(out + k, n - k, "\\u%04x", ch);
        else out[k++] = (char)ch;
    }
    out[k] = '\0';
    return k;
}

static void gather(void)
{
    static char text[6144], etext[7000], ereason[160];
    struct pd_status st;
    int sfd = open(getenv("STUCKSTOP_PATH") ? getenv("STUCKSTOP_PATH") : PD_PATH, O_RDONLY);
    ssize_t n = 0, got;

    memset(&st, 0, sizeof st);
    if (sfd >= 0) {
        while ((got = read(sfd, text + n, sizeof text - 1 - (size_t)n)) > 0)
            n += got;
        close(sfd);
    }
    text[n > 0 ? n : 0] = '\0';
    pd_status(fd, &st);
    esc(etext, sizeof etext, text);
    esc(ereason, sizeof ereason, pump ? pump->reason : "");
    snprintf(json, sizeof json,
             "{\"motor\":%d,\"alarm\":%d,\"delivered_ml\":%.2f,\"feeding\":%u,\"reason\":\"%s\",\"text\":\"%s\"}",
             pump ? (int)(pump->motor_on && pump->motor_enable) : 0, pump ? (int)pump->alarm : 0,
             pump ? pump->delivered_ul / 1000.0 : 0.0, st.feeding, ereason, etext);
}

static void reply(int c, const char *type, const char *body)
{
    char head[160];
    int hl = snprintf(head, sizeof head, "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nCache-Control: no-store\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n", type, strlen(body));

    (void)!write(c, head, (size_t)hl);
    (void)!write(c, body, strlen(body));
}

static void serve(void)
{
    for (int i = 0; i < 4; i++) {
        struct timeval tv = { 0, 200000 };
        char req[256] = "";
        int c = accept(listener, NULL, NULL);

        if (c < 0)
            return;
        fcntl(c, F_SETFL, 0);
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        (void)!read(c, req, sizeof req - 1);
        if (strncmp(req, "GET /s", 6) == 0)
            reply(c, "application/json", json);
        else
            reply(c, "text/html; charset=utf-8", page);
        close(c);
    }
}

static void listen_web(void)
{
    struct sockaddr_in a;
    int one = 1;

    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(PD_WEB_PORT);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (listener < 0 || bind(listener, (struct sockaddr *)&a, sizeof a) != 0 || listen(listener, 8) != 0) {
        perror("display: port 8080");
        exit(1);
    }
    fcntl(listener, F_SETFL, O_NONBLOCK);
}

int main(int argc, char *argv[])
{
    const char *base = basename(argv[0]);
    const struct role *r = NULL;
    double delivered_ml = 0.0;
    unsigned cycle;

    for (size_t i = 0; i < sizeof roles / sizeof roles[0]; i++)
        if (strstr(base, roles[i].name) != NULL || (argc > 1 && strcmp(argv[1], roles[i].name) == 0))
            r = &roles[i];
    if (r == NULL) {
        fprintf(stderr, "pump_task: install as pump_dosing, pump_alarm or pump_display\n");
        return 2;
    }
    if (fault("fault", r->name)) {
        fprintf(stderr, "%s: cannot start (injected start failure)\n", r->name);
        return 1;
    }
    period.tv_sec = r->period_ms / 1000;
    period.tv_nsec = (long)(r->period_ms % 1000) * 1000000L;
    for (int tries = 0; (fd = pd_register(r->name, r->period_ms, r->deadline_ms, r->checkpoints)) < 0; tries++) {
        if (tries == 50) {
            fprintf(stderr, "%s: cannot register with stuckstop: %s\n", r->name, strerror(errno));
            return 1;
        }
        nanosleep(&(struct timespec){ 0, 100000000L }, NULL);
    }
    pump = pd_pump_io();
    if (pump != NULL && strcmp(r->name, "dosing") == 0)
        delivered_ml = pump->delivered_ul / 1000.0;    /* carry on from the last dose after a restart */
    if (strcmp(r->name, "display") == 0)
        listen_web();
    printf("%s: registered (pid %d), period %u ms, deadline %u ms, %u checkpoints\n",
           r->name, getpid(), r->period_ms, r->deadline_ms, r->checkpoints);
    fflush(stdout);

    for (cycle = 1;; cycle++) {
        pd_checkpoint(fd, cycle, 1);
        if (strcmp(r->name, "display") == 0)
            gather();
        pd_checkpoint(fd, cycle, 2);
        if (fault("stall", r->name))
            stall(r->name, cycle);
        if (fault("crash", r->name)) {
            printf("%s: cycle %u: crashing\n", r->name, cycle);
            fflush(stdout);
            abort();
        }
        if (strcmp(r->name, "dosing") == 0) {
            if (pump != NULL) {
                pump->motor_on = pump->motor_enable ? 1 : 0;
                if (pump->motor_on)
                    delivered_ml += 120.0 * r->period_ms / 3600000.0;   /* 120 ml/h */
                pump->delivered_ul = (uint32_t)(delivered_ml * 1000.0);
            }
            pd_checkpoint(fd, cycle, 3);
        } else if (strcmp(r->name, "alarm") == 0) {
            if (pump != NULL && pump->alarm && cycle % 10 == 0) {
                printf("alarm: SOUNDING (%s)\n", pump->reason);
                fflush(stdout);
            }
        } else {
            serve();
        }
        nanosleep(&period, NULL);
    }
}
