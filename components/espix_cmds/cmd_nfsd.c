/*
 * nfsd -- the NFSv3 server. Run it as nfsd.service, or the way a Unix daemon
 * runs in the foreground, which is the same thing.
 */

#include <stdio.h>
#include <string.h>

#include "espix_cmds_priv.h"
#include "espix_kernel.h"
#include "espix_nfsd.h"
#include "espix_proc.h"

/* Run by a unit, it is a process, and stops when asked; run by hand, it stops
 * when the system is going down. Either way the daemon learns it, and returns. */
static bool keep_going(void)
{
    return !espix_proc_stopping();
}

static int cmd_nfsd(espix_session_t *s, int argc, char **argv)
{
    if (s->uid != 0 && !(argc > 1 && strcmp(argv[1], "exports") == 0)) {
        espix_eprintf(s, "nfsd: only root may serve files\n");
        return 1;
    }

    if (argc > 1 && strcmp(argv[1], "trace") == 0) {
        if (argc > 2 && strcmp(argv[2], "on") == 0) {
            espix_nfsd_trace(true);
            espix_printf(s, "nfsd: tracing to /tmp/nfsd.trace\n");
            return 0;
        }
        if (argc > 2 && strcmp(argv[2], "off") == 0) {
            espix_nfsd_trace(false);
            espix_printf(s, "nfsd: tracing off\n");
            return 0;
        }
        espix_printf(s, "nfsd: tracing %s\n",
                     espix_nfsd_tracing() ? "on" : "off");
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "reload") == 0) {
        espix_nfsd_reload();
        espix_printf(s, "nfsd: rereading /etc/exports (within five seconds)\n");
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "exports") == 0) {
        const int n = espix_nfsd_export_count();
        for (int i = 0; i < n; i++) {
            const char *path, *who;
            if (espix_nfsd_export_info(i, &path, &who)) {
                espix_printf(s, "nfsd:   %s  %s\n", path, who);
            }
        }
        if (n == 0) {
            espix_printf(s, "nfsd: no exports in /etc/exports\n");
        }
        return 0;
    }

    if (argc > 1 && (strcmp(argv[1], "start") != 0)) {
        espix_eprintf(s, "usage: nfsd [exports | reload | trace [on|off]]\n");
        return 1;
    }

    espix_printf(s, "nfsd: serving; stop the unit or close the session to end it\n");
    const esp_err_t e = espix_nfsd_run(keep_going);
    if (e != ESP_OK) {
        espix_eprintf(s, "nfsd: %s\n", esp_err_to_name(e));
        return 1;
    }
    return 0;
}

static espix_cmd_t s_nfsd_cmds[] = {
    { .name = "nfsd", .fn = cmd_nfsd,
      .service = true,
      .help = "The NFSv3 server. With no word it serves until it is stopped.\n\n"
              "  exports   what it made of /etc/exports, options and all\n"
              "  reload    read /etc/exports again\n"
              "  trace     append every request to /tmp/nfsd.trace\n\n"
              "Folders to share go in /etc/exports. Run it as a service:\n"
              "  sudo systemctl enable --now nfsd",
      .usage = "nfsd [exports | reload | trace [on|off]]" },
};

void espix_cmds_register_nfsd(void)
{
    espix_cmds_register_table(s_nfsd_cmds,
                              sizeof(s_nfsd_cmds) / sizeof(s_nfsd_cmds[0]));
}
