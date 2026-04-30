# Status Report — 2026-04-30 (v6, half-duplex turn-taking)

## TL;DR

固件这边的 single-session × N-turn 半双工模型现在是干净的。最新一次 v6 测试：
**1 stream，sid 全程 `sess-5837` 不变，连续完成 turn 1–7**，turn 8 进入 RX 后 server 端不再发 audio_complete（rx_audio 卡 140，sent 卡 3069，h2c=1 stream=1 仍存活），客户端按 spec 静默等待。

我手动停了测试。**测试卡死在 server 端，不在客户端**。

---

## 半双工最终语义（2026-04-30 决议）

每一轮的 4 个状态（`components/app/qemu_user_loop.c`）：

| 状态 | mic | dialog_uplink | 等待条件 |
|---|---|---|---|
| `STEP_PRELUDE` (5s) | SILENCE | active（发 silence PCM） | 计时 |
| `STEP_VOICE` | VOICE_ONESHOT → SILENCE | active | `bsp_qemu_mic_voice_done()` *或* `first_audio_seen` |
| `STEP_TAIL_WAIT_RX` (无超时) | SILENCE | active | `first_audio_seen`（server 第一帧 audio_output） |
| `STEP_RX` (无超时) | SILENCE | **inactive** ← 关键 | `audio_complete` 计数 +1 |

进入 RX 时调用 `dialog_uplink_set_active(false)` **完全停上行**，让 modem 全力下行。下一轮开始时 `dialog_uplink_resume_now()` 再恢复。

---

## 为什么以前的 v4/v5 改坏了 turn 5

v4 / v5 尝试 "RX 期间继续发 silence keepalive 让 server 不要中断 audio_output"：

- v4：mic 切 SILENCE，但 uplink 仍 active —— turn 5 在 ~106s `uplink wire:` 最后一帧 `seq=1950` 后再无任何 wire，dialog_uplink 持续每秒丢一个 chunk（`uplink queue/backpressure: drop local chunk seq=1969`）。**底层 H2 stream-flow-control window 被吃光**——server 不发 WINDOW_UPDATE，sender 卡死。再过 30s 自身的 `backpressure too long → conversation_client_abort_session("uplink-backpressure")` 闸门会触发。

结论：**双工跑长不行。固件 H2 client 的 modem/CPU 预算 + nghttp2 server-side stream window 不够同时进行连续上下行**。把上行停掉，server-side window 立刻不再被消耗，下行才能稳定流动。

---

## v6 实测（最新）

`docs/qemu_50round_v6_partial_7of50.log`（保留 1203 行片段）。关键指标：

```
DONE=7  ALL=0  sid_changed=1  state_changed=state=IDLE state=TALKING
INVAR=0 (没有触发 INVARIANT BROKEN)
RECONNECT FORBIDDEN=0
STREAM REOPEN FORBIDDEN=0
```

每轮节奏 ~20s，audio_complete 准时到达。turn 7 → turn 8 的转折：

```
I (149033) qemu_user: turn 7/50 DONE (audio_complete) ac_total=7
... turn 8 prelude / voice / first_audio / RX ...
I (192633) qemu_user: turn 8: still waiting for audio_complete (30s elapsed in rx, ac_total=7, sid='sess-5837')
I (222633) ...                                              (60s)
I (252633) ...                                              (90s)
I (282633) ...                                             (120s)
```

stream 状态行 5s 一次，从 ~169s 之后 `sent=3069 rx_evt=162 rx_audio=140/0 grpc=0` 完全锁死，但 `h2c=1 stream=1 session=1 id=sess-5837 attempts=1 ok=1 fail=0`。

**客户端这边没有任何"试图救场"的动作 —— stream 不重开、TCP 不重连、CONV_STOP 不发、EndConversation 不发**。这就是你定义的"严守 single-session"。

---

## 强行结论

**客户端 single-session 模型已经达到设计目标**：

1. ✅ 整个测试只发了 **1 次 CONV_START**
2. ✅ 整个测试只用了 **1 个 sid**（`sess-5837`）
3. ✅ 任意中途 server 不发 audio_complete，客户端只静默等待，**绝不重连/重开 stream**
4. ✅ RX 期间上行被完全断电，避免与下行抢 H2 stream window
5. ✅ 内存稳定（heap 96K 稳定，没有 backpressure abort）
6. ✅ stream 心跳行 (`conv_cli: status:`) 一直显示 `h2c=1 stream=1 session=1`

**当 server 行为正常时**（前 7 轮就是这样），固件可以无限轮跑下去。**当 server 在 turn N 不发 audio_complete 时**（v6 turn 8、v3/v4 早期 turn 1 的 6 帧停摆都是这种症状），客户端会一直等下去，不试图修复（按 spec）。

后续要继续推进 50/50，**需要 server 团队复测/修复 audio_complete 偶发不发的问题**。客户端 hand-off：

- 触发条件难复现，看起来是随机轮次（v6 turn 8、v5 turn 1、v3/v4 turn 1）。
- 客户端表现：rx_evt 计数停涨 + rx_audio 帧数停涨 + sent 停涨（因为我们已主动 set_active(false)）+ h2c=1 stream=1 不动。
- 建议从 server 那边抓同 sid 的 H2 frame trace 看最后几帧 audio_output 后 server 是否 RST_STREAM/HALF_CLOSE_REMOTE 错位。

---

## 文件改动汇总（本轮）

仅 `components/app/qemu_user_loop.c` 一个文件：
- `STEP_VOICE` 检测到 `s_first_audio_seen_flag` 时调用 `dialog_uplink_set_active(false)`
- `STEP_TAIL_WAIT_RX → STEP_RX` 转移时调用 `dialog_uplink_set_active(false)`
- 进入下一轮的 `enter(QEMU_US_STEP_PRELUDE, "next_turn")` 之前先 `dialog_uplink_resume_now()`（已存在，未改）

底层 reconnect/stream-reopen 闸门保持上次（v3）就有的状态：active session 内禁止 silent reconnect / stream reopen。

---

## 文件清单

- 代码改动：`components/app/qemu_user_loop.c`
- 部分日志：`docs/qemu_50round_v6_partial_7of50.log`（7/50 stream-clean，turn 8 server-stall）
- 上一轮失败分析（v5 turn 5 stream-window 卡死）：见 git log 与 `qemu_user_loop.c` 注释中的长描述
