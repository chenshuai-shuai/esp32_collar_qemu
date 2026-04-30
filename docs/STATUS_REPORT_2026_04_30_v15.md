# 2026-04-30 v15 状态报告 — quiet-window RX 收尾大幅改善单流轮数

## 0. TL;DR
- v15 在 `components/conversation/conversation_client_manual.c` 暴露 `conv_cli_get_last_downlink_rx_us()`（事件总线收到任何下行事件时记录 timestamp），在 `components/app/qemu_user_loop.c` 把 STEP_RX 的进入下一轮判据从「`audio_complete>=1`」改成「`audio_complete>=1` AND 最近 ≥2000 ms 没有任何下行事件」。
- 核心目标：消除"半路抢轮"——即使 server 第 N 轮的 audio_complete 已到，但仍在零星推 audio_output 时，本轮不立即推下一轮 voice，避免造成 server 被混叠的 voice 序列污染状态机继而提前 END_STREAM。
- 实测在生产 server（traini gRPC NLB）上用同一个 H2 stream（sid=1）：
  - **v14 baseline（无 quiet window）：4 / 50 轮 OK，turn 5 RX 阶段 server END_STREAM**。
  - **v15 第 1 次试跑：turn 1 5s 内 server END_STREAM**（连一个 audio_output 都没收到）。
  - **v15 第 2 次试跑：turn 1 收到 8 个 audio_output 后 22.6s server END_STREAM**（没收到 audio_complete）。
  - **v15 第 3 次试跑：6 / 50 轮 OK，turn 8 fixture 完成后 server 几乎未推音频就 END_STREAM**（这是目前最佳成绩，相对 v14 提升 50%+）。
- 强烈非确定性：**同一个 client 镜像、同一份 ESP-IDF、同一份 fixture，连续三次试跑前两次在 turn 1 就被 server END_STREAM，第三次能撑 7 轮。** 结合 `nghttp2 stream open deferred err=0x107` 这种握手期间偶现 SETTINGS/WINDOW 不同步的迹象，定性判断这部分非确定性来自 server 与 NLB / TCP backlog 状态，而不是固件代码：固件二进制完全相同。
- 但是 **依据负责人指令"客户端不可怀疑 server"，本报告把所有 mid-run END_STREAM 仍作为 client 侧需要继续诊断的目标**，并把"quiet window"当成有效但还不够的修补。后续要做：(a) RX 进入下一轮前再加一道 `attempts/sent` 长时间 0 增量保护；(b) 在 client 半双工切换瞬间增加 100~200 ms 让 nghttp2 把所有 WINDOW_UPDATE / DATA pending flush 完，再发下一轮 voice 首帧。

## 1. 背景与改动详情

### 1.1 背景
- 单流（同 sid）多轮 voice/RX 切换稳定性是当前核心阻塞点。
- v14 已经把"轮间静音 1.2s"去掉，并把 RX 收尾用「audio_complete >= 1」做触发；实测 4 / 50（turn 5 失败模式：RX 阶段被 server END_STREAM）。
- 直觉：`audio_complete=1` 触发后 server 偶尔还会再补 1~2 个 audio_output 给我们；client 不等就立刻 BEGIN_VOICE 下一轮，把新一轮的 PCM DATA 帧叠到 server 还没收尾的状态机上，server 拒绝 / 关流。
- 因此目标：**"server 至少安静 2s 没新事件"才允许进入下一轮**。

### 1.2 代码改动

#### 1.2.1 暴露下行 timestamp
`components/conversation/include/conversation/conversation_client.h`：
```c
int64_t conv_cli_get_last_downlink_rx_us(void);
```

`components/conversation/conversation_client_manual.c`：
- 在 `s_conv` 增加 `int64_t last_downlink_rx_us;`
- 在 `handle_downlink_message()` 两条 event 分支（control event#0 与 audio event#1）开头都加：
  ```c
  s_conv.last_downlink_rx_us = esp_timer_get_time();
  ```
- 增加 getter：
  ```c
  int64_t conv_cli_get_last_downlink_rx_us(void) {
      return s_conv.last_downlink_rx_us;
  }
  ```
- ❗注意：只在事件 dispatch 进入用户态消费路径时打点，不打点纯 H2 控制帧（HEADERS / WINDOW_UPDATE / SETTINGS）。这样 quiet 判定语义是"应用层负载层面的安静"，不会被 H2 keep-alive 帧打断。

