/*
 * SSH user authentication (RFC 4252): a public key of the user's (ssh_pubkey.c),
 * or their password.
 *
 * The shape of the exchange is dictated by how clients behave rather than by
 * what a server would design: OpenSSH probes with "none" to discover which
 * methods exist, then offers every public key it has, and only then asks the
 * user for a password. All of those arrive as USERAUTH_REQUEST, and each refusal
 * names the methods, or the client is left with nothing to try.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_auth.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "ssh_priv.h"

#define TAG "sshauth"

#define SERVICE_USERAUTH   "ssh-userauth"
#define SERVICE_CONNECTION "ssh-connection"

/* OpenSSH's server settings, those of them there are: PasswordAuthentication and PermitRootLogin. */
#define CONFIG_PATH "/etc/ssh/sshd_config"

/*
 * Password attempts before the connection is dropped. OpenSSH's client offers
 * three prompts by default, so matching that avoids the client appearing to
 * hang up on itself mid-prompt.
 */
#define MAX_PASSWORD_TRIES 3

/*
 * Total requests, including the "none" probe and every public key offered.
 * A client with several keys legitimately sends a handful; anything far beyond
 * that is not a real client and should not be able to keep a task busy.
 */
#define MAX_REQUESTS 24

/* Delay after a wrong password. Not a real defence — an attacker can open a new
 * connection — but it takes online guessing from thousands per second to a
 * handful, for one line and no complexity. */
#define FAIL_DELAY_MS 1000

/* `key`'s value in sshd_config, its first as sshd has it, or `value` as it was. */
static void config_get(const char *key, char *value, size_t len)
{
    FILE *const f = fopen(CONFIG_PATH, "r");
    char        line[128];
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        char *save = NULL;
        const char *const name = strtok_r(line, " \t=\r\n", &save);
        const char *const v    = strtok_r(NULL, " \t=\r\n", &save);
        if (name != NULL && strcasecmp(name, "Match") == 0) {
            break;                      /* what follows is for some logins only */
        }
        if (name != NULL && v != NULL && strcasecmp(name, key) == 0) {
            strlcpy(value, v, len);
            break;
        }
    }
    if (f != NULL) {
        fclose(f);
    }
}

/* Whether `user` may log in this way. root may by key, and by password only where the settings say so. */
static bool may_log_in(const char *user, bool by_password)
{
    char password[8] = "yes", root[24] = "prohibit-password";
    config_get("PasswordAuthentication", password, sizeof(password));
    if (by_password && strcasecmp(password, "no") == 0) {
        return false;
    }
    if (strcmp(user, "root") == 0) {
        config_get("PermitRootLogin", root, sizeof(root));
        return strcasecmp(root, "yes") == 0 || (!by_password && strcasecmp(root, "no") != 0);
    }
    return true;
}

static esp_err_t send_failure(ssh_conn_t *c)
{
    ssh_buf_t b;
    ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));

    ssh_put_u8(&b, SSH_MSG_USERAUTH_FAILURE);
    ssh_put_cstr(&b, may_log_in("", true) ? "publickey,password" : "publickey");
    ssh_put_u8(&b, 0);      /* not a partial success */

    return ssh_packet_write(c, &b);
}

static esp_err_t send_success(ssh_conn_t *c)
{
    ssh_buf_t b;
    ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));
    ssh_put_u8(&b, SSH_MSG_USERAUTH_SUCCESS);
    return ssh_packet_write(c, &b);
}

/*
 * The publickey method. Without a signature the client only asks whether a key
 * would do, so that it need not unlock one for nothing. With one, what is signed is
 * the session's id and the request up to the signature, so that neither can be
 * used again elsewhere. `in` is past the method's name; true once `user` is in.
 */
