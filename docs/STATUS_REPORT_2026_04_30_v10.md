# Status Report — 2026-04-30 v10

> 上一份报告是同日上午的 `STATUS_REPORT_2026_04_30.md` (v6 阶段，turn 8 卡)。
> 本次报告覆盖当晚 v6 → v7 → v8 → v9 → v10 全部修复迭代，并冻结 v10 的成果。

---

## TL;DR

* **v10 是目前为止跑得最远的版本**：QEMU 单 session 长跑稳定通过 **15/50 轮 audio_complete**，包含历次卡死的 turn 5（v7 卡）和 turn 8（v6 卡）。
* **真因 1（v10 修复）**：HTTP/2 connection-level 接收窗口默认仅 65535 字节，且 `SETTINGS_INITIAL_WINDOW_SIZE` **只**作用于 stream-level 窗口。一次下行 burst（≈115 KB）就把 connection-level 窗口打到负值，server 必须暂停整条 TCP 上所有 stream，audio_complete 永远写不出来。
* **真因 2（v10 暴露但尚未修）**：server 在每轮 audio_complete 之后会主动给 sid=1 发 `END_STREAM`（gRPC trailers）。当前固件强不变量 `STREAM REOPEN FORBIDDEN` 拒绝在同一 session 内重新开 stream，因此 turn 16 必然失败。

---

## 当前已部署的固件级修复（全部在 `components/conversation/conversation_client_manual.c`）

1. **Connection-level WINDOW_UPDATE（v10 核心修复，修复了 turn 5/8 卡死）**
   `h2_connect_if_needed()` 在 `nghttp2_session_client_new()` 之后立即：
   ```c
   nghttp2_session_set_local_window_size(s_h2.session,
                                         NGHTTP2_FLAG_NONE,
                                         /*stream_id=*/0,
                                         1 * 1024 * 1024);
   ```
   这会立刻排队一个 WINDOW_UPDATE(stream=0, increment=1MiB-65535) 到下一次 `session_send`，server 看到的 conn-window 在 audio_output 第一帧到达前已是 1 MiB，burst-vs-default-window race 消除。

2. **Stream-level INITIAL_WINDOW_SIZE = 1 MiB（v7 添加，保留）**
   `nghttp2_submit_settings()` 把 stream 维度也放宽，多一道保险。

3. **chunk_recv_cb 显式 `nghttp2_session_consume()`（v9 添加，保留）**
   与 nghttp2 默认 auto-window-update 等价但更明确，避免某些 release 默认行为变化。

4. **半双工 RX 期间停 uplink（v6 已合）**
   `s_h2.seen_first_audio == true` 期间 `xQueueReset(s_tx_queue)`，防止上行打爆下行 TCP 窗口。
   `qemu_user_loop` 同步：`set_active(false)` on enter RX、`set_active(true)` on next turn。

5. **Single-session / single-stream INVARIANT（保留为故障检测，非修复）**
   `h2_connect_if_needed()` 拒绝 active session 内的静默 TCP 重连。
   `h2_open_stream_if_needed()` 拒绝 active session 内的静默 H2 stream 重开。
   **这就是 turn 16 失败的拦截器**——它做对了，是测试方法/不变量本身需要重新设计。

---

## v10 50 轮 QEMU 长跑结果

* 二进制：`build-qemu/esp_wifi_collar_qemu.bin`
* 启动脚本：`tools/run_qemu_loop.sh until-done 2400 /tmp/qemu_50round_v10.log`
* 完整原始日志归档：`docs/qemu_50round_v10_partial_15of50.log`（2893 行）

### 干净通过的轮次

```
turn  1/50 DONE  T=  25.215 s   ac_total=1
turn  2/50 DONE  T=  68.415 s   ac_total=2
turn  3/50 DONE  T=  82.615 s   ac_total=3
turn  4/50 DONE  T= 132.015 s   ac_total=4
turn  5/50 DONE  T= 145.415 s   ac_total=5    ← v7 在这里卡 17 分钟
turn  6/50 DONE  T= 159.615 s   ac_total=6
turn  7/50 DONE  T= 180.015 s   ac_total=7
turn  8/50 DONE  T= 219.415 s   ac_total=8    ← v6 在这里卡
turn  9/50 DONE  T= 233.015 s   ac_total=9
turn 10/50 DONE  T= 248.015 s   ac_total=10
turn 11/50 DONE  T= 261.425 s   ac_total=11
turn 12/50 DONE  T= 278.015 s   ac_total=12
turn 13/50 DONE  T= 299.015 s   ac_total=13
turn 14/50 DONE  T= 314.615 s   ac_total=14
turn 15/50 DONE  T= 328.615 s   ac_total=15
```

### Turn 16 失败的关键日志（紧接 turn 15 DONE）

