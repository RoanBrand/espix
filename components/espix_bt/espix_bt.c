/*
 * Bluetooth, espix-shaped: a native layer over esp_bt with the names
 * bluetoothctl uses on Linux. Phase 1 is the S31 (Classic + BLE), with the
 * A2DP source as the audio output.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"

#include "espix_kernel.h"
#include <math.h>

#include "espix_bt.h"

#define TAG      "bt"
#define DEV_MAX  32
/*
 * The PCM ring, in PSRAM. Sized for slack, not for the frame: at 44.1 kHz
 * stereo the sink takes ~180 kB/s, so 64 kB was only ~350 ms and the ring could
 * be seen dipping to zero whenever the producer paused for a read or a decode
 * burst -- audible as padded-silence artefacts. PSRAM is the free pool here.
 */
/*
 * Sized for jitter, not for throughput.
 *
 * A quarter of a megabyte is 1.45 seconds of 44.1 kHz stereo, and a buffer that
 * can swallow a second and a half of overproduction cannot pace its producer:
 * the mixer writing into it never blocks, so nothing upstream is ever held to
 * the link's real rate -- measured, Doom's mixer produced 161287 frames a
 * second where 44100 was wanted, with the ring reporting 225280 B queued while
 * the callback asked for 513 bytes a call.
 *
 * 16 KB is a little over 90 ms: enough that a mixer late by several blocks is
 * absorbed, small enough that the link's consumption is what everything
 * upstream feels. The ring is the clock; see espix_audio.c's STREAM_RING.
 */
#define PCM_BUF  (16 * 1024)

#if CONFIG_ESPIX_BT

#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "esp_bt.h"
#if CONFIG_ESP_COEX_ENABLED
#include "esp_coexist.h"
#endif
#include "espix_pm.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_a2dp_legacy_api.h"
#include "esp_avrc_api.h"

#define BT_BOOT_WAIT_MS 5000

#if CONFIG_ESPIX_AUDIO_SINK_BT_A2DP
#include "espix_audio.h"
#include "espix_audio_sink.h"

#define AUDIO_STOP_MS 2000      /* the decoder answers in a frame's time */
static const espix_audio_sink_ops_t s_a2dp_sink;
#endif

static espix_bt_dev_t s_devs[DEV_MAX];
static size_t         s_dev_count;
static bool           s_inited;
static bool           s_scanning;
static char           s_pin[ESPIX_BT_PIN_MAX] = "0000";

static StreamBufferHandle_t s_pcm;        /* decoded PCM, waiting for the stack */
static esp_timer_handle_t   s_retry;      /* re-issues a failed A2DP connect */
static uint8_t              s_target[ESPIX_BDA_LEN];
static bool                 s_want_connect;
static unsigned             s_retries;
static StaticStreamBuffer_t s_pcm_cb;     /* its control block (internal RAM) */
static uint8_t             *s_pcm_storage;/* its storage (PSRAM) */
static bool                 s_a2d_connected;
static uint8_t              s_connected_bda[ESPIX_BDA_LEN];

/*
 * While a sink is connected, Wi-Fi is told to sleep as deeply as it can.
 *
 * The antenna is shared, and that is the whole problem: with Wi-Fi associated,
 * an SBC stream arrives as bursts with gaps, and disconnecting Wi-Fi makes it
 * continuous -- measured by ear, repeatedly, with the link otherwise healthy
 * (realtime drain, good signal, valid config). Asking the arbiter to prefer
 * Bluetooth is not enough on its own; a Wi-Fi radio that is awake by default
 * keeps taking its turn regardless. Preference is still set here, because the
 * two do different jobs: one wins the arbitration, the other removes the
 * demand.
 *
 * The demand is a request, not a setting this file makes: espix_pm counts it,
 * espix_net decides what it means -- today the deepest modem sleep and a
 * channel narrowed to HT20 -- and the user's own setting comes back when it is
 * released. That is also what keeps esp_wifi out of this component: a
 * Bluetooth stack reaching into the Wi-Fi driver is precisely the coupling the
 * request exists to avoid, and this file did it first.
 */
/* The link's own report of how loudly it hears a sink, filled from GAP. */
static volatile bool s_rssi_got;
static int8_t        s_rssi_value;
static uint8_t       s_rssi_stat;

/* Both requests answer on the GAP callback; wait for whichever was asked. */
static esp_err_t rssi_wait(int8_t *out)
{
    for (int i = 0; i < 100 && !s_rssi_got; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_rssi_got) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_rssi_stat != ESP_BT_STATUS_SUCCESS) {
        return ESP_ERR_NOT_SUPPORTED;       /* the controller would not answer */
    }
    *out = s_rssi_value;
    return ESP_OK;
}

/*
 * What was connected when the stack last went down, so `power on` can bring it
 * back. It is the one device known to work with this board -- re-paging a
 * bonded sink that has never been tried here is how the Audioengine HD3 took
 * the controller down.
 */
static uint8_t              s_last_bda[ESPIX_BDA_LEN];
static bool                 s_have_last;

/*
 * Whether the A2DP stream is on the air. START and SUSPEND are sent only on
 * transitions: two `play`s in quick succession otherwise had the first one's
 * SUSPEND and the second one's START cross, and Bluedroid logged "un-acked
 * a2dp cmd: 3" and stalled the ring while it sorted itself out.
 */
static bool                 s_streaming;

/* A zero address turns up in connection-state events for "no device"; it is
 * not a device and must not enter the list (it showed as 00:00:...). */
static bool bda_valid(const uint8_t bda[ESPIX_BDA_LEN])
{
    for (int i = 0; i < ESPIX_BDA_LEN; i++) {
        if (bda[i] != 0) {
            return true;
        }
    }
    return false;
}

