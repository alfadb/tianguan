// SPDX-License-Identifier: GPL-3.0-or-later
//
// 软件回声消除（speexdsp MDF）。输入与参考都是 48 kHz 单声道 S16LE。
// 参考信号 = 本机正在播放的音频（渲染器实际写出的数据），麦克风信号 = 本机采集。
//
// This header only declares the interface: the implementation (and its
// speexdsp dependency) lives in recorder_aec.cxx so the host unit test can
// include this header without any OHOS headers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace tianguan {
namespace record {

class EchoCanceller {
 public:
  virtual ~EchoCanceller() = default;
  // frameSize=480（10 ms），filterLengthSamples=14400（滤波器覆盖约 300 ms 的回声延迟与尾响）。
  static std::unique_ptr<EchoCanceller> create(int sampleRate = 48000, int frameSize = 480,
                                               int filterLengthSamples = 14400);
  // 播放线程调用：追加参考信号（任意长度）。线程安全。
  virtual void pushReference(const int16_t* mono, size_t frames) = 0;
  // 麦克风线程调用：输入任意长度，输出等长（输出相对输入延迟不超过一帧，第一帧不足部分补 0）。线程安全。
  virtual size_t process(const int16_t* in, size_t frames, int16_t* out) = 0;
  // 统计：已处理帧数、参考队列是否曾为空（用于日志/测试）。
  virtual uint64_t framesProcessed() const = 0;
  virtual bool referenceUnderrun() const = 0;
};

}  // namespace record
}  // namespace tianguan
