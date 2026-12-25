/* Internal to espix_ssh. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "psa/crypto.h"

#include "espix_shell.h"
#include "espix_task.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Largest packet we accept. RFC 4253 asks that 32768 bytes of payload be
 * supported, but a shell session never approaches it and each connection holds
 * two of these buffers against DIRAM already 40% used. Anything larger is
 * treated as abuse and drops the connection.
 */
#define SSH_MAX_PACKET   4096

/*
 * Cache-line alignment for the buffers the crypto accelerators touch.
 *
 * These live inside a connection struct that comes from PSRAM, and mbedtls
 * drives SHA and AES by DMA over whatever pointer it is handed. ESP-IDF is
 * explicit about both halves of what that requires: a DMA buffer in external
 * RAM wants MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, and "cache memory
 * synchronization to an unaligned address region may silently corrupt the
 * memory" -- which is precisely what esp_sha_dma_process() does, calling
 * esp_cache_msync(..., ESP_CACHE_MSYNC_FLAG_UNALIGNED) on the input it is
 * given.
 *
 * At an arbitrary offset inside the struct, a write-back of the region the MAC
 * covers rounds out to whole cache lines and can take neighbouring heap memory
 * with it. Aligning the start to a cache line, with each buffer a whole number
 * of lines long, keeps that rounding inside the buffer itself: the head is on a
 * boundary and the tail can only spill into the rest of the same array.
 *
 * SSH_MAX_PACKET is a multiple of 64, so only the start needs stating.
 */
#define SSH_DMA_ALIGN 64

#define SSH_VERSION_MAX  256

/*
 * Largest payload we let a peer put in one CHANNEL_DATA, advertised in
 * CHANNEL_OPEN_CONFIRMATION.
 *
 * It was 256 while the channel only ever carried keystrokes. That made a file
 * transfer pay a 32-byte MAC for every 256 bytes — around 20% of the wire, and
 * an HMAC and AES setup per packet — so a megabyte cost four thousand packets.
 *
 * 2048 is the largest value that needs no other buffer to grow: a CHANNEL_DATA
 * carrying it needs 1 + 4 + 4 + 2048 bytes in out_buf, well inside
 * SSH_MAX_PACKET. Overhead falls to about 2.6%. Going further would mean
 * growing in_buf, out_buf and tx_frame together, three times the memory for
 * roughly one more percent.
 *
 * Shared with sftp.c, which has to size its reassembly buffer against it.
 */
#define SSH_CHANNEL_MAX_PACKET 2048

/*
 * Extended data type codes (RFC 4254 §5.2). Only stderr is defined by the RFC,
 * and it is what makes `ssh host cmd 2>/dev/null` work at the *client* end: a
 * client routes this to its own stderr rather than mixing it into stdout.
 */
#define SSH_EXTENDED_DATA_STDERR  1

/* Message numbers (RFC 4253 §12, RFC 4252 §6, RFC 4254 §9). */
enum {
    SSH_MSG_DISCONNECT                = 1,
    SSH_MSG_IGNORE                    = 2,
    SSH_MSG_UNIMPLEMENTED             = 3,
    SSH_MSG_DEBUG                     = 4,
    SSH_MSG_SERVICE_REQUEST           = 5,
    SSH_MSG_SERVICE_ACCEPT            = 6,
    SSH_MSG_EXT_INFO                  = 7,
    SSH_MSG_KEXINIT                   = 20,
    SSH_MSG_NEWKEYS                   = 21,
    SSH_MSG_KEX_ECDH_INIT             = 30,
    SSH_MSG_KEX_ECDH_REPLY            = 31,
    SSH_MSG_USERAUTH_REQUEST          = 50,
    SSH_MSG_USERAUTH_FAILURE          = 51,
    SSH_MSG_USERAUTH_SUCCESS          = 52,
    SSH_MSG_USERAUTH_PK_OK            = 60,
    SSH_MSG_GLOBAL_REQUEST            = 80,
    SSH_MSG_REQUEST_FAILURE           = 82,
    SSH_MSG_CHANNEL_OPEN              = 90,
    SSH_MSG_CHANNEL_OPEN_CONFIRMATION = 91,
    SSH_MSG_CHANNEL_OPEN_FAILURE      = 92,
    SSH_MSG_CHANNEL_WINDOW_ADJUST     = 93,
    SSH_MSG_CHANNEL_DATA              = 94,
    SSH_MSG_CHANNEL_EXTENDED_DATA     = 95,
    SSH_MSG_CHANNEL_EOF               = 96,
    SSH_MSG_CHANNEL_CLOSE             = 97,
    SSH_MSG_CHANNEL_REQUEST           = 98,
    SSH_MSG_CHANNEL_SUCCESS           = 99,
    SSH_MSG_CHANNEL_FAILURE           = 100,
};