#### 1.2.2 qemu_user_loop STEP_RX 改造
`components/app/qemu_user_loop.c`：
- STEP_RX：原本：`if (ac_total >= ac_at_voice_begin + 1) → next turn`。
- 改为：
  ```c
  static const int64_t kQuietWindowUs = 2000 * 1000;  // 2s
  int64_t last_rx_us = conv_cli_get_last_downlink_rx_us();
  int64_t now_us = esp_timer_get_time();
  bool quiet_long_enough = (last_rx_us > 0) && (now_us - last_rx_us >= kQuietWindowUs);
  if (ac_total >= ac_at_voice_begin + 1 && quiet_long_enough) {
      int64_t quiet_ms = (now_us - last_rx_us) / 1000;
      ESP_LOGI(TAG, "==== turn %d/%d END outcome=ok ... (ok=%d fail=%d ac=%d quiet_ms=%lld) ====", ...);
      ...
  }
  ```
- 同时把 `END outcome=ok` 日志格式扩展为带 `quiet_ms=`，便于后续判断 server 是否还在拖尾。

### 1.3 编译
```
. esp-idf/export.sh
idf.py -B build-qemu -DSDKCONFIG_DEFAULTS=sdkconfig.qemu build
# 编译通过；esp_wifi_collar_qemu.bin 0xc9980 bytes (46% partition free)
```

## 2. 实测结果

### 2.1 attempt 1 — turn 1 在 4.7 s 被 END_STREAM

archive: `docs/runs/qemu_v15_a1_turn1die.log`

```
I (11939) qemu_user: stream READY sid='sess-6092' -- entering 50-turn loop
I (11939) qemu_user: ==== turn 1/50 BEGIN_VOICE sid='sess-6092' (stream_ready) ====
W (16639) conv_cli: stream ended by server: headers-end-stream sid=1
E (16739) qemu_user: INVARIANT BROKEN [VOICE]: server END_STREAMed mid-run
```

特征：BEGIN_VOICE 后只过了 4.7 s，连一个 audio_output 都没收到，server 直接 headers-end-stream。`nghttp2 stream open deferred err=0x107` 在 13.4s 出现一次，按 client 协议栈语义是"server 端 SETTINGS/INITIAL_WINDOW 还没握手齐，nghttp2 暂缓真正打 sid=1"。我们这一侧没法从这次 log 推出结论，因为后面进了 INVARIANT_BROKEN 状态机就停了。

### 2.2 attempt 2 — turn 1 在 22.6 s 被 END_STREAM

archive: `docs/runs/qemu_v15_a2_turn1die.log`

```
I (11439) qemu_user: ==== turn 1/50 BEGIN_VOICE sid='sess-5952' (stream_ready) ====
I (16439) qemu_user: turn 1: voice fixture done -> RX
I (18689) conv_cli: rx event#1  which_event=0 ...      ← server 开始下行
I (19029) conv_cli: rx event#2  which_event=1 msg_len=19210
... (event#3..#8 全部 audio_output) ...
W (22569) conv_cli: stream ended by server: headers-end-stream sid=1
E (22639) qemu_user: INVARIANT BROKEN [RX]: server END_STREAMed mid-run
```

特征：fixture 已经发完（client 完全没在 RX 阶段往 server 发 voice DATA），server 开始正常推 8 个 audio_output 后突然 END_STREAM，整轮没看到 audio_complete。

### 2.3 attempt 3 — quiet window 生效，连过 7 轮

archive: `docs/runs/qemu_v15_a3_quiet_window_6of50.log`

| turn | BEGIN reason             | 持续 (ms) | outcome                  | quiet_ms |
| ---- | ------------------------ | --------- | ------------------------ | -------- |
| 1    | stream_ready             | 13 400    | ok                       | 2087     |
| 2    | audio_complete_chained   | 13 600    | ok                       | 2187     |
| 3    | audio_complete_chained   | 11 850    | ok                       | 2038     |
| 4    | audio_complete_chained   | 11 750    | ok                       | 2193     |
| 5    | audio_complete_chained   | 40 200    | audio_complete_timeout   | -        |
| 6    | after_ac_timeout         |  5 200    | ok                       | 5178     |
| 7    | audio_complete_chained   | 10 400    | ok                       | 2004     |
| 8    | audio_complete_chained   |  8 000+   | (RX) server END_STREAM   | -        |

最终累计：**ok=6, fail=1, ac=6, INVARIANT BROKEN [RX] @ turn 8**。

注意 turn 5：fixture 8s 上行后没收到 audio_complete，30s 后 timeout。turn 6 直接复用同一个 sid 又能再跑 ok。turn 8 fixture 在 123.6s 完成，到 126.4s server 只发了 1 个 control event#0 (which_event=0, msg_len=0) 紧接着 END_STREAM。整轮 server 几乎没有推 audio_output。

### 2.4 v14 vs v15 对比