static int dev_find(const uint8_t bda[ESPIX_BDA_LEN])
{
    for (size_t i = 0; i < s_dev_count; i++) {
        if (memcmp(s_devs[i].bda, bda, ESPIX_BDA_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void dev_upsert(const uint8_t bda[ESPIX_BDA_LEN], const char *name)
{
    if (!bda_valid(bda)) {
        return;
    }
    int i = dev_find(bda);
    if (i < 0) {
        if (s_dev_count >= DEV_MAX) {
            return;
        }
        i = (int)s_dev_count++;
        memset(&s_devs[i], 0, sizeof(s_devs[i]));
        memcpy(s_devs[i].bda, bda, ESPIX_BDA_LEN);
    }
    if (name != NULL && name[0] != '\0') {
        strlcpy(s_devs[i].name, name, sizeof(s_devs[i].name));
    }
}

/*
 * A bonded device's name is not always in the inquiry response, and not in the
 * pairing result either for one paired before the name was asked for -- which
 * is how this board's bonded sinks both show as "(unnamed)". The stack can be
 * asked directly; the answer arrives as ESP_BT_GAP_READ_REMOTE_NAME_EVT.
 */
static void request_names(void)
{
    for (size_t i = 0; i < s_dev_count; i++) {
        if (s_devs[i].name[0] == '\0' && bda_valid(s_devs[i].bda)) {
            (void)esp_bt_gap_read_remote_name(s_devs[i].bda);
        }
    }
}

static void mark_bonded(void)
{
    esp_bd_addr_t list[DEV_MAX];
    int n = esp_bt_gap_get_bond_device_num();

    if (n <= 0) {
        return;
    }
    if (n > DEV_MAX) {
        n = DEV_MAX;
    }
    if (esp_bt_gap_get_bond_device_list(&n, list) != ESP_OK) {
        return;
    }
    for (int i = 0; i < n; i++) {
        dev_upsert((const uint8_t *)list[i], NULL);
        const int j = dev_find((const uint8_t *)list[i]);
        if (j >= 0) {
            s_devs[j].bonded = true;
        }
    }
    request_names();
}

/* ---- GAP: discovery, pairing ---- */

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        char name[ESPIX_BT_NAME_MAX] = {0};
        for (int i = 0; i < param->disc_res.num_prop; i++) {
            if (param->disc_res.prop[i].type == ESP_BT_GAP_DEV_PROP_BDNAME) {
                strlcpy(name, (const char *)param->disc_res.prop[i].val, sizeof(name));
            }
        }
        dev_upsert((const uint8_t *)param->disc_res.bda, name);
        break;
    }
    case ESP_BT_GAP_READ_ACL_REAL_RSSI_EVT:
        s_rssi_value = param->read_acl_real_rssi.rssi;
        s_rssi_stat  = param->read_acl_real_rssi.stat;
        s_rssi_got   = true;
        break;
    case ESP_BT_GAP_READ_RSSI_DELTA_EVT:
        s_rssi_value = param->read_rssi_delta.rssi_delta;
        s_rssi_stat  = param->read_rssi_delta.stat;
        s_rssi_got   = true;
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        s_scanning = (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED);
        espix_klog(ESPIX_KLOG_INFO, TAG, "discovery %s",
                   s_scanning ? "started" : "stopped");
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {0};
        const size_t len = strlen(s_pin);
        memcpy(pin, s_pin, len < sizeof(pin) ? len : sizeof(pin));
        (void)esp_bt_gap_pin_reply(param->pin_req.bda, true, (uint8_t)len, pin);
        espix_klog(ESPIX_KLOG_INFO, TAG, "pin requested; replied '%s'", s_pin);
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        (void)esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        espix_klog(ESPIX_KLOG_INFO, TAG, "ssp %06" PRIu32 " auto-accepted",
                   param->cfm_req.num_val);
        break;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        espix_klog(ESPIX_KLOG_INFO, TAG, "ssp passkey %06" PRIu32,
                   param->key_notif.passkey);
        break;
    case ESP_BT_GAP_KEY_REQ_EVT:
        (void)esp_bt_gap_ssp_passkey_reply(param->key_req.bda, true, 0);
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
        const int i = dev_find((const uint8_t *)param->read_rmt_name.bda);
        if (i >= 0 && param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS &&
            param->read_rmt_name.rmt_name[0] != '\0') {
            strlcpy(s_devs[i].name, (const char *)param->read_rmt_name.rmt_name,
                    sizeof(s_devs[i].name));
        }
        break;
    }
    case ESP_BT_GAP_AUTH_CMPL_EVT: {
        const int i = dev_find((const uint8_t *)param->auth_cmpl.bda);
        if (i >= 0 && param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            s_devs[i].bonded = true;
            if (param->auth_cmpl.device_name[0] != 0) {
                strlcpy(s_devs[i].name, (const char *)param->auth_cmpl.device_name,
                        sizeof(s_devs[i].name));
            }
        }
        espix_klog(param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS ? ESPIX_KLOG_INFO
                                                                 : ESPIX_KLOG_WARN,
                   TAG, "pairing: %s", esp_err_to_name(param->auth_cmpl.stat));
        break;
    }
    default:
        break;
    }
}

/* ---- A2DP source ---- */

/*
 * The stack pulls PCM here, in the SBC frame size it needs; the play command
 * fills the buffer. An empty buffer yields silence rather than a stall, so a
 * connected speaker does not decide the link is dead between tracks.
 */
static const char *sbc_freq_str(uint8_t f)
{
    switch (f) {
    case 0: return "16000";
    case 1: return "32000";
    case 2: return "44100";
    case 3: return "48000";
    default: return "?";
    }
}

/*
 * The CIE channel-mode field is a *bitmask*, not an index: MONO 0x8, DUAL 0x4,
 * STEREO 0x2, JOINT 0x1 (esp_a2dp_api.h). The old 0-3 mapping printed "?" for
 * every real value, which hid which mode was actually negotiated -- exactly the
 * thing to know when a per-ear artefact is being chased.
 */
static const char *sbc_ch_str(uint8_t c)
{
    switch (c) {
    case 0x8: return "mono";
    case 0x4: return "dual";
    case 0x2: return "stereo";
    case 0x1: return "joint";
    default:  return "?";
    }
}

/*
 * Drain accounting. The PCM ring is only ever pulled from here, so bytes per
 * second is the sink's real consumption rate: at 48 kHz stereo it should read
 * ~192000 B/s, at 44.1 kHz ~176400 B/s. A lower number, or a ring that keeps
 * reading empty, is the stutter.
 */
static uint32_t s_drain_bytes;
static uint32_t s_drain_calls;
static uint32_t s_short_calls;
static uint32_t s_short_bytes;
static int64_t  s_drain_mark_us;

/*
 * The negotiated stream is MONO (see the preferred codec config in a2d_cb), so
 * the encoder asks for mono frames while the ring holds stereo PCM. Downmix
 * here rather than converting on the feed side: the callback already runs per
 * frame, and this keeps the ring's format a plain stereo PCM stream.
 */
static bool     s_mono;
static int16_t  s_dm[1024];   /* stereo samples for up to 512 mono samples */

/*
 * Pre-roll.
 *
 * A play that starts with an empty ring underruns until the producer has built
 * a cushion, because the producer only runs slightly ahead of realtime: a mono
 * tone measured 34 short calls (17 kB) in its first moments, heard as gaps,
 * then short 0 once the ring was deep. Until the cushion exists, hand the sink
 * silence rather than a partly-filled frame -- it is already playing, so
 * silence is inaudible where a gap is not. Reset for each play.
 */
/*
 * How much to hold before the stream goes on the air. 64 KB was 370 ms of
 * silence queued at every connect; a couple of blocks is enough to cover the
 * first callback arriving before the mixer has settled.
 */
#define PREROLL_BYTES (8 * 1024)
static bool     s_prerolled;

