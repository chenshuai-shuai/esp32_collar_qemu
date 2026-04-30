#include "sdkconfig.h"

#if CONFIG_COLLAR_QEMU_OPENETH
/*
 * QEMU "virtual user" driver  (rev 2026-04-30 v14, SINGLE-SESSION,
 * NO silence between turns).
 *
 * User feedback 2026-04-30 (b):
 *   * After audio_complete, the firmware must *immediately* start
 *     sending the next user voice payload -- NOT silence. Sending a
 *     silence prelude after audio_complete looks like end-of-utterance
 *     to the server VAD, which then closes the stream.
 *   * The downlink must drain the server's TTS to completion (every
 *     audio_output frame + the audio_complete event must be observed)
 *     before the next user turn begins. v13 already counts
 *     audio_complete events accurately via conv_cli; we keep that.
 *
 * v14 lifecycle:
 *   BOOT -> WAIT_READY -> CONV_START (ONCE) -> WAIT_STREAM_READY
 *   -> [VOICE -> RX]   x 50            (NO PRELUDE silence; NO trailing
 *                                       silence; on audio_complete go
 *                                       straight to next VOICE)
 *   -> CONV_STOP (ONCE) -> WAIT_IDLE -> DONE.
 *
 *   The H2 stream and session_id MUST be the same across all 50 turns.
 *   Any session_active/stream_ready loss mid-run is a HARD FAIL.
 *   Per-turn watchdog only fails the current turn (audio_complete
 *   timeout) without tearing down the session.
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

#define STEP_STREAM_READY_TIMEOUT_MS      30000U
#define STEP_VOICE_MAX_MS                 8000U   /* fixture is ~3.7s; cap at 8s */
/*
 * v17 — RX wait policy.
 *
 * v16 used a flat 35s cap from the moment uplink stopped to the moment
 * audio_complete arrives. That cap doesn't care whether the server is
 * actively streaming TTS: if a long reply runs >35s wall-clock, we
 * declare audio_complete_timeout *while audio_output frames are still
 * arriving on the wire* — which is what we observed on v16 turn 5/7/10.
 *
 * v17 splits the wait into two budgets:
 *
 *   STEP_RX_IDLE_GAP_MS   max gap between consecutive downlink events
 *                         (audio_output OR audio_complete). As long as
 *                         the server keeps dribbling bytes, we keep
 *                         waiting. Effectively a "TTS is still talking"
 *                         continuation timer.
 *
 *   STEP_RX_HARD_MAX_MS   absolute ceiling for one turn no matter what.
 *                         Catches the pathological "server is stuck in
 *                         a permanent loop", not the legitimate "long
 *                         answer" case.
 *
 * The OK path remains the same: at least one audio_complete must have
 * been observed AND the downlink must have been quiet for
 * STEP_RX_QUIET_MS. The TIMEOUT path is now triggered ONLY when both
 * (a) the inter-event idle gap exceeds STEP_RX_IDLE_GAP_MS AND we have
 * NOT yet seen an audio_complete, OR (b) we hit STEP_RX_HARD_MAX_MS.
 */
#define STEP_RX_IDLE_GAP_MS               8000U   /* server silent for 8s w/o audio_complete -> bail */
#define STEP_RX_HARD_MAX_MS               120000U /* absolute per-turn ceiling */
#define STEP_RX_MAX_MS                    STEP_RX_HARD_MAX_MS  /* legacy alias */

/*
 * v15 — End-of-TTS QUIET window.
 *
 * v14 evidence (turn 3->4 in qemu_v14_no_silence_4of50.log):
 *   t=94.168  ConversationEvent.audio_complete arrives -> firmware
 *             counter ++ -> v14 immediately fires next user voice.
 *   t=97.128  server pushes ANOTHER audio_output frame on the SAME
 *             stream (~3 s after audio_complete!).
 *   t=98.118  server END_STREAM (we were already mid-uplink of next turn).
 *
 * Conclusion: ConversationEvent.audio_complete is NOT the last downlink
 * frame -- the server may keep dribbling audio_output bytes after it.
 * The Android client copes with this by waiting for the downlink to go
 * quiet (no audio_output / audio_complete arrival for N ms) before
 * opening the mic again. We mirror that here: only end the RX step
 * when (a) at least one audio_complete was observed AND (b) the conv
 * client has not received any downlink event for STEP_RX_QUIET_MS.
 *
 * 2000ms is generous enough to absorb the worst seen tail (3 s would
 * also work but inflates per-turn time on a 50-round run; 2 s + the
 * existing audio_complete requirement closes the race in practice;
 * if v15 still loses turns to "tail audio_output after quiet window"
 * we can bump it to 3000-4000 ms).
 */
