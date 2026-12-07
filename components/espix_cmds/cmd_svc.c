/*
 * service -- what the supervisor is doing.
 *
 * Listing is the point. A unit is not a job, so the jobs table cannot show it,
 * and without this the only way to know whether a daemon started is to read the
 * klog. The verbs are small because the supervisor does the work: start and
 * stop set the intent, and the next tick acts on it.
 */

#include <stdio.h>
#include <string.h>

#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_svc.h"

static const char *state_of(const espix_svc_info_t *u)
{
    if (u->pid != ESPIX_PID_NONE) {
        return u->stopping ? "stopping" : "running";
    }
    if (u->waiting && u->enabled) {
        return "waiting";
    }
    if (u->every_s > 0) {
        /* Between runs: waiting for its next due time, not starting. */
        return u->enabled ? "scheduled" : "stopped";
    }
    if (u->always) {
        return u->enabled ? "starting" : "stopped";
    }
    if (u->ran) {
        /* A oneshot that has run. It exited; its effect did not -- wg0 is up
         * after "vpn once vpn up" leaves, and that is not a failure. */
        return u->last_ok ? "done" : "failed";
    }
    return "stopped";
}

static int cmd_service(espix_session_t *s, int argc, char **argv)
{
    if (argc == 1) {
        const int n = espix_svc_count();
        if (espix_fs_root_state() == ESPIX_FS_ROOT_ABSENT) {
            espix_printf(s, "emergency mode: no rootfs; units are not started "
                            "(see dmesg)\n");
        } else if (espix_svc_safe_mode()) {
            espix_printf(s, "safe mode: a core dump is stored; units are not "
                            "started (coredump erase, then service reload)\n");
        }
        if (n == 0) {
            espix_printf(s, "no units\n");
            return 0;
        }

        espix_printf(s, "%-16s %-8s %-6s %s\n", "NAME", "PID", "RESTART",
                     "STATE");
        for (int i = 0; i < n; i++) {
            espix_svc_info_t u;
            if (!espix_svc_info(i, &u)) {
                continue;
            }
            espix_printf(s, "%-16s %-8d %-6s %s\n", u.name,
                         (u.pid == ESPIX_PID_NONE) ? -1 : (int)u.pid,
                         u.always ? "always"
                                  : (u.every_s ? "every" : "once"),
                         state_of(&u));
        }
        return 0;
    }

    if (strcmp(argv[1], "reload") == 0) {
        /*
         * Root's, because the file is: /etc/units is 0600 -- a unit line is a
         * root command line and can carry a password -- and a reload is what
         * reads it. The split systemctl draws: daemon-reload is root,
         * list-units is not. Listing here stays open to everyone.
         */
        if (s != NULL && s->uid != 0) {
            espix_eprintf(s, "service: only root may reload the units\n");
            return 1;
        }

        const esp_err_t err = espix_svc_reload();
        if (err != ESP_OK) {
            espix_eprintf(s, "service: reload failed: %s\n",
                          esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "reloaded\n");
        return 0;
    }

    if (argc != 3) {
        espix_eprintf(s, "usage: service [start|stop|restart] <name> | reload\n");
        return 1;
    }

    esp_err_t err;
    if (strcmp(argv[1], "start") == 0) {
        err = espix_svc_start(argv[2]);
    } else if (strcmp(argv[1], "stop") == 0) {
        err = espix_svc_stop(argv[2]);
    } else if (strcmp(argv[1], "restart") == 0) {
        (void)espix_svc_stop(argv[2]);
        err = espix_svc_start(argv[2]);
    } else {
        espix_eprintf(s, "service: unknown verb '%s'\n", argv[1]);
        return 1;
    }

    if (err != ESP_OK) {
        espix_eprintf(s, "service: %s: %s\n", argv[2], esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static espix_cmd_t s_svc_cmds[] = {
    { .name = "service", .fn = cmd_service,
      .help = "list or manage the units espix runs at boot",
      .usage = "service [start|stop|restart] <name> | reload" },
};

void espix_cmds_register_svc(void)
{
    espix_cmds_register_table(s_svc_cmds,
                              sizeof(s_svc_cmds) / sizeof(s_svc_cmds[0]));
}