static int32_t a2d_data_cb(uint8_t *data, int32_t len)
{
    if (data == NULL || len <= 0) {
        return 0;
    }

    if (!s_prerolled) {
        if (xStreamBufferBytesAvailable(s_pcm) < PREROLL_BYTES) {
            memset(data, 0, (size_t)len);
            s_drain_bytes += (uint32_t)len;
            s_drain_calls++;
            return (int32_t)len;
        }
        s_prerolled = true;
    }

    size_t got;
    if (s_mono) {
        const size_t need = (size_t)len * 2;
        const size_t want = (need <= sizeof(s_dm)) ? need : sizeof(s_dm);
        got = xStreamBufferReceive(s_pcm, s_dm, want, 0);
        if (got < want) {
            memset((uint8_t *)s_dm + got, 0, want - got);
            s_short_calls++;
            s_short_bytes += (uint32_t)(want - got);
        }
        int16_t *out = (int16_t *)data;
        const int n = len >> 1;
        for (int i = 0; i < n; i++) {
            out[i] = (int16_t)(((int32_t)s_dm[2 * i] + (int32_t)s_dm[2 * i + 1]) / 2);
        }
        got = (size_t)len;
    } else {
        got = xStreamBufferReceive(s_pcm, data, (size_t)len, 0);
        if (got < (size_t)len) {
            memset(data + got, 0, (size_t)len - got);
            s_short_calls++;
            s_short_bytes += (uint32_t)((size_t)len - got);
        }
    }

    s_drain_bytes += (uint32_t)len;
    s_drain_calls++;
    const int64_t now = esp_timer_get_time();
    if (s_drain_mark_us == 0) {
        s_drain_mark_us = now;
    } else if (now - s_drain_mark_us >= 1000000) {
        /*
         * Normalised, and it was not: the counters were printed raw as if the
         * window were exactly one second, so any longer window understated the
         * rate -- which is how a healthy link can read as a starving one. The
         * consumer's real rate is the only number worth trusting here.
         */
        const uint32_t ms = (uint32_t)((now - s_drain_mark_us) / 1000);
        /*
         * DEBUG, not INFO. The comment said so while the call said INFO, which is
         * why this spammed the console once a second: klog's ring is asynchronous
         * but its console echo is not, and this line has no business on the
         * terminal unless someone is debugging the drain. It stays in the ring
         * for dmesg.
         */
        espix_klog(ESPIX_KLOG_DEBUG, TAG,
                   "drain %u B/s, %u calls/s, ring %u B, short %u calls/%u B",
                   ms ? (unsigned)((uint64_t)s_drain_bytes * 1000 / ms) : 0,
                   ms ? (unsigned)((uint64_t)s_drain_calls * 1000 / ms) : 0,
                   (unsigned)xStreamBufferBytesAvailable(s_pcm),
                   (unsigned)s_short_calls, (unsigned)s_short_bytes);
        s_drain_bytes = 0;
        s_drain_calls = 0;
        s_short_calls = 0;
        s_short_bytes = 0;
        s_drain_mark_us = now;
    }
    return len;
}

/* Minimal AVRCP controller callback: its existence is what A2DP requires, and
 * the connection state is worth a line in the log. */
/*
 * AVRCP absolute volume.
 *
 * A sink with a digital volume (the Q45) changes it itself and reports the new
 * value; we can also set it. The register-notification command is one-shot, so
 * it is re-armed after every report -- miss that and the sink's later changes
 * are silent. A sink whose volume is an analogue knob (the HD3) simply never
 * reports, which is why the value stays unknown there and setting it does
 * nothing audible.
 */
static uint8_t s_sink_volume;
static bool    s_sink_volume_known;
static uint8_t s_rc_tl;

/*
 * The volume we present as an AVRCP target, 0..127, and whether it means
 * anything yet. A sink whose buttons are not local (the Q45) sends passthrough
 * volume-up/down to the *source*, expecting the source to hold the volume and
 * tell it back -- and it does not move its own volume while it waits. With no
 * TG those commands had nowhere to land, which is why its buttons did nothing.
 */
static uint8_t s_tg_volume = 64;
static bool    s_tg_volume_valid;

static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        espix_klog(ESPIX_KLOG_INFO, TAG, "avrc tg %s",
                   param->conn_stat.connected ? "connected" : "disconnected");
        break;

    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
        /* Act on the press; ignore the release that follows it. */
        if (param->psth_cmd.key_state != ESP_AVRC_PT_CMD_STATE_PRESSED) {
            break;
        }
        if (param->psth_cmd.key_code == ESP_AVRC_PT_CMD_VOL_UP ||
            param->psth_cmd.key_code == ESP_AVRC_PT_CMD_VOL_DOWN) {
            const int step = (param->psth_cmd.key_code == ESP_AVRC_PT_CMD_VOL_UP) ? 5 : -5;
            int v = (int)s_tg_volume + step;
            v = (v < 0) ? 0 : (v > 127 ? 127 : v);

            /* There is no PCM gain yet, so the audible level is the sink's own
             * absolute volume: set that, which is the effect the button asked
             * for. When a mixer arrives this becomes the gain instead. */
            (void)espix_bt_set_volume((uint8_t)v);
            espix_klog(ESPIX_KLOG_INFO, TAG, "sink volume %d/127 (its buttons)", v);
        }
        break;

    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
        /* The sink setting *our* volume -- it is the CT for this direction. */
        s_tg_volume       = param->set_abs_vol.volume;
        s_tg_volume_valid = true;
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "sink set our volume to %u/127",
                   (unsigned)s_tg_volume);
        break;

    default:
        break;
    }
}

static uint8_t rc_next_tl(void)
{
    s_rc_tl = (uint8_t)((s_rc_tl + 1) & 0x0f);   /* 0..15, consecutive differ */
    return s_rc_tl;
}

static void avrc_arm_volume(void)
{
    const esp_err_t e = esp_avrc_ct_send_register_notification_cmd(rc_next_tl(),
                                                                  ESP_AVRC_RN_VOLUME_CHANGE, 0);
    if (e != ESP_OK) {
        /*
         * If this fails, the sink's later changes cannot reach us and the value
         * stays unknown forever -- so say so rather than leaving it a mystery.
         */
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "cannot register for volume notifications: %s",
                   esp_err_to_name(e));
    }
}

esp_err_t espix_bt_set_volume(uint8_t v)
{
    if (v > 0x7f) {
        v = 0x7f;
    }

    s_tg_volume       = v;
    s_tg_volume_valid = true;

    return esp_avrc_ct_send_set_absolute_volume_cmd(rc_next_tl(), v);
}

int espix_bt_volume(void)
{
    if (s_sink_volume_known) {
        return (int)s_sink_volume;      /* the sink told us */
    }
    if (s_tg_volume_valid) {
        return (int)s_tg_volume;        /* the value we last set */
    }
    return -1;
}

static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        espix_klog(ESPIX_KLOG_INFO, TAG, "avrc %s",
                   param->conn_stat.connected ? "connected" : "disconnected");
        if (param->conn_stat.connected) {
            avrc_arm_volume();
        } else {
            s_sink_volume_known = false;
        }
        break;

    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        /*
         * DEBUG, not INFO: a chatty sink (the Q45 reports more than volume) would
         * otherwise fill the console. It is in dmesg, which is where to look when
         * asking whether a sink reports at all.
         */
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "avrc notify %d",
                   (int)param->change_ntf.event_id);
        if (param->change_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            s_sink_volume       = param->change_ntf.event_parameter.volume;
            s_sink_volume_known = true;
            espix_klog(ESPIX_KLOG_INFO, TAG, "sink volume %u/127",
                       (unsigned)s_sink_volume);
            avrc_arm_volume();      /* one-shot: ask for the next change */
        }
        break;

    default:
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "avrc ct event %d", (int)event);
        break;
    }
}