#define STEP_RX_QUIET_MS                  2000U
#define STEP_WAIT_IDLE_MAX_MS             15000U
#define WAIT_HEARTBEAT_MS                 10000U

typedef enum {
    QEMU_US_BOOT,
    QEMU_US_WAIT_READY,
    QEMU_US_SEND_CONV_START,
    QEMU_US_WAIT_STREAM_READY,
    QEMU_US_TURN_BEGIN_VOICE,
    QEMU_US_STEP_VOICE,
    QEMU_US_STEP_RX,
    QEMU_US_SEND_CONV_STOP,
    QEMU_US_WAIT_IDLE,
    QEMU_US_DONE,
    QEMU_US_FAIL_HARD,
} qemu_user_state_t;

typedef enum {
    TURN_OUTCOME_UNKNOWN = 0,
    TURN_OUTCOME_OK,
    TURN_OUTCOME_FAIL_AUDIO_COMPLETE_TIMEOUT,
} qemu_turn_outcome_t;

static const char *outcome_str(qemu_turn_outcome_t o)
{
    switch (o) {
    case TURN_OUTCOME_OK:                              return "ok";
    case TURN_OUTCOME_FAIL_AUDIO_COMPLETE_TIMEOUT:     return "audio_complete_timeout";
    default:                                           return "unknown";
    }
}

static qemu_user_state_t s_st = QEMU_US_BOOT;
static int64_t  s_t_birth_us;
static int64_t  s_state_t0_us;

static char     s_sid_locked[72];
static uint32_t s_turn_idx;
static uint32_t s_turn_ok;
static uint32_t s_turn_fail;
static uint32_t s_ac_at_turn_start;
static uint32_t s_ac_total;
static volatile bool s_first_audio_seen_flag;
static qemu_turn_outcome_t s_last_outcome;

static TaskHandle_t s_qu_task;

static void qemu_first_audio_cb(void)
{
    s_first_audio_seen_flag = true;
}

static void send_cmd_line(const char *line)
{
    char buf[128];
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
    ESP_LOGI(TAG, "state -> %d (%s) [turn=%lu/%u ok=%lu fail=%lu sid='%s']",
             (int)st, why ? why : "",
             (unsigned long)s_turn_idx, (unsigned)QEMU_USER_ROUNDS_TARGET,
             (unsigned long)s_turn_ok, (unsigned long)s_turn_fail,
             s_sid_locked[0] ? s_sid_locked : "-");
    s_st = st;
}

static void heartbeat(int64_t in_state_ms, const char *what)
{
    if (in_state_ms >= (int64_t)WAIT_HEARTBEAT_MS &&
        (in_state_ms % (int64_t)WAIT_HEARTBEAT_MS) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
        ESP_LOGI(TAG,
                 "turn %lu: still %s (%llds elapsed, sid='%s', stream_ready=%d session=%d state=%d ac_total=%lu)",
                 (unsigned long)s_turn_idx, what,
                 (long long)(in_state_ms / 1000),
                 s_sid_locked[0] ? s_sid_locked : "-",
                 (int)conversation_client_stream_ready(),
                 (int)conversation_client_session_active(),
                 (int)conversation_client_get_state(),
                 (unsigned long)s_ac_total);
    }
}

