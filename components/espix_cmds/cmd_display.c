/*
 * vnc: the display service's front door.
 *
 * Nothing is brought up at boot. Starting the server is what allocates the
 * canvas and starts the desktop task, and stopping it gives all of that back --
 * the same laziness Bluetooth and audio already have, for the same reason: a
 * board that never opens a remote screen should not be paying for one.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sdkconfig.h"

#include "espix_cmds_priv.h"
#include "espix_desktop.h"
#include "espix_display.h"
#include "espix_net.h"
#include "espix_shell.h"

#define VNC_DEFAULT_PORT 5900
#define JPEG_MAX (4 << 20)     /* the bench's */

/*
 * The first interface a client could actually reach: not loopback, and with an
 * address. Loopback is excluded because "connect to 127.0.0.1:5900" is not a
 * useful thing to print at someone holding a laptop.
 */
static bool reachable_addr(char *out, size_t len)
{
    espix_ifinfo_t ifs[8];
    const size_t   n = espix_net_iflist(ifs, sizeof(ifs) / sizeof(ifs[0]));

    for (size_t i = 0; i < n; i++) {
        if (ifs[i].kind == ESPIX_IF_LO || !ifs[i].has_addr || ifs[i].ip == 0) {
            continue;
        }
        char buf[ESPIX_IP4STR_MAX];
        espix_net_ip4str(ifs[i].ip, buf, sizeof(buf));
        snprintf(out, len, "%s", buf);
        return true;
    }
    return false;
}

static void print_reach(espix_session_t *s, uint16_t port)
{
    char addr[ESPIX_IP4STR_MAX];

    if (reachable_addr(addr, sizeof(addr))) {
        espix_printf(s, "vnc: point a VNC client at %s:%u\n", addr, (unsigned)port);
    } else {
        espix_printf(s, "vnc: no address yet; 'vnc' shows it once there is one\n");
    }
}

static int cmd_vnc(espix_session_t *s, int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : NULL;

    if (sub == NULL || strcmp(sub, "status") == 0) {
        if (!espix_display_vnc_running()) {
            espix_printf(s, "vnc: stopped\n");
            return 0;
        }
        const uint16_t port = espix_display_vnc_port();
        espix_printf(s, "vnc: listening on port %u, %d client(s)\n",
                     (unsigned)port, espix_display_vnc_clients());
        if (espix_display_vnc_clients() > 0) {
            espix_printf(s, "vnc: connected: %s\n", espix_display_vnc_peer());
            espix_printf(s, "vnc: client %s\n", espix_display_vnc_encodings());
        }
        espix_printf(s, "vnc: %s\n", espix_display_vnc_auth_required()
                                      ? "'sudo vnc password' shows the password" : "no password");
        print_reach(s, port);
        return 0;
    }

    if (strcmp(sub, "start") == 0) {
        uint16_t port = VNC_DEFAULT_PORT;

        if (argc > 2) {
            const int p = atoi(argv[2]);
            if (p < 1 || p > 65535) {
                espix_eprintf(s, "vnc: %s: not a port\n", argv[2]);
                return 1;
            }
            port = (uint16_t)p;
        }

        const esp_err_t err = espix_display_vnc_start(port);
        if (err == ESP_ERR_INVALID_STATE) {
            espix_eprintf(s, "vnc: already listening on port %u\n",
                          (unsigned)espix_display_vnc_port());
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "vnc: cannot start: %s\n", esp_err_to_name(err));
            return 1;
        }

        espix_printf(s, "vnc: listening on port %u\n", (unsigned)port);
        print_reach(s, port);
        return 0;
    }

    if (strcmp(sub, "stop") == 0) {
        if (!espix_display_vnc_running()) {
            espix_printf(s, "vnc: already stopped\n");
            return 0;
        }
        espix_display_vnc_stop();
        if (espix_display_ready()) {
            espix_printf(s, "vnc: stopped (the desktop is still up; "
                            "'display stop' frees it)\n");
        } else {
            espix_printf(s, "vnc: stopped\n");
        }
        return 0;
    }

    /* Both apply to the next connection, so the server may be running. */
    const bool password = strcmp(sub, "password") == 0;
    if (password || strcmp(sub, "nopassword") == 0) {
        if (s->uid != 0) {
            espix_eprintf(s, "vnc: only root may see or change the password\n");
            return 1;
        }
        if (password && argc > 2) {
            espix_display_vnc_set_password(argv[2]);
            if (strlen(argv[2]) > 8) {
                espix_printf(s, "vnc: note: VNC uses only the first 8 characters\n");
            }
        } else if (password) {
            char pw[9];
            espix_printf(s, "%s\n", espix_display_vnc_password(pw) ? pw : "vnc: no password this boot");
        } else {
            espix_display_vnc_set_password(NULL);
            espix_printf(s, "vnc: no password for the rest of this boot\n");
        }
        return 0;
    }

    espix_eprintf(s, "usage: vnc [start [port] | stop | status | "
                     "password [new] | nopassword]\n");
    return 1;
}

