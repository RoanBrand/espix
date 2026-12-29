/*
 * tailscaled: this board as a node of a tailnet. tailscale-embedded is the client; here are its settings, the
 * step down from root, and the Unix socket tailscale(1) asks through.
 *
 * What only root may do is done at the start, from what is saved: a new setting or a new address is written down,
 * and the program ends for the service manager to start it again.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <mbedtls/platform_time.h>
#include <psa/crypto.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "crypto.h"
#include "doh.h"
#include "platform.h"
#include "server.h"
#include "tailscaled.h"

#define VERSION   "tailscale-embedded"
#define SERVER    "https://controlplane.tailscale.com"
#define AGAIN     75                    /* EX_TEMPFAIL: start me again */
#define A_CLOCK   1767225600            /* 2026: before it, the clock was never set */
#define PING_MS   5000
#define CALL_MS   10000                 /* and no caller takes longer */
#define ACTIVE_MS 180000                /* a session in use makes new keys every two minutes */
#define CALLERS   4

typedef struct {
    bool up, exit_node;
    char server[256], name[64], key[256], routes[256];
} settings_t;

typedef struct {
    uint8_t key[TSNET_KEY_LEN], ip4[4];
    char    name[64];
    int     online, home;
} peer_t;

typedef struct {
    int      fd;                        /* -1: free */
    uid_t    uid;
    char     ask[1024];
    size_t   len;
    char    *says;                      /* the answer, once there is one */
    size_t   size, at;
    bool     pings;
    uint8_t  whom[TSNET_KEY_LEN];
    uint64_t until;
} caller_t;

static const char     *s_dir = "/var/lib/tailscale";
static settings_t      s_set;
static bool            s_again;         /* end, to be started again, once the callers have their answers */
static tsnet_server_t *s_server;
static tsnet_client_state_t s_state;
static char            s_why[512];
static char            s_offers[320], s_waits[320];     /* the routes offered, and those nobody has approved yet */
static peer_t          s_self, *s_peers;
static size_t          s_n_peers;
static struct { int id; char code[16]; } s_regions[64];
static caller_t        s_callers[CALLERS];

psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *ctx, uint8_t *out, size_t size,
                                             size_t *len)
{
    (void)ctx;
    *len = size;
    return tsnet_random(out, size) == 0 ? PSA_SUCCESS : PSA_ERROR_INSUFFICIENT_ENTROPY;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    return (mbedtls_ms_time_t)tsnet_now_ms();
}

/* ------------------------------------------------------------------ settings --- */

/* One line of the settings file, or of an `up`: name=value. */
static void set_line(settings_t *s, const char *line)
{
    const struct { const char *name; char *to; size_t size; } all[] = {
        { "login-server=", s->server, sizeof s->server },
        { "hostname=",     s->name,   sizeof s->name },
        { "auth-key=",     s->key,    sizeof s->key },
        { "advertise-routes=", s->routes, sizeof s->routes },
    };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        const size_t n = strlen(all[i].name);
        if (strncmp(line, all[i].name, n) == 0) {
            snprintf(all[i].to, all[i].size, "%s", line + n);
        }
    }
    s->up |= strcmp(line, "up") == 0;
    if (strncmp(line, "advertise-exit-node=", 20) == 0) {
        s->exit_node = strcmp(line + 20, "true") == 0;
    }
}

static void set_lines(settings_t *s, char *text)
{
    char *at;
    for (char *l = strtok_r(text, "\n", &at); l != NULL; l = strtok_r(NULL, "\n", &at)) {
        set_line(s, l);
    }
}

/* Read as root too, from a folder that is another user's: a file, not a link to one. */
static ssize_t saved(const char *name, void *buf, size_t size)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    const int     fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const ssize_t n  = fd >= 0 ? read(fd, buf, size) : -1;
    close(fd);
    return n;
}

static void save_settings(void)
{
    char text[sizeof s_set + 128];
    const int n = snprintf(text, sizeof text, "%slogin-server=%s\nhostname=%s\nauth-key=%s\nadvertise-routes=%s\n"
                           "advertise-exit-node=%s\n", s_set.up ? "up\n" : "", s_set.server, s_set.name, s_set.key,
                           s_set.routes, s_set.exit_node ? "true" : "false");
    if (tsnet_store_set("settings", text, (size_t)n) != 0) {
        syslog(LOG_ERR, "cannot save the settings in %s: %m", s_dir);
    }
    tsnet_wipe(text, sizeof text);
}

