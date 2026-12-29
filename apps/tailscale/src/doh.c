#include "doh.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define HEAD_MAX   2048             /* a request's lines */
#define DNS_MAX    4096             /* a question, or an answer */
#define DNS_HEAD   12
#define SERVERS    3                /* resolv.conf's own limit */
#define AGAIN_MS   1000             /* then the next server is asked */
#define TRIES      3
#define IDLE_MS    30000
#define FIRST_MS   5000             /* for a new connection's request */
#define QUEUE      16

typedef enum { FREE, READING, ASKING, ANSWERING } doing_t;

typedef struct {
    doing_t  doing;
    bool     may, last;             /* last: no other request follows */
    int      tcp;
    int      tries;
    struct in_addr server;          /* who was asked, */
    uint16_t id;                    /* under this number */
    uint8_t  own_id[2];             /* the caller's */
    uint64_t until;
    size_t   len, at;
    size_t   question, asked;       /* where it is in buf, and its length */
    uint8_t  buf[HEAD_MAX + DNS_MAX];
} caller_t;

static int       s_door = -1;
static int       s_out  = -1;       /* to the servers: open while a question is, so its port changes */
static bool    (*s_may)(const uint8_t ip4[4]);
static caller_t *s_callers[DOH_CALLERS];

static void end(caller_t *c)
{
    close(c->tcp);
    for (int i = 0; i < DOH_CALLERS; i++) {
        if (s_callers[i] == c) {
            s_callers[i] = NULL;
        }
    }
    free(c);
}

/* The answer replaces the request, which is done with. A connection is kept only while others find a place. */
static void answer(caller_t *c, const char *status, const uint8_t *body, size_t len)
{
    char head[160];
    int  busy = 0;
    for (int i = 0; i < DOH_CALLERS; i++) {
        busy += s_callers[i] != NULL;
    }
    c->last |= busy > DOH_CALLERS / 2;
    const int n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s\r\n", status,
                           len > 0 ? "application/dns-message" : "text/plain", (unsigned)len, c->last ? "Connection: close\r\n" : "");
    memmove(c->buf + n, body, len);
    memcpy(c->buf, head, (size_t)n);
    c->len   = (size_t)n + len;
    c->at    = 0;
    c->doing = ANSWERING;
    c->until = tsnet_now_ms() + IDLE_MS;
}

static void refuse(caller_t *c, const char *status)
{
    c->last = true;
    answer(c, status, (const uint8_t *)"", 0);
}

/* The n'th server of /etc/resolv.conf, counted round. */
static bool server(int n, struct in_addr *to)
{
    struct in_addr all[SERVERS];
    int   have = 0;
    char  line[128], word[64];
    FILE *const f = fopen("/etc/resolv.conf", "r");
    while (f != NULL && have < SERVERS && fgets(line, sizeof line, f) != NULL) {
        have += sscanf(line, "nameserver %63s", word) == 1 && inet_pton(AF_INET, word, &all[have]) == 1;
    }
    if (f != NULL) {
        fclose(f);
    }
    if (have > 0) {
        *to = all[n % have];
    }
    return have > 0;
}

static caller_t *asker(uint16_t id)
{
    for (int i = 0; i < DOH_CALLERS; i++) {
        if (s_callers[i] != NULL && s_callers[i]->doing == ASKING && s_callers[i]->id == id) {
            return s_callers[i];
        }
    }
    return NULL;
}

static void ask(caller_t *c)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53) };
    uint16_t id;
    c->doing = READING;
    if (c->tries == TRIES || !server(c->tries, &c->server)) {
        refuse(c, "502 Bad Gateway");
        return;
    }
    do {
        tsnet_random(&id, sizeof id);
    } while (asker(id) != NULL);
    c->tries++;
    c->id = id;
    c->doing   = ASKING;
    c->until   = tsnet_now_ms() + AGAIN_MS;
    a.sin_addr = c->server;
    memcpy(c->buf + c->question, &id, 2);
    if (s_out < 0 && (s_out = socket(AF_INET, SOCK_DGRAM, 0)) >= 0) {
        fcntl(s_out, F_SETFL, O_NONBLOCK);
    }
    if (sendto(s_out, c->buf + c->question, c->asked, 0, (struct sockaddr *)&a, sizeof a) != (ssize_t)c->asked) {
        c->until = tsnet_now_ms() + 100;        /* the next one, shortly */
    }
}

/* The servers' answers, each to who asked. */
static void answers(void)
{
    static uint8_t from[DNS_MAX];
    struct sockaddr_in a;
    socklen_t len = sizeof a;
    uint16_t  id;
    ssize_t   n;
    while ((n = recvfrom(s_out, from, sizeof from, 0, (struct sockaddr *)&a, &len)) >= 0) {
        memcpy(&id, from, 2);
        caller_t *const c = n >= DNS_HEAD && (from[2] & 0x80) != 0 ? asker(id) : NULL;
        if (c != NULL && a.sin_addr.s_addr == c->server.s_addr && a.sin_port == htons(53)) {
            memcpy(from, c->own_id, 2);
            answer(c, "200 OK", from, (size_t)n);
        }
        len = sizeof a;
    }
}

/* A header's value in the lines between at and end, or NULL. */
static const char *header(const char *at, const char *name)
{
    const size_t n = strlen(name);
    while ((at = strstr(at, "\r\n")) != NULL && at[2] != '\r') {
        at += 2;
        if (strncasecmp(at, name, n) == 0) {
            return at + n + strspn(at + n, " \t");
        }
    }
    return NULL;
}