/*
 * A2DP source connections habitually fail the first several times with HCI
 * Page Timeout (st 0x4) and then succeed -- issue #15913 has the same log on a
 * plain ESP32. IDF's example retries until connected; so does espix now, or a
 * single connect would look like a permanent failure.
 */
static void retry_connect(void *arg)
{
    (void)arg;
    if (!s_want_connect || s_retries >= 40) {
        return;
    }
    s_retries++;
    espix_klog(ESPIX_KLOG_INFO, TAG, "a2dp connect retry %u", s_retries);
    if (esp_a2d_source_connect(s_target) != ESP_OK) {
        /*
         * The request was refused outright, so no disconnect event is coming to
         * re-arm this -- which is why a reconnect after `power on` could sit
         * there doing nothing. Keep the timer going ourselves.
         */
        (void)esp_timer_start_once(s_retry, 3 * 1000 * 1000);
    }
}

/*
 * Which SBC configuration to ask the sink for.
 *
 * This is a *policy over the sink's capabilities*, not a capability limit. The
 * sink advertises what it can decode (the Q45: every sample rate, every channel
 * mode, bitpool 2-52); what espix should send is the intersection of that with
 * what espix can encode, de-rated to what the link has been *measured* to hold.
 *
 * ESPIX_BT_SBC_QUALITY is that de-rating dial:
 *   0  mono, bitpool <= 35   the measured-reliable point on this link, and what
 *                            IDF's stock a2dp_source example picks; plays clean.
 *   1  joint stereo, <= 35
 *   2  joint stereo, <= 52   the sink's full advertised bitpool
 * Raise it by testing, one step at a time -- which is the point of keeping
 * capability and measured-reliable separate.
 */
/*
 * Runtime rather than a #define: the quality dial is the thing to A/B by ear
 * when chasing an artefact, and rebuilding for each setting is a wasted cycle.
 * `bluetoothctl quality [0|1|2]` sets it; it applies to the next codec
 * negotiation, so reconnect (or re-run `bluetoothctl connect`) after changing.
 */
/*
 * Default q1: joint stereo, bitpool <= 35.
 *
 * q2 (the sink's full bitpool of 52) does sound better on a quiet link, and was
 * the default after a CPU measurement cleared it. What that measurement could
 * not show is the *radio*: with Wi-Fi coexisting on the one antenna -- and the
 * desktop's VNC load on top -- q2 does not fit, and the link says so with a
 * flood of L2CAP congestion. Stereo is kept; the bitpool is what gives way,
 * which is the trade the two settings are for.
 *
 * A mono source is still sent as two channels (the ring is stereo by contract,
 * so the difference channel is empty); this dial is about the link, not the file.
 */
static int s_sbc_quality = 1;

void espix_bt_set_sbc_quality(int q)
{
    s_sbc_quality = (q < 0) ? 0 : (q > 2 ? 2 : q);
}

int espix_bt_sbc_quality(void)
{
    return s_sbc_quality;
}

static esp_err_t a2d_pick_pref_mcc(const esp_a2d_mcc_t *caps, esp_a2d_mcc_t *out)
{
    if (caps->type != ESP_A2D_MCT_SBC) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_a2d_cie_sbc_t *c = &caps->cie.sbc_info;

    memset(out, 0, sizeof(*out));
    out->type = ESP_A2D_MCT_SBC;
    esp_a2d_cie_sbc_t *p = &out->cie.sbc_info;

    /* No resampler yet, so 44.1 kHz or nothing. */
    if (!(c->samp_freq & ESP_A2D_SBC_CIE_SF_44K)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    p->samp_freq = ESP_A2D_SBC_CIE_SF_44K;

    /* Best channels this level is willing to send and the sink can take. */
    if (s_sbc_quality >= 1 && (c->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO)) {
        p->ch_mode = ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    } else if (s_sbc_quality >= 1 && (c->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_STEREO)) {
        p->ch_mode = ESP_A2D_SBC_CIE_CH_MODE_STEREO;
    } else if (c->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) {
        p->ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO;
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* Where more is better, take the best the sink offers. */
    p->block_len    = (c->block_len    & ESP_A2D_SBC_CIE_BLOCK_LEN_16)        ? ESP_A2D_SBC_CIE_BLOCK_LEN_16
                    : (c->block_len    & ESP_A2D_SBC_CIE_BLOCK_LEN_12)        ? ESP_A2D_SBC_CIE_BLOCK_LEN_12
                    : c->block_len;
    p->num_subbands = (c->num_subbands & ESP_A2D_SBC_CIE_NUM_SUBBANDS_8)      ? ESP_A2D_SBC_CIE_NUM_SUBBANDS_8
                    : c->num_subbands;
    p->alloc_mthd   = (c->alloc_mthd   & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) ? ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS
                    : c->alloc_mthd;

    /* Bitpool: inside the sink's range and under this level's cap. */
    const uint8_t cap = (s_sbc_quality >= 2) ? 52 : 35;
    p->min_bitpool = (c->min_bitpool < 2) ? 2 : c->min_bitpool;
    p->max_bitpool = (c->max_bitpool > cap) ? cap : c->max_bitpool;
    if (p->max_bitpool < p->min_bitpool) {
        p->max_bitpool = p->min_bitpool;
    }
    return ESP_OK;
}

static volatile bool s_a2d_inited, s_a2d_deinited;     /* the BTC task has done it */

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
        s_a2d_inited   = s_a2d_inited || param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS;
        s_a2d_deinited = s_a2d_deinited || param->a2d_prof_stat.init_state == ESP_A2D_DEINIT_SUCCESS;
        break;
    case ESP_A2D_CONNECTION_STATE_EVT: {
        const esp_a2d_connection_state_t st = param->conn_stat.state;
        const int i = dev_find((const uint8_t *)param->conn_stat.remote_bda);
        if (i >= 0) {
            s_devs[i].connected = (st == ESP_A2D_CONNECTION_STATE_CONNECTED);
        }
        if (st == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            s_a2d_connected = true;
            memcpy(s_connected_bda, param->conn_stat.remote_bda, ESPIX_BDA_LEN);
            s_want_connect = false;
            s_retries = 0;
            /*
             * Audio is the latency-sensitive half of the one radio. While a
             * sink is connected the coex arbiter is told to favour Bluetooth,
             * which is what stops Wi-Fi's time slices landing in the middle of
             * an SBC frame -- the "morse code" of an L2CAP that keeps
             * congesting. Balanced again on disconnect, so Wi-Fi gets its share
             * back when nothing is playing.
             */
            (void)esp_coex_preference_set(ESP_COEX_PREFER_BT);
            (void)espix_pm_acquire(ESPIX_PM_AUDIO_AIR);
            espix_klog(ESPIX_KLOG_INFO, TAG, "a2dp connected; checking source");
            (void)esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (st == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            s_a2d_connected = false;
            s_streaming     = false;
            (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            (void)espix_pm_release(ESPIX_PM_AUDIO_AIR);
            espix_klog(ESPIX_KLOG_INFO, TAG, "a2dp disconnected");
            if (s_want_connect && s_retry != NULL) {
                (void)esp_timer_start_once(s_retry, 2 * 1000 * 1000);
            }
        }
        break;
    }
    case ESP_A2D_AUDIO_CFG_EVT: {
        const esp_a2d_mcc_t *m = &param->audio_cfg.mcc;
        if (m->type == ESP_A2D_MCT_SBC) {
            espix_klog(ESPIX_KLOG_INFO, TAG,
                       "sink cfg: SBC %s Hz, %s, subbands %u, block %u, bitpool %u-%u",
                       sbc_freq_str(m->cie.sbc_info.samp_freq),
                       sbc_ch_str(m->cie.sbc_info.ch_mode),
                       (unsigned)m->cie.sbc_info.num_subbands,
                       (unsigned)m->cie.sbc_info.block_len,
                       (unsigned)m->cie.sbc_info.min_bitpool,
                       (unsigned)m->cie.sbc_info.max_bitpool);
        } else {
            espix_klog(ESPIX_KLOG_INFO, TAG, "sink cfg: codec type 0x%x",
                       (unsigned)m->type);
        }
        break;
    }
    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT: {
        /*
         * The stock a2dp_source example sets a preferred codec config here,
         * and it is load-bearing: with the sink's defaults (joint stereo,
         * bitpool up to 52/53) this link delivers a garbled stream that the
         * sink plays as harsh noise, while the example's mono + bitpool<=35
         * config is clean. Matched to the example's values.
         */
        const esp_a2d_conn_hdl_t h = param->a2d_report_snk_codec_caps_stat.conn_hdl;
        const esp_a2d_mcc_t *caps = &param->a2d_report_snk_codec_caps_stat.mcc;

        esp_a2d_mcc_t pref;
        const esp_err_t picked = a2d_pick_pref_mcc(caps, &pref);
        if (picked != ESP_OK) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "sink offers nothing this engine can encode (type 0x%x)",
                       (unsigned)caps->type);
            break;
        }
        const esp_err_t e = esp_a2d_source_set_pref_mcc(h, &pref);
        s_mono = (e == ESP_OK) && (pref.cie.sbc_info.ch_mode == ESP_A2D_SBC_CIE_CH_MODE_MONO);
        espix_klog(e == ESP_OK ? ESPIX_KLOG_INFO : ESPIX_KLOG_WARN, TAG,
                   "preferred mcc: %s (q%d, %s, bitpool %u-%u)",
                   esp_err_to_name(e), s_sbc_quality,
                   s_mono ? "mono" : "stereo",
                   (unsigned)pref.cie.sbc_info.min_bitpool,
                   (unsigned)pref.cie.sbc_info.max_bitpool);
        break;
    }
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY &&
            param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
            /*
             * Suspend rather than start: a source that starts here streams
             * continuously, so an idle connection had Bluedroid encoding silence
             * once a second forever -- measured at 8% of a core on BTC_TASK, plus
             * the link airtime, plus a drain log line a second. The stream is
             * started by `play` (espix_bt_audio_start) and suspended again when
             * playback finishes, which is what a phone does.
             */
            (void)esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
            s_streaming = false;
        }
        break;
    default:
        break;
    }
}