/* The next login is a new machine's. */
static void forget_node(void)
{
    static const char *const names[] = { "node", "old_node", "node_id", "address" };
    char path[256];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", s_dir, names[i]);
        unlink(path);
    }
}

void tun_new_address(const uint8_t ip4[4])
{
    if (tsnet_store_set("address", ip4, 4) == 0) {
        syslog(LOG_NOTICE, "this node is %u.%u.%u.%u: starting again with it", ip4[0], ip4[1], ip4[2], ip4[3]);
        s_again = true;
    }
}

/* ---------------------------------------------------------------- the client --- */

static void on_state(void *ctx, tsnet_client_state_t state, const char *detail)
{
    (void)ctx;
    s_state = state;
    snprintf(s_why, sizeof s_why, "%s", detail);
}

static bool peer_of(peer_t *p, const tsnet_node_t *n)
{
    memcpy(p->key, n->key, sizeof p->key);
    snprintf(p->name, sizeof p->name, "%.*s", (int)strcspn(n->name, "."), n->name);
    p->online = n->online;
    p->home   = n->home_derp;
    for (size_t i = 0; i < n->n_addresses; i++) {
        if (!n->addresses[i].ip.is6) {
            memcpy(p->ip4, n->addresses[i].ip.ip, 4);
            return true;
        }
    }
    return false;
}

/* What is offered but not among the addresses the control server gives this node. */
static void approved(const tsnet_node_t *n)
{
    s_waits[0] = '\0';
    for (const char *r = s_offers; *r != '\0';) {
        char one[64];
        tsnet_prefix_t p;
        const size_t len = strcspn(r, ",");
        snprintf(one, sizeof one, "%.*s", (int)len, r);
        r += len + (r[len] == ',');
        bool is = tsnet_prefix_parse(&p, one) != 0;
        for (size_t i = 0; i < n->n_allowed_ips; i++) {
            const tsnet_prefix_t *const a = &n->allowed_ips[i];
            is |= a->bits == p.bits && a->ip.is6 == p.ip.is6 && memcmp(a->ip.ip, p.ip.ip, a->ip.is6 ? 16 : 4) == 0;
        }
        if (!is) {
            const size_t at = strlen(s_waits);
            snprintf(s_waits + at, sizeof s_waits - at, "%s%s", at > 0 ? ", " : "", one);
        }
    }
}

static void on_netmap(void *ctx, const tsnet_netmap_t *nm, int changed)
{
    (void)ctx;
    peer_t *const all = calloc(nm->n_peers + 1, sizeof *all);
    if (all != NULL) {
        free(s_peers);
        s_peers   = all;
        s_n_peers = 0;
        for (size_t i = 0; i < nm->n_peers; i++) {
            s_n_peers += peer_of(&all[s_n_peers], &nm->peers[i]);
        }
    }
    if (nm->has_node) {
        peer_of(&s_self, &nm->node);
        approved(&nm->node);
    }
    if ((changed & TSNET_NM_DERP) && nm->derp_map != NULL) {
        memset(s_regions, 0, sizeof s_regions);
        for (size_t i = 0; i < nm->derp_map->n_regions && i < sizeof s_regions / sizeof s_regions[0]; i++) {
            s_regions[i].id = nm->derp_map->regions[i].region_id;
            snprintf(s_regions[i].code, sizeof s_regions[i].code, "%.15s", nm->derp_map->regions[i].code);
        }
    }
    if (s_set.key[0] != '\0') {         /* it has served */
        tsnet_wipe(s_set.key, sizeof s_set.key);
        save_settings();
    }
}

static const char *region(int id)
{
    for (size_t i = 0; i < sizeof s_regions / sizeof s_regions[0]; i++) {
        if (id != 0 && s_regions[i].id == id) {
            return s_regions[i].code;
        }
    }
    return "?";
}

/* --------------------------------------------------------------- the callers --- */

