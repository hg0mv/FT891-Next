/* DX-cluster kliens: telnetes kapcsolat, a "DX de" sorok spotként tárolva */
#include "ft891ctl.h"
#include "net.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SPOT_MAX 300
#define SPOT_AGE (30 * 60)     /* ennyi másodpercig él egy spot */

typedef struct { long long hz; char call[16], de[16], info[48]; time_t t; } spot_t;

static pthread_mutex_t D = PTHREAD_MUTEX_INITIALIZER;
static spot_t SP[SPOT_MAX];
static int spn;
static unsigned seq;
static char status[160];
static pthread_t th;
static int started;
static _Atomic int restart;

static void set_status(const char *s) {
    pthread_mutex_lock(&D);
    if (strcmp(status, s)) { snprintf(status, sizeof status, "%s", s); seq++; }
    pthread_mutex_unlock(&D);
}

unsigned dx_seq(void) { pthread_mutex_lock(&D); unsigned v = seq; pthread_mutex_unlock(&D); return v; }
void dx_status(char *out, size_t cap) { pthread_mutex_lock(&D); snprintf(out, cap, "%s", status); pthread_mutex_unlock(&D); }
void dx_restart(void) { restart = 1; }

static void expire_locked(time_t now) {
    int k = 0;
    for (int i = 0; i < spn; i++)
        if (now - SP[i].t < SPOT_AGE) SP[k++] = SP[i];
    if (k != spn) { spn = k; seq++; }
}

/* "DX de HA5XX-#:    14025.0  DL1ABC       CQ CQ 22 dB 25 WPM          1834Z" */
static void parse_spot(const char *l) {
    char de[32], call[32];
    double khz;
    int off = 0;
    if (strncmp(l, "DX de ", 6)) return;
    if (sscanf(l + 6, "%31[^:]: %lf %31s %n", de, &khz, call, &off) < 3 || khz < 100 || khz > 500000) return;
    char info[64] = "";
    if (off) snprintf(info, sizeof info, "%s", l + 6 + off);
    /* a sor végi időt (1834Z) és a lokátort levágjuk */
    size_t n = strlen(info);
    while (n && isspace((unsigned char)info[n - 1])) info[--n] = 0;
    /* a végén lehet lokátor (JO60), előtte az idő (1834Z) */
    char *sp = strrchr(info, ' ');
    if (sp && strlen(sp + 1) >= 4 && strlen(sp + 1) <= 6 && isalpha((unsigned char)sp[1]) && isalpha((unsigned char)sp[2]) &&
        isdigit((unsigned char)sp[3]) && isdigit((unsigned char)sp[4]) && sp[-1] == 'Z') { *sp = 0; n = strlen(info); }
    while (n && isspace((unsigned char)info[n - 1])) info[--n] = 0;
    if (n >= 5 && info[n - 1] == 'Z' && isdigit((unsigned char)info[n - 2])) { n -= 5; info[n] = 0; }
    while (n && isspace((unsigned char)info[n - 1])) info[--n] = 0;
    for (char *p = info; *p; p++) if (*p == '"' || *p == '\\' || (unsigned char)*p < 32) *p = ' ';
    for (char *p = call; *p; p++) if (!isalnum((unsigned char)*p) && *p != '/') { *p = 0; break; }
    for (char *p = de; *p; p++) if (!isalnum((unsigned char)*p) && !strchr("/-#", *p)) { *p = 0; break; }
    if (!call[0]) return;
    long long hz = (long long)(khz * 1000.0 + 0.5);
    time_t now = time(NULL);
    pthread_mutex_lock(&D);
    expire_locked(now);
    int at = -1;
    for (int i = 0; i < spn; i++)       /* ugyanaz az állomás ugyanott: frissítjük */
        if (!strcmp(SP[i].call, call) && llabs(SP[i].hz - hz) < 1000) { at = i; break; }
    if (at < 0) {
        if (spn == SPOT_MAX) { memmove(SP, SP + 1, sizeof SP[0] * (SPOT_MAX - 1)); spn--; }
        at = spn++;
    }
    spot_t *s = &SP[at];
    s->hz = hz;
    s->t = now;
    snprintf(s->call, sizeof s->call, "%.15s", call);
    snprintf(s->de, sizeof s->de, "%.15s", de);
    snprintf(s->info, sizeof s->info, "%s", info);
    seq++;
    pthread_mutex_unlock(&D);
}

void dx_json(sb_t *b) {
    time_t now = time(NULL);
    pthread_mutex_lock(&D);
    expire_locked(now);
    sb_add(b, "{\"status\":\"%s\",\"spots\":[", status);
    for (int i = 0; i < spn; i++)
        sb_add(b, "%s{\"f\":%lld,\"c\":\"%s\",\"d\":\"%s\",\"i\":\"%s\",\"a\":%lld}", i ? "," : "",
               SP[i].hz, SP[i].call, SP[i].de, SP[i].info, (long long)(now - SP[i].t));
    sb_add(b, "]}");
    pthread_mutex_unlock(&D);
}

/* Megszakítható várakozás: leállításkor vagy új beállításnál azonnal kilép */
static int wait_s(int sec) {
    for (int i = 0; i < sec * 10; i++) {
        if (g_stop || restart) return -1;
        sleep_ms(100);
    }
    return 0;
}

