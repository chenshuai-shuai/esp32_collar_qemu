#include "sdkconfig.h"

#if CONFIG_COLLAR_QEMU_OPENETH
/*
 * QEMU "virtual user" driver  (rev 2026-04-27c, turn-taking model).
 *
 * Goal:  ONE CONV_START -> ONE gRPC stream -> 10 turns of (silence
 *        prelude -> one fixture utterance -> silence tail until server
 *        replies -> upload paused while server speaks -> server signals
 *        audio_complete -> next turn). Strict invariants:
 *          * exactly ONE CONV_START is emitted in the whole test;
 *          * NO ESP:CONV_STOP is ever emitted;
 *          * NO EndConversation RPC is ever issued;
 *          * the H2 stream / sid is preserved across all 10 turns.
 *
 * The 4-stage per-turn state machine maps to bsp_qemu_mic_set_mode():
 *   STEP_PRELUDE      : bsp_qemu_mic_set_mode(SILENCE)  for ~5s
 *   STEP_VOICE        : bsp_qemu_mic_set_mode(VOICE_ONESHOT) -> the BSP
 *                       drains the fixture exactly once and reverts to
 *                       SILENCE on its own; we poll bsp_qemu_mic_voice_done()
 *   STEP_TAIL_WAIT_RX : SILENCE again, until the server delivers the
 *                       first audio_output / audio_start of the turn
 *                       (signalled by dialog_downlink_qemu_set_first_audio_cb)
 *   STEP_RX           : uplink completely paused (dialog_uplink_set_active
 *                       false); we wait for the audio_complete monotonic
 *                       counter to tick. Then turn++ and back to STEP_PRELUDE
 *                       (without touching the stream).
 *
 * No watchdog timeouts on the wait-for-server side (2026-04-30):
 *   The product spec says EVERY turn ends with an audio_complete event
 *   from the server, and the server may emit audio_output frames very
 *   slowly (one TTS chunk per character). We MUST NOT treat a long
 *   silence between audio_output frames as "turn over" -- we just keep
 *   waiting for audio_complete. If the server truly went away the H2
 *   transport will surface that as a stream/transport error and the
 *   conversation_client failure path takes over (it does NOT silently
 *   reconnect during an active session). Until then we wait, period.
 *
 *   We do log a periodic "still waiting for audio_complete" line every
 *   30s so a human watching the log sees forward progress.
 *
 * On overall completion (N audio_completes observed) we log a single
 * line  "ALL N rounds done"  that the run_qemu_loop.sh wrapper picks
 * up as PASS. We then keep the stream alive (do nothing) forever.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app/dialog_orchestrator.h"
#include "conversation/conversation_client.h"
#include "bsp/microphone_input.h"
#include "dialog_downlink.h"
#include "dialog_uplink.h"

#define TAG "qemu_user"

#define QEMU_USER_TICK_PERIOD_MS          200U
#define QEMU_USER_BOOT_GUARD_MS           5000U
#define QEMU_USER_ROUNDS_TARGET           50U

/* Per-step durations (ms).
 *
 * IMPORTANT (2026-04-30):
 * STEP_TAIL_WAIT_RX and STEP_RX have NO timeout. The server is allowed
 * to take an arbitrary amount of time between audio_output frames (TTS
 * may stream one short chunk per character), and every turn is
 * guaranteed to terminate with an audio_complete event from the server.
 * The contract here is "wait for audio_complete, period". If the
 * transport actually broke, the conversation_client failure path
 * surfaces it as session_active==false / conv_state==IDLE and the
 * generic invariant guard above takes us to QEMU_US_DONE.
 *
 * We log a "still waiting" heartbeat every WAIT_HEARTBEAT_MS so a human
 * watching the log can see the firmware is alive and patient.
 */
#define STEP_PRELUDE_MS                   5000U   /* leading silence before voice */
#define STEP_VOICE_MAX_MS                 8000U   /* fixture is ~3.7s; cap at 8s */
#define WAIT_HEARTBEAT_MS                 30000U  /* periodic 'still waiting' log */
#define BOOTSTRAP_CONV_START_RETRY_MS     8000U   /* if conv state did not advance, just wait */

typedef enum {
    QEMU_US_BOOT,
    QEMU_US_WAIT_READY,         /* wait for cloud + transport */
    QEMU_US_CONV_STARTED,       /* one-shot CONV_START sent, waiting for stream_ready */
    QEMU_US_STEP_PRELUDE,
    QEMU_US_STEP_VOICE,
    QEMU_US_STEP_TAIL_WAIT_RX,
    QEMU_US_STEP_RX,
    QEMU_US_DONE,
} qemu_user_state_t;