```
T=328.615 s  qemu_user: turn 15/50 DONE (audio_complete) ac_total=15
T=328.615 s  qemu_user: state -> 3 (next_turn) [turn=15/50]
T=328.665 s  W conv_cli: stream ended by server: headers-end-stream sid=1
T=329.305 s  W dlg_ul: uplink queue/backpressure: drop local chunk seq=6102
T=329.835 s  W conv_cli: drop uplink seq=6093 after send backpressure
T=329.855 s  E conv_cli: STREAM REOPEN FORBIDDEN: server closed sid=1 during
                       active session sid='sess-5724'; refusing to silently
                       open a new H2 stream
T=329.855 s  E conv_cli: session abort: open-stream-fail err=0xffffffff -> IDLE
T=329.855 s  W conv_cli: h2 close: open-stream-fail
T=329.865 s  conv_cli: session abort: auto EndConversation sid='sess-5724' -> OK
T=330.015 s  E qemu_user: INVARIANT BROKEN: stream died mid-test
                          (turn=15/50, conv_state=0, sid='sess-5724').
                          Halting state machine; will NOT issue
                          CONV_STOP/EndConversation per test spec.
T=330.015 s  qemu_user: state -> 7 (stream_died_invariant) [turn=15/50]
```

---

## Turn 16 失败诊断（不再是流控，是协议状态机）

### 事实

1. `ng_on_frame_recv_cb` 在 turn 15 audio_complete 后约 50 ms 收到一个 HEADERS 帧带 `END_STREAM` flag（即 gRPC trailers），把 sid=1 标记为 ended。
2. 当下一个 turn 的第一帧 audio data 想写出去时，`h2_open_stream_if_needed()` 触发 `STREAM REOPEN FORBIDDEN` 分支：因为 `session_active==true` 且 `connect_successes>0` 且 `s_h2.stream_id != 0`，这是预设的"server 主动关 stream 即视作整个 session 死亡"硬不变量。
3. 该分支调用 `conv_set_error("server-closed-stream")` 并 abort session，conv_state 回到 IDLE。
4. `qemu_user_loop` 看到 conv_state=IDLE 但 turn 没跑满 50，触发 INVARIANT BROKEN halt（合理：测试规约就要求"中途不许重连"）。

### 暗含的协议对齐结论

**前 14 轮其实都"运气好"——server 每轮其实都在 audio_complete 之后想关 stream，只是它的 trailers 帧到达的时间总是比下一帧 audio_data 晚，所以下一帧 audio_data 在固件的 nghttp2 看来仍写到了"未关闭"的 sid=1 上**。Server 那边按 spec 完全可以 RST_STREAM 我们，目前没杀只是宽容。

turn 16 这次纯属时序：server 的 trailers 提前到达并被 nghttp2 dispatch，stream 被立即标记 ended。

**结论**：固件假设的"single-stream-per-session"硬不变量 **与 server 实际语义不一致**。Server 的真实语义是 _一轮 StreamConversation = 一条 H2 stream（trailers 收尾）_，而非 _一条 H2 stream 服务整段 session_。

### Server 端不可改

* 用户已确认 server 已固化，无法调整其 audio_complete-then-trailers 行为。
* 因此固件必须接受"每个 RPC turn = 一条独立 H2 stream"作为**协议事实**。

---

## 待办（下一次会话开工前必读）

下面是必须做的决策，**未决之前不要动代码**——一旦动到 `h2_open_stream_if_needed()` 或 `qemu_user_loop` 状态机，会立刻让目前已稳定的"15/50 + connection-window 修复"行为出现回归风险。

### 决策点 — 怎么对齐 server 的"每轮一条 stream"语义

| 选项 | 客户端行为 | session_id 策略 |
|---|---|---|
| **A** | 每轮新 H2 stream | **每轮** 新 `sess-<currentTimeMillis()>`（与 Android `BlinkyManager` 对齐，最保守） |
| **C** | 每轮新 H2 stream | **跨轮复用** 同一个 sess-id（依赖 server 是否真的把 sess-id 当跨 stream 的 conversation key） |

* **优先建议**：选 A。理由——前 14 轮虽然在同一连接上 + 同一 sess-id，但 server 是按"独立 stream = 独立 RPC"看待的，每一条 stream 在 server 端应该都是新建/复用 session 状态机（视 server 实现而定）。Android 客户端历史上跑通的姿势就是 A。
* **C 仅在以下情况成立**：明确知道 server 在 `StreamConversation` 这条 RPC 上会按 metadata 的 `session-id` 跨 RPC 关联状态。如果不确定就别选。

### 决策一旦定了，需要触动的代码

无论 A 还是 C，都需要：

1. `components/conversation/conversation_client_manual.c::h2_open_stream_if_needed()`
   * 拆掉 `STREAM REOPEN FORBIDDEN` 分支，或者把"server 主动关 stream"判定为"该 turn 正常结束"，下一轮 `s_h2.stream_id = 0` 后允许 `nghttp2_submit_headers()` 重新开。
   * 注意 nghttp2 的 stream id 是单调递增的（1, 3, 5, …），由 nghttp2 自己分配，不需要我们管。