static int dial(const char *host, const char *port) {
    struct addrinfo h, *ai = NULL;
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &h, &ai) || !ai) return -1;
    int s = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { freeaddrinfo(ai); return -1; }
    sock_nonblock(s, 1);
    connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen);
    freeaddrinfo(ai);
    struct pollfd p = {s, POLLOUT, 0};
    int err = 0;
    socklen_t el = sizeof err;
    for (int i = 0; i < 100; i++) {          /* legfeljebb 10 mp */
        if (g_stop || restart) { sock_close(s); return -1; }
        p.revents = 0;
        if (sock_poll(&p, 1, 100) > 0) break;
    }
    if (!(p.revents & POLLOUT) || getsockopt(s, SOL_SOCKET, SO_ERROR, (void *)&err, &el) || err) {
        sock_close(s);
        return -1;
    }
    return s;
}

static void *dx_main(void *arg) {
    (void)arg;
    while (!g_stop) {
        restart = 0;
        char host[128], call[16];
        pthread_mutex_lock(&g_cfg_mx);
        int on = g_cfg.cluster_on;
        snprintf(host, sizeof host, "%s", g_cfg.cluster);
        snprintf(call, sizeof call, "%s", g_cfg.call);
        pthread_mutex_unlock(&g_cfg_mx);
        if (!on || !call[0] || !host[0]) {
            set_status(!on ? TR("Kikapcsolva", "Off") : TR("Add meg a hívójeledet és a cluster címét.", "Enter your callsign and the cluster address."));
            while (!g_stop && !restart) sleep_ms(200);
            continue;
        }
        char port[16] = "23", *c = strrchr(host, ':');
        if (c) { snprintf(port, sizeof port, "%s", c + 1); *c = 0; }
        char m[200];
        snprintf(m, sizeof m, TR("Kapcsolódás: %s", "Connecting: %s"), host);
        utf8_trim(m);
        set_status(m);
        int s = dial(host, port);
        if (s < 0) {
            if (g_stop || restart) continue;
            snprintf(m, sizeof m, TR("Nem érhető el: %s, újra 30 mp múlva", "Not reachable: %s, retrying in 30 s"), host);
            utf8_trim(m);
            set_status(m);
            log_msg("DX cluster: %s", m);
            wait_s(30);
            continue;
        }
        char buf[2048];
        size_t bn = 0;
        int logged = 0, shown = 0;
        long long since = now_ms();
        while (!g_stop && !restart) {
            struct pollfd p = {s, POLLIN, 0};
            int r = sock_poll(&p, 1, 500);
            if (r < 0) break;
            if (r == 0) {
                /* ha 5 mp alatt nem jött bejelentkezési kérdés, akkor is elküldjük a hívójelet */
                if (!logged && now_ms() - since > 5000) {
                    char l[24];
                    int n = snprintf(l, sizeof l, "%s\r\n", call);
                    send(s, l, n, MSG_NOSIGNAL);
                    logged = 1;
                }
                continue;
            }
            int n = (int)recv(s, buf + bn, (int)(sizeof buf - 1 - bn), 0);
            if (n <= 0) break;
            bn += (size_t)n;
            buf[bn] = 0;
            /* telnet-vezérlőbájtok (IAC) kihagyása */
            size_t k = 0;
            for (size_t i = 0; i < bn; i++) {
                if ((unsigned char)buf[i] == 255 && i + 2 < bn) { i += 2; continue; }
                if ((unsigned char)buf[i] == 255) break;
                buf[k++] = buf[i];
            }
            bn = k;
            buf[bn] = 0;
            if (!logged) {
                char low[sizeof buf];
                for (size_t i = 0; i <= bn; i++) low[i] = (char)tolower((unsigned char)buf[i]);
                if (strstr(low, "login") || strstr(low, "call") || strstr(low, "please enter")) {
                    char l[24];
                    int ln = snprintf(l, sizeof l, "%s\r\n", call);
                    send(s, l, ln, MSG_NOSIGNAL);
                    logged = 1;
                    snprintf(m, sizeof m, TR("Kapcsolódva: %s", "Connected: %s"), host);
                    utf8_trim(m);
                    set_status(m);
                    log_msg("DX cluster: %s", m);
                    shown = 1;
                }
            }
            char *line = buf, *nl;
            while ((nl = memchr(line, '\n', bn - (size_t)(line - buf)))) {
                *nl = 0;
                if (nl > line && nl[-1] == '\r') nl[-1] = 0;
                char *dx = strstr(line, "DX de ");   /* a sor elején lehet a bejelentkezési kérdés maradéka */
                if (dx) {
                    if (!logged) logged = 1;
                    parse_spot(dx);
                    if (!shown) {
                        snprintf(m, sizeof m, TR("Kapcsolódva: %s", "Connected: %s"), host);
                        utf8_trim(m);
                        set_status(m);
                        shown = 1;
                    }
                }
                line = nl + 1;
            }
            size_t rest = bn - (size_t)(line - buf);
            if (rest > 1500) rest = 0;            /* túl hosszú sor: eldobjuk */
            memmove(buf, line, rest);
            bn = rest;
        }
        sock_close(s);
        if (g_stop || restart) continue;
        snprintf(m, sizeof m, TR("A kapcsolat megszakadt (%s), újra 30 mp múlva", "Connection lost (%s), retrying in 30 s"), host);
        utf8_trim(m);
        set_status(m);
        log_msg("DX cluster: %s", m);
        wait_s(30);
    }
    return NULL;
}

void dx_start(void) {
    if (!pthread_create(&th, NULL, dx_main, NULL)) started = 1;
}

void dx_stop(void) {
    if (started) pthread_join(th, NULL);
}