/* What has come so far: the request once it is whole. */
static void request(caller_t *c)
{
    char *const text = (char *)c->buf;
    text[c->len] = '\0';
    char *const blank = strstr(text, "\r\n\r\n");
    if (blank == NULL) {
        if (c->len >= HEAD_MAX || memchr(text, '\0', c->len) != NULL) {
            refuse(c, "431 Request Header Fields Too Large");
        }
        return;
    }
    const size_t head = (size_t)(blank + 4 - text);
    blank[2] = '\0';                /* the lines end here, for header() */
    const char *const length = header(text, "Content-Length:");
    const char *const kind   = header(text, "Content-Type:");
    const char *const more   = header(text, "Connection:");
    const unsigned long body = length != NULL ? strtoul(length, NULL, 10) : 0;
    blank[2] = '\r';

    c->last = more != NULL && strncasecmp(more, "close", 5) == 0;
    if (strncmp(text, "POST /dns-query HTTP/1.", 23) != 0) {
        refuse(c, strstr(text, " /dns-query") != NULL ? "405 Method Not Allowed" : "404 Not Found");
    } else if (!c->may) {
        refuse(c, "403 Forbidden");
    } else if (kind == NULL || strncasecmp(kind, "application/dns-message", 23) != 0) {
        refuse(c, "415 Unsupported Media Type");
    } else if (body < DNS_HEAD || body > sizeof c->buf - 1 - HEAD_MAX || head > HEAD_MAX) {
        refuse(c, "400 Bad Request");
    } else if (c->len >= head + body) {
        c->question = head;
        c->asked    = body;
        c->tries    = 0;
        memcpy(c->own_id, c->buf + head, 2);
        ask(c);
    }
}

static void step(caller_t *c, bool readable)
{
    const bool late = tsnet_now_ms() >= c->until;
    ssize_t n;
    switch (c->doing) {
    case READING:
        n = readable ? recv(c->tcp, c->buf + c->len, sizeof c->buf - 1 - c->len, 0) : -1;
        if (n > 0) {
            c->len += (size_t)n;
            request(c);
        } else if (late || (readable && (n == 0 || errno != EAGAIN))) {
            end(c);
            return;
        }
        break;
    case ASKING:
        if (late) {
            ask(c);
        }
        break;
    default:
        break;
    }
    if (c->doing == ANSWERING) {
        n = send(c->tcp, c->buf + c->at, c->len - c->at, MSG_NOSIGNAL);
        c->at += n > 0 ? (size_t)n : 0;
        if (c->at == c->len && !c->last) {
            c->doing = READING;
            c->len   = 0;
            c->until = tsnet_now_ms() + IDLE_MS;
        } else if (c->at == c->len || late || (n < 0 && errno != EAGAIN)) {
            end(c);
        }
    }
}

/* A place for one more, or -1. */
static int place(void)
{
    for (int i = 0; i < DOH_CALLERS; i++) {
        if (s_callers[i] == NULL) {
            return i;
        }
    }
    return -1;
}

uint16_t doh_open(const uint8_t ip4[4], bool (*may)(const uint8_t ip4[4]))
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    socklen_t len = sizeof a;
    memcpy(&a.sin_addr, ip4, 4);
    s_may  = may;
    s_door = socket(AF_INET, SOCK_STREAM, 0);
    if (s_door < 0 || fcntl(s_door, F_SETFL, O_NONBLOCK) != 0 || bind(s_door, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(s_door, QUEUE) != 0 || getsockname(s_door, (struct sockaddr *)&a, &len) != 0) {
        const int why = errno;
        if (s_door >= 0) {
            close(s_door);
        }
        s_door = -1;
        errno  = why;
        return 0;
    }
    return ntohs(a.sin_port);
}

int doh_poll(tsnet_poll_t p[DOH_POLL], int *wait_ms)
{
    if (s_door < 0) {
        return 0;
    }
    const uint64_t now = tsnet_now_ms();
    bool asking = false;
    p[0] = (tsnet_poll_t){ .fd = place() >= 0 ? s_door : -1 };
    for (int i = 0; i < DOH_CALLERS; i++) {
        const caller_t *const c = s_callers[i];
        asking  |= c != NULL && c->doing == ASKING;
        p[2 + i] = (tsnet_poll_t){ .fd = c == NULL || c->doing == ASKING ? -1 : c->tcp,
                                   .want_write = c != NULL && c->doing == ANSWERING };
        if (c != NULL) {
            const int left = c->until > now ? (int)(c->until - now) : 0;
            *wait_ms = *wait_ms < 0 || left < *wait_ms ? left : *wait_ms;
        }
    }
    if (!asking && s_out >= 0) {
        close(s_out);
        s_out = -1;
    }
    p[1] = (tsnet_poll_t){ .fd = s_out };
    return DOH_POLL;
}

void doh_step(const tsnet_poll_t *p, int n)
{
    if (n > 0 && p[1].readable) {
        answers();
    }
    for (int i = 0; i < DOH_CALLERS && n > 0; i++) {
        if (s_callers[i] != NULL) {
            step(s_callers[i], p[2 + i].readable);
        }
    }
    if (n > 0 && p[0].readable) {
        struct sockaddr_in a = { 0 };
        socklen_t len = sizeof a;
        const int fd = accept(s_door, (struct sockaddr *)&a, &len);
        const int i  = fd >= 0 ? place() : -1;
        if (i < 0 || (s_callers[i] = calloc(1, sizeof *s_callers[i])) == NULL) {
            if (fd >= 0) {
                close(fd);
            }
            return;
        }
        fcntl(fd, F_SETFL, O_NONBLOCK);
        *s_callers[i] = (caller_t){ .doing = READING, .tcp = fd, .until = tsnet_now_ms() + FIRST_MS,
                                    .may = s_may((const uint8_t *)&a.sin_addr) };
    }
}