/* If the SINGLE session contract is violated, log everything and stop. */
static bool single_session_invariant_ok(const char *where)
{
    if (!conversation_client_session_active()) {
        ESP_LOGE(TAG,
                 "INVARIANT BROKEN [%s]: session went IDLE mid-run (turn=%lu/%u ok=%lu fail=%lu sid='%s' state=%d)",
                 where,
                 (unsigned long)s_turn_idx,
                 (unsigned)QEMU_USER_ROUNDS_TARGET,
                 (unsigned long)s_turn_ok,
                 (unsigned long)s_turn_fail,
                 s_sid_locked[0] ? s_sid_locked : "-",
                 (int)conversation_client_get_state());
        return false;
    }
    if (!conversation_client_stream_ready()) {
        ESP_LOGE(TAG,
                 "INVARIANT BROKEN [%s]: server END_STREAMed mid-run (turn=%lu/%u ok=%lu fail=%lu sid='%s' state=%d)",
                 where,
                 (unsigned long)s_turn_idx,
                 (unsigned)QEMU_USER_ROUNDS_TARGET,
                 (unsigned long)s_turn_ok,
                 (unsigned long)s_turn_fail,
                 s_sid_locked[0] ? s_sid_locked : "-",
                 (int)conversation_client_get_state());
        return false;
    }
    return true;
}

/* Begin a new user turn IMMEDIATELY: load voice fixture, resume uplink.
 * No silence prelude. */
static void begin_user_voice_now(const char *why)
{
    s_first_audio_seen_flag = false;
    s_ac_at_turn_start = s_ac_total;
    s_last_outcome = TURN_OUTCOME_UNKNOWN;
    bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_VOICE_ONESHOT);
    if (!dialog_uplink_is_active()) dialog_uplink_resume_now();
    ESP_LOGI(TAG, "==== turn %lu/%u BEGIN_VOICE sid='%s' (%s) ====",
             (unsigned long)s_turn_idx,
             (unsigned)QEMU_USER_ROUNDS_TARGET,
             s_sid_locked, why);
    enter(QEMU_US_STEP_VOICE, why);
}

