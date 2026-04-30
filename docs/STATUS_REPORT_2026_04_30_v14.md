# Status Report — 2026-04-30 v14 (NO inter-turn silence)

## 用户两个 hypothesis 对照
> 1. 我们 audio_complete 后是不是立刻就开始上行音频，而不是发静音？
> 2. 我们下行接收是不是接收完整、并准确识别 audio_complete？

**用户 hypothesis #1 是对的，这是真正的根因。** v13 在 audio_complete 后还要垫
1.2 秒静音 (`STEP_PRELUDE`) + `STEP_TAIL_WAIT_RX` 期间也是静音帧，server VAD
看起来像"用户结束说话"就关 stream。

**用户 hypothesis #2 部分对：** firmware 确实"看见"了 audio_complete 事件
（`conv_cli` 在 `ConversationEvent.audio_complete_tag` 收到时 `audio_complete_count++`），
**但我们对它语义的理解错了** —— 见下面的 v14 实测。

## 已做改动
**`components/app/qemu_user_loop.c` v14**:
- 删掉 `STEP_PRELUDE`（每轮 1s 静音）
- 删掉 `STEP_TAIL_WAIT_RX`（fixture 后再发 silence 等 server）
- 删掉 `STEP_INTER_TURN_GAP`（300ms 喘息）
- audio_complete 一观察到就 `begin_user_voice_now()`：立刻
  `BSP_QEMU_MIC_MODE_VOICE_ONESHOT` + `dialog_uplink_resume_now()`，
  下一轮的 user voice fixture 紧贴上一轮的 audio_complete。

完整状态机：`BOOT → CONV_START → STREAM_READY → [VOICE → RX] ×50 → CONV_STOP`。

## v14 实测结果（决定性）
日志：`docs/runs/qemu_v14_no_silence_4of50.log` (39 KB)

```
I (11968) qemu_user: stream READY sid='sess-6050' -- entering 50-turn loop
I (11968) qemu_user: ==== turn 1/50 BEGIN_VOICE sid='sess-6050' (stream_ready) ====
I (48768) qemu_user: ==== turn 1/50 END outcome=ok           (ok=1 fail=0 ac=1)
I (48768) qemu_user: ==== turn 2/50 BEGIN_VOICE              (audio_complete_chained)
I (88968) qemu_user: ==== turn 2/50 END outcome=audio_complete_timeout (ok=1 fail=1 ac=1)
I (88968) qemu_user: ==== turn 3/50 BEGIN_VOICE              (after_ac_timeout)
I (94168) qemu_user: ==== turn 3/50 END outcome=ok           (ok=2 fail=1 ac=2)   ← sid 仍在
I (94168) qemu_user: ==== turn 4/50 BEGIN_VOICE              (audio_complete_chained)
I (97128) conv_cli: rx event#54 which_event=0 msg_len=0 (audio_output=1 audio_complete=2 error=100)
W (98118) conv_cli: stream ended by server: headers-end-stream sid=1
E (98168) qemu_user: INVARIANT BROKEN [VOICE]: server END_STREAMed mid-run (turn=4)
```

### 关键收获
1. **去掉 inter-turn silence 之后，server 真的允许 sid 不变多 turn 跑**：
   v13 在 turn 1 之后 11s 就被关流；v14 撑到了 turn 3 OK，**sid=sess-6050
   不变，stream id=1 不变，全程没发任何 EndConversation/CONV_STOP**。
   方向完全对了。

2. **但 firmware 对 `audio_complete` 事件的语义理解错了** —— 看 turn 3→4 :
   - t=94.168 firmware 收到第 2 次 `audio_complete` → 标 turn 3 OK，**立刻**进 turn 4 voice
   - t=97.128 server 又推了 1 个 event #54（`audio_output=1 audio_complete=2 error=100`
     —— 这条是当前 oneof 计数 dump，意思是这一帧是 audio_output）
   - t=98.118 server END_STREAM

   也就是说 server 在发送完 `ConversationEvent.audio_complete` 之后**还会继续发
   audio_output 尾巴**。我们一收到 audio_complete 就抢着开下一轮 mic voice，
   等于在 server 还在播 TTS 的时候硬塞用户说话进去 —— server 检测异常 → 关流。

3. **turn 2 audio_complete_timeout** 其实是同一现象的另一面：上一轮我们也是收到
   audio_complete 就立刻开 voice，但下一轮我们再等 audio_complete 时，那一帧已经
   被上一轮"消费过"了 —— 计数器还在涨，但和 voice 边界对不上。

### 与 Android app 行为差距 (用户 hypothesis #2 的真意)
"完整接收 grpc 服务器下发的数据，每次都准确识别 audio_complete" 真正要求的是：
- 不是"看到 audio_complete event 就跳到下一轮"，
- 而是 **"等到本轮 server 真的把 TTS 全部下行完毕、不再有任何 audio_output
  到达，再切到下一轮 user voice"**。

这跟 Android 客户端做法一致：Android `BlinkyManager` / collar SDK 应该是在
audio_output 流静默一段时间（例如 200–500ms 没有新 audio_output 帧）之后
才认为"server 说完了"，再开 mic 上传新一轮 user voice。
这等价于"在客户端做 server-side end-of-utterance 检测"。

## 下一步建议
1. **修正 firmware "turn ended" 判定**（v15）：
   - 不再用 `audio_complete_count++` 一发生就判定本轮结束。
   - 改成：观察"最后一次任意 audio_output 或 audio_complete 帧到达"的时间戳；
     再静默 `END_OF_TTS_QUIET_MS`（建议先 500ms）后，才进入下一轮 voice。
   - 同时本轮内必须**至少**收到过 1 个 `audio_complete`，否则按超时算。
2. v15 跑通若干轮后，把 `END_OF_TTS_QUIET_MS` 调到与 Android 完全一致（需要查 Android 端代码）。
3. 与服务端再确认：`audio_complete` 事件之后是否**约定**还能发 audio_output？
   如果按协议它应当是"最后一帧标志"，那就是服务端发完顺序错了；如果按
   实现它就是"中间标志/分段标志"（更像现在的实测），那 firmware 必须按"静默窗口"判端点。

## 复现命令
```
cd esp_wifi_collar_qemu
. /home/csubuntu/Desktop/esp32/esp-idf/export.sh
idf.py -B build-qemu -DSDKCONFIG_DEFAULTS=sdkconfig.qemu build
bash tools/run_qemu_loop.sh until-done 2400 /tmp/qemu_v14_full.log
grep -E "stream READY|BEGIN_VOICE|outcome=|stream ended by server|INVARIANT" /tmp/qemu_v14_full.log
```