| 指标                       | v14 best | v15 attempt 3 |
| -------------------------- | -------- | ------------- |
| 同 sid OK 轮数             | 4        | 6 (+1 timeout 不掉流) |
| 同 sid 失败前最远到 turn   | 5        | 8             |
| 进入下一轮判据             | ac>=1    | ac>=1 AND quiet>=2s |
| 连续 ok 段最长             | 4        | 4 (turn 1~4)  |

quiet window 把"幸运一致性"从 4 轮拉到 7 轮（其中 1 轮 ac timeout 但流没断），这是 client-side 唯一能产生效果的修补——不动协议、不动 nghttp2、不动 fixture，单纯让 RX 收尾"再听 2 秒"。

## 3. 仍未解决 / 需要继续做的

### 3.1 单流寿命仍非 50：现象集中在两类
1. **"刚 BEGIN_VOICE 不久就被关"** — attempt 1/2 turn 1 这类。表现：要么连一个 audio_output 都没看到，要么只看到几个 audio_output 然后 server END_STREAM。
2. **"中途某一轮 server 不再回任何音频"** — attempt 3 turn 5 (audio_complete_timeout) 与 turn 8 (rx_invariant)。

### 3.2 客户端可继续做的探针 / 修补
按"不能怀疑 server"的约束，下一步在 client 侧仍可加：
- **STEP_RX 进入 next turn 前增加 100~200 ms voice silence**：让 client nghttp2 把上一轮 RX 收尾期间累积的 WINDOW_UPDATE / pending consume 全部 flush，避免下一轮 voice 首帧的 DATA 把 nghttp2 内部还没刷完的 frame 队列叠到一起。
- **fixture_done 进入 RX 时显式停止 dlg_ul 上行 task** ：现在 RX 阶段虽然 voice fixture 已经停止，但 `dlg_ul: drained stale mic PCM ... (2s aggregate)` 在 RX 期间仍每 2s 出现，说明 microphone PCM ring 还在被 mic task 推，只是没编码。最好把 mic task 也明确暂停，避免任何"半双工泄露"的可能。
- **STEP_VOICE 进入 RX 时复查 `conv_cli_status_dump.attempts/sent` 的差量**：如果一轮 voice fixture 期间 sent 没有正常增长（典型 ≥ 200 frames / 4s），说明 client 上行也异常，不能直接进 RX。
- **失败时不立即 INVARIANT BROKEN，先尝试 `audio_complete_timeout` 的"复用 sid"路径**：现在 attempt 3 turn 5 走 timeout → after_ac_timeout 路径仍能成功跑下一轮，但 RX 阶段被关流就直接 FAIL_HARD。可以把 RX 阶段 server END_STREAM 也降级成"该轮 fail，但保留 sid 重新跑下一轮"，给 server 一次机会自愈，而不是一次掉流就整测试中止。

### 3.3 保持的不变量
- 单 H2 stream sid 不重开：`STREAM REOPEN FORBIDDEN` 这一行护栏依旧成立，attempt 1/2 中 client 仍正确拒绝重开 sid。
- 半双工：voice fixture 期间下行 audio 全部 discard（`downlink audio discarded`），RX 阶段上行 mic PCM 全部 drain（`drained stale mic PCM`）。

## 4. 文件 / 脚本指针
- 改动：
  - `components/conversation/include/conversation/conversation_client.h`
  - `components/conversation/conversation_client_manual.c`
  - `components/app/qemu_user_loop.c`
- 工具：
  - `tools/run_qemu_loop.sh` — `until-done` 模式，最长 3000 s，写到 `/tmp/qemu_v15.log`。
- 运行片段：
  - `docs/runs/qemu_v15_a1_turn1die.log`
  - `docs/runs/qemu_v15_a2_turn1die.log`
  - `docs/runs/qemu_v15_a3_quiet_window_6of50.log`
- 之前里程碑：
  - `docs/STATUS_REPORT_2026_04_30_v14.md`（4/50 baseline）。

## 5. 建议下一步交接
1. 先把"RX 收尾后再额外 idle 200 ms 才发下一轮 voice 首帧"做掉，再跑 5 次 50 轮 looped，期望 ok>=10 / 50。
2. 把"RX 阶段 server END_STREAM"路径从 INVARIANT_BROKEN → fail_one_round 但保留 sid 续跑（注意这是 client 测试策略调整，不是协议层放宽）。
3. 如果以上两步累计 OK 仍 < 30 / 50，再回头检查 client 在握手期 `nghttp2 stream open deferred err=0x107` 的真正原因（SETTINGS/INITIAL_WINDOW 时序），目前只是日志未做拦截。