/*
 * Internal RAM the stack takes (measured: 51-54 KB from controller init to "up"),
 * and what must be left after it: at 24 KB left, ssh key exchange and new VNC
 * connections failed. The controller library cannot be trusted to fail cleanly
 * when short -- its own unwind dereferenced NULL -- so it is not asked.
 */
#define BT_INTERNAL_NEED (56 * 1024)
#define BT_INTERNAL_KEEP (24 * 1024)
#define BT_LARGEST_NEED  (24 * 1024)

static char s_last_error[64];

const char *espix_bt_last_error(void) { return s_last_error; }

/* Undo init down to (not including) stage `upto`; see espix_bt_init(). */
enum { BT_UP_CTRL = 1, BT_UP_ENABLED, BT_UP_BLUEDROID, BT_UP_BD_ENABLED,
       BT_UP_PCM, BT_UP_TIMER, BT_UP_AVRC_CT, BT_UP_AVRC_TG, BT_UP_A2D };

/* What A2DP is given to end. A connection it is still trying for ends first, 5 s when nothing answers, and a stack
 * taken away before that refuses to start again. A shutdown has no such time, nor the need. */
#define A2D_DEINIT_MS          8000
#define A2D_DEINIT_SHUTDOWN_MS 1000
#define A2D_INIT_MS            2000    /* it takes a few; a connect before it is refused */

static void bt_unwind(int stage, int a2d_ms)
{
    /* AVRCP before A2DP: Bluedroid asks for that order, not the reverse of init. */
    if (stage >= BT_UP_AVRC_TG)    { (void)esp_avrc_tg_deinit(); }
    if (stage >= BT_UP_AVRC_CT)    { (void)esp_avrc_ct_deinit(); }
    if (stage >= BT_UP_A2D) {
        /* Deinit finishes on the BTC task; the stack must stay up until it does. */
        s_a2d_deinited = false;
        if (esp_a2d_source_deinit() == ESP_OK) {
            for (int ms = 0; ms < a2d_ms && !s_a2d_deinited; ms += 10) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (!s_a2d_deinited) {
                espix_klog(ESPIX_KLOG_WARN, TAG, "a2dp did not end in %d ms", a2d_ms);
            }
        }
    }
    if (stage >= BT_UP_TIMER && s_retry != NULL) {
        esp_timer_delete(s_retry);
        s_retry = NULL;
    }
    if (stage >= BT_UP_PCM && s_pcm_storage != NULL) {
        heap_caps_free(s_pcm_storage);
        s_pcm_storage = NULL;
        s_pcm = NULL;
    }
    if (stage >= BT_UP_BD_ENABLED) { (void)esp_bluedroid_disable(); }
    if (stage >= BT_UP_BLUEDROID)  { (void)esp_bluedroid_deinit(); }
    if (stage >= BT_UP_ENABLED)    { (void)esp_bt_controller_disable(); }
    if (stage >= BT_UP_CTRL)       { (void)esp_bt_controller_deinit(); }
}

static void bt_shutdown_step(int64_t deadline_us);

