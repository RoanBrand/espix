/*
 * smbd -- the SMB2/3 file server. Run it as smbd.service, or the way a Unix
 * daemon runs in the foreground, which is the same thing.
 */

#include <stdio.h>
#include <string.h>

#include "espix_cmds_priv.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_smbd.h"

/* Run by a unit, it is a process, and stops when asked; run by hand, it stops
 * when the system is going down. Either way the daemon learns it, and returns. */
static bool keep_going(void)
{
    return !espix_proc_stopping();
}

static int cmd_smbd(espix_session_t *s, int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "exports") == 0) {
        espix_printf(s, "smbd: sharing %s as '%s'\n",
                     espix_smbd_path(), espix_smbd_share());
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "start") != 0) {
        espix_eprintf(s, "usage: smbd [exports]\n");
        return 1;
    }

    if (s->uid != 0) {
        espix_eprintf(s, "smbd: only root may serve files\n");
        return 1;
    }

    espix_printf(s, "smbd: serving; stop the unit or close the session to end it\n");
    const esp_err_t e = espix_smbd_run(keep_going);
    if (e != ESP_OK) {
        espix_eprintf(s, "smbd: %s\n", esp_err_to_name(e));
        return 1;
    }
    return 0;
}

static espix_cmd_t s_smbd_cmds[] = {
    { .name = "smbd", .fn = cmd_smbd,
      .service = true,
      .help = "The SMB server, for Windows, macOS, Linux and phones. With no word it serves\n"
              "until it is stopped; 'exports' prints the share.\n\n"
              "/etc/smb.conf, a key=value to a line, read at the start:\n"
              "  share, path     the share's name (home) and its folder (/home)\n"
              "  user, password  who may log in; their files are their account's\n"
              "  guest account   whose files a guest's are (nobody)\n\n"
              "Run it as a service:\n"
              "  sudo systemctl enable --now smbd",
      .usage = "smbd [exports]" },
};

void espix_cmds_register_smbd(void)
{
    espix_cmds_register_table(s_smbd_cmds,
                              sizeof(s_smbd_cmds) / sizeof(s_smbd_cmds[0]));
}