/*
 * The desktop without a viewer attached. This is what a panel would use, and
 * what makes local input meaningful with no network involved at all -- which is
 * the reason the display and its backends are separate things.
 */
static int cmd_display(espix_session_t *s, int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : NULL;

    if (sub == NULL || strcmp(sub, "status") == 0) {
        espix_canvas_t *cv = espix_display_canvas();
        if (cv == NULL) {
            espix_printf(s, "display: down\n");
            return 0;
        }
        espix_printf(s, "display: %dx%d canvas up, vnc %s\n",
                     espix_canvas_width(cv), espix_canvas_height(cv),
                     espix_display_vnc_running() ? "attached" : "not attached");

        const char *fault = espix_display_accel_fault();
        if (fault != NULL) {
            espix_printf(s, "accelerator: %s\n", fault);
        }
        return 0;
    }

    if (strcmp(sub, "start") == 0) {
        const esp_err_t err = espix_display_start();
        if (err != ESP_OK) {
            espix_eprintf(s, "display: cannot start: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "display: %dx%d canvas up\n",
                     ESPIX_DISPLAY_W, ESPIX_DISPLAY_H);
        return 0;
    }

    if (strcmp(sub, "stop") == 0) {
        if (!espix_display_ready()) {
            espix_printf(s, "display: already down\n");
            return 0;
        }
        /*
         * Refused while a viewer is attached, rather than taking it down too:
         * the connection would be left holding a canvas that no longer exists,
         * and two commands say clearly what one command would have guessed at.
         */
        if (espix_display_vnc_running()) {
            espix_eprintf(s, "display: vnc is attached; stop that first\n");
            return 1;
        }
        espix_display_stop();
        espix_printf(s, "display: down\n");
        return 0;
    }

    /*
     * Which rectangles would be better off as a JPEG, asked directly.
     *
     * The same classifier the server runs on every rectangle it sends, and the
     * reason it is a command: the thresholds in it are worth setting from
     * measurements of actual content, and a file -- or the canvas itself, with
     * no argument -- is a great deal easier to point at than a running desktop
     * driven over RFB.
     */
    if (strcmp(sub, "classify") == 0) {
        espix_surface_t *img = NULL;
        uint8_t         *buf = NULL;
        const espix_px_t *px = NULL;
        int w = 0, h = 0, stride = 0;

        if (argc >= 3) {
            FILE *f = fopen(argv[2], "rb");

            if (f != NULL) {
                fseek(f, 0, SEEK_END);
                const long sz = ftell(f);
                fseek(f, 0, SEEK_SET);

                if (sz > 4 && sz < (4 << 20)) {
                    buf = malloc((size_t)sz);
                    if (buf != NULL && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
                        free(buf);
                        buf = NULL;
                    }
                    if (buf != NULL) {
                        img = espix_image_jpeg(buf, (size_t)sz);
                    }
                }
                fclose(f);
            }
            if (img == NULL) {
                espix_eprintf(s, "display classify: cannot read %s\n", argv[2]);
                free(buf);
                return 1;
            }
            px     = espix_surface_pixels(img);
            w      = espix_surface_width(img);
            h      = espix_surface_height(img);
            stride = w;
        } else {
            espix_canvas_t *cv = espix_display_canvas();

            if (cv == NULL) {
                espix_eprintf(s, "display classify: the display is down\n");
                return 1;
            }
            espix_canvas_lock(cv);
            px     = espix_canvas_pixels(cv);
            w      = espix_canvas_width(cv);
            h      = espix_canvas_height(cv);
            stride = w;
        }

        espix_display_class_t cl;
        espix_display_classify(px, stride, 0, 0, w, h, &cl);

        espix_printf(s, "classify %dx%d: %u colours, %u%% edges -> %s\n",
                     w, h, (unsigned)cl.colours,
                     (unsigned)(cl.pairs ? cl.edges * 100 / cl.pairs : 0),
                     cl.jpeg ? "JPEG" : "Hextile");

        if (argc < 3) {
            espix_canvas_unlock(espix_display_canvas());
        }
        espix_surface_free(img);
        free(buf);
        return 0;
    }

    if (strcmp(sub, "bench") == 0) {
        const size_t max  = 4096;
        const char  *path = (argc >= 3) ? argv[2] : "/home/esp/test.jpg";
        char        *out  = malloc(max);
        size_t       len  = 0;
        uint8_t     *jpg  = NULL;
        FILE        *f    = NULL;

        if (out == NULL) {
            espix_eprintf(s, "display bench: no memory\n");
            return 1;
        }
        size_t at = espix_display_bench(out, max);
        if ((f = fopen(path, "rb")) != NULL) {
            struct stat st;
            if (fstat(fileno(f), &st) == 0 && st.st_size <= JPEG_MAX && (jpg = malloc((size_t)st.st_size + 1)) != NULL) {
                len = fread(jpg, 1, (size_t)st.st_size, f);
                at += espix_image_bench(out + at, max - at, jpg, len);
            }
            fclose(f);
        }
        espix_write(s, out, at);
        free(jpg);
        free(out);
        return 0;
    }

    /*
     * Live resize. The canvas is reallocated in place and a connected viewer is
     * told with ExtendedDesktopSize, so this does not drop the connection -- a
     * client that never offered that encoding is dropped and reconnects at the
     * new size instead.
     */
    if (strcmp(sub, "size") == 0) {
        int w = 0, h = 0;
        if (argc < 3 || sscanf(argv[2], "%dx%d", &w, &h) != 2) {
            espix_eprintf(s, "usage: display size <w>x<h>\n");
            return 1;
        }
        if (!espix_display_size_ok(w, h)) {
            espix_eprintf(s, "display: %dx%d out of range (320x200 .. 1920x1200)\n",
                          w, h);
            return 1;
        }
        const esp_err_t err = espix_display_resize(w, h);
        if (err == ESP_ERR_INVALID_STATE) {
            espix_eprintf(s, "display: not up\n");
            return 1;
        }
        if (err == ESP_ERR_NO_MEM) {
            espix_eprintf(s, "display: no memory for a %dx%d canvas\n", w, h);
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "display: resize failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "display: %dx%d\n", w, h);
        return 0;
    }

    espix_eprintf(s, "usage: display [start | stop | status | size <w>x<h> | "
                     "bench [jpeg]]\n");
    return 1;
}

#if CONFIG_ESPIX_DESKTOP
/* The desktop, claimed and released; `ls` says what is on it and where. */
static int cmd_desktop(espix_session_t *s, int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : NULL;

    if (sub == NULL || strcmp(sub, "status") == 0) {
        const char *owner = espix_display_owner();
        espix_printf(s, "desktop: screen owner is %s\n",
                     owner[0] != '\0' ? owner : "(none -- the default content)");
        return 0;
    }

    if (strcmp(sub, "start") == 0) {
        const esp_err_t err = espix_desktop_start();
        if (err != ESP_OK) {
            /*
             * claim() has exactly one failure mode, and it is not this one: it
             * takes over rather than refusing, so "already on the screen" was
             * never what the error meant -- it printed the empty owner name and
             * read as nonsense. What it actually means is that there is no
             * canvas to claim, which is what `desktop start` as the first
             * command after a boot looks like.
             */
            espix_eprintf(s, "desktop: the display is down; 'display start' "
                             "or 'vnc start' brings it up\n");
            return 1;
        }
        espix_printf(s, "desktop: up\n");
        return 0;
    }

    if (strcmp(sub, "stop") == 0) {
        espix_desktop_stop();
        espix_printf(s, "desktop: down\n");
        return 0;
    }

    if (strcmp(sub, "open") == 0 && argc >= 3) {
        if (!espix_desktop_open(argv[2])) {
            espix_eprintf(s, "desktop: not running\n");
            return 1;
        }
        return 0;
    }

    if (strcmp(sub, "redraw") == 0) {
        if (!espix_desktop_redraw(!(argc >= 3 && strcmp(argv[2], "comp") == 0))) {
            espix_eprintf(s, "desktop: not running\n");
            return 1;
        }
        return 0;
    }

    if (strcmp(sub, "ls") == 0 || strcmp(sub, "bench") == 0) {
        char *out = malloc(4096);

        if (out == NULL) {
            return 1;
        }
        const bool   bench = sub[0] == 'b';
        const size_t got   = bench ? espix_desktop_bench(out, 4096) : espix_desktop_describe(out, 4096);

        if (got == 0) {
            espix_eprintf(s, "desktop: not running\n");
            free(out);
            return 1;
        }
        for (char *line = out, *nl; *line != '\0'; line = nl + 1) {
            nl = strchr(line, '\n');
            if (nl == NULL) {
                espix_printf(s, "%s\n", line);
                break;
            }
            *nl = '\0';
            espix_printf(s, "%s\n", line);
        }
        free(out);
        return 0;
    }

    espix_eprintf(s, "usage: desktop [start | stop | status | ls | bench | redraw [comp] | open <app | path>]\n");
    return 1;
}
#endif

static espix_cmd_t s_display_cmds[] = {
    { .name = "vnc", .fn = cmd_vnc,
      .service = true,
      .help = "The VNC server: any VNC viewer is the monitor, keyboard and mouse.\n\n"
              "Run it as a service, with the desktop on it:\n"
              "  sudo systemctl enable --now desktop\n"
              "  sudo vnc password      # what the viewer asks for",
      .usage = "vnc [start [port] | stop | status | password [new] | nopassword]" },
    { .name = "display", .fn = cmd_display,
      .service = true,
      .help = "The screen without VNC: the canvas a panel or local input uses.",
      .usage = "display [start | stop | status | size <w>x<h> | bench [jpeg]]" },
#if CONFIG_ESPIX_DESKTOP
    { .name = "desktop", .fn = cmd_desktop,
      .service = true,
      .help = "The desktop: windows, a taskbar and the apps it ships with.\n\n"
              "  open      start an app in a window\n"
              "  ls        the windows, and where they are\n"
              "  redraw    paint everything again\n\n"
              "Run it as a service:\n"
              "  sudo systemctl enable --now desktop\n"
              "  sudo vnc password      # what the viewer asks for",
      .usage = "desktop [start | stop | status | ls | bench | redraw [comp] | open <app | path>]" },
#endif
};

void espix_cmds_register_display(void)
{
    espix_cmds_register_table(s_display_cmds,
                              sizeof(s_display_cmds) / sizeof(s_display_cmds[0]));
}
