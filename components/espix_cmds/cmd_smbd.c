/*
 * smbd -- the SMB2/3 file server. Run it as smbd.service, or the way a Unix
 * daemon runs in the foreground, which is the same thing.
 */

#include <stdio.h>
#include <string.h>

#include "mbedtls/platform_util.h"

#include "espix_auth.h"
#include "espix_cmds_priv.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_smbd.h"
#include "espix_svc.h"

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

static int cmd_smbpasswd(espix_session_t *s, int argc, char **argv)
{
    const bool remove = argc > 1 && strcmp(argv[1], "-x") == 0;
    const int  first  = 1 + (remove || (argc > 1 && strcmp(argv[1], "-a") == 0));
    if (first >= argc || argv[first][0] == '-' || argc > first + (remove ? 1 : 2)) {
        espix_eprintf(s, "usage: smbpasswd [-a | -x] <user> [new-password]\n");
        return 1;
    }
    if (s->uid != 0) {
        espix_eprintf(s, "smbpasswd: only root may set SMB passwords\n");
        return 1;
    }

    const char *const user = argv[first];
    char              typed[ESPIX_PASSWORD_MAX + 1] = "";
    espix_user_t      u;
    if (!remove && espix_auth_lookup(user, &u) != ESP_OK) {
        espix_eprintf(s, "smbpasswd: %s: no such user\n", user);
        return 1;
    }
    if (!remove && first + 1 == argc && !espix_cmd_new_password(s, "smbpasswd", typed, sizeof(typed))) {
        return 1;
    }
    const esp_err_t err = remove ? espix_smbd_passwd_remove(user)
                                 : espix_smbd_passwd_set(user, (first + 1 < argc) ? argv[first + 1] : typed);
    mbedtls_platform_zeroize(typed, sizeof(typed));
    if (err != ESP_OK) {
        espix_eprintf(s, "smbpasswd: %s: %s\n", user,
                      (err == ESP_ERR_NOT_FOUND) ? "has no SMB password" : esp_err_to_name(err));
        return 1;
    }
    espix_printf(s, "%s %s\n", user, remove ? "can no longer log in over SMB" : "may log in over SMB");

    espix_svc_info_t smbd;
    if (!remove && espix_svc_find("smbd.service", &smbd) && smbd.state != ESPIX_SVC_ACTIVE) {
        espix_printf(s, "smbd is not running; start it with 'systemctl %s smbd'\n",
                     smbd.enabled ? "start" : "enable --now");
    }
    return 0;
}

static espix_cmd_t s_smbd_cmds[] = {
    { .name = "smbd", .fn = cmd_smbd,
      .service = true,
      .help = "The SMB server, for Windows, macOS, Linux and phones. With no word it serves\n"
              "until it is stopped; 'exports' prints the share.\n\n"
              "An account may log in once it has an SMB password:\n"
              "  sudo smbpasswd -a esp\n"
              "  sudo systemctl enable --now smbd\n\n"
              "/etc/smb.conf, a key=value to a line, read at the start:\n"
              "  share, path     the share's name (home) and its folder (/home)\n"
              "  guest ok        'yes' lets anybody in, without a password (no)\n"
              "  guest account   whose files a guest's are (nobody)",
      .usage = "smbd [exports]" },
    { .name = "smbpasswd", .fn = cmd_smbpasswd,
      .service = true,
      .help = "Give an account a password for SMB, or take it away with -x. It is apart from\n"
              "the one for logging in here, and asked for unless given.",
      .usage = "smbpasswd [-a | -x] <user> [new-password]" },
};

void espix_cmds_register_smbd(void)
{
    espix_cmds_register_table(s_smbd_cmds,
                              sizeof(s_smbd_cmds) / sizeof(s_smbd_cmds[0]));
}
