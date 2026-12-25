/*
 * /etc/smbpasswd, in Samba's format: who may log in, and the NT hash of the
 * password, which is what a client proves it knows.
 *
 *   name:uid:<LM hash, never kept>:<NT hash>:[U          ]:LCT-<hex time>:
 *
 * The hash has no salt and serves in place of the password, so the file is
 * root's alone and separate from /etc/shadow.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "mbedtls/platform_util.h"

#include "smb2.h"
#include "libsmb2.h"
#include "md4.h"

#include "espix_fs.h"
#include "espix_smbd.h"
#include "smbd_priv.h"

#define NT_HEX   32
#define LINE_LEN 160

static bool nt_hash(const char *password, char hex[NT_HEX + 1])
{
    struct smb2_utf16 *const wide = smb2_utf8_to_utf16(password);
    if (wide == NULL) {
        return false;
    }
    MD4_CTX       ctx;
    unsigned char hash[NT_HEX / 2];
    const size_t  len = (size_t)wide->len * 2;
    MD4Init(&ctx);
    MD4Update(&ctx, (unsigned char *)wide->val, len);
    MD4Final(hash, &ctx);
    for (size_t i = 0; i < sizeof(hash); i++) {
        snprintf(hex + 2 * i, 3, "%02X", hash[i]);
    }
    mbedtls_platform_zeroize(wide->val, len);
    mbedtls_platform_zeroize(hash, sizeof(hash));
    free(wide);
    return true;
}

/* Whether `line` is `user`'s, in any case, as Windows sends names. */
static bool is_line_of(const char *line, const char *user)
{
    const size_t n = strlen(user);
    return strncasecmp(line, user, n) == 0 && line[n] == ':';
}

bool smbd_passwd_any(void)
{
    char        line[LINE_LEN];
    FILE *const f   = fopen(ESPIX_SMBPASSWD_PATH, "r");
    const bool  any = f != NULL && fgets(line, sizeof(line), f) != NULL;
    if (f != NULL) {
        fclose(f);
    }
    mbedtls_platform_zeroize(line, sizeof(line));
    return any;
}

bool smbd_passwd_find(const char *user, espix_user_t *account, char secret[SMBD_SECRET_LEN])
{
    char        line[LINE_LEN];
    FILE *const f     = fopen(ESPIX_SMBPASSWD_PATH, "r");
    bool        found = false;
    while (f != NULL && !found && fgets(line, sizeof(line), f) != NULL) {
        char     name[ESPIX_USER_MAX], hash[NT_HEX + 1];
        unsigned uid;
        /* An account made anew under an old name has another uid, and no claim to its password. */
        found = is_line_of(line, user) &&
                sscanf(line, "%16[^:]:%u:%*32[^:]:%32[0-9A-Fa-f]", name, &uid, hash) == 3 &&
                strlen(hash) == NT_HEX && espix_auth_lookup(name, account) == ESP_OK && account->uid == uid;
        if (found) {
            snprintf(secret, SMBD_SECRET_LEN, "ntlm:%s", hash);
        }
        mbedtls_platform_zeroize(hash, sizeof(hash));
    }
    if (f != NULL) {
        fclose(f);
    }
    mbedtls_platform_zeroize(line, sizeof(line));
    return found;
}

/* The file without `user`'s line, and with `add` if there is one. */
static esp_err_t rewrite(const char *user, const char *add)
{
    char        line[LINE_LEN], tmp[64];
    FILE *const out = espix_fs_replace_open(ESPIX_SMBPASSWD_PATH, tmp, sizeof(tmp));
    if (out == NULL) {
        return ESP_FAIL;
    }
    bool        had = false;
    esp_err_t   err = espix_fs_chmod(tmp, 0600);
    FILE *const in  = fopen(ESPIX_SMBPASSWD_PATH, "r");
    while (err == ESP_OK && in != NULL && fgets(line, sizeof(line), in) != NULL) {
        if (is_line_of(line, user)) {
            had = true;
        } else {
            fputs(line, out);
        }
    }
    if (in != NULL) {
        fclose(in);
    }
    if (add != NULL) {
        fputs(add, out);
    }
    const esp_err_t closed = espix_fs_replace_close(out, tmp, ESPIX_SMBPASSWD_PATH);
    mbedtls_platform_zeroize(line, sizeof(line));
    if (err != ESP_OK || closed != ESP_OK) {
        return ESP_FAIL;
    }
    return (add == NULL && !had) ? ESP_ERR_NOT_FOUND : espix_fs_chmod(ESPIX_SMBPASSWD_PATH, 0600);
}

esp_err_t espix_smbd_passwd_set(const char *user, const char *password)
{
    espix_user_t u;
    char         hash[NT_HEX + 1], line[LINE_LEN];
    if (password[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (espix_auth_lookup(user, &u) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!nt_hash(password, hash)) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(line, sizeof(line), "%s:%u:XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX:%s:[U          ]:LCT-%08lX:\n", u.name,
             (unsigned)u.uid, hash, (unsigned long)time(NULL));
    const esp_err_t err = rewrite(u.name, line);
    mbedtls_platform_zeroize(hash, sizeof(hash));
    mbedtls_platform_zeroize(line, sizeof(line));
    return err;
}

esp_err_t espix_smbd_passwd_remove(const char *user)
{
    return rewrite(user, NULL);
}
