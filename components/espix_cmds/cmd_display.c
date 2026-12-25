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

#include "sdkconfig.h"

#include "espix_cmds_priv.h"
#include "espix_desktop.h"
#include "espix_display.h"
#include "espix_net.h"
#include "espix_shell.h"

#define VNC_DEFAULT_PORT 5900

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

/* How authentication is configured, for status and for the start warning. */
static const char *auth_str(void)
{
    if (!espix_display_vnc_auth_required()) {
        return "off";
    }
    return espix_display_vnc_auth_is_default()
               ? "VNC, built-in default (" ESPIX_DISPLAY_VNC_DEFAULT_PASSWORD ")"
               : "VNC, custom password";
}

static int cmd_vnc(espix_session_t *s, int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : NULL;

    if (sub == NULL || strcmp(sub, "status") == 0) {
        if (!espix_display_vnc_running()) {
            espix_printf(s, "vnc: stopped (authentication %s)\n", auth_str());
            return 0;
        }
        const uint16_t port = espix_display_vnc_port();
        espix_printf(s, "vnc: listening on port %u, %d client(s)\n",
                     (unsigned)port, espix_display_vnc_clients());
        if (espix_display_vnc_clients() > 0) {
            espix_printf(s, "vnc: connected: %s\n", espix_display_vnc_peer());
            espix_printf(s, "vnc: client %s\n", espix_display_vnc_encodings());
        }
        espix_printf(s, "vnc: authentication: %s\n", auth_str());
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
        if (espix_display_vnc_auth_is_default()) {
            espix_printf(s, "vnc: using the built-in password '%s'; a client "
                            "that asks for one gets it, and TigerVNC and "
                            "RealVNC are offered none. Change it with "
                            "'vnc password <pw>'\n",
                         ESPIX_DISPLAY_VNC_DEFAULT_PASSWORD);
        }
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

    /*
     * The password applies to the next connection, so it can be set or cleared
     * while the server is running.
     */
    if (strcmp(sub, "password") == 0) {
        if (argc <= 2) {
            espix_eprintf(s, "vnc: password needs a value\n");
            return 1;
        }
        espix_display_vnc_set_password(argv[2]);
        if (strlen(argv[2]) > 8) {
            espix_printf(s, "vnc: note: VNC uses only the first 8 characters\n");
        }
        espix_printf(s, "vnc: authentication required from now on\n");
        return 0;
    }

    if (strcmp(sub, "nopassword") == 0) {
        espix_display_vnc_set_password(NULL);
        espix_printf(s, "vnc: authentication off for this boot "
                        "(the built-in default returns at the next one)\n");
        return 0;
    }

    espix_eprintf(s, "usage: vnc [start [port] | stop | status | "
                     "password <pw> | nopassword]\n");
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

    /*
     * The software path, measured, before there is anything to compare it
     * with. Mpx/s rather than MB/s because bytes per pixel is a convention and
     * pixels per second is not -- and it is the figure the accelerators have to
     * beat on this board rather than on another one.
     */
    if (strcmp(sub, "bench") == 0) {
        espix_display_bench_t rows[ESPIX_DISPLAY_BENCH_MAX];
        size_t n = espix_display_bench(rows, ESPIX_DISPLAY_BENCH_MAX);

        /*
         * A JPEG row, and the one row that needs an input rather than a size:
         * decoding is not an operation to sweep, it is the whole of one file,
         * and the comparison worth having is the two paths on the same picture.
         * So it comes from a path -- the viewer's own test.jpg by default --
         * rather than from a synthetic size, and it is simply absent when there
         * is no file to decode.
         */
        if (n < ESPIX_DISPLAY_BENCH_MAX) {
            const char *path = argc >= 3 ? argv[2] : "/home/esp/test.jpg";
            uint8_t    *jpg  = NULL;
            size_t      len  = 0;
            FILE       *f    = fopen(path, "rb");

            if (f != NULL) {
                fseek(f, 0, SEEK_END);
                const long sz = ftell(f);
                fseek(f, 0, SEEK_SET);

                if (sz > 4 && sz < (4 << 20)) {
                    jpg = malloc((size_t)sz);
                    if (jpg != NULL && fread(jpg, 1, (size_t)sz, f) != (size_t)sz) {
                        free(jpg);
                        jpg = NULL;
                    }
                    if (jpg != NULL) {
                        len = (size_t)sz;
                    }
                }
                fclose(f);
            }

            if (jpg == NULL) {
                espix_eprintf(s, "display bench: cannot read %s\n", path);
            } else {
                if (espix_image_bench(&rows[n], jpg, len)) {
                    n++;
                }
                free(jpg);
            }
        }

        espix_printf(s, "%-5s %-9s %6s %9s %10s %9s %10s  %s\n",
                     "OP", "SIZE", "ITERS", "SW ms", "SW Mpx/s",
                     "HW ms", "HW Mpx/s", "PATH");
        for (size_t i = 0; i < n; i++) {
            const espix_display_bench_t *r = &rows[i];
            char size[16];
            char hw_ms[16]  = "-";
            char hw_mpx[16] = "-";
            snprintf(size, sizeof(size), "%dx%d", r->w, r->h);

            if (r->us_sw == 0) {
                espix_printf(s, "%-5s %-9s %6u %9s %10s %9s %10s  %s\n",
                             r->op, size, (unsigned)r->iters, "no memory",
                             "-", "-", "-", "-");
                continue;
            }

            const uint64_t px = r->px_per_iter * r->iters;

            if (r->us_hw != 0) {
                const uint64_t hw10 = px * 10 / r->us_hw;
                snprintf(hw_ms, sizeof(hw_ms), "%u.%01u",
                         (unsigned)(r->us_hw / 1000),
                         (unsigned)((r->us_hw / 100) % 10));
                snprintf(hw_mpx, sizeof(hw_mpx), "%u.%01u",
                         (unsigned)(hw10 / 10), (unsigned)(hw10 % 10));
            }

            const uint64_t mpx10 = px * 10 / r->us_sw;      /* Mpx/s, times ten */

            espix_printf(s, "%-5s %-9s %6u %6u.%01u %7u.%01u %9s %10s  %s\n",
                         r->op, size, (unsigned)r->iters,
                         (unsigned)(r->us_sw / 1000),
                         (unsigned)((r->us_sw / 100) % 10),
                         (unsigned)(mpx10 / 10), (unsigned)(mpx10 % 10),
                         hw_ms, hw_mpx,
                         r->hw != NULL ? r->hw : "-");
        }

        /* A fast wrong answer is worse than a slow right one, so the path is
         * checked against the pixels before its numbers are worth reading. */
        int any_hw = 0, all_ok = 1;
        for (size_t i = 0; i < n; i++) {
            if (rows[i].hw != NULL) {
                any_hw = 1;
                if (!rows[i].hw_ok) {
                    all_ok = 0;
                }
            }
        }
        if (any_hw) {
            espix_printf(s, "\naccelerated path %s\n",
                         all_ok ? "verified: every pixel matches the software path"
                                : "FAILED verification -- the HW numbers are wrong");
        }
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

    if (strcmp(sub, "dmatest") == 0) {
        const int  secs   = (argc >= 3) ? atoi(argv[2]) : 20;
        const bool serial = (argc >= 4) && strcmp(argv[3], "serial") == 0;
        char       out[200];

        const int bad = espix_display_dma_stress(secs, serial, out, sizeof(out));
        espix_printf(s, "%s", out);
        return bad == 0 ? 0 : 1;
    }

    if (strcmp(sub, "ppatest") == 0) {
        const int iters = (argc >= 3) ? atoi(argv[2]) : 200;
        char     *out   = malloc(2048);

        if (out == NULL) {
            espix_eprintf(s, "display ppatest: no memory\n");
            return 1;
        }
        const bool tight = (argc >= 4) && strcmp(argv[3], "tight") == 0;
        const int  bad   = espix_display_ppa_stress(iters, tight, out, 2048);
        espix_printf(s, "%s", out);
        free(out);
        return bad == 0 ? 0 : 1;
    }

    espix_eprintf(s, "usage: display [start | stop | status | size <w>x<h> | "
                     "bench [jpeg] | ppatest [n [tight]]]\n");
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
              "  sudo systemctl enable --now vnc desktop",
      .usage = "vnc [start [port] | stop | status | password <pw> | nopassword]" },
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
              "  sudo systemctl enable --now vnc desktop",
      .usage = "desktop [start | stop | status | ls | bench | redraw [comp] | open <app | path>]" },
#endif
};

void espix_cmds_register_display(void)
{
    espix_cmds_register_table(s_display_cmds,
                              sizeof(s_display_cmds) / sizeof(s_display_cmds[0]));
}
