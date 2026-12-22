// SPDX-License-Identifier: GPL-3.0-or-later
//
// 软件回声消除实现（speexdsp MDF）。见 recorder_aec.h。
//
// 参考、麦克风输入与输出各有一个 FIFO，全部状态由一把 mutex 保护：
//   * pushReference 追加参考信号；积压超过滤波器长度时丢弃最旧的数据，
//     只保留最近 filterLengthSamples 个样本，避免没有麦克风消费时无限增长。
//   * process 把输入追加到麦克风 FIFO，每凑满一帧就与参考 FIFO 的一帧配对
//     （参考不足一帧时整帧用 0 并标记 underrun），结果追加到输出 FIFO，
//     最后弹出 min(frames, 可用) 个样本，不足部分补 0。
//   * 空 mic / 空参考指针按 0 处理；公开入口捕获所有异常，不让异常越过 C 回调边界。
#include "recorder_aec.h"

#include <speex/speex_echo.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <vector>

#if defined(__MUSL__)
#include <hilog/log.h>
#endif

namespace tianguan {
namespace record {
namespace {

const char* kTag = "TianguanRecord";
const unsigned int kDomain = 0x0000;

void LogWarn(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
#if defined(__MUSL__)
  OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "%{public}s", line);
#else
  std::fprintf(stderr, "W %s %s\n", kTag, line);
  std::fflush(stderr);
#endif
}

void LogInfo(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
#if defined(__MUSL__)
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "%{public}s", line);
#else
  std::fprintf(stderr, "I %s %s\n", kTag, line);
  std::fflush(stderr);
#endif
}

class EchoCancellerImpl : public EchoCanceller {
 public:
  EchoCancellerImpl(int sampleRate, int frameSize, int filterLengthSamples)
      : sampleRate_(sampleRate),
        frameSize_(frameSize),
        filterLengthSamples_(filterLengthSamples) {}

  ~EchoCancellerImpl() override {
    if (state_ != nullptr) speex_echo_state_destroy(state_);
  }

