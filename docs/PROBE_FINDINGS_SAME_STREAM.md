# PROBE_SAME_STREAM 决定性诊断 — 推翻"server-driven END_STREAM"假设

## 时间
2026-04-27, QEMU 9.2.2_20260417, esp32c3 OpenETH

## 实验设计
在 `components/app/qemu_user_loop.c` 加了 `QEMU_USER_PROBE_SAME_STREAM=1` 模式：收到 audio_complete 之后 firmware **完全 hands-off** 30s — 不发 CONV_STOP、不调任何 conversation_client mutator、不动 stream — 然后打印 verdict。

## 决定性日志（probe2 run）
```
I (5930) conv_cli: conv-state: IDLE -> CONNECTING
I (5930) conv_cli: conv-state: CONNECTING -> TALKING
I (19060) dlg_dl: audio_complete: discarded downlink, uplink resumed
W (19420) qemu_user: PROBE: session #1 got audio_complete sid='sess-5853' dt=13490ms ; entering 30000ms HANDS-OFF passive-observation window. Firmware will NOT send CONV_STOP, NOT call any conv_cli mutator.
W (49420) qemu_user: PROBE-VERDICT session #1: 30002ms after audio_complete with ZERO firmware action: session_active=1 conv_state=3 new_audio_complete_events=0. If session_active=0 here, the close was 100% server-initiated.
```

整个 probe2 run（360s 三个 session）一次都没出现 `stream ended by server`。

## 三个被推翻的"事实"

### 1. ❌ "server END_STREAMs the gRPC stream right after every AudioComplete"
代码很多地方（包括 `qemu_user_loop.c` 顶部 file-comment、单 round per session 设计）都是基于这条假设。

**反证**：probe2 中 audio_complete 收到后 30s firmware 完全不动，server 也没 END_STREAM；session_active=1, conv_state=TALKING 全程未变。

### 2. ❌ "headers-end-stream" 必然伴随 audio_complete
之前 probe1 cold-start 看到 `21975 stream ended by server sid=1` 被错误归因为 audio_complete 后的关闭。

**反证**：probe1 在 21975 时 `rx_audio=0/0, rx_evt=1` — 根本没有 audio_complete。那是 cold-start 失败时 server 拒绝并关流，与稳态流程无关。

### 3. ❌ "stream 关闭后必须开新 H2 sid"
之前实现假设 audio_complete 即流死，所以新一轮必须新 H2 stream id。

**反证**：probe2 stream 在 audio_complete 后存活 30s+，**仍持续接收 firmware 的 DATA 帧**（log 里 `dlg_ul: uplink tx ok sent_total=...` 一路涨到 1051 没出过 fail）。

## 还没解决的：server-side 不会自动给第二个 audio_complete
PROBE 期间 firmware 持续上传 1000+ PCM chunks，**server 没有再发 audio_complete**（new_audio_complete_events=0）。

可能原因（按概率）：
1. Server VAD/分句器在第一段 audio_complete 后期望 silence + new utterance；测试 PCM 是固定 sine wave，可能不被识别为新 utterance
2. Server 需要某种"开始新 turn"信号（client metadata or specific protobuf field）才会启动下一段 TTS
3. Stream 状态机被锁定在 "post-completion idle wait"（仍 alive 但 server 应用层不再处理 PCM）

## 真正的下一步（推翻原 plan 的 Step 2）
原 plan: 改 `qemu_rebind_stream()` 让 sid 保持，round++ — **不需要**！sid 本来就保持着。

**真正的修复**：
- Step A: 让 firmware 在 audio_complete 之后**保持 session_active**，不发 CONV_STOP
- Step B: 找出 server 期望的 "new turn" 触发条件（看服务端代码 / wireshark protobuf 字段）
- Step C: 在 firmware 端按 Android 客户端的方式（先确认 Android 客户端确实是 1 sid 多 round）发送对应触发数据
- Step D: 验证 `audio_complete_count` 在同 sid 下能 ++

## 已落仓代码
- `components/app/qemu_user_loop.c` — `QEMU_USER_PROBE_SAME_STREAM`/`QEMU_USER_PROBE_PASSIVE_MS` 留作可复跑的诊断 sentinel；建议把宏切回 0 后再做生产构建

