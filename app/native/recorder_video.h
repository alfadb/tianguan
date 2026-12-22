// SPDX-License-Identifier: GPL-3.0-or-later
//
// Video track for session recording: AVCodec H.264 surface-mode encoder fed
// from an EGL window surface created on the render thread's shared EGL display.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

// Forward declaration of the OHOS muxer type (native_avmuxer.h:
// `typedef struct OH_AVMuxer OH_AVMuxer;`). Keeping the OHOS headers out of
// this interface mirrors render.h's NativeWindow forward declaration.
struct OH_AVMuxer;

namespace tianguan {
namespace record {

class VideoTrack {
 public:
  virtual ~VideoTrack() = default;

  // Called before OH_AVMuxer_Start: adds the video/avc track (width/height are
  // the encoded dimensions, frame rate 30). start() must have been called
  // first so the encoded dimensions are known.
  virtual bool attach(OH_AVMuxer* muxer, int32_t* trackIndex, std::string* errorMsg) = 0;

  // Creates and starts the encoder and its EGLSurface. width/height are the
  // remote frame dimensions.
  virtual bool start(int width, int height, std::string* errorMsg) = 0;

  // Called on the render thread with its GL context current. Draws the remote
  // frame into the encoder surface (contain/letterbox) and submits it.
  // frameWidth/frameHeight are the current remote frame dimensions (may change
  // while recording); values <= 0 fall back to the start() dimensions.
  virtual bool submit(unsigned texture, bool external, const float* texMatrix16,
                      int frameWidth, int frameHeight, int64_t ptsUs) = 0;

  virtual void endOfStream() = 0;
  virtual bool waitEos(int timeoutMs) = 0;
  virtual void destroy() = 0;
};

std::unique_ptr<VideoTrack> makeVideoTrack();

}  // namespace record
}  // namespace tianguan