static void qemu_user_tick_once(void)
{
    s_ac_total = conversation_client_audio_complete_count();

    const int64_t now_us = esp_timer_get_time();
    const int64_t since_birth_ms = (now_us - s_t_birth_us) / 1000LL;
    const int64_t in_state_ms    = (now_us - s_state_t0_us) / 1000LL;

    if (since_birth_ms < (int64_t)QEMU_USER_BOOT_GUARD_MS) return;

    switch (s_st) {

    case QEMU_US_BOOT:
        enter(QEMU_US_WAIT_READY, "boot_done");
        break;

    case QEMU_US_WAIT_READY: {
        if (!ready_for_first_session()) break;
        dialog_downlink_qemu_set_first_audio_cb(qemu_first_audio_cb);
        s_turn_idx = 0U;
        s_turn_ok = 0U;
        s_turn_fail = 0U;
        s_ac_at_turn_start = s_ac_total;
        s_sid_locked[0] = '\0';
        s_first_audio_seen_flag = false;
        s_last_outcome = TURN_OUTCOME_UNKNOWN;
        ESP_LOGI(TAG,
                 "TEST START: SINGLE-SESSION v14 (no silence between turns), target=%u "
                 "voice_max=%ums rx_max=%ums",
                 (unsigned)QEMU_USER_ROUNDS_TARGET,
                 (unsigned)STEP_VOICE_MAX_MS,
                 (unsigned)STEP_RX_MAX_MS);
        bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
        enter(QEMU_US_SEND_CONV_START, "first_session");
    } break;

    case QEMU_US_SEND_CONV_START: {
        send_cmd_line("ESP:CONV_START");
        enter(QEMU_US_WAIT_STREAM_READY, "conv_start_sent");
    } break;

    case QEMU_US_WAIT_STREAM_READY: {
        if (conversation_client_stream_ready()) {
            const char *cur = conversation_client_current_session_id();
            if (cur && cur[0] != '\0') {
                strlcpy(s_sid_locked, cur, sizeof(s_sid_locked));
            }
            ESP_LOGI(TAG, "stream READY sid='%s' -- entering 50-turn loop", s_sid_locked);
            s_turn_idx = 1U;
            begin_user_voice_now("stream_ready");
            break;
        }
        if (!conversation_client_session_active() ||
            conversation_client_get_state() == CONVERSATION_STATE_IDLE) {
            ESP_LOGE(TAG, "INVARIANT BROKEN: session died before first stream_ready");
            enter(QEMU_US_FAIL_HARD, "session_died_before_ready");
            break;
        }
        if (in_state_ms >= (int64_t)STEP_STREAM_READY_TIMEOUT_MS) {
            ESP_LOGE(TAG, "stream_ready timeout after %llds", (long long)(in_state_ms / 1000));
            enter(QEMU_US_FAIL_HARD, "stream_ready_timeout");
            break;
        }
        heartbeat(in_state_ms, "waiting stream_ready");
    } break;

    /* The user is speaking: voice fixture is being uplinked. We stay in
     * VOICE until either:
     *   - the server starts replying (first audio_output) -> half-duplex
     *     stop uplink, transition to RX
     *   - the fixture finishes playing (or VOICE_MAX_MS hit) -> we leave
     *     uplink ACTIVE but switched to silence (just so audio path keeps
     *     flowing if anything keeps DATA frames moving), and transition
     *     to RX waiting for audio_complete. There is NO standalone
     *     "TAIL_WAIT_RX" silence step in v14 anymore. */
    case QEMU_US_STEP_VOICE: {
        if (!single_session_invariant_ok("VOICE")) {
            enter(QEMU_US_FAIL_HARD, "voice_invariant");
            break;
        }
        if (s_first_audio_seen_flag) {
            ESP_LOGI(TAG, "turn %lu: server replying mid-utterance -> half-duplex RX",
                     (unsigned long)s_turn_idx);
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
            dialog_uplink_set_active(false);
            enter(QEMU_US_STEP_RX, "early_reply");
            break;
        }
        if (bsp_qemu_mic_voice_done() || in_state_ms >= (int64_t)STEP_VOICE_MAX_MS) {
            ESP_LOGI(TAG, "turn %lu: voice fixture done -> RX (uplink stays half-duplex paused)",
                     (unsigned long)s_turn_idx);
            bsp_qemu_mic_set_mode(BSP_QEMU_MIC_MODE_SILENCE);
            dialog_uplink_set_active(false);
            enter(QEMU_US_STEP_RX, "fixture_done");
        }
    } break;

    /* Wait for audio_complete. v13/v14 conv_cli already increments
     * audio_complete_count exactly when ConversationEvent.audio_complete
     * is parsed off the H2 stream; we trust that counter here. */
    case QEMU_US_STEP_RX: {
        if (!single_session_invariant_ok("RX")) {
            enter(QEMU_US_FAIL_HARD, "rx_invariant");
            break;
        }
        const uint32_t ac_in_turn = s_ac_total - s_ac_at_turn_start;
        /*
         * v17.1 FIX — idle/quiet baseline must be the MAX of
         *   (a) the last downlink event timestamp, AND
         *   (b) the moment we entered STEP_RX (s_state_t0_us).
         *
         * Reason: conversation_client_last_downlink_rx_us() is
         * monotonic across the whole session — turn N+1 inherits
         * turn N's last_rx_us. Without clamping it, the very first
         * tick of turn N+1 sees `now - last_rx_us` ≈ "time since the
         * last downlink event of the PREVIOUS turn", which is already
         * > STEP_RX_IDLE_GAP_MS most of the time, so the new turn
         * fails before any uplink even reaches the server. v17 hit
         * exactly that pattern (turn 18 BEGIN_VOICE -> END timeout in
         * the same wall-clock second, ac=6 unchanged).
         */
        const int64_t last_rx_us_raw = conversation_client_last_downlink_rx_us();
        const int64_t baseline_us =
            (last_rx_us_raw > s_state_t0_us) ? last_rx_us_raw : s_state_t0_us;
        if (ac_in_turn > 0U) {
            /* v15: audio_complete observed -- but server may STILL push
             * trailing audio_output frames AFTER audio_complete (seen on
             * v14 turn 3, ~3s tail). Wait for STEP_RX_QUIET_MS of
             * downlink-quiet before declaring this turn done. */
            const int64_t quiet_ms = (now_us - baseline_us) / 1000LL;

            if (quiet_ms < (int64_t)STEP_RX_QUIET_MS) {
                /* Heartbeat the wait so we can see it in the log. */
                if ((quiet_ms / 1000LL) != 0LL &&
                    (in_state_ms % 1000LL) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
                    ESP_LOGI(TAG,
                             "turn %lu: audio_complete seen (ac_in_turn=%lu); waiting quiet (have %lldms / need %ums)",
                             (unsigned long)s_turn_idx,
                             (unsigned long)ac_in_turn,
                             (long long)quiet_ms,
                             (unsigned)STEP_RX_QUIET_MS);
                }
                heartbeat(in_state_ms, "TTS quiet window");
                break;
            }

            s_turn_ok++;
            s_last_outcome = TURN_OUTCOME_OK;
            ESP_LOGI(TAG,
                     "==== turn %lu/%u END outcome=ok sid='%s' (ok=%lu fail=%lu ac=%lu quiet_ms=%lld) ====",
                     (unsigned long)s_turn_idx,
                     (unsigned)QEMU_USER_ROUNDS_TARGET,
                     s_sid_locked, (unsigned long)s_turn_ok,
                     (unsigned long)s_turn_fail, (unsigned long)s_ac_total,
                     (long long)quiet_ms);

            if (s_turn_idx >= QEMU_USER_ROUNDS_TARGET) {
                ESP_LOGI(TAG,
                         "ALL %u turns attempted within ONE session: ok=%lu fail=%lu ac_total=%lu sid='%s'",
                         (unsigned)QEMU_USER_ROUNDS_TARGET,
                         (unsigned long)s_turn_ok,
                         (unsigned long)s_turn_fail,
                         (unsigned long)s_ac_total,
                         s_sid_locked);
                enter(QEMU_US_SEND_CONV_STOP, "all_turns_done");
                break;
            }
            /* IMMEDIATELY start next user turn -- NO silence padding. */
            s_turn_idx++;
            begin_user_voice_now("audio_complete_chained");
            break;
        }
        /*
         * v17.1 watchdog: as long as the server is feeding us downlink
         * events we keep waiting. Only declare timeout when EITHER
         *   (a) we've gone STEP_RX_IDLE_GAP_MS without any downlink
         *       event AND audio_complete still hasn't fired this turn,
         *   (b) or the absolute STEP_RX_HARD_MAX_MS ceiling was hit.
         *
         * Same baseline-clamp fix as the OK branch above: idle gap is
         * "now - max(last_rx, STEP_RX_entry)", not the raw monotonic
         * last_rx — otherwise turn N's last audio_output dominates the
         * decision for turn N+1 from the very first tick.
         */
        const int64_t idle_gap_ms = (now_us - baseline_us) / 1000LL;
        const bool gap_exceeded  = idle_gap_ms >= (int64_t)STEP_RX_IDLE_GAP_MS;

        const bool hard_exceeded = in_state_ms >= (int64_t)STEP_RX_HARD_MAX_MS;
        if (gap_exceeded || hard_exceeded) {
            ESP_LOGW(TAG,
                     "turn %lu: RX timeout in_state_ms=%lld idle_gap_ms=%lld reason=%s ac_in_turn=%lu",
                     (unsigned long)s_turn_idx,
                     (long long)in_state_ms,
                     (long long)idle_gap_ms,
                     hard_exceeded ? "hard_ceiling" : "idle_gap",
                     (unsigned long)ac_in_turn);
            s_last_outcome = TURN_OUTCOME_FAIL_AUDIO_COMPLETE_TIMEOUT;
            s_turn_fail++;
            ESP_LOGI(TAG,
                     "==== turn %lu/%u END outcome=%s sid='%s' (ok=%lu fail=%lu ac=%lu) ====",
                     (unsigned long)s_turn_idx,
                     (unsigned)QEMU_USER_ROUNDS_TARGET,
                     outcome_str(s_last_outcome),
                     s_sid_locked, (unsigned long)s_turn_ok,
                     (unsigned long)s_turn_fail, (unsigned long)s_ac_total);
            if (s_turn_idx >= QEMU_USER_ROUNDS_TARGET) {
                enter(QEMU_US_SEND_CONV_STOP, "all_turns_done_after_fail");
                break;
            }
            s_turn_idx++;
            begin_user_voice_now("after_ac_timeout");
            break;
        }
        heartbeat(in_state_ms, "waiting audio_complete");

    } break;

    case QEMU_US_SEND_CONV_STOP: {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "ESP:CONV_STOP:%s",
                 s_sid_locked[0] ? s_sid_locked : "-");
        send_cmd_line(cmd);
        enter(QEMU_US_WAIT_IDLE, "stop_sent");
    } break;

    case QEMU_US_WAIT_IDLE: {
        if (!conversation_client_session_active() &&
            conversation_client_get_state() == CONVERSATION_STATE_IDLE) {
            ESP_LOGI(TAG,
                     "ALL %u rounds done (single-session sid='%s' ok=%lu fail=%lu ac_total=%lu)",
                     (unsigned)QEMU_USER_ROUNDS_TARGET,
                     s_sid_locked,
                     (unsigned long)s_turn_ok,
                     (unsigned long)s_turn_fail,
                     (unsigned long)s_ac_total);
            enter(QEMU_US_DONE, "idle_reached");
            break;
        }
        if (in_state_ms >= (int64_t)STEP_WAIT_IDLE_MAX_MS) {
            ESP_LOGE(TAG, "WAIT_IDLE timeout after %llds",
                     (long long)(in_state_ms / 1000));
            enter(QEMU_US_FAIL_HARD, "wait_idle_timeout");
            break;
        }
        heartbeat(in_state_ms, "waiting IDLE after CONV_STOP");
    } break;

    case QEMU_US_DONE: {
        if ((in_state_ms / 30000LL) > 0LL && (in_state_ms % 30000LL) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
            ESP_LOGI(TAG, "DONE: idling (ok=%lu fail=%lu ac=%lu)",
                     (unsigned long)s_turn_ok,
                     (unsigned long)s_turn_fail,
                     (unsigned long)s_ac_total);
        }
    } break;

    case QEMU_US_FAIL_HARD: {
        if ((in_state_ms / 30000LL) > 0LL && (in_state_ms % 30000LL) < (int64_t)QEMU_USER_TICK_PERIOD_MS) {
            ESP_LOGE(TAG, "FAIL_HARD: idling at turn=%lu (ok=%lu fail=%lu ac=%lu sid='%s')",
                     (unsigned long)s_turn_idx,
                     (unsigned long)s_turn_ok,
                     (unsigned long)s_turn_fail,
                     (unsigned long)s_ac_total,
                     s_sid_locked[0] ? s_sid_locked : "-");
        }
    } break;

    case QEMU_US_TURN_BEGIN_VOICE:
        /* unused in v14: begin_user_voice_now() jumps straight to STEP_VOICE */
        enter(QEMU_US_FAIL_HARD, "unexpected_state");
        break;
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
    s_sid_locked[0] = '\0';

    BaseType_t br = xTaskCreate(qemu_user_task, "qemu_user", 6144, NULL, 4, &s_qu_task);
    if (br != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate(qemu_user) failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG,
             "QEMU virtual user up (SINGLE-SESSION v14, no inter-turn silence): tick=%ums target=%u voice_max=%ums rx_max=%ums",
             (unsigned)QEMU_USER_TICK_PERIOD_MS,
             (unsigned)QEMU_USER_ROUNDS_TARGET,
             (unsigned)STEP_VOICE_MAX_MS,
             (unsigned)STEP_RX_MAX_MS);
    return ESP_OK;
}

#else /* !CONFIG_COLLAR_QEMU_OPENETH */

#include "esp_err.h"
esp_err_t qemu_user_loop_start(void) { return ESP_OK; }

#endif