static bool try_pubkey(ssh_conn_t *c, ssh_buf_t *in, const char *user, bool *answered)
{
    size_t               alg_len = 0, blob_len = 0, sig_len = 0;
    const bool           has_sig = ssh_get_bool(in);
    const uint8_t *const alg     = ssh_get_string(in, &alg_len);
    const uint8_t *const blob    = ssh_get_string(in, &blob_len);
    const size_t         signed_len = in->pos;

    if (alg == NULL || blob == NULL || !ssh_pubkey_usable(alg, alg_len, blob, blob_len) ||
        !may_log_in(user, false) || !ssh_pubkey_authorized(user, blob, blob_len)) {
        return false;
    }
    if (!has_sig) {
        ssh_buf_t b;
        ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));
        ssh_put_u8(&b, SSH_MSG_USERAUTH_PK_OK);
        ssh_put_string(&b, alg, alg_len);
        ssh_put_string(&b, blob, blob_len);
        *answered = ssh_packet_write(c, &b) == ESP_OK;
        return false;
    }

    const uint8_t *const sig = ssh_get_string(in, &sig_len);
    const size_t         room = 4 + SSH_HASH_LEN + signed_len;
    uint8_t       *const msg = espix_any_malloc(room);
    if (sig == NULL || msg == NULL) {
        free(msg);
        return false;
    }
    ssh_buf_t m;
    ssh_buf_init(&m, msg, room);
    ssh_put_string(&m, c->session_id, SSH_HASH_LEN);
    ssh_put_raw(&m, c->in_payload, signed_len);
    const bool ok = !m.bad && ssh_pubkey_verify(alg, alg_len, blob, blob_len, sig, sig_len, msg, m.len);
    free(msg);
    if (ok) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s authenticated by key (%.*s)", user, (int)alg_len, (const char *)alg);
    } else {
        espix_klog(ESPIX_KLOG_WARN, TAG, "bad signature from a key of %s's", user);
        ssh_server_note_rejection();
        vTaskDelay(pdMS_TO_TICKS(FAIL_DELAY_MS));
    }
    return ok;
}

/* SERVICE_REQUEST must name ssh-userauth before anything else may happen. */
static esp_err_t accept_service(ssh_conn_t *c)
{
    if (ssh_packet_read(c) != ESP_OK) {
        return ESP_FAIL;
    }
    if (c->in_payload[0] != SSH_MSG_SERVICE_REQUEST) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "expected SERVICE_REQUEST, got %u",
                   c->in_payload[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ssh_buf_t in;
    ssh_buf_read_from(&in, c->in_payload, c->in_len);
    ssh_skip(&in, 1);

    size_t         name_len = 0;
    const uint8_t *name = ssh_get_string(&in, &name_len);
    if (in.bad || name == NULL ||
        name_len != strlen(SERVICE_USERAUTH) ||
        memcmp(name, SERVICE_USERAUTH, name_len) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "unsupported service requested");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ssh_buf_t b;
    ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));
    ssh_put_u8(&b, SSH_MSG_SERVICE_ACCEPT);
    ssh_put_cstr(&b, SERVICE_USERAUTH);
    return ssh_packet_write(c, &b);
}