  bool init() {
    state_ = speex_echo_state_init(frameSize_, filterLengthSamples_);
    if (state_ == nullptr) {
      LogWarn("speex_echo_state_init failed (rate=%d frame=%d filter=%d)",
              sampleRate_, frameSize_, filterLengthSamples_);
      return false;
    }
    int rate = sampleRate_;
    const int ctlResult = speex_echo_ctl(state_, SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
    if (ctlResult != 0) {
      LogWarn("speex_echo_ctl(SET_SAMPLING_RATE=%d) failed: %d", rate, ctlResult);
    }
    inFrame_.assign(static_cast<size_t>(frameSize_), 0);
    refFrame_.assign(static_cast<size_t>(frameSize_), 0);
    outFrame_.assign(static_cast<size_t>(frameSize_), 0);
    return true;
  }

  void pushReference(const int16_t* mono, size_t frames) override {
    if (frames == 0) return;
    try {
      std::lock_guard<std::mutex> lock(mutex_);
      if (mono == nullptr) {
        refFifo_.insert(refFifo_.end(), frames, static_cast<int16_t>(0));
      } else {
        refFifo_.insert(refFifo_.end(), mono, mono + frames);
      }
      // 没有麦克风在消费时参考只保留最近 filterLengthSamples 个样本。
      const size_t cap = static_cast<size_t>(filterLengthSamples_);
      if (refFifo_.size() > cap) {
        const size_t drop = refFifo_.size() - cap;
        refFifo_.erase(refFifo_.begin(), refFifo_.begin() + drop);
      }
    } catch (...) {
      LogWarn("pushReference failed (frames=%zu)", frames);
    }
  }

  size_t process(const int16_t* in, size_t frames, int16_t* out) override {
    if (frames == 0 || out == nullptr) return 0;
    try {
      std::lock_guard<std::mutex> lock(mutex_);
      if (in == nullptr) {
        inFifo_.insert(inFifo_.end(), frames, static_cast<int16_t>(0));
      } else {
        inFifo_.insert(inFifo_.end(), in, in + frames);
      }
      framesProcessed_ += static_cast<uint64_t>(frames);
      const size_t fs = static_cast<size_t>(frameSize_);
      while (inFifo_.size() >= fs) {
        for (size_t i = 0; i < fs; ++i) {
          inFrame_[i] = inFifo_.front();
          inFifo_.pop_front();
        }
        if (refFifo_.size() >= fs) {
          for (size_t i = 0; i < fs; ++i) {
            refFrame_[i] = refFifo_.front();
            refFifo_.pop_front();
          }
        } else {
          // 参考不足一帧：整帧按静音配对并记一次 underrun；残余半帧丢弃以保持对齐。
          referenceUnderrun_ = true;
          refFifo_.clear();
          std::fill(refFrame_.begin(), refFrame_.end(), static_cast<int16_t>(0));
        }
        speex_echo_cancellation(state_, inFrame_.data(), refFrame_.data(),
                                outFrame_.data());
        // speexdsp 的 MDF 内部带 DC notch 与预/去加重滤波器，即使参考全 0 也会
        // 改变麦克风信号。没有参考（underrun / 空参考补 0）时输出必须等于输入，
        // 所以这一帧用原始输入覆盖 speex 结果（状态仍按全 0 参考推进）。
        bool refAllZero = true;
        for (size_t i = 0; i < fs; ++i) {
          if (refFrame_[i] != 0) {
            refAllZero = false;
            break;
          }
        }
        if (refAllZero) {
          std::copy(inFrame_.begin(), inFrame_.end(), outFrame_.begin());
        }
        outFifo_.insert(outFifo_.end(), outFrame_.begin(), outFrame_.end());
      }
      const size_t produce = std::min(frames, outFifo_.size());
      for (size_t i = 0; i < produce; ++i) {
        out[i] = outFifo_.front();
        outFifo_.pop_front();
      }
      for (size_t i = produce; i < frames; ++i) out[i] = 0;
      return produce;
    } catch (...) {
      LogWarn("process failed (frames=%zu)", frames);
      for (size_t i = 0; i < frames; ++i) out[i] = 0;
      return 0;
    }
  }

  uint64_t framesProcessed() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return framesProcessed_;
  }

  bool referenceUnderrun() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return referenceUnderrun_;
  }

 private:
  int sampleRate_;
  int frameSize_;
  int filterLengthSamples_;
  SpeexEchoState* state_ = nullptr;
  mutable std::mutex mutex_;
  std::deque<int16_t> refFifo_;
  std::deque<int16_t> inFifo_;
  std::deque<int16_t> outFifo_;
  std::vector<int16_t> inFrame_;
  std::vector<int16_t> refFrame_;
  std::vector<int16_t> outFrame_;
  uint64_t framesProcessed_ = 0;
  bool referenceUnderrun_ = false;
};

}  // namespace

std::unique_ptr<EchoCanceller> EchoCanceller::create(int sampleRate, int frameSize,
                                                     int filterLengthSamples) {
  if (sampleRate <= 0 || frameSize <= 0 || filterLengthSamples <= 0) {
    LogWarn("EchoCanceller::create invalid args (rate=%d frame=%d filter=%d)",
            sampleRate, frameSize, filterLengthSamples);
    return nullptr;
  }
  try {
    std::unique_ptr<EchoCancellerImpl> impl(
        new EchoCancellerImpl(sampleRate, frameSize, filterLengthSamples));
    if (!impl->init()) return nullptr;
    LogInfo("EchoCanceller created (rate=%d frame=%d filter=%d)", sampleRate,
            frameSize, filterLengthSamples);
    return std::unique_ptr<EchoCanceller>(impl.release());
  } catch (...) {
    LogWarn("EchoCanceller::create failed");
    return nullptr;
  }
}

}  // namespace record
}  // namespace tianguan