enum {
    SSH_DISCONNECT_PROTOCOL_ERROR        = 2,
    SSH_DISCONNECT_KEY_EXCHANGE_FAILED   = 3,
    SSH_DISCONNECT_MAC_ERROR             = 5,
    SSH_DISCONNECT_SERVICE_NOT_AVAILABLE = 7,
    SSH_DISCONNECT_NO_MORE_AUTH_METHODS  = 14,
};

/*
 * Cursor over a packet payload. Every SSH field is length-prefixed, so bounds
 * are checked per access and a single `bad` flag is inspected once at the end
 * rather than after every field — which is what keeps the parsers readable.
 */
typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;    /* bytes written (writer) or total valid (reader) */
    size_t   pos;    /* read cursor */
    bool     bad;    /* overflow or truncation seen */
} ssh_buf_t;

void ssh_buf_init(ssh_buf_t *b, uint8_t *storage, size_t cap);
void ssh_buf_read_from(ssh_buf_t *b, uint8_t *data, size_t len);

void ssh_put_u8(ssh_buf_t *b, uint8_t v);
void ssh_put_u32(ssh_buf_t *b, uint32_t v);
void ssh_put_raw(ssh_buf_t *b, const void *data, size_t len);
void ssh_put_string(ssh_buf_t *b, const void *data, size_t len);
void ssh_put_cstr(ssh_buf_t *b, const char *s);

uint8_t        ssh_get_u8(ssh_buf_t *b);
uint32_t       ssh_get_u32(ssh_buf_t *b);
/* Points into the buffer; no copy, valid while the packet lives. */
const uint8_t *ssh_get_string(ssh_buf_t *b, size_t *out_len);
bool           ssh_get_bool(ssh_buf_t *b);
void           ssh_skip(ssh_buf_t *b, size_t len);

/* ------------------------------------------------------------------ */

/* Sizes fixed by the one algorithm set we offer. */
#define SSH_AES_KEY_LEN   32    /* aes256 */
#define SSH_AES_IV_LEN    16
#define SSH_MAC_KEY_LEN   32    /* hmac-sha2-256 */
#define SSH_MAC_LEN       32
#define SSH_HASH_LEN      32    /* sha256 */
#define SSH_HASH_BLOCK    64    /* sha256 block, and so the HMAC pad length */
#define SSH_X25519_LEN    32
#define SSH_P256_POINT    65    /* 0x04 || X || Y */

/*
 * The exchange hash covers both complete KEXINIT payloads, so both must be kept
 * from the moment they cross the wire until KEX completes — and not one moment
 * longer.
 *
 * The server's is ours, fixed by the single algorithm set we offer, and small
 * enough to hold inline. The client's is neither. This was a 1600-byte array,
 * sized when "OpenSSH offers long name-lists, ~1.3KB in practice" was true;
 * OpenSSH 10.3 sends 1656, having added post-quantum key exchange and a
 * 560-byte host-key list, and every connection from it was refused. Those lists
 * grow with every release, so a larger fixed number would only move the date.
 *
 * It is therefore a heap buffer, allocated at the size actually received and
 * released the moment KEX is done. There is no rekey path — SSH_MSG_KEXINIT is
 * read exactly once per connection — so nothing reads it again, and holding it
 * inline meant a session carried 1600 bytes from login to logout to serve
 * something live for a few hundred milliseconds.
 *
 * The bound is now the one ssh_packet_read() already enforces: a KEXINIT that
 * reaches recv_kexinit() arrived in a buffer of SSH_MAX_PACKET, so it fits by
 * construction and there is no second limit left to outgrow.
 */
#define SSH_KEXINIT_MAX_S 256

