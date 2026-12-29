/* tailscale: asks tailscaled, through its Unix socket. The commands are Tailscale's own. */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *s_socket = "/run/tailscale/tailscaled.sock";

static const char s_usage[] =
    "usage: tailscale [--socket=PATH] COMMAND\n"
    "\n"
    "  up [--hostname=NAME] [--auth-key=KEY] [--login-server=URL]\n"
    "                    connect, and log in if need be; KEY may be file:PATH\n"
    "  set, up [--advertise-routes=NET,...] [--advertise-exit-node[=false]]\n"
    "                    let others of the tailnet reach these networks, or the internet, through\n"
    "                    this machine, once the admin console approves; NET is as 192.168.1.0/24\n"
    "  down              disconnect\n"
    "  status            this machine and its peers\n"
    "  ip [PEER]         its tailnet address\n"
    "  ping [-c N] PEER  the way to a peer, until it is a direct one\n";

/* What tailscaled answers, "" when it hangs up without a word; NULL when nobody listens. */
static char *call(const char *text)
{
    static char  answer[65536];
    size_t       len = 0;
    ssize_t      n;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", s_socket);

    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return NULL;
    }
    if (send(fd, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text)) {
        shutdown(fd, SHUT_WR);
        while (len < sizeof answer - 1 && (n = read(fd, answer + len, sizeof answer - 1 - len)) > 0) {
            len += (size_t)n;
        }
    }
    close(fd);
    answer[len] = '\0';
    return answer;
}

/* An answer's body when its first line is "ok"; otherwise that is the reason, and the end. */
static char *body(char *says)
{
    if (says == NULL) {
        fprintf(stderr, "tailscale: tailscaled is not running (sudo systemctl start tailscaled)\n");
        exit(1);
    }
    if (strncmp(says, "ok\n", 3) == 0) {
        return says + 3;
    }
    char *const why = says + strcspn(says, "\n");
    *why = '\0';
    char *const detail = why + 1;
    if (strcmp(says, "Stopped") == 0) {
        fprintf(stderr, "Tailscale is stopped.\n");
    } else if (strcmp(says, "NeedsLogin") == 0) {
        fprintf(stderr, "Logged out: %s", detail);
    } else if (strcmp(says, "Starting") == 0) {
        fprintf(stderr, "Tailscale is starting: %s", detail);
    } else {
        fprintf(stderr, "tailscale: %s\n", says);
    }
    exit(1);
}

static char *ask(const char *text)
{
    return body(call(text));
}

/* tailscaled starts again with what it was told: until it answers, in this state if one is given. */
static void back(const char *in)
{
    for (int left = 50; left > 0; left--) {
        usleep(100000);
        const char *const says = call("state\n");
        if (says != NULL && strncmp(says, "ok\n", 3) == 0 && (in == NULL || strncmp(says + 3, in, strlen(in)) == 0)) {
            break;
        }
    }
}

/* tailscaled starts again with what it is told, and then has a login link, or is connected. */
static int up(const char *settings)
{
    enum { STEP_US = 300000, GONE = 30000000 / STEP_US };
    char shown[512] = "";
    int  gone = 0;

    for (int left = 20; left > 0 && call("state\n") == NULL; left--) {
        usleep(100000);                 /* its service may have been started just now */
    }
    ask(settings);
    for (;;) {
        usleep(STEP_US);
        char *const says = call("state\n");
        if (says == NULL || *says == '\0') {
            if (++gone > GONE) {
                fprintf(stderr, "tailscale: tailscaled does not come back: systemctl status tailscaled\n");
                return 1;
            }
            continue;
        }
        gone = 0;
        char *const is  = says + 3;
        char *const why = is + strcspn(is, "\n") + 1;
        why[strcspn(why, "\n")] = '\0';
        if (strncmp(is, "Running\n", 8) == 0) {
            if (shown[0] != '\0') {
                printf("Success.\n");
            }
            return 0;
        }
        if (strncmp(is, "NeedsLogin\n", 11) == 0 && strcmp(why, shown) != 0) {
            if (strncmp(why, "http", 4) != 0) {
                fprintf(stderr, "tailscale: cannot log in: %s\n", why);
                return 1;
            }
            snprintf(shown, sizeof shown, "%s", why);
            printf("\nTo authenticate, visit:\n\n\t%s\n\n", why);
            fflush(stdout);
        }
    }
}