static qemu_user_state_t s_st = QEMU_US_BOOT;
static int64_t  s_t_birth_us;
static int64_t  s_state_t0_us;
static int64_t  s_session_t0_us;

static char     s_sid_snapshot[72];
static TaskHandle_t s_qu_task;

/* Turn book-keeping. */
static uint32_t s_turn_index;                       /* completed turns (audio_completes observed) */
static uint32_t s_audio_complete_total;             /* lifetime mirror of conv_cli counter */
static uint32_t s_audio_complete_at_session_t0;     /* counter snapshot at CONV_START */
static volatile bool s_first_audio_seen_flag;       /* set by downlink callback */

static void qemu_first_audio_cb(void)
{
    /* Runs on conv worker task. Keep tiny. */
    s_first_audio_seen_flag = true;
}

static void send_cmd_line(const char *line)
{
    char buf[96];
    strlcpy(buf, line, sizeof(buf));
    ESP_LOGI(TAG, "inject: %s", buf);
    dialog_orchestrator_process_line(buf);
}

static bool ready_for_first_session(void)
{
    if (!conversation_client_is_configured()) return false;
    if (conversation_client_session_active()) return false;
    if (conversation_client_get_state() != CONVERSATION_STATE_IDLE) return false;
    return true;
}

static void enter(qemu_user_state_t st, const char *why)
{
    s_state_t0_us = esp_timer_get_time();
    ESP_LOGI(TAG, "state -> %d (%s) [turn=%lu/%u]",
             (int)st, why ? why : "",
             (unsigned long)s_turn_index, (unsigned)QEMU_USER_ROUNDS_TARGET);
    s_st = st;
}

static void log_done_pass(void)
{
    ESP_LOGI(TAG,
             "ALL %u rounds done sid='%s' ac_total=%lu",
             (unsigned)QEMU_USER_ROUNDS_TARGET,
             s_sid_snapshot,
             (unsigned long)s_audio_complete_total);
}