static void caller_end(caller_t *c)
{
    close(c->fd);
    free(c->says);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static void say(caller_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vasprintf(&c->says, fmt, ap);
    va_end(ap);
    if (n < 0) {
        c->says = NULL;
        caller_end(c);
        return;
    }
    c->size  = (size_t)n;
    c->pings = false;
}

static void on_ping(void *ctx, const uint8_t key[TSNET_KEY_LEN], const tsnet_ping_result_t *r, int home)
{
    (void)ctx;
    const unsigned ms = (unsigned)((r->latency_us + 500) / 1000);
    for (caller_t *c = s_callers; c < s_callers + CALLERS; c++) {
        if (c->fd < 0 || !c->pings || memcmp(c->whom, key, sizeof c->whom) != 0) {
            continue;
        }
        if (r->via_derp) {
            say(c, "ok\nvia DERP(%s) in %ums\n", region(home), ms);
        } else {
            say(c, "ok\nvia %u.%u.%u.%u:%u in %ums\n", r->ip[12], r->ip[13], r->ip[14], r->ip[15], r->port, ms);
        }
    }
}

/* A peer by its name or its address. */
static const peer_t *find(const char *who)
{
    char ip[16];
    for (size_t i = 0; i < s_n_peers; i++) {
        const peer_t *const p = &s_peers[i];
        snprintf(ip, sizeof ip, "%u.%u.%u.%u", p->ip4[0], p->ip4[1], p->ip4[2], p->ip4[3]);
        if (strcasecmp(who, p->name) == 0 || strcmp(who, ip) == 0) {
            return p;
        }
    }
    return NULL;
}

static void put_peer(FILE *f, const peer_t *p)
{
    char ip[16];
    snprintf(ip, sizeof ip, "%u.%u.%u.%u", p->ip4[0], p->ip4[1], p->ip4[2], p->ip4[3]);
    fprintf(f, "%-15s %-24s ", ip, p->name);
    if (p == &s_self) {
        fputs("-\n", f);
        return;
    }
    tsnet_magicsock_t *const ms = tsnet_server_magicsock(s_server);
    tsnet_wgdev_t *const     wg = tsnet_server_wgdev(s_server);
    uint64_t last = 0;
    uint8_t  to[16];
    uint16_t port;
    if (wg == NULL || !tsnet_wgdev_session(wg, p->key, &last) || tsnet_now_ms() - last > ACTIVE_MS) {
        fputs(p->online == 0 ? "offline\n" : "idle\n", f);
    } else if (tsnet_magicsock_peer_path(ms, p->key, to, &port) == 1) {
        fprintf(f, "active; direct %u.%u.%u.%u:%u\n", to[12], to[13], to[14], to[15], port);
    } else {
        fprintf(f, "active; relay \"%s\"\n", region(p->home));
    }
}

/* Running, NeedsLogin, Starting or Stopped, as tailscaled calls them; then what there is to say of it. */
static const char *state(const char **why)
{
    *why = "";
    if (!s_set.up) {
        return "Stopped";
    }
    if (s_server == NULL) {
        *why = "waiting for the clock to be set";
        return "Starting";
    }
    if (s_state == TSNET_CLIENT_RUNNING) {
        return "Running";
    }
    *why = s_why;
    return s_state == TSNET_CLIENT_NEEDS_AUTH || s_state == TSNET_CLIENT_NODE_REMOVED ? "NeedsLogin" : "Starting";
}

static void ask_status(caller_t *c)
{
    size_t size = 0;
    FILE *const f = open_memstream(&c->says, &size);
    if (f == NULL) {
        caller_end(c);
        return;
    }
    fputs("ok\n", f);
    put_peer(f, &s_self);
    for (size_t i = 0; i < s_n_peers; i++) {
        put_peer(f, &s_peers[i]);
    }
    if (s_offers[0] != '\0') {
        fprintf(f, "\n# This node offers a way to %s.\n", s_offers);
    }
    if (s_waits[0] != '\0') {
        fprintf(f, "# Not yet approved, by the admin console's route settings of this machine: %s\n", s_waits);
    }
    fclose(f);
    c->size = size;
}

static void ask_up(caller_t *c)
{
    settings_t new = s_set;
    const char *why;
    set_lines(&new, c->ask);
    if (tun_offer(new.routes, new.exit_node) != 0) {
        (void)tun_offer(s_set.routes, s_set.exit_node);
        say(c, "\"%s\" is not a list of IPv4 networks, such as 192.168.1.0/24\n", new.routes);
        return;
    }
    if (strcmp(state(&why), "Running") == 0 && memcmp(&new, &s_set, sizeof new) == 0) {
        say(c, "ok\n");
        return;
    }
    if (strcmp(new.server, s_set.server) != 0 || s_state == TSNET_CLIENT_NODE_REMOVED) {
        forget_node();
    }
    s_set = new;
    save_settings();
    s_again = true;
    say(c, "ok\n");
}

static void ask_ping(caller_t *c, const char *who)
{
    const peer_t *const p = find(who);
    if (p == NULL) {
        say(c, "no peer \"%s\"\n", who);
    } else if (s_server == NULL || tsnet_server_magicsock(s_server) == NULL ||
               tsnet_magicsock_ping(tsnet_server_magicsock(s_server), p->key) != 0) {
        say(c, "no way to reach %s\n", p->name);
    } else {
        memcpy(c->whom, p->key, sizeof c->whom);
        c->until = tsnet_now_ms() + PING_MS;
        c->pings = true;
    }
}

/* The whole of a request is in: a command on its first line, what it takes after it. */
static void ask(caller_t *c)
{
    char *const arg = c->ask + strcspn(c->ask, " \n");
    const bool  up  = strncmp(c->ask, "up\n", 3) == 0 || strncmp(c->ask, "set\n", 4) == 0;
    const char *why, *const is = state(&why);

    if (up || strcmp(c->ask, "down\n") == 0) {
        if (c->uid != 0) {
            say(c, "access denied: only root may do that\n");
        } else if (up) {
            ask_up(c);
        } else {
            s_again  = s_set.up;
            s_set.up = false;
            save_settings();
            say(c, "ok\n");
        }
        return;
    }
    const bool  more = *arg == ' ';
    *arg = '\0';
    char *const who = more ? arg + 1 : arg;
    who[strcspn(who, "\n")] = '\0';

    if (strcmp(c->ask, "state") == 0) {
        say(c, "ok\n%s\n%s\n", is, why);
    } else if (strcmp(is, "Running") != 0) {
        say(c, "%s\n%s\n", is, why);
    } else if (strcmp(c->ask, "status") == 0) {
        ask_status(c);
    } else if (strcmp(c->ask, "ping") == 0) {
        ask_ping(c, who);
    } else if (strcmp(c->ask, "ip") == 0) {
        const peer_t *const p = more ? find(who) : &s_self;
        if (p == NULL) {
            say(c, "no peer \"%s\"\n", who);
        } else {
            say(c, "ok\n%u.%u.%u.%u\n", p->ip4[0], p->ip4[1], p->ip4[2], p->ip4[3]);
        }
    } else {
        say(c, "what is %s?\n", c->ask);
    }
}

static void caller_new(int fd)
{
    struct ucred who = { .uid = (uint32_t)-1 };
    socklen_t    len = sizeof who;
    for (caller_t *c = s_callers; c < s_callers + CALLERS; c++) {
        if (c->fd < 0 && getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &len) == 0) {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            c->fd    = fd;
            c->uid   = who.uid;
            c->until = tsnet_now_ms() + CALL_MS;
            return;
        }
    }
    close(fd);
}