typedef struct {
    bool                  active;
    psa_cipher_operation_t cipher;   /* CTR is a stream: one long operation */
    mbedtls_svc_key_id_t  cipher_key;

    /*
     * HMAC-SHA256's key schedule, prepared once when the key is installed: the
     * SHA-256 state after absorbing the ipad and opad blocks.
     *
     * The schedule is fixed for the life of the key, but psa_mac_*() rebuilds it
     * on every operation -- two SHA setups, each a heap allocation and a
     * peripheral reset, plus a PSA key-slot lookup. Measured on the packet path
     * that was ~300us of setup before a byte was hashed. Holding the two states
     * makes each MAC two hashes fed to the peripheral directly, with no
     * allocation and no key slot.
     */
    uint8_t               mac_inner[SSH_HASH_LEN];
    uint8_t               mac_outer[SSH_HASH_LEN];
} ssh_dir_t;

typedef struct {
    int      fd;
    uint32_t seq_in;
    uint32_t seq_out;

    char     client_version[SSH_VERSION_MAX];

    uint8_t *kexinit_c;      /* heap, KEX only; see kexinit_c_release() */
    size_t   kexinit_c_len;
    uint8_t  kexinit_s[SSH_KEXINIT_MAX_S];
    size_t   kexinit_s_len;

    /* Terrapin (CVE-2023-48795) mitigation, when the client offers it. */
    bool     strict_kex;
    bool     ext_info;       /* the client takes SSH_MSG_EXT_INFO */
    int      hostkey;        /* the one agreed on */

    uint8_t  session_id[SSH_HASH_LEN];
    bool     have_session_id;

    /* Authenticated user. Wider than espix's own limit so an over-long name
     * fails authentication rather than being silently truncated into a
     * different, possibly valid, account. */
    char     user[64];

    ssh_dir_t rx;
    ssh_dir_t tx;

    uint8_t  in_buf[SSH_MAX_PACKET] __attribute__((aligned(SSH_DMA_ALIGN)));
    uint8_t *in_payload;
    size_t   in_len;

    /*
     * The one outgoing packet buffer for this connection: every writer builds
     * here, and ssh_packet_write() encrypts in place and bumps seq_out.
     *
     * A channel's tx_lock therefore has to be held from the first ssh_put_*
     * until after the send -- not just around the send. Filling it unlocked
     * overwrites whatever another task has in flight, which is how
     * `ssh host <cmd>` came to truncate its output and lose its exit status
     * about a third of the time.
     */
    uint8_t  out_buf[SSH_MAX_PACKET] __attribute__((aligned(SSH_DMA_ALIGN)));

    /*
     * Transmit only, and the name says so because the alternative cost a long
     * hunt: this held the outbound frame *and* was borrowed as scratch by the
     * inbound MAC check. The send path keeps it live across write_all() -- the
     * ciphertext on the wire is tx_frame + SSH_DMA_ALIGN, with the sequence
     * number and length in the 8 bytes before it -- so an inbound packet landing
     * mid-send rewrote bytes that had already been MAC'd. tx_lock did not help,
     * because the other party held rx_lock. The receive path now streams its
     * MAC and touches nothing here; keep it that way.
     */
    uint8_t  tx_frame[SSH_DMA_ALIGN + SSH_MAX_PACKET + SSH_MAC_LEN]
        __attribute__((aligned(SSH_DMA_ALIGN)));

    /*
     * The receive ring, and the task that fills it (R-P7.1).
     *
     * One task does nothing but recv() and put the bytes here, so the
     * connection task can block on them arriving instead of polling recv()
     * with vTaskDelay(1) between tries. The ring carries ciphertext exactly as
     * it came off the socket: the wire protocol, and therefore every cipher,
     * stays on the connection task, which is what keeps the crypto single
     * threaded.
     *
     * head and tail are monotonic byte counts, so wrap needs no special case;
     * the difference is always less than the ring.
     */
    uint8_t          *rx_buf;       /* SSH_RX_RING bytes, PSRAM if it can */
    uint32_t          rx_head;      /* read off the socket */
    uint32_t          rx_tail;      /* handed to the connection task */
    SemaphoreHandle_t rx_data;      /* given on bytes, on eof, on error */
    bool              rx_eof;
    bool              rx_err;
    volatile bool     rx_stop;      /* teardown asked the reader to finish */
    volatile bool     rx_linger;    /* teardown: take what the client still sends, unread, until it hangs up */
    int64_t           login_by;     /* us: the deadline for authenticating, 0 once done */
    espix_task_exit_t rx_exit;      /* the reader, announced as it leaves */
    TaskHandle_t      rx_wake;      /* the connection task, notified on arrival */

    /*
     * After ssh_rx_handoff() the reader decrypts each packet itself and hands it
     * to rx_dispatch on its own task, so one task owns the inbound protocol.
     * rx_parse is held by whoever is decrypting: the connection task at the
     * handoff, the reader after it.
     */
    int             (*rx_dispatch)(void *ctx, const uint8_t *payload, size_t len);
    void             *rx_ctx;
    SemaphoreHandle_t rx_parse;
    volatile bool     rx_held;      /* the dispatcher could not take a packet's data yet */
    void             *chan;         /* the channel, for sftp's raw calls */
} ssh_conn_t;