static int ping(const char *who, int count)
{
    char text[128];
    bool any = false;
    snprintf(text, sizeof text, "ping %s\n", who);
    while (count-- > 0) {
        char *const says = call(text);
        if (says != NULL && strcmp(says, "timed out\n") == 0) {
            printf("no answer from %s\n", who);
            continue;
        }
        const char *const way = body(says);
        printf("pong from %s %s", who, way);
        fflush(stdout);
        any = true;
        if (strncmp(way, "via DERP", 8) != 0) {
            return 0;
        }
        if (count > 0) {
            sleep(1);
        }
    }
    printf("direct connection not established\n");
    return any ? 0 : 1;
}

/* --name=value of `up`, as tailscaled's setting; 0 for one there is not. */
static size_t setting(char *to, size_t size, const char *arg)
{
    static const char *const names[][2] = {
        { "--auth-key=", "auth-key=" }, { "--authkey=", "auth-key=" },
        { "--hostname=", "hostname=" }, { "--login-server=", "login-server=" },
        { "--advertise-routes=", "advertise-routes=" }, { "--advertise-exit-node=", "advertise-exit-node=" },
    };
    if (strcmp(arg, "--advertise-exit-node") == 0) {
        arg = "--advertise-exit-node=true";
    }
    char key[256] = "";
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const size_t n = strlen(names[i][0]);
        if (strncmp(arg, names[i][0], n) != 0) {
            continue;
        }
        const char *value = arg + n;
        if (strncmp(value, "file:", 5) == 0) {      /* sudo logs its command line, a key in it too */
            FILE *const f = fopen(value + 5, "r");
            if (f == NULL || fgets(key, sizeof key, f) == NULL) {
                fprintf(stderr, "tailscale: %s: %s\n", value + 5, strerror(errno));
                exit(1);
            }
            fclose(f);
            key[strcspn(key, "\r\n")] = '\0';
            value = key;
        }
        return (size_t)snprintf(to, size, "%s%s\n", names[i][1], value);
    }
    return 0;
}

int main(int argc, char **argv)
{
    int i = 1;
    if (i < argc && strncmp(argv[i], "--socket=", 9) == 0) {
        s_socket = argv[i++] + 9;
    }
    const char *const cmd = i < argc ? argv[i++] : "";
    char text[1024];

    if (strcmp(cmd, "up") == 0 || (strcmp(cmd, "set") == 0 && i < argc)) {
        size_t n = (size_t)snprintf(text, sizeof text, "%s\n", cmd);
        for (; i < argc; i++) {
            const size_t more = setting(text + n, sizeof text - n, argv[i]);
            if (more == 0 || (n += more) >= sizeof text) {
                fputs(s_usage, stderr);
                return 2;
            }
        }
        if (cmd[0] == 'u') {
            return up(text);
        }
        ask(text);
        back(NULL);
        return 0;
    }
    if (strcmp(cmd, "down") == 0 && i == argc) {
        ask("down\n");
        back("Stopped");
        return 0;
    }
    if (strcmp(cmd, "status") == 0 && i == argc) {
        fputs(ask("status\n"), stdout);
        return 0;
    }
    if (strcmp(cmd, "ip") == 0 && i >= argc - 1) {
        snprintf(text, sizeof text, i < argc ? "ip %s\n" : "ip\n", argv[i]);
        fputs(ask(text), stdout);
        return 0;
    }
    if (strcmp(cmd, "ping") == 0) {
        int count = 10;
        if (i + 1 < argc && strcmp(argv[i], "-c") == 0) {
            count = atoi(argv[i + 1]);
            i += 2;
        }
        if (i == argc - 1) {
            return ping(argv[i], count);
        }
    }
    fputs(s_usage, stderr);
    return 2;
}