static void caller_step(caller_t *c, const tsnet_poll_t *p)
{
    if (tsnet_now_ms() >= c->until) {
        if (!c->pings) {
            caller_end(c);
            return;
        }
        c->until += CALL_MS;
        say(c, "timed out\n");
    }
    if (c->says == NULL && p->readable) {
        const ssize_t n = recv(c->fd, c->ask + c->len, sizeof c->ask - 1 - c->len, 0);
        c->len += n > 0 ? (size_t)n : 0;
        if (n == 0) {
            ask(c);
        } else if ((n < 0 && errno != EAGAIN) || c->len == sizeof c->ask - 1) {
            caller_end(c);
        }
    }
    if (c->fd >= 0 && c->says != NULL) {
        const ssize_t n = send(c->fd, c->says + c->at, c->size - c->at, MSG_NOSIGNAL);
        c->at += n > 0 ? (size_t)n : 0;
        if (c->at == c->size || (n < 0 && errno != EAGAIN)) {
            caller_end(c);
        }
    }
}

/* -------------------------------------------------------------------- start --- */

static bool clock_set(void)
{
    return time(NULL) > A_CLOCK;
}

static void client_start(void)
{
    static struct utsname u;
    static char host[64];
    uint8_t  ip4[4];
    uint16_t port = 0;
    if (s_set.exit_node && saved("address", ip4, sizeof ip4) == sizeof ip4) {
        if ((port = doh_open(ip4, tun_may_internet)) == 0) {
            syslog(LOG_ERR, "no DNS for who has this node as exit node: %m");
        }
        tun_let_in(port);
    }
    uname(&u);
    gethostname(host, sizeof host - 1);
    const tsnet_server_cfg_t cfg = {
        .client = {
            .server_url  = s_set.server,
            .auth_key    = s_set.key,
            .hostname    = s_set.name[0] != '\0' ? s_set.name : host,
            .ipn_version = VERSION,
            .os          = u.sysname,
            .os_version  = u.release,
            .machine     = u.machine,
            .routes      = s_offers,
            .dns_port    = port,
        },
        .use_derp_http = getenv("TS_DEBUG_USE_DERP_HTTP") != NULL,      /* Tailscale's own: relays without TLS */
        .on_state  = on_state,
        .on_netmap = on_netmap,
        .on_ping   = on_ping,
    };
    if ((s_server = tsnet_server_new(&cfg)) == NULL) {
        syslog(LOG_ERR, "cannot start: is %s ours to write, and %s a URL?", s_dir, s_set.server);
        exit(1);
    }
}