/* The reader's ring and stack. The stack decrypts, dispatches, and sends what
 * the line discipline echoes; the connection task keeps the 8192 because
 * commands run inline on it. */
#define SSH_RX_RING   4096
#define SSH_RX_STACK  6144

/* What a dispatcher returns, and the payload-less calls it can get. */
#define SSH_RX_OK      0
#define SSH_RX_HOLD    1    /* keep the rest; carry on after ssh_rx_resume() */
#define SSH_RX_STOP    2    /* the channel is done: nothing more to dispatch */
#define SSH_RX_RESUME  0    /* payload NULL: retry what was held */
#define SSH_RX_GONE    1    /* payload NULL: the connection has ended */

/* From here the reader decrypts and dispatches every packet; the caller reads no more. */
void ssh_rx_handoff(ssh_conn_t *c, int (*fn)(void *ctx, const uint8_t *payload, size_t len), void *ctx);
/* A held dispatcher can take more: wake the reader. */
void ssh_rx_resume(ssh_conn_t *c);

/* Start and stop the connection's reader task. ssh_rx_start() is called once
 * the fd is known; ssh_rx_stop() before the fd is drained and closed. False when
 * the reader would not stop: nothing it uses may be freed, the connection included. */
esp_err_t ssh_rx_start(ssh_conn_t *c);
bool      ssh_rx_stop(ssh_conn_t *c);

/*
 * Bytes already in the ring, and a bounded wait for some to arrive.
 *
 * A select() on the socket is not the test it looks like any more: the reader
 * owns recv(), so it can have taken a whole packet into the ring while the
 * socket is quiet. Every wait that used to select on the fd asks this instead.
 */
size_t ssh_rx_pending(const ssh_conn_t *c);
bool   ssh_rx_wait(ssh_conn_t *c, uint32_t timeout_ms);

/*
 * Prepare HMAC-SHA256's ipad/opad states from a raw key, once per key. The key
 * must not exceed the hash block; the only caller passes SSH_MAC_KEY_LEN.
 */
void ssh_mac_prepare(const uint8_t *key, size_t key_len,
                     uint8_t inner[SSH_HASH_LEN], uint8_t outer[SSH_HASH_LEN]);

esp_err_t ssh_transport_banner(ssh_conn_t *c);
esp_err_t ssh_packet_read(ssh_conn_t *c);
/* ssh_packet_read() when the whole packet is already in the ring; ESP_ERR_NOT_FINISHED when it is not. */
esp_err_t ssh_packet_try(ssh_conn_t *c);
esp_err_t ssh_packet_write(ssh_conn_t *c, ssh_buf_t *b);
esp_err_t ssh_send_disconnect(ssh_conn_t *c, uint32_t reason, const char *text);

/* SSH mpint: two's-complement big-endian, leading zeros stripped, one 0x00
 * prepended when the top bit would otherwise read as negative. */
void ssh_put_mpint(ssh_buf_t *b, const uint8_t *be, size_t len);

/* Our advertised identification string, also fed into the exchange hash. */
extern const char *const ssh_server_version;

/* ------------------------------------------------------------------ */
/* Host key (ssh_hostkey.c)                                            */
/* ------------------------------------------------------------------ */

