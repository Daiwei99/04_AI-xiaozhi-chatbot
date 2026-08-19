#pragma once

#include <stdbool.h>
#include <stddef.h>

// 在线音乐播放（路线 B：服务端转码）
//
// 设计前提：中转服务 D:\BaiduNetdiskDownload\music\music_server.py 把任意 MP3
// 转成 16000Hz / 单声道 / s16le 裸 PCM 再流式吐出来，所以设备侧收到什么就直接
// 丢给 ES8311，不解码、不重采样、不改 I2S 采样率。
// ⚠️ 放歌之前必须先在电脑上把那个脚本跑起来（python music_server.py），
//    并确认 xiaozhi_music.c 里的 XIAOZHI_MUSIC_SERVER 是电脑当前的局域网 IP。
//
// 🔴 为什么不能在设备侧解 MP3 再重采样：
//    ES8311 在本工程里是全双工共享 BCLK/WS，改播放采样率会连带把录音采样率
//    也改掉，而 AFE/WakeNet 只吃 16kHz，一放音乐唤醒词就失效。

// 按歌名开始播放。异步：立刻返回，实际播放在独立任务里。
// 已经在播时返回 false。
bool xiaozhi_music_play(const char *song_name);

// 请求停止（异步生效，任务会在下一次读循环退出）
void xiaozhi_music_stop(void);

bool xiaozhi_music_is_playing(void);

// ── 歌词 ────────────────────────────────────────────────
//
// 当前该显示的那一句；没有歌词、或者还在前奏（第一句还没到）时返回 NULL。
// 返回的是 PSRAM 里的常驻字符串，调用方不用释放、也不要改它。
//
// 🔑 由显示层**主动来拉**，而不是播放任务推给显示层：
//    推的话只能在 music_play_task 里做，而那个任务栈在 PSRAM、又是实时音频的
//    sink，在里面取 LVGL 锁（portMAX_DELAY 无界等待）会让 DMA 饿死断音。
//    显示层本来就有一个 100ms 轮询的状态任务，让它顺手拉一下最省。
const char *xiaozhi_music_lyric_line(void);

// ── 语音点歌：从服务器回传的 stt 文本里识别意图 ──────────
//
// 🔴 为什么是"本地关键词"而不是"让大模型决定"：
//    参考项目 Maggotxy/xiaozhi-esp32-music 的语音点歌走的是 MCP tool
//    self.music.play_song，而本工程实现的是**旧 IoT 协议**（8/15 还专门从
//    hello 里删掉了 features.mcp，因为代码全程不处理 type=="mcp"）。
//    旧 IoT 协议下服务器不会主动下发点歌命令，所以只能自己认。
//    代价：这是死板的关键词匹配，不是语义理解 ——「随便来点音乐」这类它不认。

// 从一句话里识别"点歌"意图。识别到则把清理后的查询串写入 out 并返回 true。
// 例：「播放周杰伦的歌」-> "周杰伦"；「我想听晴天」-> "晴天"
bool xiaozhi_music_match_request(const char *sentence, char *out, size_t out_size);

// 识别"停止播放"意图。
// ⚠️ 必须在 match_request 之前调 —— 「停止播放」里含有「播放」，
//    顺序反了会被当成"播放"+空查询串。
bool xiaozhi_music_match_stop(const char *sentence);

// 把待播歌名暂存起来（在 websocket 事件回调里调，只做拷贝，不阻塞）
void xiaozhi_music_set_pending(const char *song_name);

// 播放暂存的歌名（在业务任务里调）
bool xiaozhi_music_play_pending(void);