/* What comes for the networks behind this node leaves under its own address, as Tailscale's iptables rules have it. */
static void masquerade(void)
{
    char *const av[] = { "nat", "on", TUN_NAME, NULL };
    posix_spawn_file_actions_t to;
    pid_t pid;
    int   st = -1;
    posix_spawn_file_actions_init(&to);
    posix_spawn_file_actions_addopen(&to, 1, "/dev/null", O_WRONLY, 0);
    if (posix_spawn(&pid, "/bin/nat", &to, NULL, av, NULL) != 0 || waitpid(pid, &st, 0) != pid || st != 0) {
        syslog(LOG_ERR, "no NAT on " TUN_NAME ": the routes this node offers lead nowhere");
    }
    posix_spawn_file_actions_destroy(&to);
}

/* What needs root, then root is gone: the state's owner is who this runs as. */
static void privileged(const char *socket_dir)
{
    struct stat st;
    uint8_t ip4[4];

    if (getuid() != 0) {
        return;
    }
    mkdir(s_dir, 0700);
    if (stat(s_dir, &st) != 0 || chmod(s_dir, 0700) != 0 ||
        (mkdir(socket_dir, 0755) == 0 && chown(socket_dir, st.st_uid, st.st_gid) != 0)) {
        syslog(LOG_ERR, "%s, %s: %m", s_dir, socket_dir);
        exit(1);
    }
    /* Whoever wrote the file, it is a tailnet's address or none. */
    if (s_set.up && saved("address", ip4, sizeof ip4) == sizeof ip4 && ip4[0] == 100 && (ip4[1] & 0xC0) == 64 &&
        tun_open(ip4) != 0) {
        syslog(LOG_ERR, "/dev/net/tun: %m");
        exit(1);
    }
    if (s_offers[0] != '\0') {
        masquerade();
    }
    if (st.st_uid != 0 && (setgroups(0, NULL) != 0 || setgid(st.st_gid) != 0 || setuid(st.st_uid) != 0)) {
        syslog(LOG_ERR, "cannot become uid %u: %m", (unsigned)st.st_uid);
        exit(1);
    }
}

static int listen_at(const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    unlink(path);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || chmod(path, 0666) != 0 ||
        listen(fd, CALLERS) != 0) {
        syslog(LOG_ERR, "%s: %m", path);
        exit(1);
    }
    return fd;
}