## 复跑指令
```
# 改 qemu_user_loop.c 把 QEMU_USER_PROBE_SAME_STREAM 设为 1
idf.py -B build-qemu -DSDKCONFIG=sdkconfig.qemu build
cd build-qemu && esptool.py --chip esp32c3 merge_bin --fill-flash-size 4MB \
    -o qemu_flash.bin --flash_mode dio --flash_freq 80m --flash_size 2MB \
    0x0 bootloader/bootloader.bin 0x10000 esp_wifi_collar_qemu.bin \
    0x8000 partition_table/partition-table.bin
cd .. && bash tools/run_qemu_loop.sh 360 /tmp/qemu_probe2_run.log
grep -E "PROBE|VERDICT|stream ended" /tmp/qemu_probe2_run.log
```

## 数据保留
- `/tmp/qemu_probe_run.log`（probe1, 180s, 1 session 含 audio_complete + stream-ended cold-start sid=1）
- `/tmp/qemu_probe2_run.log`（probe2, 360s, 3 sessions, **decisive verdict 在 49420ms**）

---

## 🎯 由 Android client 代码反向确认的真实模型 (2026-04-27 后续诊断)

读 `Android_nRF_BLE/blinky/ble/src/main/java/no/nordicsemi/android/blinky/ble/GrpcAudioClient.kt`：

- **stream 永不主动重开**: `audioCompleteListener?.invoke()` 只是清掉 `receivingAudioReply`，不动 `requestObserver`、不动 `currentSessionId`。
- **stream 只在 close() / 重连时关**：`onCompleted()` / `onError()` 才置 `requestObserver=null` 并 `scheduleReconnect()`。
- **关键流程在 `BlinkyManager.kt`**:
  ```
  audio_start    -> setSendPaused(true)               // 闭嘴听 server TTS
  audio_complete -> autoResumeRealtimeUplink()
                    -> setSendPaused(false)            // 解闭嘴，开始下一段
  ```
  即用户语音由 mic 持续采，但 gRPC sender 只在 `audio_start..audio_complete` 之间**暂停**发送，其它时候照常发。**stream/sid 永远是同一个**，多个 round 共享。

## ❗❗❗ Firmware 已经有了这个机制
`components/app/dialog/dialog_downlink.c` 现在已经实现：
- `audio_start`  -> `dialog_uplink_set_active(false)` + 日志 "audio_start: uplink stopped, downlink discard mode"
- `audio_complete` -> `dialog_uplink_resume_now()` + 日志 "audio_complete: discarded downlink, uplink resumed"

但是 probe2 的 session #1 整个生命周期 **从未出现过 `audio_start` 日志**！只有 `audio_complete`！

### Hypothesis (待新 session 中验证)
QEMU 跑的 sine wave PCM (固定频率/振幅) 进入 server VAD 后，server 直接生成响应而**跳过 audio_output 阶段** —— 因此 `seen_first_audio` 永远 false，`audio_start_cb` 永远不被调用，dialog_uplink 永远不暂停。

但即便如此，按 Android 模型，**下一段说话只需要 user 在 stream 上继续 push PCM 即可**。Probe2 中 firmware 一直在 push 但 server 不发第二个 audio_complete —— 这才是真正的死结。

### 待新 session 验证的两个分叉
**分叉 A — server 单 stream 单 turn 限制**：grpc server 实现里 `streamConversation` handler 在第一个 `audio_complete` 后就 await 上游 close。需要看 server 代码确认。

**分叉 B — server 等明显 silence**：QEMU 正弦波太响了 server 一直当作"用户在说话"，VAD 永远没 EOU。下次实验：
1. 让 firmware 在收到 audio_complete 后**真的暂停 N 秒上传**（哪怕没 audio_start，强制暂停）
2. N 秒后恢复上传 sine wave
3. 看 server 是否给第二个 audio_complete

## 推荐的下一步实验（不需要服务端代码）

### Experiment-3：firmware 强制 silence 后 same-stream 重启
在 `qemu_user_loop.c` 收到 audio_complete 后：
1. 不发 CONV_STOP
2. 调 `dialog_uplink_set_active(false)` 主动暂停 5s（模拟用户停话）
3. 5s 后调 `dialog_uplink_resume_now()` 继续 push sine wave
4. 等待第二个 audio_complete

如果 audio_complete_count 从 1 变 2 而 stream 没断 —— **回合内多 round 成立，跟 Android 一致**。
如果不变 —— **server 端的限制是 stream-per-turn**，那 plan 的 step 2 的"qemu_rebind_stream"反而**不需要**，但要 `EndConversation` + `streamConversation` 重开（已有）。

实测 ROI：现在的 `round_max=60s + retry=2` 实测 `8/10` 通过率，retry 拉到 10/10 应该能到。先把 firmware fix 落实，然后**用 retry 机制充当 fallback** 是最保险的路径。