static void qemu_user_tick_once(void)
{
    s_audio_complete_total = conversation_client_audio_complete_count();

    const int64_t now_us = esp_timer_get_time();
    const int64_t since_birth_ms = (now_us - s_t_birth_us) / 1000LL;
    const int64_t in_state_ms    = (now_us - s_state_t0_us) / 1000LL;

    if (since_birth_ms < (int64_t)QEMU_USER_BOOT_GUARD_MS) return;

    /* Stream-died global guard: in any non-{BOOT,DONE} state, if conv
     * state is IDLE we can't continue this test - the invariant is
     * broken. Log and stop touching anything (do not retry, do not send
     * CONV_STOP - that would be a control-signal change). */
    if (s_st != QEMU_US_BOOT && s_st != QEMU_US_WAIT_READY && s_st != QEMU_US_DONE) {
        const conversation_state_t cli = conversation_client_get_state();
        const bool sess = conversation_client_session_active();
        if (!sess || cli == CONVERSATION_STATE_IDLE) {
            ESP_LOGE(TAG,
                     "INVARIANT BROKEN: stream died mid-test (turn=%lu/%u, conv_state=%d, sid='%s'). "
                     "Halting state machine; will NOT issue CONV_STOP/EndConversation per test spec.",
                     (unsigned long)s_turn_index, (unsigned)QEMU_USER_ROUNDS_TARGET,
                     (int)cli, s_sid_snapshot);
            enter(QEMU_US_DONE, "stream_died_invariant");
            return;
        }
    }

    switch (s_st) {

    case QEMU_US_BOOT:
        enter(QEMU_US_WAIT_READY, "boot_done");
        break;

    case QEMU_US_WAIT_READY: {
        if (!ready_for_first_session()) break;

        /* Attach our once-per-turn first-audio hook BEFORE issuing
         * CONV_START so we never miss the very first audio_output. */
        dialog_downlink_qemu_set_first_audio_cb(qemu_first_audio_cb);

        s_turn_index = 0U;
        s_audio_complete_at_session_t0 = s_audio_complete_total;
        s_sid_snapshot[0] = '\0';
        s_first_audio_seen_flag = false;

        ESP_LOGI(TAG,
                 "TEST START: 1 stream, %u rounds, turn-taking model "
                 "(prelude=%ums voice=oneshot tail_wait=infinite rx_wait=infinite, ends only on audio_complete)",
                 (unsigned)QEMU_USER_ROUNDS_TARGET,
                 (unsigned)STEP_PRELUDE_MS);

        /* Start with mic in SILENCE so the very first uplink frames are
         * already low-noise rather than the (default) silence noise. We
         * then leave it in SILENCE until STEP_VOICE. */
        bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);

        send_cmd_line("ESP:CONV_START");
        s_session_t0_us = esp_timer_get_time();
        enter(QEMU_US_CONV_STARTED, "conv_start_sent");
    } break;

    case QEMU_US_CONV_STARTED: {
        /* Wait for stream_ready before we enter the per-turn state
         * machine; until then the uplink frames go nowhere. */
        if (!conversation_client_stream_ready()) {
            if (in_state_ms >= (int64_t)BOOTSTRAP_CONV_START_RETRY_MS &&
                (in_state_ms % 4000) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
                ESP_LOGW(TAG, "still waiting stream_ready after %llds", (long long)(in_state_ms/1000));
            }
            break;
        }
        const char *cur = conversation_client_current_session_id();
        if (cur != NULL && cur[0] != '\0') {
            strlcpy(s_sid_snapshot, cur, sizeof(s_sid_snapshot));
        }
        ESP_LOGI(TAG, "stream READY sid='%s' starting turn 1/%u",
                 s_sid_snapshot, (unsigned)QEMU_USER_ROUNDS_TARGET);
        /* Make sure dialog_uplink is sending (silence). */
        dialog_uplink_resume_now();
        enter(QEMU_US_STEP_PRELUDE, "turn_begin");
    } break;

    case QEMU_US_STEP_PRELUDE: {
        /* Uplink: low-noise silence (already set). */
        bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
        if (!dialog_uplink_is_active()) dialog_uplink_resume_now();

        if (in_state_ms >= (int64_t)STEP_PRELUDE_MS) {
            ESP_LOGI(TAG, "turn %lu: prelude done -> voice fixture",
                     (unsigned long)(s_turn_index + 1U));
            /* Arm the first-audio detector for THIS turn before the
             * fixture goes out, so a fast STT doesn't race us. */
            s_first_audio_seen_flag = false;
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_VOICE_ONESHOT);
            enter(QEMU_US_STEP_VOICE, "fixture_started");
        }
    } break;

    case QEMU_US_STEP_VOICE: {
        /* Wait for fixture playback to finish, OR for server to start
         * replying ahead of us (rare; means server VAD triggered early).
         *
         * Half-duplex semantics (2026-04-30, decided by product):
         *   the moment the server starts replying we STOP the uplink
         *   COMPLETELY (set_active(false)) so the on-device modem can
         *   spend all its bandwidth/CPU on the downlink. We do NOT
         *   send silence keepalive in parallel - keeping the uplink
         *   running fills the server-side stream-flow-control window
         *   with silence and starves the actual TTS stream (observed
         *   2026-04-30 v5: turn 5 froze with sent stuck at 1947 and
         *   ~50ms of further `uplink wire:` log entries, while
         *   dialog_uplink kept generating chunks the H2 layer could no
         *   longer accept).
         *   The price of stopping uplink is that the server is
         *   responsible for getting all of audio_output + audio_complete
         *   out before we resume; if it stalls (e.g. emits only 6
         *   audio_output frames and never sends audio_complete), that
         *   is a server-side issue, not a client issue. We just wait.
         */
        if (s_first_audio_seen_flag) {
            ESP_LOGI(TAG, "turn %lu: server began replying mid-utterance -> STOP uplink (half-duplex)",
                     (unsigned long)(s_turn_index + 1U));
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
            dialog_uplink_set_active(false);
            enter(QEMU_US_STEP_RX, "early_reply");
            break;
        }
        if (bsp_qemu_mic_voice_done() || in_state_ms >= (int64_t)STEP_VOICE_MAX_MS) {
            ESP_LOGI(TAG, "turn %lu: fixture played, switching to silence tail",
                     (unsigned long)(s_turn_index + 1U));
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
            enter(QEMU_US_STEP_TAIL_WAIT_RX, "fixture_done");
        }
    } break;

    case QEMU_US_STEP_TAIL_WAIT_RX: {
        /* Keep uplink active (silence) so server sees a continuous DATA
         * stream and won't 30s-idle-close us. Wait for server's first
         * audio_output of this turn. */
        bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
        if (!dialog_uplink_is_active()) dialog_uplink_resume_now();

        if (s_first_audio_seen_flag) {
            /* Half-duplex: STOP uplink completely while server speaks.
             * See the long comment in QEMU_US_STEP_VOICE for rationale
             * (server-side stream window will fill up if we don't). */
            ESP_LOGI(TAG, "turn %lu: first audio_output observed -> STOP uplink (half-duplex)",
                     (unsigned long)(s_turn_index + 1U));
            dialog_uplink_set_active(false);
            enter(QEMU_US_STEP_RX, "rx_armed");
            break;
        }
        /* No timeout: server might just be slow to start TTS. Heartbeat
         * every WAIT_HEARTBEAT_MS so a human can see we're still alive. */
        if (in_state_ms >= (int64_t)WAIT_HEARTBEAT_MS &&
            (in_state_ms % (int64_t)WAIT_HEARTBEAT_MS) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
            ESP_LOGI(TAG,
                     "turn %lu: still waiting for first audio_output (%llds elapsed in tail-wait, sid='%s')",
                     (unsigned long)(s_turn_index + 1U),
                     (long long)(in_state_ms/1000),
                     s_sid_snapshot);
        }
    } break;

    case QEMU_US_STEP_RX: {
        /* Uplink paused. Watch the audio_complete counter delta. */
        const uint32_t ac_in_session =
            s_audio_complete_total - s_audio_complete_at_session_t0;
        if (ac_in_session > s_turn_index) {
            s_turn_index = ac_in_session;
            ESP_LOGI(TAG,
                     "turn %lu/%u DONE (audio_complete) ac_total=%lu",
                     (unsigned long)s_turn_index,
                     (unsigned)QEMU_USER_ROUNDS_TARGET,
                     (unsigned long)s_audio_complete_total);
            if (s_turn_index >= QEMU_USER_ROUNDS_TARGET) {
                log_done_pass();
                enter(QEMU_US_DONE, "all_rounds_done");
                break;
            }
            /* Resume uplink (silence) and start next turn from PRELUDE.
             * STREAM/sid stays the same: we never touched it. */
            s_first_audio_seen_flag = false;
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
            dialog_uplink_resume_now();
            enter(QEMU_US_STEP_PRELUDE, "next_turn");
            break;
        }
        /* No timeout: server is still streaming TTS, possibly very
         * slowly. We must wait for audio_complete; that is the only
         * legitimate end-of-turn signal. Heartbeat every
         * WAIT_HEARTBEAT_MS so the log shows we're still alive. */
        if (in_state_ms >= (int64_t)WAIT_HEARTBEAT_MS &&
            (in_state_ms % (int64_t)WAIT_HEARTBEAT_MS) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
            ESP_LOGI(TAG,
                     "turn %lu: still waiting for audio_complete (%llds elapsed in rx, ac_total=%lu, sid='%s')",
                     (unsigned long)(s_turn_index + 1U),
                     (long long)(in_state_ms/1000),
                     (unsigned long)s_audio_complete_total,
                     s_sid_snapshot);
        }
    } break;

    case QEMU_US_DONE: {
        /* Per spec: stream stays alive forever. We don't poke anything. */
        if ((in_state_ms / 30000LL) > 0LL && (in_state_ms % 30000LL) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
            ESP_LOGI(TAG, "DONE: holding stream alive (ac_total=%lu)",
                     (unsigned long)s_audio_complete_total);
        }
    } break;
    }
}

static void qemu_user_task(void *arg)
{
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(QEMU_USER_TICK_PERIOD_MS);
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        qemu_user_tick_once();
        vTaskDelayUntil(&last, period);
    }
}

esp_err_t qemu_user_loop_start(void)
{
    if (s_qu_task) return ESP_OK;

    s_t_birth_us = esp_timer_get_time();
    s_state_t0_us = s_t_birth_us;
    s_sid_snapshot[0] = '\0';

    BaseType_t br = xTaskCreate(qemu_user_task,
                                "qemu_user",
                                6144,
                                NULL,
                                4,
                                &s_qu_task);
    if (br != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate(qemu_user) failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG,
             "QEMU virtual user up (turn-taking-model): tick=%ums target=%u prelude=%ums tail=infinite rx=infinite (audio_complete-only)",
             (unsigned)QEMU_USER_TICK_PERIOD_MS,
             (unsigned)QEMU_USER_ROUNDS_TARGET,
             (unsigned)STEP_PRELUDE_MS);
    return ESP_OK;
}

#else /* !CONFIG_COLLAR_QEMU_OPENETH */

#include "esp_err.h"
esp_err_t qemu_user_loop_start(void) { return ESP_OK; }

#endif