static const char *option(const char *arg, const char *name)
{
    const size_t n = strlen(name);
    return strncmp(arg, name, n) == 0 && arg[n] == '=' ? arg + n + 1 : NULL;
}

int main(int argc, char **argv)
{
    const char *const state_dir = getenv("STATE_DIRECTORY"), *const run_dir = getenv("RUNTIME_DIRECTORY");
    char socket_dir[96], path[sizeof ((struct sockaddr_un *)0)->sun_path];
    int  level = LOG_NOTICE;

    s_dir = state_dir != NULL ? state_dir : s_dir;
    snprintf(socket_dir, sizeof socket_dir, "%s", run_dir != NULL ? run_dir : "/run/tailscale");
    snprintf(path, sizeof path, "%s/tailscaled.sock", socket_dir);
    for (int i = 1; i < argc; i++) {
        const char *v;
        if ((v = option(argv[i], "--statedir")) != NULL) {
            s_dir = v;
        } else if ((v = option(argv[i], "--socket")) != NULL) {
            snprintf(path, sizeof path, "%s", v);
        } else if ((v = option(argv[i], "--verbose")) != NULL) {
            level = atoi(v) > 1 ? LOG_DEBUG : atoi(v) > 0 ? LOG_INFO : LOG_NOTICE;
        } else {
            fprintf(stderr, "usage: tailscaled [--statedir=DIR] [--socket=PATH] [--verbose=N]\n");
            return 2;
        }
    }
    openlog("tailscaled", LOG_PID | (isatty(2) ? LOG_PERROR : 0), LOG_DAEMON);
    setlogmask(LOG_UPTO(level));
    signal(SIGPIPE, SIG_IGN);
    setenv("TSNET_STATE_DIR", s_dir, 1);

    char text[sizeof s_set + 128];
    const ssize_t n = saved("settings", text, sizeof text - 1);
    text[n > 0 ? n : 0] = '\0';
    snprintf(s_set.server, sizeof s_set.server, "%s", SERVER);
    set_lines(&s_set, text);
    tsnet_wipe(text, sizeof text);

    if (tun_offer(s_set.routes, s_set.exit_node) == 0) {
        snprintf(s_offers, sizeof s_offers, "%s%s%s", s_set.routes, s_set.routes[0] != '\0' && s_set.exit_node ? "," : "",
                 s_set.exit_node ? "0.0.0.0/0,::/0" : "");
    }
    privileged(socket_dir);
    const int door = listen_at(path);
    for (int i = 0; i < CALLERS; i++) {
        s_callers[i].fd = -1;
    }

    for (;;) {
        tsnet_poll_t p[TSNET_SERVER_POLL_MAX + 1 + CALLERS + DOH_POLL];
        int  ms   = 1000;
        bool busy = false;

        if (s_server == NULL && s_set.up && !s_again && clock_set()) {
            client_start();
        }
        const int own = s_server != NULL ? tsnet_server_poll(s_server, p, TSNET_SERVER_POLL_MAX, &ms) : 0;
        p[own] = (tsnet_poll_t){ .fd = door };
        for (int i = 0; i < CALLERS; i++) {
            p[own + 1 + i] = (tsnet_poll_t){ .fd = s_callers[i].pings ? -1 : s_callers[i].fd,
                                             .want_write = s_callers[i].says != NULL };
            busy |= s_callers[i].fd >= 0;
        }
        if (s_again && !busy) {
            return AGAIN;
        }
        const int dns = doh_poll(&p[own + 1 + CALLERS], &ms);
        tsnet_poll(p, own + 1 + CALLERS + dns, ms < 0 || ms > 1000 ? 1000 : ms);
        doh_step(&p[own + 1 + CALLERS], dns);

        if (s_server != NULL) {
            tsnet_server_step(s_server);
        }
        for (int i = 0; i < CALLERS; i++) {
            if (s_callers[i].fd >= 0) {
                caller_step(&s_callers[i], &p[own + 1 + i]);
            }
        }
        if (p[own].readable && !s_again) {
            const int fd = accept(door, NULL, NULL);
            if (fd >= 0) {
                caller_new(fd);
            }
        }
    }
}
