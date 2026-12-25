/*
 * sshd -- the SSH server, run as sshd.service. Stopping it
 * stops new logins; the ones already open carry on.
 */

#include "sdkconfig.h"

#include "espix_cmds_priv.h"
#include "espix_kernel.h"
#include "espix_proc.h"

#if CONFIG_ESPIX_SSH_ENABLED

#include "espix_ssh.h"

static bool keep_going(void)
{
    return !espix_proc_stopping();
}

static int cmd_sshd(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    const esp_err_t e = espix_ssh_run(keep_going);
    if (e != ESP_OK) {
        espix_eprintf(s, "sshd: %s\n", (e == ESP_ERR_INVALID_STATE)
                                       ? "already running" : esp_err_to_name(e));
        return 1;
    }
    return 0;
}

static espix_cmd_t s_sshd_cmds[] = {
    { .name = "sshd", .fn = cmd_sshd,
      .service = true,
      .help = "The SSH server: logins, commands, scp and sftp.\n\n"
              "Its settings are in /etc/ssh/sshd_config, and a user's keys in\n"
              "~/.ssh/authorized_keys. It runs as sshd.service, from boot.",
      .usage = "sshd" },
};

void espix_cmds_register_sshd(void)
{
    espix_cmds_register_table(s_sshd_cmds,
                              sizeof(s_sshd_cmds) / sizeof(s_sshd_cmds[0]));
}

#else

void espix_cmds_register_sshd(void)
{
}

#endif