esp_err_t espix_bt_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_last_error[0] = '\0';

    /* Wi-Fi shares the radio, and may still be starting. */
    (void)espix_kernel_boot_settled_wait(BT_BOOT_WAIT_MS);

    const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t big_int  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    espix_klog(ESPIX_KLOG_INFO, TAG, "init: internal %u free, %u largest; dma %u free, %u largest",
               (unsigned)free_int, (unsigned)big_int, (unsigned)free_dma,
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    if (free_int < BT_INTERNAL_NEED + BT_INTERNAL_KEEP || big_int < BT_LARGEST_NEED) {
        if (big_int < BT_LARGEST_NEED) {
            snprintf(s_last_error, sizeof(s_last_error),
                     "needs a %u KB internal block, largest %u KB",
                     (unsigned)(BT_LARGEST_NEED / 1024), (unsigned)(big_int / 1024));
        } else {
            snprintf(s_last_error, sizeof(s_last_error),
                     "needs %u KB internal RAM, %u KB free",
                     (unsigned)((BT_INTERNAL_NEED + BT_INTERNAL_KEEP) / 1024),
                     (unsigned)(free_int / 1024));
        }
        espix_klog(ESPIX_KLOG_WARN, TAG, "not started: %s (largest %u)",
                   s_last_error, (unsigned)big_int);
        return ESP_ERR_NO_MEM;
    }

    int stage = 0;
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_CTRL;
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_ENABLED;
    err = esp_bluedroid_init();
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_BLUEDROID;
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_BD_ENABLED;

    (void)esp_bt_gap_register_callback(gap_cb);
    (void)esp_bt_gap_set_device_name(CONFIG_ESPIX_BT_NAME);
    (void)esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

    /*
     * PSRAM for the PCM: 32 KB of contiguous internal RAM is not there once
     * Bluetooth, WiFi and Ethernet have taken theirs, and PSRAM is where
     * audio belongs on this chip anyway.
     */
    s_pcm_storage = heap_caps_malloc(PCM_BUF, MALLOC_CAP_SPIRAM);
    if (s_pcm_storage == NULL) {
        s_pcm_storage = malloc(PCM_BUF);
    }
    if (s_pcm_storage == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no PCM buffer");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    stage = BT_UP_PCM;
    s_pcm = xStreamBufferCreateStatic(PCM_BUF, 1, s_pcm_storage, &s_pcm_cb);
    if (s_pcm == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    const esp_timer_create_args_t retry_args = {
        .callback = retry_connect,
        .name     = "bt_retry",
    };
    err = esp_timer_create(&retry_args, &s_retry);
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_TIMER;

    /*
     * AVRCP first. Bluedroid refuses the A2DP link with "A2DP Enable without
     * AVRC" when the controller half is missing -- exactly the
     * BTA_AV_OPEN_EVT::FAILED the speaker produced.
     */
    err = esp_avrc_ct_init();
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_AVRC_CT;
    (void)esp_avrc_ct_register_callback(avrc_ct_cb);

    /*
     * And the target half, which is what lets a sink's own buttons reach us.
     * A sink whose volume is not local sends passthrough volume-up/down to the
     * source and waits for it to hold the level; with CT alone those commands
     * had nowhere to land.
     */
    err = esp_avrc_tg_init();
    if (err != ESP_OK) {
        goto fail;
    }
    stage = BT_UP_AVRC_TG;
    (void)esp_avrc_tg_register_callback(avrc_tg_cb);

    s_a2d_inited = false;
    (void)esp_a2d_register_callback(a2d_cb);
    err = esp_a2d_source_init();
    for (int ms = 0; err == ESP_OK && !s_a2d_inited; ms += 10) {
        if (ms >= A2D_INIT_MS) {
            err = ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (err != ESP_OK) {
        goto fail;
    }
    (void)esp_a2d_source_register_data_callback(a2d_data_cb);

    s_inited = true;

    /*
     * Bring back whatever was connected last time, which is what "turn
     * Bluetooth on again and the Q45 comes back after a few seconds" asks for.
     * The connect-retry timer covers the first attempt landing before the
     * controller can page.
     */
    if (s_have_last) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "will reconnect the last sink");
        memcpy(s_target, s_last_bda, ESPIX_BDA_LEN);
        s_want_connect = true;
        s_retries      = 0;
        /*
         * Through the timer, not a direct call: the controller has only just
         * been enabled and a connect request issued here is refused before the
         * stack can page anything.
         */
        if (s_retry != NULL) {
            (void)esp_timer_start_once(s_retry, 3 * 1000 * 1000);
        }
    }

    (void)espix_shutdown_add(ESPIX_SHUTDOWN_HARDWARE, bt_shutdown_step, "bluetooth");
    espix_klog(ESPIX_KLOG_INFO, TAG, "up as '%s' (a2dp source)", CONFIG_ESPIX_BT_NAME);
    return ESP_OK;

fail:
    espix_klog(ESPIX_KLOG_ERROR, TAG, "init failed at stage %d: %s; unwinding",
               stage, esp_err_to_name(err));
    snprintf(s_last_error, sizeof(s_last_error), "failed: %s", esp_err_to_name(err));
    bt_unwind(stage, A2D_DEINIT_MS);
    return err;
}

/*
 * Take the controller down, mirroring espix_bt_init(). Needed for two things:
 * a `power off` that is not a reboot, and a guaranteed fresh codec negotiation
 * -- the SBC quality only applies to a new negotiation, and a plain A2DP
 * disconnect leaves the sink free to re-establish with the old config.
 */
static esp_err_t bt_down(int a2d_ms)
{
    if (!s_inited) {
        return ESP_OK;
    }

#if CONFIG_ESPIX_AUDIO_SINK_BT_A2DP
    /* The player first: it crashes with the stream torn down under it. */
    if (espix_audio_sink_default() == &s_a2dp_sink) {
        (void)espix_audio_stop_wait(AUDIO_STOP_MS);
    }
#endif

    /* Stop wanting the link first: the retry timer would otherwise reconnect
     * into a stack that is being torn down. */
    s_want_connect = false;
    if (s_retry != NULL) {
        (void)esp_timer_stop(s_retry);
    }

    /*
     * Tell the sink before the stack goes. Deinitialising without this leaves
     * the speaker believing the source is still there -- it says nothing, which
     * is what "turning Bluetooth off does not make the Q45 announce the source
     * disconnected" was. The wait gives the AVDTP close a chance to reach the
     * air; it is remembered first, so power-on can bring it back.
     */
    if (s_a2d_connected) {
        memcpy(s_last_bda, s_connected_bda, ESPIX_BDA_LEN);
        s_have_last = true;
        espix_klog(ESPIX_KLOG_INFO, TAG, "remembering the sink for next power-on");
        (void)esp_a2d_source_disconnect(s_connected_bda);
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    bt_unwind(BT_UP_A2D, a2d_ms);

    s_inited = false;
    s_a2d_connected = false;

    espix_klog(ESPIX_KLOG_INFO, TAG, "powered off");
    return ESP_OK;
}

esp_err_t espix_bt_shutdown(void)
{
    return bt_down(A2D_DEINIT_MS);
}

static void bt_shutdown_step(int64_t deadline_us)
{
    (void)deadline_us;
    (void)bt_down(A2D_DEINIT_SHUTDOWN_MS);
}

bool espix_bt_ready(void)         { return s_inited; }
bool espix_bt_scanning(void)      { return s_scanning; }
bool espix_bt_a2d_connected(void) { return s_a2d_connected; }

esp_err_t espix_bt_scan(bool on)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (on) {
        s_dev_count = 0;
        return esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 0x30, 0);
    }
    return esp_bt_gap_cancel_discovery();
}

size_t espix_bt_devices(espix_bt_dev_t *out, size_t n)
{
    size_t count = 0;
    if (s_inited) {
        mark_bonded();
    }
    for (size_t i = 0; i < s_dev_count && count < n; i++) {
        out[count++] = s_devs[i];
    }
    return count;
}

/*
 * How loudly the link hears the far end, in dBm.
 *
 * This is the number that answers "is it the distance?": a marginal ACL is a
 * link that cannot hold realtime, and that shows up on the audio side as a
 * drain rate under 176400 B/s -- the sink is handed less than it needs and
 * plays nothing. Only a live connection answers; a bonded but idle device has
 * no ACL to measure.
 */
esp_err_t espix_bt_rssi(const uint8_t bda[ESPIX_BDA_LEN], int *dbm)
{
    if (!s_inited || dbm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)bda;
    /*
     * Not available here, and not because the controller declines to answer:
     * this target's closed BT library does not define
     * esp_bt_gap_read_acl_real_rssi at all, so merely naming it fails the link
     * -- which is how it was found, as an undefined reference rather than as a
     * runtime zero. What can be asked for on this platform is the delta, and
     * it is a different unit, so espix_bt_rssi_delta() below reports that
     * under its own name rather than this one returning something that is not
     * dBm.
     */
    return ESP_ERR_NOT_SUPPORTED;
}

/*
 * The standard fallback, and it is a different unit: the delta between the RSSI
 * and the "golden receive power range", where 0 means inside it, positive means
 * stronger than it and negative weaker. It is not dBm and is not dressed up as
 * any, because a caller that acted on a fabricated dBm would be worse off than
 * one told plainly what it has.
 */
esp_err_t espix_bt_rssi_delta(const uint8_t bda[ESPIX_BDA_LEN], int *delta)
{
    if (!s_inited || delta == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_rssi_got = false;
    const esp_err_t err = esp_bt_gap_read_rssi_delta((uint8_t *)bda);
    if (err != ESP_OK) {
        return err;
    }
    int8_t d = 0;
    if (rssi_wait(&d) != ESP_OK) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    *delta = d;
    return ESP_OK;
}

esp_err_t espix_bt_info(const uint8_t bda[ESPIX_BDA_LEN], espix_bt_dev_t *out)
{
    if (s_inited) {
        mark_bonded();
    }
    const int i = dev_find(bda);
    if (i < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_devs[i];
    return ESP_OK;
}

/* For a speaker, pairing and connecting are the same act: bonding follows the
 * A2DP link. pair exists because bluetoothctl has it and people reach for it. */
esp_err_t espix_bt_pair(const uint8_t bda[ESPIX_BDA_LEN])
{
    return espix_bt_connect(bda);
}

esp_err_t espix_bt_connect(const uint8_t bda[ESPIX_BDA_LEN])
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Already connected to this one: re-requesting it is not a harmless no-op.
     * Bluedroid's A2DP state machine is in "started", so it drops the request
     * with "btc_av_state_started_handler : unhandled event:BTC_AV_CONNECT_REQ_EVT"
     * and nothing happens -- which reads as the command being broken. This is
     * also the common case when the sink connects by itself, since a bonded
     * sink re-opens the link unprompted.
     */
    if (s_a2d_connected && memcmp(s_connected_bda, bda, ESPIX_BDA_LEN) == 0) {
        return ESP_OK;
    }

    dev_upsert(bda, NULL);
    memcpy(s_target, bda, ESPIX_BDA_LEN);
    s_want_connect = true;
    s_retries      = 0;
    return esp_a2d_source_connect((uint8_t *)bda);
}

esp_err_t espix_bt_disconnect(const uint8_t bda[ESPIX_BDA_LEN])
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_want_connect = false;
    if (s_retry != NULL) {
        (void)esp_timer_stop(s_retry);
    }
    return esp_a2d_source_disconnect((uint8_t *)bda);
}

esp_err_t espix_bt_remove(const uint8_t bda[ESPIX_BDA_LEN])
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_bt_gap_remove_bond_device((uint8_t *)bda);
    const int i = dev_find(bda);
    if (i >= 0 && err == ESP_OK) {
        s_devs[i].bonded = false;
    }
    return err;
}

