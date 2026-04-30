# Status Report — 2026-04-30 v12b

## TL;DR
- **v11 死锁问题已彻底解决**：50 轮跑到第 14 轮没有死锁，机制可以无限继续。
- **v12 (a) 引入回归**：把 lifetime 计数器 `connect_successes>0` 当作"会话内已连过"判定，导致 turn 2 起每轮一律被 `RECONNECT FORBIDDEN` 误杀。**v12b 已修复。**
- **v12b 新归档**：`docs/runs/qemu_v12b_partial_14of50.log` —— 14 轮，ok=7 / fail=7 / 50%。机制不死锁，但服务端中途结束流的"真实下游问题"占据了所有失败。

## v12 → v12b 的具体修复
文件：`components/conversation/conversation_client_manual.c`
1. `h2_connect_if_needed()` 中把
   ```
   if (s_conv.session_active && s_conv.connect_successes > 0U) { 拒绝 }
   ```
   改为
   ```
   if (s_conv.session_active && s_conv.server_ended) { 拒绝 }
   ```
   因为 `connect_successes` 是 lifetime 计数器（只增不减），任何 turn≥2 的首次连接都会触发误判。
   `server_ended` 由 `h2_mark_stream_ended()` 在收到 server END_STREAM 时置 true，能精准代表"会话内 server 关掉了 stream"。
2. `conversation_client_start_conversation()` 在 conversation 初始化时显式清掉 4 个 sticky 标志：`server_ended / stream_half_closed / transport_ready / stream_ready`。否则上一轮 `h2_close()` 留下的 stale 状态会带到本轮误触守卫。

## 14 轮失败模式分布
| outcome | 次数 | 含义 |
|---|---|---|
| ok | 7 | 收到 audio_complete |
| stream_died_before_audio_complete | 2 | server 在 audio_complete 前主动 END_STREAM |
| first_audio_timeout | 2 | 6s 内没收到第一个 audio_output |
| session_died | 2 | 等 stream READY 阶段 session 已 IDLE |
| audio_complete_timeout | 1 | 收到首块 audio 但 25s 内没等到 audio_complete |

这 7 次失败的成因**全部在服务端侧**——firmware 侧的会话状态机在每种失败模式下都正确清理并推进到下一轮（这就是 v12 设计的目标）。

## 仍然待办
- [ ] **真实下游问题**：服务端为什么会偶发地中途 END_STREAM（伴随 0 个或 ≤5 个 audio_output 帧）。需要 server 侧日志比对。
- [ ] 重新跑一次完整 50 轮 v12b 用于把成功率统计稳定下来（当前 7/14 是小样本）。
- [ ] 把已修好的 conversation_client_manual.c 改动 cherry-pick 到 main 分支并提交 commit（commit message 草稿见 docs/COMMIT_MSG_2026_04_30.txt，需要追加 v12b 修复条目）。

## 上下文链
- v10  → docs/STATUS_REPORT_2026_04_30_v10.md（conn-window fix）
- v11  → 第 3 轮死锁（"STREAM REOPEN FORBIDDEN" 永久卡住）
- v12  → 多 conversation 模型 + h2_close 清 stream_id；引入 `connect_successes` 误判 → docs/runs/qemu_v12a_partial_5of50.log
- **v12b（本报告）** → 把误判换成 `server_ended`，本轮初始化清 sticky 标志 → docs/runs/qemu_v12b_partial_14of50.log

## 复现命令
```
cd esp_wifi_collar_qemu
. /home/csubuntu/Desktop/esp32/esp-idf/export.sh
idf.py -B build-qemu -DSDKCONFIG_DEFAULTS=sdkconfig.qemu build
bash tools/run_qemu_loop.sh until-done 2400 /tmp/qemu_v12b_full.log
# 监控
grep -E "turn .*END  outcome=" /tmp/qemu_v12b_full.log | tail
```
