// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sunshine / Moonlight 音频渲染接口。
//
// 实现用 libopus 多流解码器把 Moonlight 的 Opus 包解成交织 S16 PCM，再经
// OH_AudioRenderer（拉模式写回调 + 环形缓冲）输出，结构照 rdp_backend.cxx 的
// rdpsnd 音频路径：
//   init():  opus_multistream_decoder_create(sampleRate, channelCount, streams,
//            coupledStreams, mapping)（参数就是下面的 POPUS_MULTISTREAM_CONFIGURATION）；
//            再按 rdp_backend.cxx 的 rdpsnd 播放路径建 OH_AudioStreamBuilder +
//            OH_AudioRenderer（S16LE / RAW / 普通延迟 / MUSIC），拉模式回调从
//            环形缓冲取 PCM；回调先预缓冲约 80 ms 再出声，欠载时退回预缓冲
//            并补静音，避免抖动造成周期性咔哒声；
//   decodeAndPlaySample(): opus_multistream_decode() 解出交织 S16 后写环形缓冲，
//            满时丢最旧的 PCM，让播放跟随实时；common-c 用空包（data=NULL /
//            长度 0）表示丢包，此时用同一个解码器的 PLC（fec=0）播出一段替代
//            音频并累计丢包数；首个正常包之前不呼叫 PLC；
//   stop(): 停止并释放 OH_AudioRenderer、销毁解码器、清空缓冲，但不释放本对象。
// 音频是旁路：OH_AudioRenderer 初始化失败或串流中报错时降级为静音（init 仍返回
// 0，会话保留视频与输入），收到的包只计数并按丢弃处理；只有解码器配置本身无效
// 才让 init 返回非 0。
// 采样率/声道数以 init 协商值为准（可能是 48kHz 立体声，也可能随服务端变化；
// 5.1/7.1 是否可播放取决于 OH_AudioRenderer 是否接受该声道数）。
#pragma once

#include <string>

#include <Limelight.h>

namespace tianguan {

// 只读计数，供后端定期打日志。
struct SunshineAudioStats {
  SunshineAudioStats()
      : packets(0),
        bytes(0),
        lostPackets(0),
        sampleRate(0),
        channels(0),
        samplesPerFrame(0) {}
  unsigned long long packets;  // receive 到的 Opus 包数（不是解码后帧数）
  unsigned long long bytes;
  unsigned long long lostPackets;  // common-c 用空包标记的丢包数（PLC 次数）
  int sampleRate;
  int channels;
  int samplesPerFrame;
};

// 音频渲染器。create() 永远返回可用实例，由后端在每次连接尝试里创建一次，并在
// LiStopConnection() 返回后延时释放。
class SunshineAudioSink {
 public:
  static SunshineAudioSink* create();

  virtual ~SunshineAudioSink() {}

  // AUDIO_RENDERER_CALLBACKS::init。返回 0 表示接受本次音频：渲染器不可用时静音
  // 降级仍返回 0；只有 Opus 配置/解码器本身无效才返回非 0（会让 common-c 放弃启动）。
  virtual int init(int audioConfiguration,
                   const POPUS_MULTISTREAM_CONFIGURATION opusConfig) = 0;
  // AUDIO_RENDERER_CALLBACKS::decodeAndPlaySample。sampleLength 是字节数；
  // data=NULL / 长度 0 表示 common-c 标记的丢包，用 PLC 生成替代音频。
  virtual void decodeAndPlaySample(char* sampleData, int sampleLength) = 0;
  // 用户静音开关（与会话的 setAudioMuted 对应）。与 rendererMuted_（渲染器不可用
  // 的故障降级位）相互独立：静音时解码线程照常解码/PLC 入环形缓冲，只有写回调
  // 改为丢弃环内数据并整块补静音，不累计播放/欠载统计。可在任意线程调用，只取
  // 环形缓冲的 lock_。幂等，值未变化时不打日志。
  virtual void setMuted(bool muted) = 0;
  // AUDIO_RENDERER_CALLBACKS::stop：音频线程已经停下，停止播放并清计数，不释放对象。
  virtual void stop() = 0;
  virtual SunshineAudioStats stats() const = 0;
  // 录制用的会话 id（diagnostics 的 sessionId）。起流前设置一次并保存为成员，
  // 写回调据此把「本应播放」的 PCM 送给录制（空字符串 = 不录制）。
  virtual void setSessionId(const std::string& sessionId) = 0;
};

}  // namespace tianguan
