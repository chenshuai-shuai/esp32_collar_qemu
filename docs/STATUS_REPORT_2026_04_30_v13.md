# Status Report — 2026-04-30 v13 (SINGLE-SESSION 模型)

## 用户契约（澄清）
真实使用场景：
> collar 只建立 1 个 conversation session、1 个 H2 stream，
> 用户说话→服务器答→用户接着说，**中间不能** EndConversation / 关 stream。
> 50 轮全部跑在同一个 session 内，最后才 CONV_STOP。

之前 v10–v12b 的 firmware 都把每轮当独立 session 处理，从 server 视角看就是
"每轮都 EndConversation 再开新 session"，正是用户在 server 后台 log 里看到的
现象。已经全部废弃。

## 已做改动
**`components/app/qemu_user_loop.c`** —— 完全重写为 v13 SINGLE-SESSION 状态机：

```
BOOT → WAIT_READY
     → SEND_CONV_START      (only ONCE)
     → WAIT_STREAM_READY    (capture sid)
     → [PRELUDE → VOICE → TAIL_WAIT_RX → RX → INTER_TURN_GAP] × 50
     → SEND_CONV_STOP       (only ONCE)
     → WAIT_IDLE → DONE
```

关键不变量：
- **整轮 50 turn 用同一个 sid 和同一个 H2 stream。**
- 每个状态进入时都调 `single_session_invariant_ok()`；如果发现
  `session_active==false` 或 `stream_ready==false`，立即 FAIL_HARD 并把
  `turn / ok / fail / sid / state` 全部 dump 出来。
- per-turn watchdog 只把"本轮"标记成 first_audio_timeout / audio_complete_timeout，
  不会主动关 session/stream。

## 实测结果（决定性的）
日志归档：`docs/runs/qemu_v13_singlesession_2of50.log` (28 KB, 完整 boot→fail)

```
I (11906) qemu_user: stream READY sid='sess-5981' -- entering 50-turn loop
I (11906) qemu_user: ==== turn 1/50 BEGIN sid='sess-5981' ====
I (23706) qemu_user: ==== turn 1/50 END outcome=ok sid='sess-5981' (ok=1 fail=0 ac=1) ====
I (24106) qemu_user: ==== turn 2/50 BEGIN sid='sess-5981' ====
I (25356) conv_cli: status: state=TALKING ... stream=1 session=1 id=sess-5981 sent=247 rx_evt=28 rx_audio=25/0
I (30306) qemu_user: turn 2: fixture played, switching to silence tail
W (34696) conv_cli: stream ended by server: headers-end-stream sid=1
E (34706) conv_cli: session abort: server-ended err=0x103 -> IDLE
W (34706) conv_cli: h2 close: server-ended (sock_errno=0 h2_code=0)
I (34706) conv_cli: conv-state: TALKING -> IDLE
E (34706) qemu_user: INVARIANT BROKEN [TAIL_WAIT_RX]: session went IDLE mid-run
                       (turn=2/50 ok=1 fail=0 sid='sess-5981' state=0)
```

时间线（从 stream READY 起：t=11.9 s）：
| t (s) | 事件 |
|---|---|
| 11.9 | stream READY，sid=sess-5981 (第一次也是唯一一次新建 session) |
| 12.1 | turn 1: PRELUDE |
| 13.1 | turn 1: VOICE 开始（client 发 mic uplink） |
| 18.1 | turn 1: 语音放完，进入 TAIL_WAIT_RX |
| 20.1 | turn 1: 收到 server 第一帧 audio_output → STEP_RX |
| 23.7 | turn 1: 收到 audio_complete → **outcome=ok** |
| 24.1 | turn 2: BEGIN（**没有** CONV_STOP，**没有** EndConversation，sid 不变） |
| 25.3 | turn 2: VOICE 开始，client 仍在向同一 stream sid=1 发 uplink |
| 30.3 | turn 2: 语音放完，进入 TAIL_WAIT_RX |
| 34.7 | **server 主动 END_STREAM (`headers-end-stream sid=1`)** ← 决定性证据 |

> **关键证据**：v13 firmware 在 turn 1 → turn 2 之间**完全没有发**任何控制消息——
> 没有 `ESP:CONV_STOP`、没有 `EndConversation` RPC，sid 不变、stream id 不变、
> uplink 仍在用 H2 stream id=1 持续发送 PCM。
>
> **是服务端在 turn 1 audio_complete 后大约 11 秒主动 sent 了
> `HEADERS + END_STREAM`** 把 stream 关掉的。这一点有 conv_cli 的
> `nghttp2 on_frame_recv` 路径直接确认（`stream ended by server:
> headers-end-stream sid=1`，`rst-stream` 路径都没走）。

## 因此结论
1. **firmware 这一层 v13 已经完全符合用户契约**（1 session / 1 stream / N 轮
   / 中间无控制消息）。
2. **但是当前部署的服务端 `traini.ConversationService.StreamConversation`
   实际行为是：每个 stream 在第 1 个 audio_complete 后会主动 END_STREAM。**
   这是客户端无论怎么改都绕不开的：HTTP/2 层一旦 server 把 stream 端关掉，
   该 stream id 就永久不可重用，本 session 也就死了。
3. 这与用户描述的"真实使用场景"对不上。需要检查的是 server 端
   `StreamConversation` handler：为什么发完 audio_complete 就 close stream，
   而不是停在 read loop 上等下一帧用户音频。

## 给服务端 / 协议侧的具体核查点
- StreamConversation server 在发完 `ConversationEvent.audio_complete` 后是否
  `responseObserver.onCompleted()` / 关闭了输出端？应改为继续保持 open，
  等下一个 user audio_input 触发新一轮 STT/LLM/TTS。
- 是否在 server 内部把 "1 个 turn = 1 个 RPC" 当协议契约？如果是，
  那 collar 要的"single session 多 turn"必须在 protobuf 这边改 schema 或在
  server handler 改 lifecycle。
- 旁证：`docs/PROBE_FINDINGS_SAME_STREAM.md` 和 `docs/QEMU_SINGLE_SESSION_10_ROUNDS_PLAN.md`
  里第 4 棒结论"1 个 sid 持续 10 round 在服务端契约下走不通"是同一根因，
  之前已被多次记录。

## 给固件侧的待办
- [ ] **不再**在 firmware 上 work-around 这一现象。v13 状态机已经是正确的
  client 行为，配合服务端修复就能直接达到 `ALL 50 rounds done`。
- [ ] 如果决定要在 firmware 端"继续做能用的妥协"（比如服务端短期内不能改），
  可以在 v13 基础上加一条选项：**当 stream ended by server 但 turn 还没全跑完时，
  不进 FAIL_HARD，而是开新 stream（保留 sid）继续**——这等价于 v12 的旧行为，
  只是 sid 不变。但**这与用户最新指令"中途不能有任何意外"直接冲突**，所以
  默认不打开。

## 复现命令
```
cd esp_wifi_collar_qemu
. /home/csubuntu/Desktop/esp32/esp-idf/export.sh
idf.py -B build-qemu -DSDKCONFIG_DEFAULTS=sdkconfig.qemu build
bash tools/run_qemu_loop.sh until-done 2400 /tmp/qemu_v13_full.log
# 关键 grep:
grep -E "stream READY|turn .* (BEGIN|END)|stream ended by server|INVARIANT|FAIL_HARD" /tmp/qemu_v13_full.log
```