#if CONFIG_ESPIX_AUDIO_SINK_BT_A2DP

/*
 * The A2DP sink, published to the audio engine.
 *
 * Registration -- espix_bt_audio_sink_register(), called once at boot -- only
 * points the engine here. Nothing is allocated and the stream is not on the air
 * until "play" starts one; connected() is the gate, because registering does
 * not mean a sink is attached.
 */
static espix_audio_format_t a2dp_format(void)
{
    /* The SBC source is 44.1 kHz, stereo, 16-bit, and its ring is stereo by
     * contract: see the mono upmix in espix_audio.c. */
    return (espix_audio_format_t){ .rate = 44100, .channels = 2, .bits = 16 };
}

/*
 * Returns the number of bytes the ring accepted, not an error code.
 *
 * xStreamBufferSend takes what fits and reports how much, so a full ring (the
 * normal state while playing) accepts part of a chunk. Reporting that as an
 * error and letting the caller retry the whole chunk re-sends the bytes that
 * were already consumed, and the stream desynchronises -- clean for the first
 * moment, then harsh noise. The caller must advance by exactly this count.
 * The short blocking timeout waits for space; the caller paces on it.
 */
/*
 * The producer's side of the same link, so the two ends can be compared: the
 * callback below reports what the link *takes*, and this reports what the mixer
 * *offers* and how much of it the ring would accept. When they disagree, the
 * ring level says which end is wrong.
 */
#if CONFIG_ESPIX_AUDIO_TRACE
static uint32_t s_wr_calls, s_wr_asked, s_wr_sent, s_wr_partial, s_wr_us;
static int64_t  s_wr_mark_us;
#endif

static size_t a2dp_write(const void *pcm, size_t len)
{
    if (!s_inited || s_pcm == NULL) {
        return 0;
    }

#if CONFIG_ESPIX_AUDIO_TRACE
    const int64_t t0   = esp_timer_get_time();
#endif
    const size_t  sent = xStreamBufferSend(s_pcm, pcm, len, pdMS_TO_TICKS(20));
#if CONFIG_ESPIX_AUDIO_TRACE
    const int64_t now  = esp_timer_get_time();

    s_wr_us += (uint32_t)(now - t0);
    s_wr_asked += (uint32_t)len;
    s_wr_sent  += (uint32_t)sent;
    if (sent < len) {
        s_wr_partial++;
    }

    if (++s_wr_calls >= 128) {
        const uint32_t ms = (uint32_t)((now - s_wr_mark_us) / 1000);
        espix_klog(ESPIX_KLOG_DEBUG, TAG,
                   "write %u calls: asked %u B, took %u B in %u ms (%u B/s), "
                   "partial %u, ring %u B",
                   (unsigned)s_wr_calls, (unsigned)s_wr_asked, (unsigned)s_wr_sent,
                   (unsigned)(s_wr_us / 1000),
                   ms ? (unsigned)((uint64_t)s_wr_sent * 1000 / ms) : 0,
                   (unsigned)s_wr_partial,
                   (unsigned)xStreamBufferBytesAvailable(s_pcm));
        s_wr_calls = 0; s_wr_asked = 0; s_wr_sent = 0;
        s_wr_partial = 0; s_wr_us = 0;
        s_wr_mark_us = now;
    }
#endif

    return sent;
}

static void a2dp_start(void)
{
    s_prerolled = false;
    if (s_pcm != NULL) {
        (void)xStreamBufferReset(s_pcm);
    }

    /* The stream is suspended at connect; this is what puts it on the air. */
    if (s_a2d_connected && !s_streaming) {
        (void)esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        s_streaming = true;
    }
}

static void a2dp_suspend(void)
{
    if (s_a2d_connected && s_streaming) {
        (void)esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        s_streaming = false;
    }
}