esp_err_t ssh_auth_run(ssh_conn_t *c)
{
    if (accept_service(c) != ESP_OK) {
        return ESP_FAIL;
    }

    unsigned tries    = 0;
    unsigned requests = 0;

    while (requests++ < MAX_REQUESTS) {
        if (ssh_packet_read(c) != ESP_OK) {
            return ESP_FAIL;    /* client gave up */
        }

        const uint8_t msg = c->in_payload[0];

        /* Both are legal at any time and carry nothing we need. */
        if (msg == SSH_MSG_IGNORE || msg == SSH_MSG_DEBUG) {
            requests--;
            continue;
        }
        if (msg == SSH_MSG_DISCONNECT) {
            return ESP_FAIL;
        }
        if (msg != SSH_MSG_USERAUTH_REQUEST) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "unexpected message %u", msg);
            return ESP_ERR_INVALID_RESPONSE;
        }

        ssh_buf_t in;
        ssh_buf_read_from(&in, c->in_payload, c->in_len);
        ssh_skip(&in, 1);

        size_t         user_len = 0, svc_len = 0, method_len = 0;
        const uint8_t *user   = ssh_get_string(&in, &user_len);
        const uint8_t *svc    = ssh_get_string(&in, &svc_len);
        const uint8_t *method = ssh_get_string(&in, &method_len);

        if (in.bad || user == NULL || svc == NULL || method == NULL) {
            return ESP_ERR_INVALID_SIZE;
        }

        /* The only service worth authenticating for. */
        if (svc_len != strlen(SERVICE_CONNECTION) ||
            memcmp(svc, SERVICE_CONNECTION, svc_len) != 0) {
            ssh_send_disconnect(c, SSH_DISCONNECT_SERVICE_NOT_AVAILABLE,
                                "unknown service");
            return ESP_ERR_NOT_SUPPORTED;
        }

        /* Copy the name before any further parsing; it points into in_buf,
         * which the reply will overwrite. Over-long names cannot match an
         * account, so they simply fail. */
        char name[sizeof(c->user)];
        if (user_len >= sizeof(name)) {
            send_failure(c);
            continue;
        }
        memcpy(name, user, user_len);
        name[user_len] = '\0';

        if (method_len == strlen("publickey") &&
            memcmp(method, "publickey", method_len) == 0) {
            bool answered = false;
            if (try_pubkey(c, &in, name, &answered)) {
                strlcpy(c->user, name, sizeof(c->user));
                return send_success(c);
            }
            if (!answered) {
                send_failure(c);
            }
            continue;
        }

        if (method_len != strlen("password") ||
            memcmp(method, "password", method_len) != 0 ||
            !may_log_in(name, true)) {
            /* The "none" probe, a method there is none of, or one switched off. */
            send_failure(c);
            continue;
        }

        /* RFC 4252 §8: boolean says whether a password *change* follows. We do
         * not support changing a password mid-login; `passwd` exists for that. */
        const bool changing = ssh_get_bool(&in);

        size_t         pw_len = 0;
        const uint8_t *pw = ssh_get_string(&in, &pw_len);
        if (in.bad || pw == NULL) {
            return ESP_ERR_INVALID_SIZE;
        }
        if (changing) {
            send_failure(c);
            continue;
        }

        char password[ESPIX_PASSWORD_MAX];
        if (pw_len >= sizeof(password)) {
            /* Too long to be one of ours; treat as a failed attempt rather
             * than a protocol error. */
            tries++;
            send_failure(c);
            continue;
        }
        memcpy(password, pw, pw_len);
        password[pw_len] = '\0';

        const bool ok = espix_auth_verify(name, password);

        /* Clear it promptly: the packet buffer is reused, but this copy is
         * ours and would otherwise sit on the stack for the session's life. */
        memset(password, 0, sizeof(password));

        if (ok) {
            strlcpy(c->user, name, sizeof(c->user));
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s authenticated", c->user);
            return send_success(c);
        }

        tries++;
        ssh_server_note_rejection();
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "failed password for %s (attempt %u of %d)",
                   name, tries, MAX_PASSWORD_TRIES);

        vTaskDelay(pdMS_TO_TICKS(FAIL_DELAY_MS));

        if (tries >= MAX_PASSWORD_TRIES) {
            ssh_send_disconnect(c, SSH_DISCONNECT_NO_MORE_AUTH_METHODS,
                                "too many authentication failures");
            return ESP_ERR_INVALID_STATE;
        }

        send_failure(c);
    }

    espix_klog(ESPIX_KLOG_WARN, TAG, "too many auth requests; dropping");
    ssh_send_disconnect(c, SSH_DISCONNECT_NO_MORE_AUTH_METHODS,
                        "too many requests");
    return ESP_ERR_INVALID_STATE;
}
