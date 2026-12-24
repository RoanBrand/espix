/*
 * sha256sum: one SHA-256 per file, in coreutils' format.
 *
 * The same primitive the OTA path wants -- an image's digest, computed on the
 * device, checked against what a manifest or a release page published.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "psa/crypto.h"

#include "espix_cmds_priv.h"

#define HASH_CHUNK 4096

/* The digest of what is left of f, as hex. */
static bool hash_file(espix_session_t *s, const char *label, FILE *f, char hex[65])
{
    psa_hash_operation_t op  = PSA_HASH_OPERATION_INIT;
    psa_status_t         st  = psa_hash_setup(&op, PSA_ALG_SHA_256);
    unsigned char *const buf = malloc(HASH_CHUNK);
    unsigned char        digest[32];
    size_t               len = 0;

    if (buf == NULL) {
        st = PSA_ERROR_INSUFFICIENT_MEMORY;
    }
    while (st == PSA_SUCCESS && (len = fread(buf, 1, HASH_CHUNK, f)) > 0) {
        st = psa_hash_update(&op, buf, len);
    }
    free(buf);
    if (st == PSA_SUCCESS) {
        st = psa_hash_finish(&op, digest, sizeof(digest), &len);
    }
    if (st != PSA_SUCCESS) {
        psa_hash_abort(&op);
        espix_eprintf(s, "sha256sum: %s: cannot hash it (%d)\n", label, (int)st);
        return false;
    }
    for (size_t i = 0; i < sizeof(digest); i++) {
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    }
    return true;
}

/* name's digest; "-" is standard input. */
static bool hash_name(espix_session_t *s, const char *name, char hex[65])
{
    bool        owned = true;
    const bool  in    = strcmp(name, "-") == 0;
    char        path[ESPIX_PATH_MAX];

    if (!in && !espix_cmd_path(s, name, path, sizeof(path))) {
        return false;
    }
    FILE *const f = in ? espix_cmd_stdin(s, &owned) : fopen(path, "rb");
    if (f == NULL) {
        espix_eprintf(s, "sha256sum: %s: %s\n", name, in ? "no input" : strerror(errno));
        return false;
    }
    const bool ok = hash_file(s, name, f, hex);
    if (in) {
        espix_cmd_stdin_done(f, owned);
    } else {
        fclose(f);
    }
    return ok;
}

/* -c: each "digest  name" line of a list against the file it names. */
static int hash_check(espix_session_t *s, const char *list)
{
    bool       owned = true;
    const bool in    = strcmp(list, "-") == 0;
    char       path[ESPIX_PATH_MAX];

    if (!in && !espix_cmd_path(s, list, path, sizeof(path))) {
        return 1;
    }
    FILE *const f = in ? espix_cmd_stdin(s, &owned) : fopen(path, "r");
    if (f == NULL) {
        espix_eprintf(s, "sha256sum: %s: %s\n", list, in ? "no input" : strerror(errno));
        return 1;
    }

    int  good = 0, bad = 0;
    char line[64 + 2 + ESPIX_PATH_MAX + 2];
    while (fgets(line, sizeof(line), f) != NULL && !espix_shell_stopping(s)) {
        line[strcspn(line, "\r\n")] = '\0';
        /* Two spaces, or a space and the '*' of a binary read. */
        if (strspn(line, "0123456789abcdefABCDEF") != 64 || line[64] != ' ' || line[65] == '\0' || line[66] == '\0') {
            continue;
        }
        char hex[65];
        line[64] = '\0';
        const bool ok = hash_name(s, line + 66, hex) && strcasecmp(hex, line) == 0;
        espix_printf(s, "%s: %s\n", line + 66, ok ? "OK" : "FAILED");
        *(ok ? &good : &bad) += 1;
    }
    if (in) {
        espix_cmd_stdin_done(f, owned);
    } else {
        fclose(f);
    }
    if (good + bad == 0) {
        espix_eprintf(s, "sha256sum: %s: no checksums in it\n", list);
    }
    return (bad == 0 && good > 0) ? 0 : 1;
}

static int cmd_sha256sum(espix_session_t *s, int argc, char **argv)
{
    /* Idempotent; the SSH server does the same before it needs PSA. */
    (void)psa_crypto_init();

    const bool check = argc > 1 && strcmp(argv[1], "-c") == 0;
    char *const input[] = { "-" };
    char *const *names  = argv + 1 + check;
    int          n      = argc - 1 - check;
    if (n == 0) {
        names = input;
        n     = 1;
    }

    int rc = 0;
    for (int i = 0; i < n; i++) {
        char hex[65];
        if (check) {
            rc |= hash_check(s, names[i]);
        } else if (hash_name(s, names[i], hex)) {
            espix_printf(s, "%s  %s\n", hex, names[i]);
        } else {
            rc = 1;
        }
    }
    return rc;
}

static espix_cmd_t s_hash_cmds[] = {
    { .name = "sha256sum", .fn = cmd_sha256sum,
      .help = "print SHA-256 checksums, or check a list of them", .usage = "sha256sum [-c] [file]..." },
};

void espix_cmds_register_hash(void)
{
    espix_cmds_register_table(s_hash_cmds,
                              sizeof(s_hash_cmds) / sizeof(s_hash_cmds[0]));
}