/*
 * The link's volume is the AVRCP absolute volume, 0..127: the sink applies it
 * itself, so this is the one control that costs no CPU and survives a master
 * gain of 100. The sink may never have reported one, in which case the getter
 * says so with -1 rather than inventing a level.
 */
static esp_err_t a2dp_set_volume(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    return espix_bt_set_volume((uint8_t)(percent * 127 / 100));
}

static int a2dp_get_volume(void)
{
    const int v = espix_bt_volume();        /* 0..127, or -1 */
    return v < 0 ? -1 : (v * 100 + 63) / 127;
}

/*
 * How much silence to hand the link before suspending it.
 *
 * Bluedroid's transmit queue is bounded at 27 SBC frames of 128 samples (2.9 ms
 * each at 44.1 kHz), so ~80 ms is still in its hands when ours are empty, with
 * the L2CAP layer and the controller's buffers on top. 250 ms covers that with
 * room, and the number matters less than what it is for: see below.
 */
#define A2DP_TAIL_MS 250

/*
 * Let the link finish, by giving it something it can afford to lose.
 *
 * Emptying our ring is handoff, not playout: every frame the callback has taken
 * is still queued downstream, and suspending flushes all of it -- cutting a
 * waveform off mid-cycle, which is a step, and a step is the pop at the end of
 * every short sound.
 *
 * The first version of this slept for a margin long enough to cover that. It
 * worked, but it was a reading of the link dressed up as a measurement: a link
 * holding longer than the margin still had real audio cut, and one holding less
 * charged the delay anyway. So hand it silence instead. Whatever depth the
 * queue turns out to be, what the flush discards is padding rather than audio,
 * and the tail survives regardless of how the link has been behaving.
 *
 * Bounded, because a link that has gone away must not wedge the caller -- and
 * the caller is closing a stream, which has to finish.
 */
static void a2dp_drain(void)
{
    if (s_pcm == NULL) {
        return;
    }

    const espix_audio_format_t f = a2dp_format();
    size_t left = (size_t)f.rate * A2DP_TAIL_MS / 1000 * f.channels * (f.bits / 8);
    static const int16_t zero[128];             /* zero, by being static */
    while (left > 0) {
        const size_t n = left > sizeof(zero) ? sizeof(zero) : left;
        const size_t w = xStreamBufferSend(s_pcm, zero, n, pdMS_TO_TICKS(100));
        if (w == 0) {
            break;
        }
        left -= w;
    }

    /* And wait for it all to leave our hands, padding included. */
    bool emptied = false;
    for (int i = 0; i < 500; i++) {             /* up to ~5 s */
        if (xStreamBufferIsEmpty(s_pcm)) {
            emptied = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!emptied) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "drain: the link did not take it all (%u B left, "
                   "%u B/s last)",
                   (unsigned)xStreamBufferBytesAvailable(s_pcm),
                   (unsigned)s_drain_bytes);
    }
}

static const espix_audio_sink_ops_t s_a2dp_sink = {
    .name       = "a2dp",
    .label      = "Bluetooth",
    .connected  = espix_bt_a2d_connected,
    .format     = a2dp_format,
    .write      = a2dp_write,
    .start      = a2dp_start,
    .drain      = a2dp_drain,
    .suspend    = a2dp_suspend,
    .set_volume = a2dp_set_volume,
    .get_volume = a2dp_get_volume,
};

esp_err_t espix_bt_audio_sink_register(void)
{
    return espix_audio_sink_register(&s_a2dp_sink);
}

#else  /* !CONFIG_ESPIX_AUDIO_SINK_BT_A2DP */

esp_err_t espix_bt_audio_sink_register(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* CONFIG_ESPIX_AUDIO_SINK_BT_A2DP */

esp_err_t espix_bt_set_pin(const char *pin)
{
    if (pin == NULL || strlen(pin) > ESPIX_BT_PIN_MAX - 1) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_pin, pin, sizeof(s_pin));
    return ESP_OK;
}

const char *espix_bt_pin(void) { return s_pin; }

#else  /* !CONFIG_ESPIX_BT */

esp_err_t espix_bt_init(void)                 { return ESP_ERR_NOT_SUPPORTED; }
const char *espix_bt_last_error(void)         { return ""; }
bool      espix_bt_ready(void)                { return false; }
bool      espix_bt_scanning(void)             { return false; }
bool      espix_bt_a2d_connected(void)        { return false; }
esp_err_t espix_bt_scan(bool on)              { (void)on; return ESP_ERR_NOT_SUPPORTED; }
size_t    espix_bt_devices(espix_bt_dev_t *o, size_t n) { (void)o; (void)n; return 0; }
esp_err_t espix_bt_info(const uint8_t b[ESPIX_BDA_LEN], espix_bt_dev_t *o)
                                              { (void)b; (void)o; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_rssi(const uint8_t b[ESPIX_BDA_LEN], int *m) { (void)b; (void)m; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_rssi_delta(const uint8_t b[ESPIX_BDA_LEN], int *d) { (void)b; (void)d; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_pair(const uint8_t b[ESPIX_BDA_LEN])       { (void)b; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_connect(const uint8_t b[ESPIX_BDA_LEN])    { (void)b; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_disconnect(const uint8_t b[ESPIX_BDA_LEN]) { (void)b; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_remove(const uint8_t b[ESPIX_BDA_LEN])     { (void)b; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_audio_sink_register(void)  { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t espix_bt_set_pin(const char *p)     { (void)p; return ESP_ERR_NOT_SUPPORTED; }
const char *espix_bt_pin(void)                { return ""; }

/*
 * The rest of the header, and it has to be all of it. This section is what a
 * target without Bluetooth links against, and a function declared there but
 * missing here fails the *link* rather than the call -- which is how an S3 build
 * once broke on espix_bt_shutdown and the two A2DP stream calls at once. Only
 * the sink registration is left of those: the engine no longer names espix_bt,
 * so a build with audio and no Bluetooth links the audio system and no
 * Bluetooth, and this stub is for a caller that names it anyway.
 */
void      espix_bt_set_sbc_quality(int q)     { (void)q; }
int       espix_bt_sbc_quality(void)          { return 0; }
esp_err_t espix_bt_set_volume(uint8_t v)      { (void)v; return ESP_ERR_NOT_SUPPORTED; }
int       espix_bt_volume(void)               { return -1; }
esp_err_t espix_bt_shutdown(void)             { return ESP_ERR_NOT_SUPPORTED; }

#endif /* CONFIG_ESPIX_BT */

const char *espix_bt_bdastr(const uint8_t bda[ESPIX_BDA_LEN], char *buf, size_t len)
{
    if (buf == NULL || len < 18) {
        return "";
    }
    snprintf(buf, len, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return buf;
}

esp_err_t espix_bt_parse_bda(const char *s, uint8_t out[ESPIX_BDA_LEN])
{
    unsigned v[ESPIX_BDA_LEN];
    if (s == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sscanf(s, "%x:%x:%x:%x:%x:%x",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < ESPIX_BDA_LEN; i++) {
        if (v[i] > 0xff) {
            return ESP_ERR_INVALID_ARG;
        }
        out[i] = (uint8_t)v[i];
    }
    return ESP_OK;
}