/* Load the keys in /etc/ssh, making the ones there are not. */
esp_err_t ssh_hostkey_init(void);

/* The types there are, best first; and the key of one, or -1. */
extern const char *const ssh_hostkey_algs;
int ssh_hostkey_find(const uint8_t *type, size_t len);

/* A key's public half as SSH encodes it, and its signature over `hash`. */
const uint8_t *ssh_hostkey_blob(int key, size_t *len);
esp_err_t      ssh_hostkey_sign(int key, const uint8_t *hash, size_t hash_len,
                                uint8_t *out, size_t cap, size_t *out_len);

/* ------------------------------------------------------------------ */
/* Key exchange (ssh_kex.c)                                            */
/* ------------------------------------------------------------------ */

/*
 * Runs from a received KEX_ECDH_INIT through NEWKEYS in both directions,
 * leaving c->rx and c->tx active. The next packet read or written is encrypted.
 */
esp_err_t ssh_kex_run(ssh_conn_t *c);

/*
 * Destroy the session keys and cipher operations ssh_kex_run() installed.
 *
 * The connection owns them, and free(c) releases only the identifiers -- the
 * slots themselves live in the PSA key store. Call on every path that ends a
 * connection, whether or not the handshake got as far as installing anything;
 * it is a no-op on a connection that did not.
 */
void ssh_kex_release_keys(ssh_conn_t *c);

/* ------------------------------------------------------------------ */
/* Authentication (ssh_auth.c)                                         */
/* ------------------------------------------------------------------ */

/*
 * Handles SERVICE_REQUEST through to USERAUTH_SUCCESS, leaving the
 * authenticated name in c->user. Returns non-OK if the client gave up, ran out
 * of attempts, or misbehaved — in every one of those cases the caller should
 * close the connection.
 */
esp_err_t ssh_auth_run(ssh_conn_t *c);

/* ssh_pubkey.c: a key as the wire has it, `blob`, and the algorithm it signs with. Whether they go together
 * and are ones there is code for; whether `user` accepts the key; whether `sig` over `msg` is its. */
extern const char *const ssh_pubkey_algs;
bool ssh_pubkey_usable(const uint8_t *alg, size_t alg_len, const uint8_t *blob, size_t blob_len);
bool ssh_pubkey_authorized(const char *user, const uint8_t *blob, size_t blob_len);
bool ssh_pubkey_verify(const uint8_t *alg, size_t alg_len, const uint8_t *blob, size_t blob_len,
                       const uint8_t *sig, size_t sig_len, const uint8_t *msg, size_t msg_len);

/* Session channel: open, pty-req, shell or sftp, then the session. */
esp_err_t ssh_channel_run(ssh_conn_t *c);

/*
 * Raw channel I/O, for a subsystem carrying bytes rather than a terminal.
 *
 * The interactive path deliberately translates line endings in both
 * directions, because espix is the pty. A file transfer must not go anywhere
 * near that — LF becoming CR LF would corrupt every binary — so these two move
 * bytes through the channel untouched.
 *
 * recv_raw hands back a pointer into the connection's packet buffer, valid
 * until the next call.
 */
esp_err_t ssh_channel_send_raw(ssh_conn_t *c, const void *data, size_t len);
esp_err_t ssh_channel_recv_raw(ssh_conn_t *c, uint8_t **out, size_t *out_len);

/* ------------------------------------------------------------------ */
/* SFTP subsystem (sftp.c)                                             */
/* ------------------------------------------------------------------ */

/* Serve SFTP on an already-open channel until the client goes away. */
/*
 * Serve the SFTP subsystem until the client goes away.
 *
 * `session` carries the authenticated identity. It is not for stdio -- SFTP
 * prints nothing -- but for espix_fs_access_check(), which finds a caller
 * through the task's current session; without one, every file operation here
 * runs as the kernel and is not checked at all.
 *
 * The session must outlive the call, and this makes it the task's current one
 * for the duration and clears it before returning.
 */
esp_err_t espix_sftp_run(ssh_conn_t *c, espix_session_t *session);

/* Counted so `sshd` status can show them; incremented by ssh_auth.c. */
void ssh_server_note_rejection(void);

#ifdef __cplusplus
}
#endif