2. `components/conversation/conversation_client_manual.c::h2_connect_if_needed()`
   * **保留** "TCP 重连禁止" 逻辑——同一 session 期间一条 TCP 是合法的；要拆的只是 stream 层不变量。

3. `components/app/qemu_user_loop.c`
   * `headers-end-stream` 后不应进 INVARIANT BROKEN；应认为"上一轮干净结束"，进入下一轮的 `CONV_START` 触发 stream 重开。
   * 这条对应 `qemu_user` 状态 7 (`stream_died_invariant`) 的拆除/降级。

4. （仅 A 方案）`conversation_client_start_conversation()` 已经默认每次生成新的 `sess-<时间戳>`，但它只在 conv_state 为 IDLE 时被调用——A 方案下需要确认 `qemu_user_loop` 在 next_turn 时**确实**让 conv_state 走过 IDLE → CONNECTING → TALKING（即调用 `conversation_client_start_conversation()` 而不是只 `start_talking()`）。

5. （仅 C 方案）需要在 `conversation_client_start_conversation()` 的"sess-id 已存在则保留"分支上额外保证：当连接被 server 关 stream 而非整段 session 时，`s_conv.session_id` 不被清空。

### 修复后必须重做的回归

* `tools/run_qemu_loop.sh until-done 2400 /tmp/qemu_50round_vNN.log` 跑满 50/50 至少 1 次。
* 检查 `rx_audio_events`、`rx_audio_bytes` 在每轮的累计是否符合预期（每轮 ≈ 100 个 audio_output frame）。
* 确认 `conv_cli` 的 `attempts/ok/fail` 计数器在 50 轮后表现合理（A 方案下 attempts ≈ 50；C 方案下 attempts 应仍为 1，因为 TCP 不重连）。

---

## 文件归档

| 路径 | 用途 |
|---|---|
| `docs/qemu_50round_v6_partial_7of50.log` | v6 在 turn 8 卡 |
| `docs/qemu_50round_v7_partial_4of50.log` | v7 在 turn 5 卡 |
| `docs/qemu_50round_v8_partial_0of50.log` | v8 select 改坏，turn 1 就卡 |
| `docs/qemu_50round_v10_partial_15of50.log` | **v10 跑到 turn 15 然后被 stream-reopen 不变量拦截**（本次） |
| `docs/STATUS_REPORT_2026_04_30.md` | v6 阶段报告（早一份） |
| `docs/STATUS_REPORT_2026_04_30_v10.md` | 本文 |

---

## 推荐 Git 提交说明

```text
fix(conv): expand connection-level recv window to 1 MiB; reach 15/50

ROOT CAUSE
  HTTP/2 has TWO independent receive windows:
    - stream-level (governed by SETTINGS_INITIAL_WINDOW_SIZE)
    - connection-level (only enlargeable via WINDOW_UPDATE on stream 0)
  We had bumped only the SETTINGS knob (v7), so a single TTS burst of
  ~115 KB still exhausted the default 65535-byte connection window.
  Server then had to stall every stream on the TCP, audio_complete
  was never written, the test hung 17+ minutes per dead turn.

FIX (v10)
  components/conversation/conversation_client_manual.c
    h2_connect_if_needed():
      after nghttp2_session_client_new(), call
        nghttp2_session_set_local_window_size(session, 0, 0, 1 MiB)
      to immediately queue a WINDOW_UPDATE(stream=0, +(1 MiB-65535))
      so the server's view of the conn-window is 1 MiB before the
      first audio_output DATA arrives.

ALSO RETAINED (no-ops if window fix is sufficient, kept for safety)
  - SETTINGS_INITIAL_WINDOW_SIZE = 1 MiB (v7)
  - nghttp2_session_consume() in chunk_recv_cb (v9)

RESULT
  QEMU 50-round single-session run reaches 15/50 turns clean
  (previous best: 7/50 on v6, 4/50 on v7, 0/50 on v8). All historically
  failing turns (5, 8) now pass.

KNOWN OPEN ISSUE — turn 16+ deadlock
  After turn 15 audio_complete the server emits HEADERS+END_STREAM
  (gRPC trailers) on sid=1. Our STREAM REOPEN FORBIDDEN invariant
  in h2_open_stream_if_needed() refuses to open a new sid for the
  same session and aborts -> qemu_user reports INVARIANT BROKEN.
  Resolution requires choosing between:
    A) per-turn new session_id + new H2 stream (Android-style)
    C) reuse session_id, only rotate H2 stream
  Decision pending. See docs/STATUS_REPORT_2026_04_30_v10.md.

ARTIFACTS
  docs/STATUS_REPORT_2026_04_30_v10.md
  docs/qemu_50round_v10_partial_15of50.log
```
